#!/bin/bash
# Build the virtual desktop D3D11 clear/present fixture (64-bit Windows PE).
#
# The fixture is a normal Win32 program: it links against the system mingw
# import libraries, so it does not need a configured Wine build.  Override CC
# to use another cross compiler.
#
#   ./build-d3d11clear.sh
#   CC=x86_64-w64-mingw32-gcc ./build-d3d11clear.sh
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
CC=${CC:-x86_64-w64-mingw32-gcc}
OUT=${OUT:-$HERE/fixtures/d3d11clear.exe}

if ! command -v "$CC" >/dev/null 2>&1; then
    echo "error: $CC not found (install mingw-w64 or set CC)" >&2
    exit 2
fi

"$CC" -O2 -Wall -Wextra -Wno-unused-parameter -municode -mconsole \
    -o "$OUT" "$HERE/tools/d3d11clear.c" \
    -ld3d11 -ldxgi -ldxguid -lgdi32 -luser32 -lmsvcrt -lkernel32

echo "built $OUT"
