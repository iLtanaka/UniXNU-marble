#!/usr/bin/env python3
"""Keep the marble board archives out of the native kernel's __DATA_CONST.

XnuPrelink places the native __DATA_CONST and __LASTDATA_CONST at the start of the 24A446 collection's
__DATA_CONST, ahead of the first retained kext (AppleARMPlatform's __DATA_CONST at 0xfffffff007ef3578). The
kernel without board drivers used 0x11c000 + 0x4000 of that 0x123578-byte run, so the vtables of MarbleUfs,
IOBlockStorageDevice and the USB log probe pushed __LASTDATA_CONST over it ("Native __LASTDATA_CONST overlaps a
retained segment", CI run 46503170730). Native __DATA has 0x80000 bytes free before Libm's __DATA.

XNU's link renames __DATA,__const to __DATA_CONST,__const for every input. This renames that section of the
board objects to __DATA,__marble_const first, so the linker keeps it in __DATA. The section header names are fixed
16-byte fields, so nothing else in the object moves. The data stays writable instead of being made read-only at
lockdown, the same trade UniXNU's sheng builder makes for its touch firmware on the macOS collection.
"""
import struct
import sys
from pathlib import Path

MH_MAGIC_64 = 0xfeedfacf
LC_SEGMENT_64 = 0x19
OLD = (b'__DATA', b'__const')
NEW = b'__marble_const'


def name(raw):
    return raw.split(b'\0', 1)[0]


def rename(path):
    path = Path(path)
    data = bytearray(path.read_bytes())
    magic, _, _, filetype, ncmds, _, _, _ = struct.unpack_from('<IiiIIIII', data, 0)
    if magic != MH_MAGIC_64 or filetype != 1:
        raise SystemExit(f'{path}: not a thin 64-bit Mach-O object')
    offset, renamed = 32, 0
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<II', data, offset)
        if cmd == LC_SEGMENT_64:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            for index in range(nsects):
                section = offset + 72 + index * 80
                if (name(data[section + 16:section + 32]), name(data[section:section + 16])) == OLD:
                    data[section:section + 16] = NEW.ljust(16, b'\0')
                    renamed += 1
        offset += cmdsize
    path.write_bytes(data)
    return renamed


if __name__ == '__main__':
    for argument in sys.argv[1:]:
        print(argument, rename(argument))
