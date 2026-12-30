#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Firmware slot 2 for the OP-XONT 71000: header + uImage, system from 0x980000, then the marks that let OpenWrt make its settings area.
usage: mkslot.py UIMAGE SQUASHFS OUT"""
import struct,sys,zlib
SLOT,SYS,END,BLK=0x780000,0x980000,0xe80000,0x10000
k,s=(open(f,'rb').read() for f in sys.argv[1:3])
if s[:4]!=b'hsqs': sys.exit('not a squashfs')
used,=struct.unpack_from('<Q',s,40);s=s[:used];s+=b'\xff'*(-len(s)%4)
if 0x140+len(k)>SYS-SLOT: sys.exit('kernel too big: %d'%len(k))
if len(s)>END-SYS-8*BLK: sys.exit('system too big: %d'%len(s))
h=bytearray(b'\0'*0x128+b'\xff'*0x18)
def w(o,*v): struct.pack_into('<%dI'%len(v),h,o,*v)
def t(o,v): h[o:o+len(v)]=v
w(0,0x99999999,0x44444444,0x55555555,0xaaaaaaaa)
for o in (0x24,0xa0): t(o,b'OpenWrt')
t(0x90,b'ZXIC DG501 NULL ')
w(0x50,1,SYS-SLOT+len(s),len(k),0x140,zlib.crc32(k),len(s),SYS-SLOT,zlib.crc32(s))
w(0x70,0x80000,0x180000,0x200000,0x580000,SLOT,SYS-SLOT,SYS,END-SYS)	# slot 1, then slot 2
w(0xd4,1);w(0xd8,zlib.crc32(h[0x14:0xd8]));t(0xdc,b'20260101000000')
w(0xf0,0,0xffffffff,0x01000000,0x00010000)
t(0x100,b'V2.1S6');t(0x110,b'\x15V$VZX01D501')
o=bytes(h)+k;o+=b'\xff'*(SYS-SLOT-len(o))+s;o+=b'\xff'*(-len(o)%BLK)+b'\xde\xad\xc0\xde'
open(sys.argv[3],'wb').write(o+b'\xff'*(-len(o)%BLK))
