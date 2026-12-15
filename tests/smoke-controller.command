#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p work
xcrun clang++ -std=c++17 -Dunix -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I. -Isrc -Itests/simulation tests/controller-smoke.cpp -o work/controller-smoke
./work/controller-smoke
