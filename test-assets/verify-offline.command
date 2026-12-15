#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p work
compiler=(xcrun clang++ -std=c++17 -Dunix -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)
"${compiler[@]}" check.cpp -o work/check-offline
./work/check-offline
"${compiler[@]}" -Itest-assets/simulation config-check.cpp -o work/config-check-offline
./work/config-check-offline
./test-assets/check-headers.command
./test-assets/fuzz-protocol.command
./test-assets/smoke-controller.command
/usr/bin/python3 test-assets/simulation/check-volume-guard.py
/usr/bin/plutil -lint Info.plist
echo "Offline checks passed."
