#!/bin/bash
set -euo pipefail

cd "$(dirname "$0")"
sdk=$(xcrun --sdk macosx --show-sdk-path)
headers="$sdk/System/Library/Frameworks/Kernel.framework/Headers"
output=${1:-build}
bundle="$output/H200Probe.kext"

mkdir -p "$bundle/Contents/MacOS"
plutil -lint Info.plist
xcrun --sdk macosx clang++ -arch x86_64 -std=c++17 -Dunix -DKERNEL \
    -mmacosx-version-min=26.0 -mkernel -fapple-kext -nostdinc -isystem "$headers" \
    -I. -Isrc -Wall -Wextra -Werror -Wno-deprecated-declarations -O2 -c src/H200Probe.cpp -o "$output/H200Probe.o"
xcrun --sdk macosx ld -arch x86_64 -kext -undefined dynamic_lookup \
    -platform_version macos 26.0 "$(xcrun --sdk macosx --show-sdk-version)" \
    "$output/H200Probe.o" -o "$bundle/Contents/MacOS/H200Probe"
cp Info.plist "$bundle/Contents/Info.plist"
file "$bundle/Contents/MacOS/H200Probe"
