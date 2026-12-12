#!/bin/bash
# Build the portable x86_64 Wine tree (x86_64 unixlibs + x86_64/i386 PE DLLs).
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
# shellcheck source=scripts/common.sh
source "$SCRIPT_DIR/common.sh"

PREFIX="$DEFAULT_BUILD_ROOT/wine"
TOOLCHAIN_DIR="${TOOLCHAIN_DIR:-$DEFAULT_BUILD_ROOT/toolchain}"
MOLTENVK_DIR="${MOLTENVK_DIR:-}"
GNUTLS_DIR="${GNUTLS_DIR:-}"
WITH_GNUTLS=1
SDL2_DIR="${SDL2_DIR:-}"
WITH_SDL2=1
WINE_BUILD_DIR="${WINE_BUILD_DIR:-$DEFAULT_BUILD_ROOT/wine-build}"
JOBS_ARG=""
LDFLAGS_EXTRA="${LDFLAGS:-}"

usage() {
    cat <<EOF
Usage: $(basename "$0") [options]

Build Wine for macOS x86_64 (with i386 PE support).

Options:
  --prefix=DIR     Wine installation directory (default: $PREFIX)
  --toolchain=DIR  toolchain directory from prepare-tools.sh
                   (default: $TOOLCHAIN_DIR)
  --moltenvk=DIR   directory containing libMoltenVK.dylib (optional)
  --gnutls=DIR     GnuTLS installation directory
                   (default: <toolchain>/gnutls-x64)
  --sdl2=DIR       SDL2 installation directory
                   (default: <toolchain>/sdl2-x64)
  --without-gnutls build without schannel/GnuTLS support
  --without-sdl2   build without SDL2 controller support
  --jobs=N         parallel build jobs (default: $JOBS)
  -h, --help       show this help

Environment:
  WINE_BUILD_DIR   out-of-tree build directory
  FREETYPE_DIR     FreeType installation directory
  GNUTLS_DIR       GnuTLS installation directory
  SDL2_DIR         SDL2 installation directory
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --prefix=*)    PREFIX=${1#*=}; shift ;;
        --prefix)      require_value "$@"; PREFIX=$2; shift 2 ;;
        --toolchain=*) TOOLCHAIN_DIR=${1#*=}; shift ;;
        --toolchain)   require_value "$@"; TOOLCHAIN_DIR=$2; shift 2 ;;
        --moltenvk=*)  MOLTENVK_DIR=${1#*=}; shift ;;
        --moltenvk)    require_value "$@"; MOLTENVK_DIR=$2; shift 2 ;;
        --gnutls=*)    GNUTLS_DIR=${1#*=}; shift ;;
        --gnutls)      require_value "$@"; GNUTLS_DIR=$2; shift 2 ;;
        --sdl2=*)      SDL2_DIR=${1#*=}; shift ;;
        --sdl2)        require_value "$@"; SDL2_DIR=$2; shift 2 ;;
        --without-gnutls) WITH_GNUTLS=0; shift ;;
        --without-sdl2) WITH_SDL2=0; shift ;;
        --jobs=*)      JOBS_ARG=${1#*=}; shift ;;
        --jobs)        require_value "$@"; JOBS_ARG=$2; shift 2 ;;
        -h|--help)     usage; exit 0 ;;
        *)             die "unknown option: $1 (use --help)" ;;
    esac
done

[ -n "$JOBS_ARG" ] && JOBS=$JOBS_ARG
PREFIX=$(normalize_dir "$PREFIX")
TOOLCHAIN_DIR=$(normalize_dir "$TOOLCHAIN_DIR")

if [ -f "$TOOLCHAIN_DIR/toolchain.env" ]; then
    # shellcheck disable=SC1091
    source "$TOOLCHAIN_DIR/toolchain.env"
fi

WINE_TOOLS_DIR=${WINE_TOOLS_DIR:-$TOOLCHAIN_DIR/wine-tools}
FREETYPE_DIR=${FREETYPE_DIR:-$TOOLCHAIN_DIR/freetype-x64}
GNUTLS_DIR=${GNUTLS_DIR:-$TOOLCHAIN_DIR/gnutls-x64}

if [ "$WITH_SDL2" -eq 1 ]; then
    if [ -z "$SDL2_DIR" ] && [ -f "$TOOLCHAIN_DIR/sdl2-x64/lib/libSDL2-2.0.0.dylib" ]; then
        SDL2_DIR="$TOOLCHAIN_DIR/sdl2-x64"
    fi
    if [ -n "$SDL2_DIR" ]; then
        [ -f "$SDL2_DIR/lib/libSDL2-2.0.0.dylib" ] || \
            die "SDL2 not found in $SDL2_DIR; run scripts/build-all.sh or build third_party/sdl2 first"
        [ -f "$SDL2_DIR/include/SDL2/SDL.h" ] || \
            die "SDL2 headers not found in $SDL2_DIR/include/SDL2"
    else
        # No SDL2 available: keep the build working without controller mappings.
        WITH_SDL2=0
    fi
fi

require_cmd clang
require_cmd make
[ -x "$WINE_TOOLS_DIR/tools/winebuild/winebuild" ] || \
    die "Wine tools not found in $WINE_TOOLS_DIR; run scripts/prepare-tools.sh first"
[ -f "$FREETYPE_DIR/lib/libfreetype.6.dylib" ] || \
    die "FreeType not found in $FREETYPE_DIR; run scripts/prepare-tools.sh first"
if [ "$WITH_GNUTLS" -eq 1 ]; then
    [ -f "$GNUTLS_DIR/lib/libgnutls.dylib" ] || \
        die "GnuTLS not found in $GNUTLS_DIR; run scripts/build-all.sh or build third_party/nettle and third_party/gnutls first"
fi
[ -x "$ROOT_DIR/configure" ] || die "Wine configure not found in $ROOT_DIR"

BREW_PREFIX=$(brew --prefix 2>/dev/null || true)
if [ -n "$BREW_PREFIX" ]; then
    export PATH="$BREW_PREFIX/opt/bison/bin:$BREW_PREFIX/bin:$PATH"
fi

MVK_LDFLAGS=""
MVK_DYLIB=""
if [ -n "$MOLTENVK_DIR" ]; then
    MVK_DYLIB=$(find "$MOLTENVK_DIR" -name libMoltenVK.dylib | head -n 1 || true)
    [ -n "$MVK_DYLIB" ] || die "libMoltenVK.dylib not found under $MOLTENVK_DIR"
    MVK_LDFLAGS="-L$(dirname "$MVK_DYLIB")"
fi

BUILD_ARCH="$(uname -m)"
[ "$BUILD_ARCH" = "arm64" ] && BUILD_ARCH="aarch64"

SDL2_CONFIGURE_ARGS=()
SDL2_CONFIGURE_ENV=()
if [ "$WITH_SDL2" -eq 1 ]; then
    log "using SDL2 from $SDL2_DIR"
    SDL2_CONFIGURE_ENV=(
        "SDL2_CFLAGS=-I$SDL2_DIR/include/SDL2"
        "SDL2_LIBS=-L$SDL2_DIR/lib -lSDL2"
        "PKG_CONFIG_PATH=$SDL2_DIR/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
    )
else
    SDL2_CONFIGURE_ARGS=(--without-sdl)
fi

GNUTLS_CONFIGURE_ARGS=()
GNUTLS_CONFIGURE_ENV=()
if [ "$WITH_GNUTLS" -eq 1 ]; then
    log "using GnuTLS from $GNUTLS_DIR"
    GNUTLS_CONFIGURE_ARGS=(--with-gnutls)
    GNUTLS_CONFIGURE_ENV=(
        "GNUTLS_CFLAGS=-I$GNUTLS_DIR/include"
        "GNUTLS_LIBS=-L$GNUTLS_DIR/lib -lgnutls"
    )
else
    GNUTLS_CONFIGURE_ARGS=(--without-gnutls)
fi

mkdir -p "$WINE_BUILD_DIR"
log "configuring Wine (x86_64 + i386 PE)"
(
    cd "$WINE_BUILD_DIR"
    env ${GNUTLS_CONFIGURE_ENV[@]+"${GNUTLS_CONFIGURE_ENV[@]}"} \
        ${SDL2_CONFIGURE_ENV[@]+"${SDL2_CONFIGURE_ENV[@]}"} \
    "$ROOT_DIR/configure" \
        --build="$BUILD_ARCH-apple-darwin" \
        --host=x86_64-apple-darwin \
        --with-wine-tools="$WINE_TOOLS_DIR" \
        --enable-archs=i386,x86_64 \
        --prefix="$PREFIX" \
        ${GNUTLS_CONFIGURE_ARGS[@]+"${GNUTLS_CONFIGURE_ARGS[@]}"} \
        ${SDL2_CONFIGURE_ARGS[@]+"${SDL2_CONFIGURE_ARGS[@]}"} \
        CC="clang -arch x86_64" \
        CXX="clang++ -arch x86_64" \
        LDFLAGS="$LDFLAGS_EXTRA $MVK_LDFLAGS" \
        FREETYPE_CFLAGS="-I$FREETYPE_DIR/include/freetype2" \
        FREETYPE_LIBS="-L$FREETYPE_DIR/lib -lfreetype" \
        MACOSX_DEPLOYMENT_TARGET=11.0

    log "building Wine"
    make -j "$JOBS"

    log "installing Wine to $PREFIX"
    make install
)

UNIXLIB_DIR="$PREFIX/lib/wine/x86_64-unix"
mkdir -p "$UNIXLIB_DIR"
# Wine 11.0 installs the loader as lib/wine/x86_64-unix/wine; provide the
# conventional bin/wine entry point used by scripts/install.sh and tests.
ln -sfn ../lib/wine/x86_64-unix/wine "$PREFIX/bin/wine"

cp -f "$FREETYPE_DIR/lib/libfreetype.6.dylib" "$UNIXLIB_DIR/"
ln -sfn wine/x86_64-unix/libfreetype.6.dylib "$PREFIX/lib/libfreetype.6.dylib"
ln -sfn libfreetype.6.dylib "$PREFIX/lib/libfreetype.dylib"

if [ -n "$MVK_DYLIB" ]; then
    cp -f "$MVK_DYLIB" "$UNIXLIB_DIR/"
    ln -sfn wine/x86_64-unix/libMoltenVK.dylib "$PREFIX/lib/libMoltenVK.dylib"
fi

if [ "$WITH_GNUTLS" -eq 1 ]; then
    # GnuTLS is loaded with dlopen() by secur32.  Keep it and its nettle
    # dependencies next to Wine's other unix libraries, and expose them
    # under lib/ for the portable launcher's DYLD_FALLBACK_LIBRARY_PATH.
    for lib in "$GNUTLS_DIR"/lib/libgnutls*.dylib \
               "$GNUTLS_DIR"/lib/libnettle*.dylib \
               "$GNUTLS_DIR"/lib/libhogweed*.dylib; do
        [ -f "$lib" ] || continue
        cp -f "$lib" "$UNIXLIB_DIR/"
        ln -sfn "wine/x86_64-unix/$(basename "$lib")" "$PREFIX/lib/$(basename "$lib")"
    done
fi

if [ "$WITH_SDL2" -eq 1 ]; then
    # winebus dlopen()s SDL2 at runtime for controller mappings.
    cp -f "$SDL2_DIR/lib/libSDL2-2.0.0.dylib" "$UNIXLIB_DIR/"
    ln -sfn "wine/x86_64-unix/libSDL2-2.0.0.dylib" "$PREFIX/lib/libSDL2-2.0.0.dylib"
    ln -sfn "libSDL2-2.0.0.dylib" "$PREFIX/lib/libSDL2.dylib"
fi

log "Wine installed: $PREFIX"
