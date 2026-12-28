#!/usr/bin/env bash
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
OUT="$ROOT/build/adreno-v127-shim"
mkdir -p "$OUT"

echo "=== [1/2] Running static & binary ABI regression checks ==="
python3 "$HERE/test_shim_abi.py"

echo "=== [2/2] Running host GSL shim concurrency & ABI unit tests (ASan + UBSan) ==="
gcc -O2 -g -Wall -Wextra -Wno-unused-function -Wno-int-to-pointer-cast -Wno-pointer-to-int-cast \
   -pthread -fsanitize=address,undefined -fno-sanitize-recover=all \
   -I"$HERE" -o "$OUT/test_host_logic" "$HERE/test_host_logic.c" -ldl
"$OUT/test_host_logic"
