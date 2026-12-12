#!/bin/bash
# Install Apple's Game Porting Toolkit redistributables into a portable Wine
# tree.  The GPTK DMG is user-supplied; this script only locates and copies it.
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
WINE=${WINE:-"$HOME/.local/opt/wine"}
IMAGE=${GPTK_IMAGE:-}
DO_BACKUP=1
KEEP_MOUNT=0
OVERLAY=1

MOUNT_DIR=""
MOUNTED_HERE=0
SOURCE_ROOT=""
BACKUP_DIR=""

usage() {
    cat <<EOF
Usage: $(basename "$0") [options]

Install the Apple Game Porting Toolkit evaluation runtime into a Wine tree.
The GPTK DMG is not downloaded by this script; point it at a user-provided
image or let it search the usual locations.

Options:
  --wine=DIR         Wine installation tree (default: \$WINE or
                     \$HOME/.local/opt/wine)
  --wine DIR
  --image=FILE       GPTK DMG (default: search third_party/gptk, Downloads,
                     and the mounted Game Porting Toolkit volume)
  --image FILE
  --overlay          Install into <wine>/lib/backends/d3dmetal (default)
  --system           Legacy mode: replace Wine's default 64-bit DLLs
  --no-backup        Do not back up files that will be replaced
  --keep-mounted     Leave the DMG mounted after installation
  -h, --help         Show this help

Environment:
  WINE               Default Wine tree
  GPTK_IMAGE         Default GPTK DMG

Examples:
  $(basename "$0") --wine "\$HOME/.local/opt/wine"
  $(basename "$0") --wine "\$HOME/.local/opt/wine" \\
      --image "\$HOME/Downloads/Evaluation_environment_for_Windows_games_4.0_beta_3.dmg"
EOF
}

die() { echo "error: $*" >&2; exit 1; }

while [ $# -gt 0 ]; do
    case "$1" in
        --wine=*) WINE=${1#*=}; shift ;;
        --wine) [ $# -ge 2 ] || die "--wine requires a value"; WINE=$2; shift 2 ;;
        --image=*) IMAGE=${1#*=}; shift ;;
        --image) [ $# -ge 2 ] || die "--image requires a value"; IMAGE=$2; shift 2 ;;
        --overlay) OVERLAY=1; shift ;;
        --system) OVERLAY=0; shift ;;
        --no-backup) DO_BACKUP=0; shift ;;
        --keep-mounted) KEEP_MOUNT=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) die "unknown option: $1 (use --help)" ;;
    esac
done

[ -n "$WINE" ] || die "Wine tree is empty"
[ -d "$WINE" ] || die "Wine tree not found: $WINE"
WINE=$(cd "$WINE" && pwd -P)
[ -d "$WINE/lib/wine/x86_64-unix" ] || die "not a Wine tree (missing lib/wine/x86_64-unix): $WINE"
[ -d "$WINE/lib/wine/x86_64-windows" ] || die "not a Wine tree (missing lib/wine/x86_64-windows): $WINE"

cleanup() {
    if [ "$MOUNTED_HERE" -eq 1 ] && [ "$KEEP_MOUNT" -eq 0 ] && [ -n "$MOUNT_DIR" ]; then
        hdiutil detach "$MOUNT_DIR" -quiet >/dev/null 2>&1 || true
        rmdir "$MOUNT_DIR" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

find_mounted_volume() {
    local volumes=(/Volumes/Evaluation\ environment\ for\ Windows\ games*)
    local v
    shopt -s nullglob
    for v in "${volumes[@]}"; do
        if [ -d "$v/redist/lib/external/D3DMetal.framework" ] && \
           [ -f "$v/redist/lib/wine/x86_64-windows/d3d11.dll" ]; then
            printf '%s\n' "$v"
            return 0
        fi
    done
    return 1
}

find_dmg() {
    local candidates=(
        "$HERE"/*.dmg
        "$HOME/Downloads"/Evaluation_environment_for_Windows_games_*.dmg
        "/Volumes/Game Porting Toolkit"/Evaluation_environment_for_Windows_games_*.dmg
    )
    local files=()
    local f
    shopt -s nullglob
    for f in "${candidates[@]}"; do
        [ -f "$f" ] && files+=("$f")
    done
    [ ${#files[@]} -gt 0 ] || return 1
    ls -t "${files[@]}" 2>/dev/null | head -n 1
}

# Prefer an already-mounted evaluation image; otherwise mount the requested
# image or find the newest matching DMG.
if [ -z "$IMAGE" ]; then
    if SOURCE_ROOT=$(find_mounted_volume); then
        :
    fi
fi

if [ -z "$SOURCE_ROOT" ]; then
    if [ -z "$IMAGE" ]; then
        IMAGE=$(find_dmg) || die "no GPTK DMG found; pass --image or set GPTK_IMAGE"
    fi
    [ -f "$IMAGE" ] || die "GPTK image not found: $IMAGE"
    IMAGE=$(cd "$(dirname "$IMAGE")" && pwd -P)/$(basename "$IMAGE")

    MOUNT_DIR=$(mktemp -d "${TMPDIR:-/tmp}/gptk-mount.XXXXXX")
    if hdiutil attach -nobrowse -readonly -mountpoint "$MOUNT_DIR" "$IMAGE" >/dev/null 2>&1; then
        SOURCE_ROOT=$MOUNT_DIR
        MOUNTED_HERE=1
    else
        rmdir "$MOUNT_DIR" >/dev/null 2>&1 || true
        MOUNT_DIR=""
        SOURCE_ROOT=$(find_mounted_volume) || \
            die "failed to mount $IMAGE (is it already mounted elsewhere?)"
    fi
fi

[ -d "$SOURCE_ROOT/redist/lib/external/D3DMetal.framework" ] || \
    die "GPTK redistributables not found under: $SOURCE_ROOT"
[ -f "$SOURCE_ROOT/redist/lib/wine/x86_64-windows/d3d11.dll" ] || \
    die "GPTK x86_64-windows d3d11.dll not found under: $SOURCE_ROOT"

if [ "$OVERLAY" -eq 1 ]; then
    INSTALL_ROOT="$WINE/lib/backends/d3dmetal"
else
    INSTALL_ROOT="$WINE/lib"
fi

if [ "$DO_BACKUP" -eq 1 ]; then
    BACKUP_DIR="$WINE/lib/gptk-backup-$(date +%Y%m%d-%H%M%S)"
    mkdir -p "$BACKUP_DIR"
    if [ "$OVERLAY" -eq 1 ]; then
        if [ -d "$INSTALL_ROOT" ]; then
            ditto "$INSTALL_ROOT" "$BACKUP_DIR/backends-d3dmetal"
        fi
    else
        if [ -d "$WINE/lib/external" ]; then
            ditto "$WINE/lib/external" "$BACKUP_DIR/external"
        fi
        for arch in x86_64-unix x86_64-windows; do
            for f in "$SOURCE_ROOT/redist/lib/wine/$arch"/*; do
                [ -e "$f" ] || continue
                base=${f##*/}
                if [ -e "$WINE/lib/wine/$arch/$base" ]; then
                    mkdir -p "$BACKUP_DIR/wine/$arch"
                    cp -p "$WINE/lib/wine/$arch/$base" "$BACKUP_DIR/wine/$arch/$base"
                fi
            done
        done
    fi
fi

echo "==> installing GPTK from $SOURCE_ROOT"
if [ "$OVERLAY" -eq 1 ]; then
    # Keep Wine's default DLLs untouched.  The overlay is selected through
    # WINE_GFX_DLLPATH by the installed launcher.
    mkdir -p "$INSTALL_ROOT"
    ditto "$SOURCE_ROOT/redist/lib/wine/x86_64-windows/" "$INSTALL_ROOT/x86_64-windows/"
    ditto "$SOURCE_ROOT/redist/lib/wine/x86_64-unix/" "$INSTALL_ROOT/x86_64-unix/"
    ditto "$SOURCE_ROOT/redist/lib/external/" "$INSTALL_ROOT/external/"
    # The source symlinks point at ../../external because they live under
    # redist/lib/wine/.  In the overlay, x86_64-unix is one level below the
    # overlay root, so retarget them to ../external.
    for f in "$INSTALL_ROOT/x86_64-unix"/*.so; do
        [ -L "$f" ] || continue
        target=$(readlink "$f")
        case "$target" in
            ../../external/*) ln -sfn "../external/${target#../../external/}" "$f" ;;
        esac
    done
    GPTK_ENV_ROOT="$INSTALL_ROOT"
else
    mkdir -p "$WINE/lib"
    # Apple's documented layout: copy redist/lib into the Wine tree's lib.
    ditto "$SOURCE_ROOT/redist/lib/" "$WINE/lib/"

    # GPTK's d3d11.so/dxgi.so use @rpath with @loader_path.  A symlink in the
    # unixlib directory lets a direct bin/wine launch find libd3dshared and the
    # framework without requiring a wrapper script.
    rm -f "$WINE/lib/wine/x86_64-unix/libd3dshared.dylib"
    ln -s ../../external/libd3dshared.dylib "$WINE/lib/wine/x86_64-unix/libd3dshared.dylib"
    if [ ! -e "$WINE/lib/wine/x86_64-unix/D3DMetal.framework" ] && \
       [ ! -L "$WINE/lib/wine/x86_64-unix/D3DMetal.framework" ]; then
        ln -s ../../external/D3DMetal.framework "$WINE/lib/wine/x86_64-unix/D3DMetal.framework"
    fi
    GPTK_ENV_ROOT="$WINE/lib"
fi

cat > "$WINE/gptk-env.sh" <<EOF
# Generated by third_party/gptk/install.sh
export DYLD_FALLBACK_LIBRARY_PATH="$GPTK_ENV_ROOT:$GPTK_ENV_ROOT/external\${DYLD_FALLBACK_LIBRARY_PATH:+:\$DYLD_FALLBACK_LIBRARY_PATH}"
export D3DMETAL_FRAMEWORK_PATH="$GPTK_ENV_ROOT/external/D3DMetal.framework/D3DMetal"
export CX_APPLEGPTK_LIBD3DSHARED_PATH="$GPTK_ENV_ROOT/external/libd3dshared.dylib"
EOF

echo "==> GPTK installed into $WINE"
[ -n "$BACKUP_DIR" ] && echo "    backup: $BACKUP_DIR"
echo "    env:    . \"$WINE/gptk-env.sh\""
if [ "$OVERLAY" -eq 1 ]; then
    echo "    overlay: $INSTALL_ROOT (selected with WINE_GFX_BACKEND=d3dmetal)"
else
    echo "    note:   GPTK replaces 64-bit d3d10/d3d11/d3d12/dxgi; 32-bit is untouched."
fi
