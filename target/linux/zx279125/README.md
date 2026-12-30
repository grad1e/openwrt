# OpenWrt for the ZTE ZX279125 (Optilink OP-XONT 71000)

This branch runs OpenWrt on a small GPON fibre box (ONU) with the ZTE ZX279125 chip.
It turns the box into a plain bridge: fibre on one side, one LAN port on the other.
There is no router, no Wi-Fi and no phone support.

It is an early port, tested on **one** device. Please read the warnings first.

## Warnings

- **Laser.** The fibre port sends invisible laser light. Never look into it.
  The driver starts with the laser off. It only turns on when you ask for it, or when
  "start automatically" is set in the settings.
- **Your provider.** A box that sends at the wrong moment can disturb other customers on the
  same fibre. Only use this on your own line, with the serial number your provider gave you.
- **You can lose the device.** Make a full copy of the flash first and have a serial console
  connected. Do not overwrite the boot loader or the stock firmware in slot 1.

## Hardware

| Part | Value |
| --- | --- |
| Chip | ZTE ZX279125, one ARM Cortex-A9 core |
| Memory | 32 MB |
| Flash | 16 MB SPI NOR, two firmware slots |
| LAN | one port, 1 Gbit/s |
| Optical chip | GN25L95 |

## What works

- Registration on the fibre, OMCI, and the bridge with one VLAN
- About 200 Mbit/s in both directions on a 200/200 line
- Multicast in both directions, IPv4 and IPv6. IPv6 with DHCP (without PPPoE) needs this. A real
  line with IPv6 DHCP is **not tested yet**
- Settings page (Network > GPON) and live status page (Status > GPON): light, temperature,
  traffic and the last 24 hours
- Reset button: under 1 second restarts the device, 5 seconds or more deletes all settings

## What does not work yet

- Large bursts: when more than about 16 packets arrive in one burst, the chip loses about
  1 % of the rest. The cause is not known
- Upgrades from the web page
- Speeds far above 200 Mbit/s are not tested well

## Build

The long list of settings keeps the image small enough for 32 MB of memory and one flash slot.

```
./scripts/feeds update -a
./scripts/feeds install -a
cat > .config <<'EOF'
CONFIG_TARGET_zx279125=y
CONFIG_TARGET_zx279125_generic=y
CONFIG_TARGET_zx279125_generic_DEVICE_optilink_op-xont-71000=y
CONFIG_DEVEL=y
CONFIG_IMAGEOPT=y
CONFIG_PREINITOPT=y
CONFIG_BUSYBOX_CUSTOM=y
CONFIG_BUSYBOX_CONFIG_DEVMEM=y
CONFIG_BUSYBOX_CONFIG_SHA256SUM=y
CONFIG_TARGET_PREINIT_TIMEOUT=2
CONFIG_TARGET_SQUASHFS_BLOCK_SIZE=256
CONFIG_KERNEL_CC_OPTIMIZE_FOR_SIZE=y
CONFIG_KERNEL_DEVMEM=y
CONFIG_KERNEL_SLUB_TINY=y
# CONFIG_KERNEL_KALLSYMS is not set
# CONFIG_KERNEL_DEBUG_INFO is not set
# CONFIG_KERNEL_DEBUG_FS is not set
# CONFIG_KERNEL_CGROUPS is not set
# CONFIG_KERNEL_NAMESPACES is not set
# CONFIG_KERNEL_SECCOMP is not set
# CONFIG_USE_SECCOMP is not set
# CONFIG_KERNEL_AIO is not set
# CONFIG_KERNEL_IO_URING is not set
# CONFIG_KERNEL_FANOTIFY is not set
# CONFIG_KERNEL_FHANDLE is not set
# CONFIG_KERNEL_IP_MROUTE is not set
# CONFIG_KERNEL_IPV6_MROUTE is not set
# CONFIG_KERNEL_KEYS is not set
# CONFIG_KERNEL_MPTCP is not set
# CONFIG_KERNEL_POSIX_MQUEUE is not set
# CONFIG_KERNEL_SWAP is not set
# CONFIG_KERNEL_BPF_SYSCALL is not set
# CONFIG_KERNEL_ELF_CORE is not set
# CONFIG_KERNEL_CRASHLOG is not set
# CONFIG_KERNEL_MAGIC_SYSRQ is not set
# CONFIG_PACKAGE_apk-mbedtls is not set
# CONFIG_PACKAGE_openwrt-keyring is not set
# CONFIG_SIGNED_PACKAGES is not set
# CONFIG_SIGNATURE_CHECK is not set
CONFIG_TARGET_ROOTFS_INITRAMFS=y
CONFIG_TARGET_INITRAMFS_COMPRESSION_XZ=y
CONFIG_PACKAGE_libmbedtls=m
CONFIG_PACKAGE_libustream-mbedtls=m
CONFIG_DROPBEAR_ECDSA=y
CONFIG_DROPBEAR_ED25519=y
EOF
make defconfig
make
```

You get two files in `bin/targets/zx279125/generic/`:

- `...-initramfs-kernel.bin` runs from memory only. Use this one first. A restart brings the
  old firmware back.
- `...-squashfs-slot2.bin` is for firmware slot 2.

## Install

You need a serial console: header `XS2` on the board, 115200 baud, 3.3 V. Counted from the round end,
pin 1 is TX of the box, pin 2 is RX and pin 3 is GND. Leave pin 4 (3.3 V) open.

Connect the LAN port too and give your computer the address `192.168.10.2` on that cable.

### With the script

`target/linux/zx279125/image/install.py` does all steps, on Linux or macOS. It only needs Python 3 and `ssh`:

    python3 install.py install /dev/ttyUSB0 ...-initramfs-kernel.bin ...-squashfs-slot2.bin full-flash.bin

It starts OpenWrt from memory, saves the whole flash to `full-flash.bin`, asks before it writes, writes slot 2,
compares the whole flash, makes slot 2 the default and restarts once to check. From then on **every normal
power-on starts OpenWrt**. It takes about 15 minutes and stops at the first problem. All settings of an older
OpenWrt in slot 2 are deleted, so note them first. Keep `full-flash.bin` private: it holds your serial number and
passwords.

Back to the stock firmware in slot 1 (`2` instead of `1` chooses OpenWrt again):

    python3 install.py choose /dev/ttyUSB0 1

### By hand

1. Take the fibre out. Turn the box on and press the space bar within 3 seconds to stop U-Boot.
   Any key works except `1`.
2. Type `xmodem 0x40600000`, send `...-initramfs-kernel.bin` with XMODEM (1K blocks, about 5 minutes),
   then type `bootm 0x40600000`. OpenWrt now runs from memory.
3. Copy the whole flash first and keep the file safe. It holds your serial number and passwords:

       ssh root@192.168.10.1 'for n in $(grep -v rootfs_data /proc/mtd | grep -o "^mtd[0-9]*"); do cat /dev/${n}ro; done' > full-flash.bin

   The file must be exactly 16777216 bytes.
4. Write slot 2. The first 2 MB go to `kernel`, the rest to `rootfs`:

       dd if=IMAGE-slot2.bin bs=65536 count=32 | ssh root@192.168.10.1 'mtd write - kernel'
       dd if=IMAGE-slot2.bin bs=65536 skip=32 | ssh root@192.168.10.1 'mtd write - rootfs'

5. Restart, stop U-Boot again and start slot 2 by hand:

       sf read 0x40600000 0x780000 0x200000
       bootm 0x40600140

   The first start takes about 80 seconds longer, because the settings area is prepared.

After these steps a normal power-on still starts the stock firmware in slot 1. To go back, just restart the box.
U-Boot reads its choice from the text `BootImageNum=` at flash address `0xe80000` (0 is slot 1, 1 is
slot 2). `install.py choose` changes it.

## Settings

At the first start the box reads its own GPON serial number from the factory data in flash (partition
`params`, read only). If only a serial number set by hand is found there, that one is used. The
default VLAN is 100. The laser stays off. Check these values on the GPON page and set what your
provider needs.

When a line does not come up, `cat /proc/gpon_omci` shows the last OMCI messages between the
provider and the ONU. They are **private**: they contain the serial number and login values.

The management address is `192.168.10.1`. There is no password: set one.

## Credits

This port is built on the work of others:

- [OpenWrt PR 25469](https://github.com/openwrt/openwrt/pull/25469): basic ZTE support, the SPI
  flash driver by Stefan Dösinger and the MDIO driver by Navid Ghahremani
- [alphaonex86/openwrt](https://github.com/alphaonex86/openwrt) by Herman Brule: the GPON driver
  ours is made from, and the shared `gpon_*` files (commit `22b662b144c2`). One change there:
  `OMCI_IP_HOST_MAX` is 10 instead of 8
- [AliLostInTheDark/openwrt-rtkpon](https://github.com/AliLostInTheDark/openwrt-rtkpon): gauges,
  graphs and style of the status page (commit `6f7993010e`). The idea of removing unused web pages
  is from [openwrt-galachip](https://github.com/AliLostInTheDark/openwrt-galachip)

Licence: GPL-2.0, see the first line of each file. No files of the stock firmware are included.
