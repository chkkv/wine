#!/bin/bash
# Build SDL2 for x86_64 macOS from the release tarball in ref.sh.
#
# winebus dlopen()s libSDL2-2.0.0.dylib, so this build only needs to provide
# the headers at compile time and a matching x86_64 dylib at runtime.
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
# shellcheck source=../../scripts/common.sh
source "$SCRIPT_DIR/../../scripts/common.sh"

: "${DEP_SRC:?DEP_SRC is required}"
: "${DEP_INSTALL:?DEP_INSTALL is required}"

cd "$DEP_SRC"

BUILD_DIR="$DEP_SRC/build-x64"
rm -rf "$BUILD_DIR"

cmake -B "$BUILD_DIR" -S "$DEP_SRC" -G Ninja \
    -DCMAKE_OSX_ARCHITECTURES=x86_64 \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=11.0 \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$DEP_INSTALL" \
    -DSDL_SHARED=ON \
    -DSDL_STATIC=OFF \
    -DSDL_TEST=OFF \
    -DSDL_TESTS=OFF

cmake --build "$BUILD_DIR" -j "${JOBS:-4}"
cmake --install "$BUILD_DIR"

lib="$DEP_INSTALL/lib/libSDL2-2.0.0.dylib"
[ -f "$lib" ] || die "SDL2 dylib was not installed: $lib"
file "$lib" | grep -q "x86_64" || die "SDL2 was not built for x86_64: $lib"

# Keep the dylib relocatable next to the Wine tree.
relocate_dylib "$lib" "$DEP_INSTALL"

# The CMake install creates these symlinks, but build-deps only copies the
# listed artifacts.  Recreate them in the shared destination so -lSDL2 works.
mkdir -p "$DEP_DEST/lib"
ln -sfn libSDL2-2.0.0.dylib "$DEP_DEST/lib/libSDL2.dylib"
ln -sfn libSDL2-2.0.0.dylib "$DEP_DEST/lib/libSDL2-2.0.dylib"
