#!/bin/bash
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
source="$root/assets/h200-popart.png"
output="$root/driverkit/Host/Assets/H200Host.icns"
temporary=$(mktemp -d /private/tmp/h200-app-icon.XXXXXX)
trap 'rm -rf "$temporary"' EXIT
iconset="$temporary/H200Host.iconset"
mkdir -p "$iconset" "$(dirname "$output")"

sips -z 16 16 "$source" --out "$iconset/icon_16x16.png" >/dev/null
sips -z 32 32 "$source" --out "$iconset/icon_16x16@2x.png" >/dev/null
sips -z 32 32 "$source" --out "$iconset/icon_32x32.png" >/dev/null
sips -z 64 64 "$source" --out "$iconset/icon_32x32@2x.png" >/dev/null
sips -z 128 128 "$source" --out "$iconset/icon_128x128.png" >/dev/null
sips -z 256 256 "$source" --out "$iconset/icon_128x128@2x.png" >/dev/null
sips -z 256 256 "$source" --out "$iconset/icon_256x256.png" >/dev/null
sips -z 512 512 "$source" --out "$iconset/icon_256x256@2x.png" >/dev/null
sips -z 512 512 "$source" --out "$iconset/icon_512x512.png" >/dev/null
sips -z 1024 1024 "$source" --out "$iconset/icon_512x512@2x.png" >/dev/null

swift -module-cache-path "$temporary/swift-cache" \
    "$root/tools/package-icon.swift" "$iconset" "$output"
