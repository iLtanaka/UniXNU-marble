#!/usr/bin/env python3
"""Compile the marble polled CDC-ACM kernel-log gadget into the device archive the kernel links.

Modeled on UniXNU-sheng scripts/build-gop-legacy-display-27.py: the kernel build's own compile
records (kernel.py build_archives leaves them in build/xnu/ios-obj) give the exact compiler flags
of the selected kernel; the builder replaces only the source and output paths, compiles the two
device package sources (kits/marble = package/, the device kit of board.toml) and archives the
objects with ar. The archive is force-loaded into the kernel by the board defconfig
(CONFIG_XNU_EXTRA_LD_ARCHIVES). No Apple binaries are involved: the sources are
package/MarbleUsbLog.c (the driver) and package/UsbLogProbe.cpp (the boot-argument gate and
worker thread, the UsbProbe.cpp pattern).
"""
import hashlib
import json
import os
import subprocess
import sys
from pathlib import Path
from kernel_target import ARCH, IOS_VERSION

BUILD = os.environ.get('UNIXNU_IPSW_BUILD') or '24A446'
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or BUILD != '24A446':
    raise SystemExit('This USB-log builder supports the arm64e iPhone/iPadOS 27 (24A446) kernel of this board.')
ROOT = Path(__file__).resolve().parents[1]
KITS = ROOT / 'kits/marble'           # the device package, linked at kits/<board.kit> by the release
OUT = ROOT / 'build/marble-usb-log'
OUT.mkdir(parents=True, exist_ok=True)
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))


def run(cmd, cwd=None):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, cwd=cwd)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def record(src, dst, recipe, extra):
    """Compile src with the flags of one kernel object (compile-record reuse, as build-gop-legacy-display-27.py)."""
    rc = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837' / recipe).read_text().strip().rstrip(','))
    cmd, args, i = [], rc['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == rc['file']:
            cmd.append(str(src))
        elif value in ('-o', '-MF', '-MT', '-MJ'):
            if value == '-o':
                cmd += ['-o', str(dst)]
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    run(cmd + list(extra), cwd=rc['directory'])


# The driver, a kernel C object: the flags of an osfmk core (as the sheng package C drivers use).
record(KITS / 'MarbleUsbLog.c', OUT / 'MarbleUsbLog.o', 'osfmk/DEVELOPMENT/startup.o.json',
       ['-Wall', '-Wextra', '-Werror', '-mgeneral-regs-only',
        '-I', str(ROOT / '.cache/xnu-work/osfmk'), '-I', str(KITS)])
# The boot-argument gate and worker thread, a kernel C++ object: the flags of an IOKit file,
# as UsbProbe.cpp is compiled on sheng. No classes are defined, so no __mod_init_func handling.
record(KITS / 'UsbLogProbe.cpp', OUT / 'UsbLogProbe.o', 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json',
       ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
        '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
        '-I', str(ROOT / '.cache/xnu-work/osfmk'), '-I', str(KITS)])
# Keep relocated const data (vtables) in __DATA: the native __DATA_CONST has no room (marble_data_const.py).
from marble_data_const import rename as keep_out_of_data_const
for obj in (OUT / 'MarbleUsbLog.o', OUT / 'UsbLogProbe.o'):
    keep_out_of_data_const(obj)
archive = OUT / 'libMarbleUsbLog.a'
archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', archive, OUT / 'MarbleUsbLog.o', OUT / 'UsbLogProbe.o'])
(OUT / 'build-report.json').write_text(json.dumps(dict(
    sources=['kits/marble/MarbleUsbLog.c', 'kits/marble/UsbLogProbe.cpp'],
    source_sha256={name: sha(ROOT / 'kits/marble' / name.split('/')[-1]) for name in
                   ('kits/marble/MarbleUsbLog.c', 'kits/marble/UsbLogProbe.cpp')},
    archive=archive.name, archive_sha256=sha(archive)), indent=2) + '\n')
print(f'USB log: {archive.name} ({sha(archive)[:16]}...)')
