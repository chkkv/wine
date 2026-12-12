#!/bin/bash
# Common helpers for the portable Wine build scripts.
# This file is meant to be sourced.

if [ -n "${WINE_BUILD_COMMON_LOADED:-}" ]; then
    return 0
fi
WINE_BUILD_COMMON_LOADED=1

case "${BASH_SOURCE[0]}" in
    "$0") echo "error: source scripts/common.sh instead of executing it" >&2; exit 1 ;;
esac

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
ROOT_DIR=$(cd "$SCRIPT_DIR/.." && pwd -P)
DEFAULT_BUILD_ROOT="$PWD/build"
JOBS=${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 4)}

die()  { echo "error: $*" >&2; exit 1; }
log()  { echo "==> $*"; }
warn() { echo "warning: $*" >&2; }

require_cmd() {
    command -v "$1" >/dev/null 2>&1 || die "missing command: $1"
}

normalize_dir() {
    local dir=$1
    mkdir -p "$dir"
    (cd "$dir" && pwd -P)
}

require_value() {
    [ $# -ge 2 ] || die "$1 requires a value"
}

# Rewrite a dylib so it can be moved next to its dependencies.
# Absolute install names under the given prefix become @loader_path/...
relocate_dylib() {
    local file=$1
    local prefix=$2
    local dep

    [ -f "$file" ] || return 0
    [ -n "$prefix" ] || die "relocate_dylib: prefix is required"

    install_name_tool -id "@loader_path/$(basename "$file")" "$file" || return 1

    while IFS= read -r dep; do
        case "$dep" in
            "$prefix"/*)
                install_name_tool -change "$dep" "@loader_path/$(basename "$dep")" "$file" || return 1
                ;;
        esac
    done < <(otool -L "$file" | awk 'NR > 1 { print $1 }')

    # install_name_tool invalidates an existing signature.  Ad-hoc signing is
    # enough for the x86_64 libraries shipped in the portable bundle.
    codesign --force --sign - "$file" >/dev/null 2>&1 || true
}
