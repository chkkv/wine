#!/bin/bash
# Build Nettle for x86_64 macOS from the release tarball in ref.sh.
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
# shellcheck source=../../scripts/common.sh
source "$SCRIPT_DIR/../../scripts/common.sh"

: "${DEP_SRC:?DEP_SRC is required}"
: "${DEP_INSTALL:?DEP_INSTALL is required}"

cd "$DEP_SRC"

BUILD_ARCH="$(uname -m)"
[ "$BUILD_ARCH" = "arm64" ] && BUILD_ARCH="aarch64"

CFLAGS_X64="-O2 -arch x86_64 -mmacosx-version-min=11.0"

./configure \
    --prefix="$DEP_INSTALL" \
    --build="$BUILD_ARCH-apple-darwin" \
    --host=x86_64-apple-darwin \
    --enable-mini-gmp \
    --disable-static \
    --disable-documentation \
    --disable-openssl \
    CC="clang -arch x86_64" \
    CFLAGS="$CFLAGS_X64" \
    LDFLAGS="-mmacosx-version-min=11.0"

make -j "${JOBS:-4}"
make install

# Make the installed dylibs relocatable: Wine bundles them next to each
# other under lib/wine/x86_64-unix.
for lib in "$DEP_INSTALL"/lib/libnettle*.dylib "$DEP_INSTALL"/lib/libhogweed*.dylib; do
    # Skip symlinks; the real versioned file is rewritten below.
    [ -f "$lib" ] && [ ! -L "$lib" ] || continue
    relocate_dylib "$lib" "$DEP_INSTALL"
done
