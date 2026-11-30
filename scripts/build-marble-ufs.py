#!/usr/bin/env python3
"""Build the marble source UFS runtime archive (MarbleUfs).

Reduced form of UniXNU's build-sheng-source-storage.py for the marble bring-up
probe ladder: it compiles the public IOBlockStorageDevice implementation
(re-registered below the original prelinked kext class, exactly as the sheng
script does), the board fork package/MarbleUfs/NativeUfs.cpp and the minimal
package/MarbleSourceStorage.cpp runtime, and archives them as
build/marble-ufs/libMarbleUfs.a for CONFIG_XNU_EXTRA_LD_ARCHIVES.

Differences from the sheng builder: no NATIVE_VERIFIED_BLOCK (marble has no
signed root-policy build yet, so root publication stays refused by startRoot's
validate()), no policy bundle, no Data RAM disk / BootLog / benchmark sources.
Run through `unixnu build kernel` (which sets UNIXNU_DEVICE and has already
prepared the storage headers and the kernel compile records).
"""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import shutil
from marble_data_const import rename as keep_out_of_data_const
import subprocess

ROOT = Path(__file__).resolve().parents[1]
# The assembled tree's refer/IOStorageFamily is this revision (out/feeds checkout);
# the same pin the sheng source-storage builder compiles against.
IOSTORAGEFAMILY_REVISION = '7edb88fbae296fb7c8ce2f64e115e116e566d51c'


def helper(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', type=Path, default=ROOT)
    parser.add_argument('--device', type=Path)
    args = parser.parse_args()
    tree = args.tree.resolve()
    device = (args.device or Path(os.environ.get('UNIXNU_DEVICE', tree))).resolve()
    for candidate in (device / 'package/MarbleUfs/NativeUfs.cpp', device / 'package/MarbleSourceStorage.cpp'):
        if not candidate.is_file():
            raise SystemExit(f'{candidate} not found; pass --device or run through unixnu build kernel')
    if os.environ.get('UNIXNU_XNU_ARCH', 'arm64e') != 'arm64e':
        raise SystemExit('This adapter requires the arm64e iPhone profile')
    build = helper('source_compile', ROOT / 'scripts/build-sheng-source-drivers.py')
    headers = helper('source_headers', ROOT / 'scripts/prepare-storage-headers.py')
    target = helper('source_target', ROOT / 'scripts/kernel_target.py')
    storage = tree / 'refer/IOStorageFamily'
    out = tree / 'build/marble-ufs'
    out.mkdir(parents=True, exist_ok=True)
    header_report = headers.prepare(storage, IOSTORAGEFAMILY_REVISION, out / 'headers')

    base = out / 'IOBlockStorageDevice.cpp'
    original = (storage / 'IOBlockStorageDevice.cpp').read_text()
    macro = 'OSDefineMetaClassAndAbstractStructors(IOBlockStorageDevice,IOService)'
    if original.count(macro) != 1:
        raise SystemExit('Pinned IOBlockStorageDevice registration macro changed')
    # The same late registration sheng uses: the source class registers below the
    # ORIGINAL prelinked kext metaclass (native_source_storage_parent), under its own
    # runtime name, so the original IOBlockStorageDriver can still match the source device.
    base.write_text(original.replace(macro, '''
extern "C" const OSMetaClass *native_source_storage_parent(void);
OSDefineMetaClassWithInit(IOBlockStorageDevice, IOService, )
IOBlockStorageDevice::MetaClass::MetaClass()
    : OSMetaClass("UniXNUBlockStorageDevice", native_source_storage_parent(), sizeof(IOBlockStorageDevice)) {}
OSDefineAbstractStructors(IOBlockStorageDevice, IOService)
OSDefineOperatorMethods(IOBlockStorageDevice)
'''))
    obj = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
    record = obj / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
    cpp = json.loads(record.read_text().strip().rstrip(','))
    includes = ['-I', str(out / 'headers/include'), '-I', str(tree / '.cache/xnu-work/osfmk')]
    # NATIVE_UFS_SOURCE_API: registration and start are owned by the source runtime
    # (MarbleSourceStorage.cpp); no second IOKit personality exists for this driver.
    # No NATIVE_VERIFIED_BLOCK here: without the signed policy bundle startRoot's
    # validate() refuses to publish, by design (package/MarbleUfs/MARBLE.md).
    flags = ['-DNATIVE_UFS_SOURCE_API=1']
    sources = [base, device / 'package/MarbleUfs/NativeUfs.cpp', device / 'package/MarbleSourceStorage.cpp']
    objects, inputs = [], {}
    objcopy = shutil.which('llvm-objcopy') or '/opt/homebrew/opt/llvm/bin/llvm-objcopy'
    for source in sources:
        output = out / (source.stem + '.o')
        command = build.compile_command(cpp, source, output, includes, flags)
        if source == base:
            command.append('-Wno-error')
        result = subprocess.run(command, cwd=cpp['directory'], text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (out / (source.stem + '.command.json')).write_text(json.dumps(command, indent=2) + '\n')
        (out / (source.stem + '.log')).write_text(result.stdout)
        if result.returncode:
            raise SystemExit(result.stdout[-6000:])
        target.check_object(output.read_bytes(), source.name)
        if source.name in ('IOBlockStorageDevice.cpp', 'NativeUfs.cpp'):
            # Late registration: MarbleSourceStorage.cpp calls these after the original
            # kext metaclass exists; a normal __mod_init_func would run too early.
            late = output.with_suffix('.late.o')
            subprocess.run([objcopy, '--remove-section=__DATA,__mod_init_func',
                            f'--globalize-symbol=__GLOBAL__sub_I_{source.name}', output, late], check=True)
            output = late
        # Keep relocated const data (vtables) in __DATA: the native __DATA_CONST has no room (marble_data_const.py).
        keep_out_of_data_const(output)
        objects.append(output)
        inputs[str(source)] = build.sha(source)
    archive = out / 'libMarbleUfs.a'
    archive.unlink(missing_ok=True)
    ar = shutil.which('llvm-ar') or 'ar'
    subprocess.run([ar, 'rcs', archive, *objects], check=True)
    report = dict(archive=str(archive), archive_sha256=build.sha(archive), sources=inputs,
                  headers=header_report, target=target.TRIPLE,
                  verified_root=False, root_publication='refused without NATIVE_VERIFIED_BLOCK')
    (out / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(archive)


if __name__ == '__main__':
    main()
