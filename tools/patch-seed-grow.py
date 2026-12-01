#!/usr/bin/env python3
"""patch-seed-grow.py SEED_DATA_GROW_PY: CI-only fix for UniXNU-dev scripts/seed-data-grow.py on macos-26.

Right after `hdiutil attach -nomount`, `diskutil apfs list` may not list the container yet, or names its physical
store as a slice (diskNs1). Retry for 20 s and accept the slice (run 46577175921: "No APFS container found")."""
import sys
from pathlib import Path

p = Path(sys.argv[1]); s = p.read_text()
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
                    if any(s['DeviceIdentifier'] == store or s['DeviceIdentifier'].startswith(store + 's')
                           for s in entry.get('PhysicalStores', [])):
                        container = entry['ContainerReference']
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
