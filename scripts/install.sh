#!/bin/bash
# Install a built portable Wine tree into a destination directory.
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
ROOT_DIR=$(cd "$SCRIPT_DIR/.." && pwd -P)
DEST=""
SRC=""
FORCE=0
WITH_GPTK=0
GPTK_IMAGE=""

usage() {
    cat <<EOF
Usage: $(basename "$0") [options] <destination>

Install a portable Wine tree into <destination>.

The source defaults to <repo>/build/wine.

Options:
  --source=DIR      Wine tree to install (default: $ROOT_DIR/build/wine)
  --force           replace <destination> if it already contains files
  --gptk            install a user-supplied GPTK image as an overlay
  --gptk-image=FILE GPTK DMG to use (implies --gptk)
  -h, --help        show this help
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --source=*) SRC=${1#*=}; shift ;;
        --source)   [ $# -ge 2 ] || { echo "error: --source requires a value" >&2; exit 1; }
                    SRC=$2; shift 2 ;;
        --force)    FORCE=1; shift ;;
        --gptk)     WITH_GPTK=1; shift ;;
        --gptk-image=*) GPTK_IMAGE=${1#*=}; WITH_GPTK=1; shift ;;
        --gptk-image)
                    [ $# -ge 2 ] || { echo "error: --gptk-image requires a value" >&2; exit 1; }
                    GPTK_IMAGE=$2; WITH_GPTK=1; shift 2 ;;
        -h|--help)  usage; exit 0 ;;
        -*)         echo "error: unknown option: $1" >&2; usage >&2; exit 1 ;;
        *)
            [ -z "$DEST" ] || { echo "error: destination specified more than once" >&2; exit 1; }
            DEST=$1
            shift
            ;;
    esac
done

[ -n "$DEST" ] || { usage >&2; exit 1; }

if [ -z "$SRC" ]; then
    SRC="$ROOT_DIR/build/wine"
fi

[ -d "$SRC" ] || { echo "error: Wine source directory not found: $SRC" >&2; exit 1; }
SRC=$(cd "$SRC" && pwd -P)
[ -x "$SRC/bin/wine" ] || { echo "error: not a Wine installation tree: $SRC" >&2; exit 1; }

mkdir -p "$DEST"
DEST=$(cd "$DEST" && pwd -P)

[ "$SRC" != "$DEST" ] || { echo "error: source and destination are the same: $DEST" >&2; exit 1; }
case "$DEST" in
    /|"$HOME")
        echo "error: refusing to install into $DEST" >&2
        exit 1
        ;;
esac
case "$DEST/" in
    "$SRC"/*)
        echo "error: destination must not be inside the source tree: $DEST" >&2
        exit 1
        ;;
esac

if [ -n "$(ls -A "$DEST" 2>/dev/null || true)" ] && [ "$FORCE" -ne 1 ]; then
    echo "error: destination is not empty: $DEST" >&2
    echo "       use --force to replace it" >&2
    exit 1
fi

TMP_DEST="${DEST}.installing.$$"
trap 'rm -rf "$TMP_DEST"' EXIT
rm -rf "$TMP_DEST"
mkdir -p "$TMP_DEST"

# ditto preserves symlinks and permissions, which the Wine tree relies on.
ditto "$SRC/" "$TMP_DEST/"

cat > "$TMP_DEST/wine" <<'LAUNCHER'
#!/bin/sh
set -e
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
export WINEPREFIX="${WINEPREFIX:-$here/prefix}"
export DYLD_FALLBACK_LIBRARY_PATH="$here/lib/wine/x86_64-unix:$here/lib:$here/lib/backends/d3dmetal/external:$here/lib/external${DYLD_FALLBACK_LIBRARY_PATH:+:$DYLD_FALLBACK_LIBRARY_PATH}"

# The default is Wine's builtin D3D implementation (wined3d, OpenGL by
# default).  GPTK and DXMT are isolated overlays selected per process.
# The environment wins over the per-prefix WINE_GFX_BACKEND file; ntdll uses
# the same priority for direct bin/wine launches.
backend_file="$WINEPREFIX/WINE_GFX_BACKEND"
if [ -n "${WINE_GFX_BACKEND:-}" ]; then
    backend="$WINE_GFX_BACKEND"
elif [ -f "$backend_file" ]; then
    backend=$(sed -n '1{s/^[[:space:]]*//;s/[[:space:]]*$//;p;q;}' "$backend_file" | tr -d '\r')
else
    backend=auto
fi
backend="${backend:-auto}"
case "$backend" in
    ""|auto|wine|wined3d) backend=wined3d ;;
    d3dmetal|gptk)        backend=d3dmetal ;;
    dxmt|DXMT)            backend=dxmt ;;
    *)
        echo "error: unsupported WINE_GFX_BACKEND='$backend' (use auto, wined3d, d3dmetal or dxmt)" >&2
        exit 1
        ;;
esac
export WINE_GFX_BACKEND="$backend"

wine_dll_path="$here/lib/wine"
gptk_dll_path="$here/lib/backends/d3dmetal"
dxmt_dll_path="$here/lib/backends/dxmt"
user_overrides="${WINEDLLOVERRIDES:-mscoree,mshtml=}"

if [ "$backend" = "dxmt" ]; then
    if [ ! -f "$dxmt_dll_path/x86_64-windows/d3d11.dll" ]; then
        echo "error: DXMT overlay not found under $dxmt_dll_path" >&2
        exit 1
    fi
    export WINE_GFX_DLLPATH="$dxmt_dll_path"
    export WINEDLLPATH="$wine_dll_path${WINEDLLPATH:+:$WINEDLLPATH}"
    export WINEDLLOVERRIDES="d3d10,d3d10_1,d3d10core,d3d11,dxgi=b;$user_overrides"
    export CX_ACTIVE_GRAPHICS_BACKEND=dxmt
    # winemetal is imported by DXMT's d3d11/dxgi and Wine resolves that
    # dependency from system32, not from the builtin overlay.
    for pair in \
        "x86_64-windows:system32" \
        "i386-windows:syswow64"; do
        arch=${pair%%:*}
        dir=${pair#*:}
        src="$dxmt_dll_path/$arch/winemetal.dll"
        dst="$WINEPREFIX/drive_c/windows/$dir"
        if [ -f "$src" ]; then
            mkdir -p "$dst" 2>/dev/null || true
            cp -f "$src" "$dst/winemetal.dll" 2>/dev/null || true
        fi
    done
elif [ "$backend" = "d3dmetal" ]; then
    if [ ! -f "$gptk_dll_path/x86_64-windows/d3d11.dll" ]; then
        echo "error: GPTK overlay not found under $gptk_dll_path" >&2
        exit 1
    fi
    export WINE_GFX_DLLPATH="$gptk_dll_path"
    export WINEDLLPATH="$wine_dll_path${WINEDLLPATH:+:$WINEDLLPATH}"
    export WINEDLLOVERRIDES="d3d10,d3d10_1,d3d11,d3d12,d3d12core,dxgi=b;$user_overrides"
    export CX_ACTIVE_GRAPHICS_BACKEND=d3dmetal
    export D3DMETAL_FRAMEWORK_PATH="$gptk_dll_path/external/D3DMetal.framework/D3DMetal"
    export CX_APPLEGPTK_LIBD3DSHARED_PATH="$gptk_dll_path/external/libd3dshared.dylib"
else
    unset WINE_GFX_DLLPATH
    export WINEDLLPATH="$wine_dll_path${WINEDLLPATH:+:$WINEDLLPATH}"
    export WINEDLLOVERRIDES="d3d10,d3d10_1,d3d10core,d3d11,d3d12,d3d12core,dxgi=b;$user_overrides"
    export CX_ACTIVE_GRAPHICS_BACKEND=wined3d
fi

exec "$here/bin/wine" "$@"
LAUNCHER
chmod +x "$TMP_DEST/wine"

rm -rf "$DEST"
mv "$TMP_DEST" "$DEST"
trap - EXIT

if [ "$WITH_GPTK" -eq 1 ]; then
    gptk_args=(--wine "$DEST" --overlay)
    [ -n "$GPTK_IMAGE" ] && gptk_args+=(--image "$GPTK_IMAGE")
    "$ROOT_DIR/third_party/gptk/install.sh" "${gptk_args[@]}"
fi

echo "==> Wine installed to $DEST"
echo "    run: $DEST/wine"
echo "    default graphics: WineD3D (OpenGL)"
echo "    select GPTK:      WINE_GFX_BACKEND=d3dmetal $DEST/wine <program>"
echo "    select DXMT:      WINE_GFX_BACKEND=dxmt $DEST/wine <program>"
echo "    per-prefix file:  echo dxmt > \"\$WINEPREFIX/WINE_GFX_BACKEND\""
echo "    icon style:       macOS rounded (WINE_MAC_ICON_STYLE=native to disable)"
echo "    msync:            echo 1 > \"\$WINEPREFIX/WINEMSYNC\" (restart prefix to apply)"
echo "    debug:            echo +loaddll > \"\$WINEPREFIX/WINEDEBUG\" (restart prefix to apply)"
