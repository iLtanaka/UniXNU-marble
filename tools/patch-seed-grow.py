#!/usr/bin/env python3
"""patch-seed-grow.py SEED_DATA_GROW_PY: CI-only fix for UniXNU-dev scripts/seed-data-grow.py on macos-26.

Right after `hdiutil attach -nomount`, `diskutil apfs list` may not list the container yet, or names its physical
store as a slice (diskNs1). Retry for 20 s and accept the slice (run 46577175921: "No APFS container found").
Run 46577831688 showed the real cause: hdiutil lists the synthesized container disk (disk10) before the raw image disk (disk9),
so `store` named the container, not its physical store. Match every /dev/diskN of the attach output and detach the raw disk."""
import sys
from pathlib import Path

p = Path(sys.argv[1]); s = p.read_text()
old_store = """        store = re.match(r'(/dev/disk\\d+)', attached).group(1).split('/')[-1]
"""
new_store = """        disks = re.findall(r'/dev/(disk\\d+)\\b(?!s)', attached)
        store = disks[0]
"""
if s.count(old_store) != 1:
    sys.exit('seed-data-grow.py store line changed upstream; review tools/patch-seed-grow.py')
s = s.replace(old_store, new_store)
old = """            listing = plistlib.loads(subprocess.check_output(['diskutil', 'apfs', 'list', '-plist']))
            container = None
            for entry in listing['Containers']:
                if any(s['DeviceIdentifier'] == store for s in entry.get('PhysicalStores', [])):
                    container = entry['ContainerReference']
            if not container:
"""
new = """            import time
            container = None
            for _ in range(20):
                listing = plistlib.loads(subprocess.check_output(['diskutil', 'apfs', 'list', '-plist']))
                for entry in listing['Containers']:
                    for ps in entry.get('PhysicalStores', []):
                        if ps['DeviceIdentifier'] in disks:
                            container, store = entry['ContainerReference'], ps['DeviceIdentifier']
                if container:
                    break
                time.sleep(1)
            if not container:
                print(attached, file=sys.stderr)
                print(subprocess.check_output(['diskutil', 'list']).decode(), file=sys.stderr)
"""
if s.count(old) != 1:
    sys.exit('seed-data-grow.py changed upstream; review tools/patch-seed-grow.py')
p.write_text(s.replace(old, new))
print('patched', p)
