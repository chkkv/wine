#!/bin/bash
# Experimental iOS build: ARM64EC PE modules + iOS host libraries.
#
# This script is a starting point, not a finished port.  It currently gets as
# far as configure/make allow; the remaining blockers are tracked in
# wine-ios/docs/route-b.md:
#
#   * The PE side still uses x18 as the TEB (Windows ARM64 ABI).  iOS reserves
#     x18 and may clear it at any time, so every PE module needs the TDB/x18
#     patcher before it can run on device.
#   * The loader needs PAGEZERO remapping plus Apple's cross-architecture
#     entitlement on iOS; neither is implemented by Wine 11.4 yet.
#   * The unix side (ntdll/loader/wineserver) has no iOS target upstream.
#
# The script intentionally fails loudly instead of producing a half-installed
# tree.
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
# shellcheck source=scripts/common.sh
source "$SCRIPT_DIR/common.sh"

PREFIX="${IOS_PREFIX:-$DEFAULT_BUILD_ROOT/wine-ios}"
BUILD_DIR="${IOS_BUILD_DIR:-$DEFAULT_BUILD_ROOT/build-ios}"
TOOLCHAIN_DIR="${IOS_TOOLCHAIN_DIR:-$ROOT_DIR/../wine-ios/toolchains/llvm-mingw}"
WINE_TOOLS="${IOS_WINE_TOOLS:-}"
SDK="${IOS_SDK:-}"
MIN_VERSION="${IOS_MIN_VERSION:-16.3}"
JOBS_ARG=""

usage() {
    cat <<USAGE
Usage: $(basename "$0") [options]

Configure and build the experimental iOS Wine tree (ARM64EC PE + iOS unixlibs).

Options:
  --prefix=DIR       installation directory (default: $PREFIX)
  --build-dir=DIR    out-of-tree build directory (default: $BUILD_DIR)
  --toolchain=DIR    llvm-mingw toolchain (default: $TOOLCHAIN_DIR)
  --wine-tools=DIR   macOS wine-tools build used by cross compilation
  --sdk=PATH         iPhoneOS SDK (default: xcrun --sdk iphoneos)
  --min=VERSION      minimum iOS version (default: $MIN_VERSION)
  --jobs=N           parallel build jobs (default: $JOBS)
  -h, --help         show this help

Environment:
  IOS_PREFIX, IOS_BUILD_DIR, IOS_TOOLCHAIN_DIR, IOS_WINE_TOOLS, IOS_SDK,
  IOS_MIN_VERSION
USAGE
}

while [ $# -gt 0 ]; do
    case "$1" in
        --prefix=*)     PREFIX=${1#*=}; shift ;;
        --prefix)       require_value "$@"; PREFIX=$2; shift 2 ;;
        --build-dir=*)  BUILD_DIR=${1#*=}; shift ;;
        --build-dir)    require_value "$@"; BUILD_DIR=$2; shift 2 ;;
        --toolchain=*)  TOOLCHAIN_DIR=${1#*=}; shift ;;
        --toolchain)    require_value "$@"; TOOLCHAIN_DIR=$2; shift 2 ;;
        --wine-tools=*) WINE_TOOLS=${1#*=}; shift ;;
        --wine-tools)   require_value "$@"; WINE_TOOLS=$2; shift 2 ;;
        --sdk=*)        SDK=${1#*=}; shift ;;
        --sdk)          require_value "$@"; SDK=$2; shift 2 ;;
        --min=*)        MIN_VERSION=${1#*=}; shift ;;
        --min)          require_value "$@"; MIN_VERSION=$2; shift 2 ;;
        --jobs=*)       JOBS_ARG=${1#*=}; shift ;;
        --jobs)         require_value "$@"; JOBS_ARG=$2; shift 2 ;;
        -h|--help)      usage; exit 0 ;;
        *)              die "unknown option: $1 (use --help)" ;;
    esac
done

[ -n "$JOBS_ARG" ] && JOBS=$JOBS_ARG

require_cmd xcrun
require_cmd clang
[ -n "$SDK" ] || SDK=$(xcrun --sdk iphoneos --show-sdk-path)
[ -x "$TOOLCHAIN_DIR/bin/arm64ec-w64-mingw32-clang" ] || \
    die "arm64ec-w64-mingw32-clang not found under $TOOLCHAIN_DIR/bin"

if [ -n "$WINE_TOOLS" ]; then
    [ -x "$WINE_TOOLS/tools/winebuild/winebuild" ] || \
        die "wine-tools not found under $WINE_TOOLS"
fi

# Homebrew bison is usually the only >= 3.0 on macOS.
if [ -x /opt/homebrew/opt/bison/bin/bison ]; then
    export PATH="/opt/homebrew/opt/bison/bin:$PATH"
fi

export PATH="$TOOLCHAIN_DIR/bin:$PATH"
export MACOSX_DEPLOYMENT_TARGET="$MIN_VERSION"

# iOS host compiler.  Wine's configure does not know the ios host triplet yet;
# passing the target through CC is the least invasive way to try it.
IOS_CC="$(xcrun --sdk iphoneos --find clang) -target arm64-apple-ios$MIN_VERSION -isysroot $SDK"
IOS_CXX="$(xcrun --sdk iphoneos --find clang++) -target arm64-apple-ios$MIN_VERSION -isysroot $SDK"

mkdir -p "$BUILD_DIR"
cd "$BUILD_DIR"

log "configuring iOS Wine (SDK: $SDK)"
set +e
"$ROOT_DIR/configure" \
    --host=aarch64-apple-ios \
    --build=aarch64-apple-darwin \
    --enable-archs=arm64ec \
    --prefix="$PREFIX" \
    --without-x --without-freetype --without-gnutls --without-sdl \
    --without-opengl --without-vulkan --without-cups --without-alsa --without-pulse \
    --without-coreaudio --without-dbus --without-udev --without-gstreamer \
    enable_explorer=yes enable_opengl32=no enable_winebus_sys=no enable_winspool_drv=no \
    enable_wineboot=arm64ec enable_start=arm64ec enable_services=arm64ec \
    ${WINE_TOOLS:+--with-wine-tools="$WINE_TOOLS"} \
    CC="$IOS_CC" CXX="$IOS_CXX" \
    > configure.log 2>&1
conf_rc=$?
set -e

if [ $conf_rc -ne 0 ]; then
    tail -20 configure.log >&2 || true
    die "configure failed (see $BUILD_DIR/configure.log). Wine 11.4 has no iOS host target yet; the macOS/ARM64 port patches are still pending."
fi

log "building (this needs the x18/TEB and PAGEZERO patches before the result can run on device)"
make -j"$JOBS"

log "done"
echo "  build: $BUILD_DIR"
echo "  ARM64EC PE modules: $BUILD_DIR/dlls/*/arm64ec-windows/"
echo "  NOTE: iOS unix libs are not yet runnable; see wine-ios/docs/route-b.md"
