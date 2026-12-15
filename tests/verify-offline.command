#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p work
compiler=(xcrun clang++ -std=c++17 -Dunix -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)
"${compiler[@]}" -I. -Isrc tests/check.cpp -o work/check-offline
./work/check-offline
"${compiler[@]}" -I. -Isrc -Itests/simulation tests/config-check.cpp -o work/config-check-offline
./work/config-check-offline
./tests/check-headers.command
./tests/fuzz-protocol.command
./tests/smoke-controller.command
/usr/bin/python3 tests/simulation/check-volume-guard.py
/usr/bin/python3 -B tests/check-signing-policy.py
/usr/bin/plutil -lint Info.plist
echo "Offline checks passed."
