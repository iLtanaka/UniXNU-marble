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
import hashlib
import os
from pathlib import Path
import shutil
from marble_data_const import rename as keep_out_of_data_const
import struct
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
    parser.add_argument('--policy-dir', type=Path,
                        help='OS/ and SystemOS/ signed policies (manifest.bin, trusted-key.bin, verification.json); '
                             'default: the device scripts/policies/iphone-<version>-<build> when present')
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
    verified = verified_policies(args, tree, device, out)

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
    # C sources (the VerifiedRoot kit and the generated anchor) take an osfmk C object's flags, as on sheng.
    c = json.loads((obj / 'osfmk/DEVELOPMENT/startup.o.json').read_text().strip().rstrip(','))
    includes = ['-I', str(out / 'headers/include'), '-I', str(tree / '.cache/xnu-work/osfmk')]
    # NATIVE_UFS_SOURCE_API: registration and start are owned by the source runtime
    # (MarbleSourceStorage.cpp); no second IOKit personality exists for this driver.
    # Without a policy directory there is no NATIVE_VERIFIED_BLOCK: startRoot's validate()
    # refuses to publish, by design (package/MarbleUfs/MARBLE.md).
    flags = ['-DNATIVE_UFS_SOURCE_API=1']
    sources = [base, device / 'package/MarbleUfs/NativeUfs.cpp', device / 'package/MarbleSourceStorage.cpp']
    if verified:
        # The sheng 24A446 verified-root build: owner-key anchor, policy handoff from /chosen/memory-map RootPolicies,
        # and the BSD root binding the offline-owner-* XNU patches query (build-sheng-source-storage.py).
        # VerifiedBlockPolicy.h is vendored beside NativeUfs.cpp (from UniXNU drivers/VirtioMmioBlock: including that
        # component would require building its archive).
        includes += ['-I', str(ROOT / 'kits/VerifiedRoot/include'), '-I', str(device / 'package/MarbleUfs')]
        flags += ['-DNATIVE_VERIFIED_BLOCK=1', '-DNATIVE_VERIFIED_BLOCK_MULTI_POLICY=1', '-DNATIVE_VERIFIED_POLICY_HANDOFF=1']
        sources += [device / 'package/SourceRootPolicies.cpp', device / 'package/SourceRootBinding.cpp',
                    ROOT / 'kits/VerifiedRoot/src/verified_root.c', ROOT / 'kits/VerifiedRoot/adapters/xnu_crypto.c',
                    verified['anchor']]
    if os.environ.get('XNU_NATIVE_RAM_BLOCK') == '1':
        # CONFIG_XNU_NATIVE_RAM_BLOCK: the RAM disk that carries the Data seed (UniXNU drivers/RamBlock), registered late
        # with the source storage classes as on sheng (build-sheng-source-storage.py). Persistence stays off unless
        # data-persist is set (MarbleUfs native_ufs_store_mode).
        flags.append('-DMARBLE_RAM_BLOCK=1')
        sources.append(ROOT / 'drivers/RamBlock/NativeRamBlock.cpp')
    objects, inputs = [], {}
    objcopy = shutil.which('llvm-objcopy') or '/opt/homebrew/opt/llvm/bin/llvm-objcopy'
    for source in sources:
        output = out / (source.stem + '.o')
        record = c if source.suffix == '.c' else cpp
        command = build.compile_command(record, source, output, includes, flags)
        if source == base:
            command.append('-Wno-error')
        result = subprocess.run(command, cwd=record['directory'], text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (out / (source.stem + '.command.json')).write_text(json.dumps(command, indent=2) + '\n')
        (out / (source.stem + '.log')).write_text(result.stdout)
        if result.returncode:
            raise SystemExit(result.stdout[-6000:])
        target.check_object(output.read_bytes(), source.name)
        if source.name in ('IOBlockStorageDevice.cpp', 'NativeUfs.cpp', 'NativeRamBlock.cpp'):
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
                  verified_root=bool(verified),
                  root_publication=('policy bundle ' + verified['bundle_sha256']) if verified else 'refused without NATIVE_VERIFIED_BLOCK',
                  trusted_key_sha256=verified['key_sha256'] if verified else None)
    (out / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(archive)


def verified_policies(args, tree, device, out):
    """The signed OS/SystemOS policies of this profile, checked as build-sheng-source-storage.py checks them.

    Returns None without a policy directory (the read-only probe build). With one, writes the "VROOTB01" bundle of the
    544-byte signed headers (the hash tables are userdata objects, XNU_SOURCE_STORAGE_TABLES=userdata) to
    out/root-policies.bin, which board.toml's [payload] root_policies hands to the kernel as /chosen/memory-map
    RootPolicies, and the owner anchor to out/RootAnchor.c. Any mismatch stops the build.
    """
    build_id = os.environ.get('UNIXNU_IPSW_BUILD', '')
    if os.environ.get('XNU_SOURCE_STORAGE', '0') != '1' and args.policy_dir is None:
        # The probe defconfig (no CONFIG_XNU_SOURCE_STORAGE) keeps the read-only build even with policies shipped.
        (out / 'root-policies.bin').unlink(missing_ok=True)
        return None
    policies = args.policy_dir
    if policies is None:
        shipped = sorted((device / 'scripts/policies').glob(f'*{build_id}')) if build_id else []
        if len(shipped) > 1:
            raise SystemExit(f'more than one policy directory for {build_id}')
        policies = shipped[0] if shipped else None
    if policies is None:
        (out / 'root-policies.bin').unlink(missing_ok=True)
        return None
    policies = (device / policies if not policies.is_absolute() else policies).resolve()
    if os.environ.get('XNU_SOURCE_STORAGE_TABLES', '') != 'userdata':
        raise SystemExit('the verified-root build needs CONFIG_XNU_SOURCE_STORAGE_TABLES="userdata" (the tables do not fit the boot image)')
    selected = ['OS', 'SystemOS']
    key = (policies / 'OS/trusted-key.bin').read_bytes()
    if len(key) != 395 or any(key != (policies / f'{name}/trusted-key.bin').read_bytes() for name in selected):
        raise SystemExit('OS and SystemOS policies must share one complete owner anchor')
    manifests = []
    for name, prefix in (('OS', 'UNIXNU_ROOT_OS'), ('SystemOS', 'UNIXNU_ROOT_SYSTEMOS')):
        digest, identity = os.environ.get(prefix + '_SHA256'), os.environ.get(prefix + '_UUID')
        if not (digest and identity):
            raise SystemExit(f'the OS profile has no [root] {name.lower()}_image_sha256 / {name.lower()}_volume_uuid')
        verification = json.loads((policies / name / 'verification.json').read_text())
        if (not verification['real_c_signature_and_block_verification'] or verification['image_sha256'] != digest or
                verification['volume_uuid'].upper() != identity.upper() or
                verification['trusted_key_sha256'] != hashlib.sha256(key).hexdigest()):
            raise SystemExit(f'{name}: require complete verification of the actual {build_id} image')
        header = policies / name / 'manifest.header.bin'
        data = header.read_bytes() if header.is_file() else (policies / name / 'manifest.bin').read_bytes()[:544]
        if len(data) != 544 or data[56:88].hex() != digest:
            raise SystemExit(f'{name}: policy header does not describe the selected image')
        manifests.append(data)
    cursor = 32 + 16 * len(manifests)
    table = bytearray()
    for data in manifests:
        table += struct.pack('<QQ', cursor, len(data))
        cursor += len(data)
    bundle = struct.pack('<8sQQQ', b'VROOTB01', 1, len(manifests), cursor) + table + b''.join(manifests)
    (out / 'root-policies.bin').write_bytes(bundle)
    # board.toml's [payload] root_policies is the committed copy beside the headers: the payload must hand the kernel
    # exactly the policies whose anchor this build links in.
    committed = policies / 'root-policies.bin'
    if not committed.is_file() or committed.read_bytes() != bundle:
        raise SystemExit(f'{committed} is missing or differs from the bundle built from its headers')
    anchor = out / 'RootAnchor.c'
    anchor.write_text('#include <stdint.h>\nconst uint8_t verified_root_key[395] = {' + ','.join(str(b) for b in key) + '};\n')
    return dict(anchor=anchor, bundle_sha256=hashlib.sha256(bundle).hexdigest(), key_sha256=hashlib.sha256(key).hexdigest())


if __name__ == '__main__':
    main()
