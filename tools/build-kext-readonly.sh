#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD
mkdir -p build/kext-readonly
destination="$root/build/kext-readonly/H200Probe.kext"
if [[ -e "$destination" ]]; then
    echo "Output already exists: $destination" >&2
    exit 1
fi
temporary=$(mktemp -d "$root/build/.kext-readonly.XXXXXX")
trap 'rm -rf "$temporary"' EXIT
./build.sh "$temporary"
/usr/bin/python3 - "$temporary/H200Probe.kext/Contents/Info.plist" <<'PY'
import plistlib, sys
from pathlib import Path
path = Path(sys.argv[1])
info = plistlib.loads(path.read_bytes())
personalities = info['IOKitPersonalities']
personalities['SAS2008 IOC Facts']['H200EnableIOCFacts'] = False
controller = personalities['SAS2008 SCSI HBA']
controller.update(H200EnableSASDriver=True, H200ReadOnly=True,
                  H200WriteTestTarget=0, H200Debug=True)
path.write_bytes(plistlib.dumps(info))
assert controller['IOPCIPrimaryMatch'] == '0x00721000'
assert controller['IOPCISecondaryMatch'] == '0x1f1c1028'
PY
/usr/bin/plutil -lint "$temporary/H200Probe.kext/Contents/Info.plist"
mv "$temporary/H200Probe.kext" "$destination"
echo "Read-only test bundle: $destination"
echo "No extension was installed or loaded."
