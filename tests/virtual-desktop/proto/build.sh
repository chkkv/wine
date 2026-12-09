#!/bin/bash
# Build the virtual desktop layer protocol test as a Wine PE executable.
# The Wine tree must already have been configured and built (make), because the
# test links against the generated import libraries.
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
BUILD=${WINE_BUILD:-$ROOT/build/build-wine}
CC=${CC:-x86_64-w64-mingw32-gcc}

if [ ! -f "$BUILD/include/config.h" ]; then
    echo "error: $BUILD does not look like a configured Wine build (set WINE_BUILD)" >&2
    exit 2
fi

NTDLL="$BUILD/dlls/ntdll/x86_64-windows/libntdll.a"
MSVCRT="$BUILD/dlls/msvcrt/x86_64-windows/libmsvcrt.a"
KERNEL32="$BUILD/dlls/kernel32/x86_64-windows/libkernel32.a"
USER32="$BUILD/dlls/user32/x86_64-windows/libuser32.a"
GDI32="$BUILD/dlls/gdi32/x86_64-windows/libgdi32.a"

for lib in "$NTDLL" "$MSVCRT" "$KERNEL32" "$USER32" "$GDI32"; do
    if [ ! -f "$lib" ]; then
        echo "error: missing Wine import library $lib" >&2
        exit 2
    fi
done

mkdir -p "$HERE/build"
"$CC" -o "$HERE/build/proto_test.exe" "$HERE/proto_test.c" \
    -I"$ROOT/include" -I"$ROOT/include/msvcrt" -I"$BUILD/include" \
    -D_MSVCR_VER=0 -D__WINESRC__ -D__WINE_PE_BUILD \
    -Wall -Wdeclaration-after-statement \
    -Wl,--start-group "$NTDLL" "$MSVCRT" "$KERNEL32" "$USER32" "$GDI32" -Wl,--end-group

echo "built $HERE/build/proto_test.exe"
