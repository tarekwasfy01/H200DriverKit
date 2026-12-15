#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
for mode in disabled probe bringup; do
    case "$mode" in
        disabled) ./tools/build-driverkit.sh ;;
        probe) ./tools/build-driverkit.sh --probe --debug ;;
        bringup) ./tools/build-driverkit.sh --bringup --debug ;;
    esac
    python3 - "$mode" <<'PY'
import plistlib,sys
from pathlib import Path
app=Path('build/driverkit/H200Host.app')
dext=app/'Contents/Library/SystemExtensions/com.tarekwasfy.h200.driver.dext'
p=plistlib.loads((dext/'Info.plist').read_bytes())['IOKitPersonalities']['Dell H200']
assert p['H200EnableIOCFacts'] == (sys.argv[1]=='probe')
assert p['H200EnableControllerBringup'] == (sys.argv[1]=='bringup')
assert p['H200Debug'] == (sys.argv[1]!='disabled')
assert not p['H200WritableSASAddress']
assert p['IOPCIPrimaryMatch']=='0x00721000' and p['IOPCISecondaryMatch']=='0x1f1c1028'
assert (dext/'com.tarekwasfy.h200.driver').is_file()
PY
done
# Leave the default artifact disabled.
./tools/build-driverkit.sh
echo "Unsigned DriverKit build and personality checks passed."
