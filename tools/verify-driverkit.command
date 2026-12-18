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
host_info=plistlib.loads((app/'Contents/Info.plist').read_bytes())
driver_info=plistlib.loads((dext/'Info.plist').read_bytes())
p=plistlib.loads((dext/'Info.plist').read_bytes())['IOKitPersonalities']['Dell H200']
assert p['H200EnableIOCFacts'] == (sys.argv[1]=='probe')
assert p['H200EnableControllerBringup'] == (sys.argv[1]=='bringup')
assert p['H200Debug'] == (sys.argv[1]!='disabled')
assert not p['H200WritableSASAddress']
assert p['IOPCIPrimaryMatch']=='0x00721000' and p['IOPCISecondaryMatch']=='0x1f1c1028'
assert (dext/'com.tarekwasfy.h200.driver').is_file()
for info,icon_path in (
    (host_info,app/'Contents/Resources/H200Host.icns'),
    (driver_info,dext/'H200Host.icns'),
):
    assert info['CFBundleIconFile']=='H200Host.icns'
    assert icon_path.is_file()
    icon=icon_path.read_bytes()
    assert icon[:4]==b'icns' and int.from_bytes(icon[4:8],'big')==len(icon)
assert driver_info['CFBundleDisplayName']=='H200 SAS Controller'
dma_source=Path('driverkit/H200Driver/DriverKitDmaBuffer.hpp').read_text()
set_length=dma_source.index('slot.memory->SetLength(bytes)')
prepare_dma=dma_source.index('slot.command->PrepareForDMA(')
assert set_length < prepare_dma, 'SetLength must establish valid DMA range before PrepareForDMA'
PY
done
# Keep the SCSI-family queue setup in its documented controller callback.
python3 - <<'PY'
from pathlib import Path
source = Path('driverkit/H200Driver/H200Driver.cpp').read_text()
iig = Path('driverkit/H200Driver/H200Driver.iig').read_text()
start = source.split('kern_return_t IMPL(H200Driver, Start)', 1)[1].split('static void stopOnFault', 1)[0]
initialize = source.split('kern_return_t IMPL(H200Driver, UserInitializeController)', 1)[1].split('kern_return_t IMPL(H200Driver, UserStartController)', 1)[0]
assert 'Start(provider, SUPERDISPATCH)' in start
assert 'SetDispatchQueue(' not in start
assert 'TYPE(IOInterruptDispatchSource::InterruptOccurred) QUEUENAME(InterruptQueue)' in iig
assert 'QUEUENAME(AuxiliaryQueue)' in iig
assert initialize.index('SetDispatchQueue("AuxiliaryQueue"') < initialize.index('SetDispatchQueue("InterruptQueue"')
assert 'IOInterruptDispatchSource::Create(pci, 0, state->interruptQueue' in initialize
print('PASS SCSI lifecycle and queue registration order')
PY
# Leave the default artifact disabled.
./tools/build-driverkit.sh
echo "Unsigned DriverKit build and personality checks passed."
