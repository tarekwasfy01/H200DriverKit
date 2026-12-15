#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p work
xcrun clang++ -std=c++17 -Dunix -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Itest-assets/simulation protocol-fuzz.cpp -o work/protocol-fuzz
./work/protocol-fuzz
