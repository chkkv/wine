#!/bin/bash
# Build Wine, MoltenVK, DXMT, Nettle, GnuTLS and SDL2 into one installation root.
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
# shellcheck source=scripts/common.sh
source "$SCRIPT_DIR/common.sh"

PREFIX="$DEFAULT_BUILD_ROOT"
JOBS_ARG=""

usage() {
    cat <<EOF
Usage: $(basename "$0") [options]

Build toolchains, Wine, MoltenVK and DXMT.

Layout under --prefix:
  toolchain/   prepared toolchains
  wine/        portable Wine installation (wined3d default + GPTK/DXMT overlays)
  deps/        staged MoltenVK
  work/        dependency source trees

Options:
  --prefix=DIR   output/install root (default: $PREFIX)
  --jobs=N       parallel build jobs (default: $JOBS)
  -h, --help     show this help
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --prefix=*) PREFIX=${1#*=}; shift ;;
        --prefix)   require_value "$@"; PREFIX=$2; shift 2 ;;
        --jobs=*)   JOBS_ARG=${1#*=}; shift ;;
        --jobs)     require_value "$@"; JOBS_ARG=$2; shift 2 ;;
        -h|--help)  usage; exit 0 ;;
        *)          die "unknown option: $1 (use --help)" ;;
    esac
done

[ -n "$JOBS_ARG" ] && JOBS=$JOBS_ARG
OUT=$(normalize_dir "$PREFIX")
TOOLCHAIN_DIR="$OUT/toolchain"
WINE_DIR="$OUT/wine"
WINE_BUILD_DIR="$OUT/build-wine"
DEPS_DIR="$OUT/deps"
WORK_DIR="$OUT/work"

[ -d "$ROOT_DIR/third_party/moltenvk" ] || die "third_party/moltenvk is missing"
[ -d "$ROOT_DIR/third_party/dxmt" ] || die "third_party/dxmt is missing"
[ -d "$ROOT_DIR/third_party/nettle" ] || die "third_party/nettle is missing"
[ -d "$ROOT_DIR/third_party/gnutls" ] || die "third_party/gnutls is missing"
[ -d "$ROOT_DIR/third_party/sdl2" ] || die "third_party/sdl2 is missing"

log "preparing toolchains in $TOOLCHAIN_DIR"
"$SCRIPT_DIR/prepare-tools.sh" --prefix="$TOOLCHAIN_DIR" --jobs="$JOBS"

# shellcheck disable=SC1091
source "$TOOLCHAIN_DIR/toolchain.env"

log "building MoltenVK"
"$SCRIPT_DIR/build-deps.sh" \
    --ref "$ROOT_DIR/third_party/moltenvk" \
    --dest "$DEPS_DIR/moltenvk" \
    --work "$WORK_DIR" \
    --toolchain "$TOOLCHAIN_DIR" \
    --jobs "$JOBS"

# GnuTLS is a build-time dependency of Wine (headers + link flags) and a
# runtime dlopen() dependency of secur32.  Build it into the toolchain so
# build-wine.sh can find it before Wine is configured.
GNUTLS_PREFIX="$TOOLCHAIN_DIR/gnutls-x64"
log "building Nettle"
"$SCRIPT_DIR/build-deps.sh" \
    --ref "$ROOT_DIR/third_party/nettle" \
    --dest "$GNUTLS_PREFIX" \
    --work "$WORK_DIR" \
    --toolchain "$TOOLCHAIN_DIR" \
    --jobs "$JOBS"

log "building GnuTLS"
"$SCRIPT_DIR/build-deps.sh" \
    --ref "$ROOT_DIR/third_party/gnutls" \
    --dest "$GNUTLS_PREFIX" \
    --work "$WORK_DIR" \
    --toolchain "$TOOLCHAIN_DIR" \
    --jobs "$JOBS"

# SDL2 is a runtime dlopen() dependency of winebus.  It must be built for
# x86_64, matching Wine, so it cannot come from the Homebrew (arm64) prefix.
SDL2_PREFIX="$TOOLCHAIN_DIR/sdl2-x64"
log "building SDL2"
"$SCRIPT_DIR/build-deps.sh" \
    --ref "$ROOT_DIR/third_party/sdl2" \
    --dest "$SDL2_PREFIX" \
    --work "$WORK_DIR" \
    --toolchain "$TOOLCHAIN_DIR" \
    --jobs "$JOBS"

log "building Wine"
TOOLCHAIN_DIR="$TOOLCHAIN_DIR" \
WINE_BUILD_DIR="$OUT/build-wine" \
"$SCRIPT_DIR/build-wine.sh" \
    --prefix "$WINE_DIR" \
    --toolchain "$TOOLCHAIN_DIR" \
    --moltenvk "$DEPS_DIR/moltenvk" \
    --gnutls "$GNUTLS_PREFIX" \
    --sdl2 "$SDL2_PREFIX" \
    --jobs "$JOBS"

log "building full DXMT into isolated overlay"
"$SCRIPT_DIR/build-deps.sh" \
    --ref "$ROOT_DIR/third_party/dxmt" \
    --dest "$WINE_DIR" \
    --work "$WORK_DIR" \
    --toolchain "$TOOLCHAIN_DIR" \
    --jobs "$JOBS"

DXMT_OVERLAY="$WINE_DIR/lib/backends/dxmt"
[ -f "$DXMT_OVERLAY/x86_64-windows/d3d11.dll" ] || \
    die "DXMT 64-bit overlay was not installed under $DXMT_OVERLAY"
[ -f "$DXMT_OVERLAY/i386-windows/d3d11.dll" ] || \
    die "DXMT 32-bit overlay was not installed under $DXMT_OVERLAY"

# Restore Wine's original D3D DLLs in the default directory.  Older versions
# of this script installed DXMT directly into lib/wine; this keeps a rebuild
# from silently leaving DXMT as the default instead of GPTK.
for arch in x86_64-windows i386-windows; do
    for dll in d3d10.dll d3d10_1.dll d3d10core.dll d3d11.dll \
               d3d12.dll d3d12core.dll dxgi.dll; do
        src="$WINE_BUILD_DIR/dlls/${dll%.dll}/$arch/$dll"
        [ -f "$src" ] || die "missing Wine DLL: $src"
        cp -f "$src" "$WINE_DIR/lib/wine/$arch/$dll"
    done
done
rm -f "$WINE_DIR/lib/wine/x86_64-windows/winemetal.dll" \
      "$WINE_DIR/lib/wine/i386-windows/winemetal.dll" \
      "$WINE_DIR/lib/wine/x86_64-unix/winemetal.so"
# winemetal is a shared dependency imported by DXMT's d3d11/dxgi.  Wine's
# dependency loader only resolves it from the prefix, so keep a support copy
# in the default tree for DXMT launches.
cp -f "$DXMT_OVERLAY/x86_64-windows/winemetal.dll" "$WINE_DIR/lib/wine/x86_64-windows/"
cp -f "$DXMT_OVERLAY/x86_64-unix/winemetal.so" "$WINE_DIR/lib/wine/x86_64-unix/"

# DXMT implements d3d10core, while Wine provides the d3d10/d3d10_1 front-end.
# Keep those front-end DLLs in the overlay because GPTK's d3d10.dll is a
# self-contained D3DMetal implementation and must not be mixed with DXMT.
for arch in x86_64-windows i386-windows; do
    for dll in d3d10.dll d3d10_1.dll; do
        cp -f "$WINE_DIR/lib/wine/$arch/$dll" "$DXMT_OVERLAY/$arch/$dll"
    done
done

# GPTK is an overlay too.  Wine's default DLLs stay intact so the default
# backend remains wined3d; GPTK is selected with WINE_GFX_BACKEND=d3dmetal.
log "installing GPTK overlay (D3D10/D3D11/D3D12)"
"$ROOT_DIR/third_party/gptk/install.sh" --wine "$WINE_DIR" --overlay --no-backup

log "done"
echo "  Wine:      $WINE_DIR"
echo "  overlays:  $WINE_DIR/lib/backends/d3dmetal"
echo "             $WINE_DIR/lib/backends/dxmt"
echo "  toolchain: $TOOLCHAIN_DIR"
echo "  MoltenVK:  $DEPS_DIR/moltenvk"
