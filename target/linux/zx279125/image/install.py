#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Install OpenWrt in firmware slot 2 of the Optilink OP-XONT 71000. For macOS and Linux.

  install.py install PORT INITRAMFS-KERNEL.bin SQUASHFS-SLOT2.bin BACKUP.bin
      Starts OpenWrt from memory, saves the whole flash to BACKUP.bin, asks, writes
      slot 2, compares the flash, makes slot 2 the default and restarts once to check.
      All settings of an older OpenWrt in slot 2 are deleted. Slot 1 is never written.
  install.py choose PORT 1|2
      Changes only the slot that a normal power-on starts: 1 is the stock firmware, 2 is OpenWrt.

PORT is the serial console, such as /dev/ttyUSB0 or /dev/cu.usbserial-0001.

  --interface NAME   network interface of the LAN cable, if the computer has several
  --address IP       address of the box while it runs from memory (default 192.168.10.1)
"""
import argparse, binascii, hashlib, os, re, secrets, select, struct, subprocess, sys, termios, time, zlib

SIZE, SLOT1, SLOT2, SYSTEM2, CHOICE, BLOCK = 1 << 24, 0x80000, 0x780000, 0x980000, 0xe80000, 0x10000
RAM, RAM_BLANK, RAM_CHECK = 0x40600000, 0x40700000, 0x40800000
BOARD = 'optilink,op-xont-71000'
PARTS = [('uboot', 0x80000), ('kernel0', 0x180000), ('rootfs0', 0x580000), ('kernel', 0x200000),
         ('rootfs', 0x500000), ('others', 0x10000), ('params', 0x10000), ('usercfg', 0x160000)]
CHOICE_TEXT = re.compile(rb'BootImageNum=0x0000000([01]),Image1Status=0x[0-9a-f]{8},Image0Status=0x[0-9a-f]{8},'
                         rb'DownloadState=0x[0-9a-f]{8},LastBooting=0x[0-9a-f]{8},O7State=0x[0-9a-f]{8},\xff+')
DIGIT = 22  # place of the slot number in that text


class Stop(Exception):
    pass


def say(text):
    print(text, flush=True)


def check_uimage(d):
    """True if U-Boot would start this kernel."""
    if len(d) < 64:
        return False
    magic, hcrc, _, size, load, entry, dcrc = struct.unpack('>7I', d[:28])
    head = bytearray(d[:64])
    head[4:8] = bytes(4)
    return (magic == 0x27051956 and zlib.crc32(head) == hcrc and size <= len(d) - 64 and
            zlib.crc32(d[64:64 + size]) == dcrc and load == entry == 0x40008000 and load + size <= RAM)


def check_slot(flash, start):
    """True if U-Boot accepts the firmware slot. The same checks as in the boot loader."""
    h = flash[start:start + 0x140]
    if h[:16] != struct.pack('<4I', 0x99999999, 0x44444444, 0x55555555, 0xaaaaaaaa):
        return False
    b = 0x14 + struct.unpack_from('<I', h, 0x10)[0]
    if b + 0xdc > 0x140:
        return False
    u = lambda o: struct.unpack_from('<I', h, b + o)[0]
    kernel = flash[start + 0x140:start + 0x140 + u(0x44)]
    at = u(0x74 if start == SLOT2 else 0x64)
    system = flash[at:at + u(0x50)]
    return (zlib.crc32(h[b:b + 0xc4]) == u(0xc4) and u(0xd8) == 0 and zlib.crc32(kernel) == u(0x4c) and
            u(0x50) > 0 and at >= start + 0x140 + u(0x44) and at + u(0x50) <= start + 0x700000 and
            zlib.crc32(system) == u(0x58) and kernel[:4] == b'\x27\x05\x19\x56')


def slot_number(block):
    m = CHOICE_TEXT.fullmatch(block)
    if not m:
        raise Stop('the flash block with the slot number does not look as expected')
    return int(m[1]) + 1


class Serial:
    def __init__(self, port):
        self.fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        a = termios.tcgetattr(self.fd)
        a[0] = a[1] = a[3] = 0
        a[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
        a[4] = a[5] = termios.B115200
        termios.tcsetattr(self.fd, termios.TCSANOW, a)
        termios.tcflush(self.fd, termios.TCIOFLUSH)

    def read(self, secs):
        if not select.select([self.fd], [], [], secs)[0]:
            return b''
        d = os.read(self.fd, 65536)
        if not d:
            raise Stop('the serial port was closed')
        return d

    def write(self, d):
        while d:
            select.select([], [self.fd], [], 5)
            try:
                d = d[os.write(self.fd, d):]
            except BlockingIOError:
                pass

    def until(self, marks, secs):
        b, end = b'', time.time() + secs
        while time.time() < end:
            b += self.read(.1)
            if any(m in b for m in marks):
                return b
        return None

    # --- boot loader ---
    def stop_boot(self, secs):
        if self.until([b'stop autoboot'], secs) is None:
            raise Stop('the boot loader did not show up on the serial console')
        self.write(b' ')
        if self.until([b'\n=> '], 8) is None:
            raise Stop('the boot loader did not stop')

    def type(self, text):
        for c in text.encode():
            self.write(bytes([c]))
            if self.until([bytes([c])], 2) != bytes([c]):
                self.write(b'\x03')
                raise Stop('the boot loader did not repeat "%s" correctly' % text)
        self.write(b'\r')

    def started(self, secs=60):
        """Nothing may be typed before this: any key during the countdown stops the boot loader."""
        if self.until([b'Starting kernel'], secs) is None:
            raise Stop('the boot loader did not start the system')

    def run(self, text, secs=20):
        self.type(text)
        b = self.until([b'\n=> '], secs)
        if b is None:
            raise Stop('no answer from the boot loader to: ' + text)
        if re.search(rb'(?i)unknown command|usage|fail|error|not found|no spi', b):
            raise Stop('the boot loader refused: ' + text)
        return b

    def memory(self, at, n):
        r = b''
        for a, d in re.findall(rb'(?m)^([0-9a-f]{8}): ((?:[0-9a-f]{2} ){1,16})', self.run('md.b 0x%x 0x%x' % (at, n))):
            if int(a, 16) != at + len(r):
                raise Stop('unreadable memory listing')
            r += bytes.fromhex(d.decode())
        if len(r) != n:
            raise Stop('incomplete memory listing')
        return r

    def same(self, a, b, n):
        return b'Total of %d byte(s) were the same' % n in self.run('cmp.b 0x%x 0x%x 0x%x' % (a, b, n))

    def send(self, data):
        self.type('xmodem 0x%x' % RAM)
        if self.until([b'C'], 15) is None:
            raise Stop('the boot loader does not wait for the file')
        blocks, n, bad, shown = (len(data) + 1023) // 1024, 0, 0, 0
        while n < blocks:
            p = data[n * 1024:n * 1024 + 1024].ljust(1024, b'\x1a')
            q = (n + 1) & 255
            self.write(bytes([2, q, 255 - q]) + p + struct.pack('>H', binascii.crc_hqx(p, 0)))
            r, end = b'', time.time() + 12
            while not r and time.time() < end:
                r = self.read(.2).replace(b'C', b'')
            if r[-1:] == b'\x06':
                n, bad = n + 1, 0
                if n * 10 // blocks > shown:
                    shown = n * 10 // blocks
                    say('   %d%%' % (shown * 10))
            elif b'\x18' in r:
                raise Stop('the boot loader cancelled the transfer')
            else:
                bad += 1
                if bad > 8:
                    self.write(b'\x18\x18\x18')
                    raise Stop('too many errors on the serial line')
        self.write(b'\x04')
        if self.until([b'=> '], 15) is None:
            raise Stop('no answer after the transfer')

    def choose(self, slot):
        """Change one digit in the text at CHOICE. A block left blank by a power cut means slot 1."""
        self.run('sf read 0x%x 0x%x 0x%x' % (RAM, CHOICE, BLOCK))
        old = self.memory(RAM, 0x90)
        now = slot_number(old)
        text = len(old.rstrip(b'\xff'))
        self.run('mw.b 0x%x 0xff 0x%x' % (RAM_BLANK, BLOCK))
        if not self.same(RAM + text, RAM_BLANK + text, BLOCK - text):
            raise Stop('the block with the slot number holds other data, it was not changed')
        if now == slot:
            say('   slot %d is the default already' % slot)
            return
        self.run('mw.b 0x%x 0x%x 1' % (RAM + DIGIT, 0x30 + slot - 1))
        if self.memory(RAM, 0x90) != old[:DIGIT] + b'%d' % (slot - 1) + old[DIGIT + 1:]:
            raise Stop('wrong change in memory, the flash was not changed')
        for _ in range(3):
            self.run('sf erase 0x%x 0x%x' % (CHOICE, BLOCK))
            self.run('sf write 0x%x 0x%x 0x%x' % (RAM, CHOICE, BLOCK))
            self.run('mw.b 0x%x 0 0x%x' % (RAM_CHECK, BLOCK))
            self.run('sf read 0x%x 0x%x 0x%x' % (RAM_CHECK, CHOICE, BLOCK))
            if self.same(RAM, RAM_CHECK, BLOCK):
                say('   slot %d is the default now' % slot)
                return
        raise Stop('the block with the slot number is WRONG after 3 tries. Do not switch the box off: run "choose" again')


class Box:
    """OpenWrt on the box, over SSH."""
    def __init__(self, serial, address, interface):
        self.serial, self.address = serial, address
        self.cmd = ['ssh', '-o', 'BatchMode=yes', '-o', 'UserKnownHostsFile=/dev/null', '-o', 'StrictHostKeyChecking=no',
                    '-o', 'LogLevel=ERROR', '-o', 'ConnectTimeout=3', '-o', 'ServerAliveInterval=5']
        if interface:
            self.cmd += ['-B', interface]
        self.cmd += ['root@' + address]

    def ask(self, command, data=None, secs=120):
        try:
            p = subprocess.run(self.cmd + [command], input=data, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                               stdin=subprocess.DEVNULL if data is None else None, timeout=secs)
        except subprocess.TimeoutExpired:
            return None
        return p.stdout if p.returncode == 0 else None

    def wait(self, ready, secs, hint=None):
        """Write a random word on the serial console and look for it over SSH: so it is this box and no other one."""
        word, end, shown = secrets.token_hex(8), time.time() + secs, False
        start = time.time()
        while time.time() < end:
            self.serial.write(b'\rtrue; echo %s > /tmp/install-id\r' % word.encode())
            self.serial.until([b'\0'], 2)  # keeps the serial buffer empty
            r = self.ask('cat /tmp/install-id; ' + ready, secs=10)
            if r is not None and r.split()[:1] == [word.encode()]:
                return
            if hint and not shown and time.time() - start > 120:
                say(hint)
                shown = True
        raise Stop('OpenWrt does not answer at %s' % self.address)

    def flash(self):
        n = ' '.join(name for name, _ in PARTS)
        read = ('for n in %s; do m=$(sed -n "s/^\\(mtd[0-9]*\\):.*\\"$n\\"\\$/\\1/p" /proc/mtd); '
                'cat /dev/${m}ro || exit 1; done' % n)
        d = self.ask(read, secs=300)
        if d is None or len(d) != SIZE:
            raise Stop('the flash could not be read')
        if (self.ask('{ %s; } | md5sum' % read, secs=300) or b'').split()[:1] != [hashlib.md5(d).hexdigest().encode()]:
            raise Stop('two readings of the flash differ')
        return d


def yes(question):
    try:
        return input(question + ' Type yes to go on: ').strip().lower() == 'yes'
    except EOFError:
        return False


def install(a):
    kernel, image = (open(f, 'rb').read() for f in (a.kernel, a.image))
    if not check_uimage(kernel) or len(kernel) > 0x500000:
        raise Stop('%s is damaged or not the initramfs-kernel image' % a.kernel)
    if len(image) > CHOICE - SLOT2 or len(image) % BLOCK or not check_slot(b'\xff' * SLOT2 + image, SLOT2):
        raise Stop('%s is damaged or not the squashfs-slot2 image' % a.image)
    if os.path.exists(a.backup):
        raise Stop('%s exists already, choose another name' % a.backup)

    s = Serial(a.port)
    box = Box(s, a.address, a.interface)
    say('1. Take the fibre OUT and connect the LAN cable. Then switch the box off and on.')
    s.stop_boot(900)
    say('2. Sending OpenWrt to the memory, about 5 minutes')
    s.send(kernel)
    s.type('bootm 0x%x' % RAM)
    s.started()
    say('3. Starting it from memory')
    box.wait('grep -q " / tmpfs " /proc/mounts && ! grep -q jffs2 /proc/mounts', 240,
             '   No answer at %s yet. The computer needs an address in the same network on the LAN cable:\n'
             '     Linux: sudo ip addr add 192.168.10.2/24 dev INTERFACE\n'
             '     macOS: sudo ifconfig INTERFACE alias 192.168.10.2 255.255.255.0\n'
             '   With several networks also use --interface. Still trying.' % a.address)
    if (box.ask('cat /tmp/sysinfo/board_name') or b'').strip() != BOARD.encode():
        raise Stop('this is not an ' + BOARD)
    mtd = dict((n.decode(), int(z, 16)) for z, n in re.findall(rb'mtd\d+: ([0-9a-f]+) [0-9a-f]+ "(\w+)"', box.ask('cat /proc/mtd') or b''))
    if any(mtd.get(n) != z for n, z in PARTS):
        raise Stop('the flash has another layout')

    say('4. Saving the whole flash')
    old = box.flash()
    default = slot_number(old[CHOICE:CHOICE + BLOCK])
    with os.fdopen(os.open(a.backup, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), 'wb') as f:
        f.write(old)
        f.flush()
        os.fsync(f.fileno())
    say('   %s: 16777216 bytes, read twice. Keep it private: it holds serial number and passwords' % a.backup)
    if not check_slot(old, SLOT1):
        say('   WARNING: the firmware in slot 1 is not valid. There is nothing to go back to if slot 2 fails')
    say('   A normal power-on starts slot %d now' % default)
    if not yes('5. Slot 2 is overwritten and becomes the default.'):
        raise Stop('nothing was written')

    new = old[:SLOT2] + image + old[SLOT2 + len(image):]
    cut = SYSTEM2 - SLOT2
    for _ in range(2):
        say('   writing slot 2, leave the power on')
        ok = (box.ask('mtd -q write - kernel', image[:cut], 300) is not None and
              box.ask('mtd -q write - rootfs', image[cut:], 300) is not None)
        if ok and box.flash() == new:
            break
        say('   the flash is not as expected')
    else:
        raise Stop('slot 2 could not be written. The default was not changed (slot %d)' % default)
    say('   the whole flash is exactly as expected')

    say('6. Restarting to make slot 2 the default. If nothing happens within a minute, switch the box off and on')
    box.ask('(sleep 1; reboot) >/dev/null 2>&1 &')
    s.stop_boot(900)
    s.choose(2)
    say('7. First start of slot 2, up to 3 minutes')
    s.run('sf read 0x%x 0x%x 0x%x' % (RAM, SLOT2, SYSTEM2 - SLOT2), 30)
    s.type('bootm 0x%x' % (RAM + 0x140))
    s.started()
    settled = 'grep -q " /overlay jffs2 " /proc/mounts'
    box.wait(settled, 300)
    say('8. Restarting once more without touching it')
    box.ask('sync; (sleep 1; reboot) >/dev/null 2>&1 &')
    if s.until([b'stop autoboot'], 90) is None:
        raise Stop('the box did not restart. Switch it off and on and look at the serial console')
    s.started()
    box.wait(settled, 240)
    say('DONE. Every normal power-on starts OpenWrt in slot 2 now.')
    say('Open http://192.168.10.1, set a password, then the values of your provider under Network > GPON.')
    say('Back to the stock firmware: %s choose %s 1' % (sys.argv[0], a.port))


def choose(a):
    s = Serial(a.port)
    if a.slot == 1:
        say('The stock firmware may turn the laser on by itself.')
    say('Take the fibre OUT, then switch the box off and on.')
    s.stop_boot(900)
    start = SLOT1 if a.slot == 1 else SLOT2
    s.run('sf read 0x%x 0x%x 0x10000' % (RAM, start))
    if s.memory(RAM, 16) != struct.pack('<4I', 0x99999999, 0x44444444, 0x55555555, 0xaaaaaaaa):
        raise Stop('there is no firmware in slot %d, nothing was changed' % a.slot)
    s.choose(a.slot)
    say('DONE. Switch the box off and on to start slot %d.' % a.slot)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter, usage=argparse.SUPPRESS)
    p.add_argument('--interface')
    p.add_argument('--address', default='192.168.10.1')
    c = p.add_subparsers(dest='what', required=True, metavar='install|choose')
    i = c.add_parser('install')
    for n in ('port', 'kernel', 'image', 'backup'):
        i.add_argument(n)
    h = c.add_parser('choose')
    h.add_argument('port')
    h.add_argument('slot', type=int, choices=(1, 2))
    a = p.parse_args()
    try:
        (install if a.what == 'install' else choose)(a)
    except (Stop, OSError) as e:
        sys.exit('STOPPED: %s' % e)
    except KeyboardInterrupt:
        sys.exit('\nSTOPPED by you')


if __name__ == '__main__':
    main()
