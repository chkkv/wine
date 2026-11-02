#!/bin/bash
# Build DXMT from the commit referenced in ref.sh.
set -euo pipefail

: "${DEP_SRC:?DEP_SRC is required}"
: "${LLVM_DIR:?LLVM_DIR is required}"
: "${DXMT_WINE_DIR:?DXMT_WINE_DIR is required}"

cd "$DEP_SRC"

build_arch() {
    local build_dir=$1
    local cross_file=$2
    local setup_args=(
        --cross-file "$cross_file"
        -Dnative_llvm_path="$LLVM_DIR"
        -Dwine_install_path="$DXMT_WINE_DIR"
        -Dwine_builtin_dll=true
        --buildtype release
        --prefix="$DEP_SRC/install"
        --strip
    )

    if [ -d "$build_dir" ]; then
        meson setup --reconfigure "${setup_args[@]}" "$build_dir"
    else
        meson setup "${setup_args[@]}" "$build_dir"
    fi
    meson compile -C "$build_dir" -j "${JOBS:-4}"
    meson install -C "$build_dir"
}

# 64-bit PE DLLs and the 64-bit Unix winemetal library.
build_arch build build-win64.txt

# 32-bit PE DLLs for a WoW64 prefix. The Unix winemetal library is shared
# with the 64-bit build and is installed by the 64-bit step.
build_arch build32 build-win32.txt
