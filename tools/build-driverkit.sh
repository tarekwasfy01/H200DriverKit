#!/bin/bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"
mode=disabled
debug=0
for arg in "$@"; do
    case "$arg" in
        --probe|--bringup)
            if [[ "$mode" != disabled ]]; then echo "Choose one controller mode" >&2; exit 2; fi
            mode=${arg#--} ;;
        --debug) debug=1 ;;
        *) echo "Usage: $0 [--probe|--bringup] [--debug]" >&2; exit 2 ;;
    esac
done
# Resolve SDKs outside the checkout. The driverkit/ directory can otherwise
# be mistaken for an SDK by xcrun on case-insensitive filesystems.
dk=$(cd /private/tmp && xcrun --sdk driverkit --show-sdk-path)
mac=$(cd /private/tmp && xcrun --sdk macosx --show-sdk-path)
frameworks="$dk/System/DriverKit/System/Library/Frameworks"
out="$root/build/driverkit"
gen="$out/generated"
app="$out/H200Host.app"
dext="$app/Contents/Library/SystemExtensions/com.tarekwasfy.h200.driver.dext"
mkdir -p "$gen/H200Driver" "$dext" "$app/Contents/MacOS"

xcrun iig --def "$root/driverkit/H200Driver/H200Driver.iig" \
    --header "$gen/H200Driver.h" --impl "$gen/H200Driver.iig.cpp" \
    --framework-name H200Driver --deployment-target 24.0 -- \
    -x c++ -isysroot "$dk" -F "$frameworks" -D__IIG=1 -D__DRIVERKIT__=1
cp "$gen/H200Driver.h" "$gen/H200Driver/H200Driver.h"
flags=(-target x86_64-apple-driverkit24.0 -isysroot "$dk" -F "$frameworks"
       -std=c++17 -Dunix -fno-exceptions -fno-rtti -Wall -Wextra -Werror
       -Wno-unused-parameter -I "$gen" -I driverkit/compat
       -I driverkit/H200Driver -I src -I .)
xcrun clang++ "${flags[@]}" -c driverkit/H200Driver/H200Driver.cpp -o "$gen/driver.o"
# IIG emits a void async sender whose generated local return status is not
# consumed; keep all other warnings as errors for the generated translation unit.
xcrun clang++ "${flags[@]}" -Wno-unused-but-set-variable \
    -c "$gen/H200Driver.iig.cpp" -o "$gen/iig.o"
xcrun clang++ "${flags[@]}" -c driverkit/H200Driver/DriverKitCoreCompile.cpp -o "$gen/core.o"
xcrun clang++ -target x86_64-apple-driverkit24.0 -isysroot "$dk" -F "$frameworks" \
    -framework DriverKit -framework PCIDriverKit -framework SCSIControllerDriverKit \
    "$gen/driver.o" "$gen/iig.o" "$gen/core.o" -o "$dext/com.tarekwasfy.h200.driver"
xcrun swiftc -module-cache-path "$out/swift-cache" -target x86_64-apple-macosx15.0 -sdk "$mac" \
    -framework AppKit -framework SystemExtensions driverkit/Host/main.swift \
    -o "$app/Contents/MacOS/H200Host"
python3 - "$root" "$app" "$dext" "$mode" "$debug" <<'PY'
from pathlib import Path
import plistlib,sys
root,app,dext=map(Path,sys.argv[1:4])
def expand(value):
    if isinstance(value,str):
        for k,v in {'PRODUCT_BUNDLE_IDENTIFIER':'com.tarekwasfy.h200.driver',
                    'EXECUTABLE_NAME':'com.tarekwasfy.h200.driver',
                    'PRODUCT_NAME':'com.tarekwasfy.h200.driver',
                    'CURRENT_PROJECT_VERSION':'21','MARKETING_VERSION':'0.4.17'}.items():
            value=value.replace('$('+k+')',v)
        return value
    if isinstance(value,dict): return {k:expand(v) for k,v in value.items()}
    if isinstance(value,list): return [expand(v) for v in value]
    return value
info=expand(plistlib.loads((root/'driverkit/H200Driver/Info.plist').read_bytes()))
personality=info['IOKitPersonalities']['Dell H200']
personality['H200EnableIOCFacts']=sys.argv[4]=='probe'
personality['H200EnableControllerBringup']=sys.argv[4]=='bringup'
personality['H200Debug']=sys.argv[5]=='1'
(dext/'Info.plist').write_bytes(plistlib.dumps(info))
(app/'Contents/Info.plist').write_bytes(plistlib.dumps({
    'CFBundleIdentifier':'com.tarekwasfy.h200','CFBundleExecutable':'H200Host',
    'CFBundleName':'H200Host','CFBundlePackageType':'APPL','CFBundleVersion':'21',
    'CFBundleShortVersionString':'0.4.17','LSMinimumSystemVersion':'15.0',
    'NSPrincipalClass':'NSApplication','NSHighResolutionCapable':True}))
PY
plutil -lint "$dext/Info.plist" "$app/Contents/Info.plist"
echo "Unsigned development bundle: $app"
echo "No driver was installed or activated."
