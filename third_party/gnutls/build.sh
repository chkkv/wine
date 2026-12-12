#!/bin/bash
# Build GnuTLS for x86_64 macOS from the release tarball in ref.sh.
#
# third_party/nettle must be built into the same install root first; its
# pkg-config files are read from $DEP_DEST.
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
# shellcheck source=../../scripts/common.sh
source "$SCRIPT_DIR/../../scripts/common.sh"

: "${DEP_SRC:?DEP_SRC is required}"
: "${DEP_INSTALL:?DEP_INSTALL is required}"
: "${DEP_DEST:?DEP_DEST is required}"

[ -f "$DEP_DEST/lib/pkgconfig/nettle.pc" ] || \
    die "nettle is not installed in $DEP_DEST; build third_party/nettle first"

cd "$DEP_SRC"

BUILD_ARCH="$(uname -m)"
[ "$BUILD_ARCH" = "arm64" ] && BUILD_ARCH="aarch64"

CFLAGS_X64="-O2 -arch x86_64 -mmacosx-version-min=11.0"

# Only look at the dependency install root.  This avoids picking up host
# (arm64) Homebrew libraries during the x86_64 cross build.
export PKG_CONFIG_LIBDIR="$DEP_DEST/lib/pkgconfig"
export PKG_CONFIG_PATH="$DEP_DEST/lib/pkgconfig"

./configure \
    --prefix="$DEP_INSTALL" \
    --build="$BUILD_ARCH-apple-darwin" \
    --host=x86_64-apple-darwin \
    --with-included-libtasn1 \
    --with-included-unistring \
    --with-nettle-mini \
    --without-p11-kit \
    --without-idn \
    --without-zlib \
    --without-brotli \
    --without-zstd \
    --without-tpm \
    --without-tpm2 \
    --disable-libdane \
    --disable-tools \
    --disable-doc \
    --disable-tests \
    --disable-guile \
    --disable-nls \
    --disable-cxx \
    --disable-static \
    --enable-shared \
    CC="clang -arch x86_64" \
    CXX="clang++ -arch x86_64" \
    CFLAGS="$CFLAGS_X64" \
    CXXFLAGS="$CFLAGS_X64" \
    LDFLAGS="-mmacosx-version-min=11.0"

make -j "${JOBS:-4}"
make install

# GnuTLS is dlopen()ed by Wine at runtime, so keep its install name and
# dependencies relative to the directory the portable bundle installs it in.
for lib in "$DEP_INSTALL"/lib/libgnutls*.dylib; do
    [ -f "$lib" ] && [ ! -L "$lib" ] || continue
    relocate_dylib "$lib" "$DEP_INSTALL"
done
