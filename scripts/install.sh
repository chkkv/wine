#!/bin/bash
# Install a built portable Wine tree into a destination directory.
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
ROOT_DIR=$(cd "$SCRIPT_DIR/.." && pwd -P)
DEST=""
SRC=""
FORCE=0
DISCARD_PREFIX=0
WITH_GPTK=0
GPTK_IMAGE=""

usage() {
    cat <<EOF
Usage: $(basename "$0") [options] <destination>

Install a portable Wine tree into <destination>.

The source defaults to <repo>/build/wine.

Options:
  --source=DIR      Wine tree to install (default: $ROOT_DIR/build/wine)
  --force           replace a recognized Wine installation
  --discard-prefix  allow --force to discard the existing destination/prefix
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
        --discard-prefix) DISCARD_PREFIX=1; shift ;;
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
die() { printf 'error: %s\n' "$*" >&2; exit 1; }
exists() { [ -e "$1" ] || [ -L "$1" ]; }
no_newline() {
    case "$1" in *$'\n'*) die 'paths containing newlines are not supported' ;; esac
}
physical_dir() (
    CDPATH= cd -P -- "$1" || exit 1
    no_newline "$PWD"
    pwd -P
)

# Resolve existing components physically, without creating missing directories.
physical_path() {
    local path=$1 parent base
    while [ "$path" != / ] && [ "${path%/}" != "$path" ]; do
        path=${path%/}
    done
    if [ -d "$path" ]; then
        physical_dir "$path"
        return
    fi
    if exists "$path"; then
        die "not a directory: $path"
    fi
    base=${path##*/}
    parent=$(physical_path "${path%/*}/") || return 1
    case "$base" in
        .)  printf '%s\n' "$parent" ;;
        ..) parent=${parent%/*}; printf '%s\n' "${parent:-/}" ;;
        *)  printf '%s/%s\n' "${parent%/}" "$base" ;;
    esac
}

# Compare directory identities as well as names (macOS volumes may ignore case).
within() {
    local path=$1 ancestor=$2
    while :; do
        if [ "$path" = "$ancestor" ] || [ "$path" -ef "$ancestor" ]; then return 0; fi
        [ "$path" != / ] || return 1
        path=${path%/*}
        path=${path:-/}
    done
}

check_destination() {
    if [ "$DEST" = / ] || [ "$DEST" = "$HOME_DIR" ] || [ "$DEST" -ef "$HOME_DIR" ]; then
        die "refusing to install into $DEST"
    fi
    if within "$DEST" "$SRC" || within "$SRC" "$DEST"; then
        die "source and destination must not overlap: $SRC and $DEST"
    fi
}

no_newline "$SRC"
no_newline "$DEST"
no_newline "$HOME"
SRC=$(physical_dir "$SRC")
[ -x "$SRC/bin/wine" ] || die "not a Wine installation tree: $SRC"
HOME_DIR=$(physical_dir "$HOME") || die "cannot resolve HOME: $HOME"
case "$DEST" in /*) ;; *) DEST="$(physical_dir .)/$DEST" ;; esac
while [ "$DEST" != / ] && [ "${DEST%/}" != "$DEST" ]; do DEST=${DEST%/}; done
[ ! -L "$DEST" ] || die "destination must not be a symbolic link: $DEST"
DEST=$(physical_path "$DEST") || die "cannot resolve destination"
check_destination

PARENT=${DEST%/*}
PARENT=${PARENT:-/}
mkdir -p "$PARENT"
PARENT=$(physical_dir "$PARENT")
DEST="${PARENT%/}/${DEST##*/}"
check_destination

MARKER=.wine-install
MARKER_FORMAT='portable-wine-install v1'
LOCK="$DEST.lock"
OLD="$DEST.old.$$"
LOCK_ID=""
STAGE=""
STAGE_ID=""
OLD_ID=""
OLD_MANAGED=0
PARENT_DEV=$(stat -f %d "$PARENT")

managed() {
    [ -f "$1/$MARKER" ] && [ ! -L "$1/$MARKER" ] &&
        printf '%s\n' "$MARKER_FORMAT" | cmp -s - "$1/$MARKER"
}

dir_id() {
    [ -d "$1" ] && [ ! -L "$1" ] && stat -f '%d:%i' "$1"
}

same_dir() {
    local id
    [ -n "$2" ] && id=$(dir_id "$1") && [ "$id" = "$2" ]
}

check_existing() {
    local entries id
    DEST_MANAGED=0
    if ! exists "$DEST"; then return 0; fi
    id=$(dir_id "$DEST") || die "destination is not a real directory: $DEST"
    [ "${id%%:*}" = "$PARENT_DEV" ] || die "destination is on a different filesystem: $DEST"
    if exists "$DEST/prefix" && [ "$DISCARD_PREFIX" -ne 1 ]; then
        die "Wine prefix found at $DEST/prefix; move or back it up first, or explicitly pass --force --discard-prefix to delete it"
    fi
    entries=$(ls -Ab "$DEST") || die "cannot inspect destination: $DEST"
    if [ -n "$entries" ]; then
        managed "$DEST" || die "unrecognized installation (missing or invalid $MARKER); refusing to replace $DEST"
        [ "$FORCE" -eq 1 ] || die "destination is not empty: $DEST (use --force to replace it)"
        DEST_MANAGED=1
    fi
}

cleanup() {
    local status=$?
    trap '' INT TERM HUP
    set +e
    if [ -n "$OLD_ID" ] && exists "$OLD"; then
        if ! same_dir "$OLD" "$OLD_ID"; then
            printf 'error: unexpected backup path; left untouched: %s\n' "$OLD" >&2
            [ "$status" -ne 0 ] || status=1
        elif ! exists "$DEST"; then
            if ! mv -h "$OLD" "$DEST"; then
                printf 'error: could not restore the original tree; backup is at %s\n' "$OLD" >&2
                [ "$status" -ne 0 ] || status=1
            fi
        elif [ "$status" -eq 0 ] && same_dir "$DEST" "$STAGE_ID"; then
            if [ "$OLD_MANAGED" -eq 0 ]; then
                rmdir "$OLD" || status=1
            elif managed "$OLD" && { [ "$DISCARD_PREFIX" -eq 1 ] || ! exists "$OLD/prefix"; }; then
                if ! rm -rfx "$OLD" || exists "$OLD"; then
                    printf 'error: backup cleanup incomplete; remaining files are at %s\n' "$OLD" >&2
                    status=1
                fi
            else
                printf 'error: backup changed or now contains a Wine prefix; not deleting %s\n' "$OLD" >&2
                status=1
            fi
        else
            printf 'warning: original tree retained at %s\n' "$OLD" >&2
        fi
    fi
    if [ -n "$STAGE" ] && exists "$STAGE"; then
        if same_dir "$STAGE" "$STAGE_ID"; then
            rm -rfx "$STAGE" || { [ "$status" -ne 0 ] || status=1; }
        else
            printf 'warning: unexpected stage path; left untouched: %s\n' "$STAGE" >&2
            [ "$status" -ne 0 ] || status=1
        fi
    fi
    if [ -n "$LOCK_ID" ]; then
        if same_dir "$LOCK" "$LOCK_ID"; then
            rmdir "$LOCK" || { [ "$status" -ne 0 ] || status=1; }
        else
            printf 'warning: unexpected lock path; left untouched: %s\n' "$LOCK" >&2
            [ "$status" -ne 0 ] || status=1
        fi
    fi
    exit "$status"
}

trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
mkdir "$LOCK" || die "cannot acquire installation lock: $LOCK"
LOCK_ID=$(dir_id "$LOCK")
check_existing
INITIAL_ID=""
if exists "$DEST"; then INITIAL_ID=$(dir_id "$DEST"); fi

STAGE=$(mktemp -d "${PARENT%/}/.wine-install.XXXXXXXX")
STAGE_ID=$(dir_id "$STAGE")
[ "${STAGE_ID%%:*}" = "$PARENT_DEV" ] || die "stage is on a different filesystem: $STAGE"

# ditto preserves symlinks and permissions, which the Wine tree relies on.
ditto "$SRC/" "$STAGE/"
same_dir "$STAGE" "$STAGE_ID" || die "stage directory changed: $STAGE"
# Never truncate a symlink or hard link copied from the source tree.
rm -f "$STAGE/wine" "$STAGE/$MARKER"
cat > "$STAGE/wine" <<'LAUNCHER'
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
chmod +x "$STAGE/wine"

if [ "$WITH_GPTK" -eq 1 ]; then
    # These are write locations used by the GPTK installer. Do not let a
    # copied symlink redirect the overlay or generated script out of stage.
    GPTK_SUBDIR=lib/backends/d3dmetal
    for rel in lib lib/backends "$GPTK_SUBDIR" \
        "$GPTK_SUBDIR/x86_64-windows" "$GPTK_SUBDIR/x86_64-unix" "$GPTK_SUBDIR/external"; do
        [ ! -L "$STAGE/$rel" ] || die "GPTK write directory is a symbolic link: $rel"
    done
    rm -f "$STAGE/gptk-env.sh"
    gptk_args=(--wine "$STAGE" --overlay)
    [ -n "$GPTK_IMAGE" ] && gptk_args+=(--image "$GPTK_IMAGE")
    "$ROOT_DIR/third_party/gptk/install.sh" "${gptk_args[@]}"
    [ -f "$STAGE/$GPTK_SUBDIR/x86_64-windows/d3d11.dll" ] &&
        [ -f "$STAGE/$GPTK_SUBDIR/external/D3DMetal.framework/D3DMetal" ] &&
        [ -f "$STAGE/$GPTK_SUBDIR/external/libd3dshared.dylib" ] || die "incomplete GPTK overlay"

    # GPTK's generated environment file embeds its absolute --wine path.
    # Rewrite it for the final destination, quoting paths for POSIX shells.
    overlay="$DEST/$GPTK_SUBDIR"
    overlay=${overlay//\'/\'\\\'\'}
    {
        printf '# Generated by scripts/install.sh\n'
        printf 'export DYLD_FALLBACK_LIBRARY_PATH=\x27%s:%s/external\x27"${DYLD_FALLBACK_LIBRARY_PATH:+:$DYLD_FALLBACK_LIBRARY_PATH}"\n' "$overlay" "$overlay"
        printf 'export D3DMETAL_FRAMEWORK_PATH=\x27%s/external/D3DMetal.framework/D3DMetal\x27\n' "$overlay"
        printf 'export CX_APPLEGPTK_LIBD3DSHARED_PATH=\x27%s/external/libd3dshared.dylib\x27\n' "$overlay"
    } > "$STAGE/gptk-env.sh"
    /bin/sh -n "$STAGE/gptk-env.sh" || die "invalid GPTK environment file"
fi

same_dir "$STAGE" "$STAGE_ID" || die "stage directory changed: $STAGE"
[ -f "$STAGE/bin/wine" ] && [ -x "$STAGE/bin/wine" ] && [ -x "$STAGE/wine" ] || die "incomplete Wine tree in $STAGE"
/bin/sh -n "$STAGE/wine" || die "invalid Wine launcher"
(set -C; printf '%s\n' "$MARKER_FORMAT" > "$STAGE/$MARKER")
# Publish with the permissions the old mkdir-based installer provided.
install_umask=$(umask)
chmod "$(printf '%03o' "$((0777 & ~install_umask))")" "$STAGE"

# Recheck the destination immediately before any rename. The lock stays
# held until rollback or backup cleanup completes.
[ "$(stat -f %d "$PARENT")" = "$PARENT_DEV" ] || die "destination parent filesystem changed"
check_existing
! exists "$OLD" || die "backup path already exists: $OLD"
if [ -n "$INITIAL_ID" ]; then
    same_dir "$DEST" "$INITIAL_ID" || die "destination changed during installation: $DEST"
    OLD_ID=$INITIAL_ID
    OLD_MANAGED=$DEST_MANAGED
    mv -h "$DEST" "$OLD"
    same_dir "$OLD" "$OLD_ID" || die "could not verify backup: $OLD"
fi
! exists "$DEST" || die "destination appeared during installation: $DEST"
mv -h "$STAGE" "$DEST"
same_dir "$DEST" "$STAGE_ID" || die "could not verify installed tree: $DEST"

echo "==> Wine installed to $DEST"
echo "    run: $DEST/wine"
echo "    default graphics: WineD3D (OpenGL)"
echo "    select GPTK:      WINE_GFX_BACKEND=d3dmetal $DEST/wine <program>"
echo "    select DXMT:      WINE_GFX_BACKEND=dxmt $DEST/wine <program>"
echo "    per-prefix file:  echo dxmt > \"\$WINEPREFIX/WINE_GFX_BACKEND\""
echo "    icon style:       macOS rounded (WINE_MAC_ICON_STYLE=native to disable)"
echo "    msync:            echo 1 > \"\$WINEPREFIX/WINEMSYNC\" (restart prefix to apply)"
echo "    debug:            echo +loaddll > \"\$WINEPREFIX/WINEDEBUG\" (restart prefix to apply)"
