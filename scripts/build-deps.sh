#!/bin/bash
# Clone, build and install one dependency described by third_party/*/ref.sh.
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
# shellcheck source=scripts/common.sh
source "$SCRIPT_DIR/common.sh"

REF=""
DEST=""
WORK="$DEFAULT_BUILD_ROOT/deps-src"
TOOLCHAIN_DIR="${TOOLCHAIN_DIR:-$DEFAULT_BUILD_ROOT/toolchain}"
JOBS_ARG=""
FORCE=0

usage() {
    cat <<EOF
Usage: $(basename "$0") --ref=DIR [options]

Reuse or build a dependency at the commit pinned in its ref.sh.

Options:
  --ref=DIR        dependency directory containing ref.sh (required)
  --dest=DIR       installation root for artifacts (default: build/deps/NAME)
  --work=DIR       source/clone working directory (default: $WORK)
  --toolchain=DIR  toolchain directory from prepare-tools.sh
  --jobs=N         parallel build jobs (default: $JOBS)
  --force          rebuild even if the cached artifacts are present
  -h, --help       show this help
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --ref=*)       REF=${1#*=}; shift ;;
        --ref)         require_value "$@"; REF=$2; shift 2 ;;
        --dest=*)      DEST=${1#*=}; shift ;;
        --dest)        require_value "$@"; DEST=$2; shift 2 ;;
        --work=*)      WORK=${1#*=}; shift ;;
        --work)        require_value "$@"; WORK=$2; shift 2 ;;
        --toolchain=*) TOOLCHAIN_DIR=${1#*=}; shift ;;
        --toolchain)   require_value "$@"; TOOLCHAIN_DIR=$2; shift 2 ;;
        --jobs=*)      JOBS_ARG=${1#*=}; shift ;;
        --jobs)        require_value "$@"; JOBS_ARG=$2; shift 2 ;;
        --force)       FORCE=1; shift ;;
        -h|--help)     usage; exit 0 ;;
        *)             die "unknown option: $1 (use --help)" ;;
    esac
done

[ -n "$JOBS_ARG" ] && JOBS=$JOBS_ARG
[ -n "$REF" ] || die "--ref=DIR is required"

if [ -d "$REF" ]; then
    REF="$REF/ref.sh"
fi
[ -f "$REF" ] || die "reference file not found: $REF"

REF_DIR=$(cd "$(dirname "$REF")" && pwd -P)
REF="$REF_DIR/$(basename "$REF")"
BUILD_SCRIPT="$REF_DIR/build.sh"
[ -f "$BUILD_SCRIPT" ] || die "build script not found: $BUILD_SCRIPT"

# shellcheck disable=SC1090
source "$REF"

: "${DEP_NAME:?DEP_NAME is required}"
if [ -n "${DEP_TARBALL_URL:-}" ]; then
    : "${DEP_TARBALL_SHA256:?DEP_TARBALL_SHA256 is required for tarball dependencies}"
else
    : "${DEP_REPO:?DEP_REPO is required}"
    : "${DEP_COMMIT:?DEP_COMMIT is required}"
fi

TOOLCHAIN_DIR=$(normalize_dir "$TOOLCHAIN_DIR")
if [ -f "$TOOLCHAIN_DIR/toolchain.env" ]; then
    # shellcheck disable=SC1091
    source "$TOOLCHAIN_DIR/toolchain.env"
fi

WORK=$(normalize_dir "$WORK")
[ -n "$DEST" ] || DEST="$DEFAULT_BUILD_ROOT/deps/$DEP_NAME"
DEST=$(normalize_dir "$DEST")

shopt -s nullglob

artifacts_present() {
    local mapping to files
    for mapping in "${DEP_ARTIFACTS[@]}"; do
        to=${mapping#*|}
        if [[ "$to" == */ ]]; then
            files=("$DEST/$to"*)
            [ ${#files[@]} -gt 0 ] || return 1
        else
            [ -f "$DEST/$to" ] || return 1
        fi
    done
    return 0
}

STAMP_DIR="$WORK/.stamps"
STAMP="$STAMP_DIR/$DEP_NAME"
if [ -n "${DEP_TARBALL_URL:-}" ]; then
    SOURCE_KEY="$DEP_TARBALL_URL:$DEP_TARBALL_SHA256"
    SOURCE_DESC="$DEP_TARBALL_URL"
else
    SOURCE_KEY="$DEP_REPO:$DEP_COMMIT"
    SOURCE_DESC="$DEP_REPO at $DEP_COMMIT"
fi
BUILD_KEY="$SOURCE_KEY:$(shasum -a 256 "$BUILD_SCRIPT" | awk '{print $1}'):$(shasum -a 256 "$REF" | awk '{print $1}')"
mkdir -p "$STAMP_DIR"

if [ "$FORCE" -eq 0 ] && [ -f "$STAMP" ] && \
   [ "$(cat "$STAMP")" = "$BUILD_KEY" ] && artifacts_present; then
    log "$DEP_NAME already built from $SOURCE_DESC"
    exit 0
fi
rm -f "$STAMP"

SRC="$WORK/$DEP_NAME"

if [ -n "${DEP_TARBALL_URL:-}" ]; then
    require_cmd curl
    require_cmd tar
    require_cmd shasum

    TARBALL="$WORK/downloads/$(basename "${DEP_TARBALL_URL%%\?*}")"
    SOURCE_STAMP="$SRC/.dep-tarball-sha256"
    mkdir -p "$WORK/downloads"

    if [ -f "$TARBALL" ] && \
       [ "$(shasum -a 256 "$TARBALL" | awk '{print $1}')" = "$DEP_TARBALL_SHA256" ]; then
        log "reusing $DEP_NAME tarball $TARBALL"
    else
        log "fetching $DEP_NAME tarball"
        rm -f "$TARBALL"
        curl -L --fail --retry 3 --retry-delay 2 -o "$TARBALL" "$DEP_TARBALL_URL"
    fi

    ACTUAL_SHA=$(shasum -a 256 "$TARBALL" | awk '{print $1}')
    [ "$ACTUAL_SHA" = "$DEP_TARBALL_SHA256" ] || \
        die "checksum mismatch for $DEP_NAME: expected $DEP_TARBALL_SHA256, got $ACTUAL_SHA"

    if [ -f "$SOURCE_STAMP" ] && [ "$(cat "$SOURCE_STAMP")" = "$DEP_TARBALL_SHA256" ]; then
        log "reusing $DEP_NAME source at $SRC"
    else
        log "extracting $DEP_NAME"
        EXTRACT_DIR="$WORK/.extract-$DEP_NAME"
        rm -rf "$EXTRACT_DIR" "$SRC"
        mkdir -p "$EXTRACT_DIR"
        tar -xf "$TARBALL" -C "$EXTRACT_DIR"
        TOP_DIR=$(find "$EXTRACT_DIR" -mindepth 1 -maxdepth 1 -type d | head -n 1)
        [ -n "$TOP_DIR" ] || die "tarball for $DEP_NAME does not contain a source directory"
        mv "$TOP_DIR" "$SRC"
        rm -rf "$EXTRACT_DIR"
        printf '%s\n' "$DEP_TARBALL_SHA256" > "$SOURCE_STAMP"
    fi
else
    REMOTE_URL=$(git -C "$SRC" remote get-url origin 2>/dev/null || true)
    if [ -d "$SRC/.git" ] && [ "$REMOTE_URL" = "$DEP_REPO" ]; then
        log "reusing $DEP_NAME source at $SRC"
    else
        log "fetching $DEP_NAME at $DEP_COMMIT"
        rm -rf "$SRC"
        git clone --depth 1 "$DEP_REPO" "$SRC"
    fi

    if ! git -C "$SRC" cat-file -e "$DEP_COMMIT^{commit}" 2>/dev/null; then
        log "fetching $DEP_NAME commit $DEP_COMMIT"
        if ! git -C "$SRC" fetch --depth 1 origin "$DEP_COMMIT"; then
            warn "shallow fetch failed, fetching full history for $DEP_NAME"
            git -C "$SRC" fetch --unshallow || git -C "$SRC" fetch origin
        fi
    fi
    git -C "$SRC" checkout --detach "$DEP_COMMIT" 2>/dev/null || \
        git -C "$SRC" checkout --detach --force "$DEP_COMMIT"

    if [ "${DEP_RECURSIVE:-0}" = "1" ]; then
        git -C "$SRC" submodule update --init --recursive
    fi
fi

log "building $DEP_NAME"
# Do not use $SRC/install here: some upstream tarballs (Nettle) contain a
# top-level file named "install".
export DEP_NAME DEP_SRC="$SRC" DEP_INSTALL="$SRC/.dep-install" DEP_DEST="$DEST"
export TOOLCHAIN_DIR JOBS LLVM_DIR DXMT_WINE_DIR
(
    cd "$SRC"
    bash "$BUILD_SCRIPT"
)

shopt -s nullglob
for mapping in "${DEP_ARTIFACTS[@]}"; do
    from=${mapping%%|*}
    to=${mapping#*|}

    matches=("$SRC"/$from)
    [ ${#matches[@]} -gt 0 ] || die "artifact not found: $DEP_NAME/$from"

    if [[ "$to" == */ ]]; then
        mkdir -p "$DEST/$to"
        cp -f "${matches[@]}" "$DEST/$to/"
    else
        [ ${#matches[@]} -eq 1 ] || die "artifact pattern must match one file: $DEP_NAME/$from"
        mkdir -p "$(dirname "$DEST/$to")"
        cp -f "${matches[0]}" "$DEST/$to"
    fi
done

# pkg-config files are generated with the build-time install prefix.  Point
# them at the shared destination so later dependencies can consume them.
if [ -d "$DEST/lib/pkgconfig" ]; then
    for pc in "$DEST/lib/pkgconfig"/*.pc; do
        [ -f "$pc" ] || continue
        if grep -q "$DEP_INSTALL" "$pc"; then
            sed -i '' "s|$DEP_INSTALL|$DEST|g" "$pc"
        fi
    done
fi

printf '%s\n' "$BUILD_KEY" > "$STAMP"
log "$DEP_NAME installed to $DEST"
