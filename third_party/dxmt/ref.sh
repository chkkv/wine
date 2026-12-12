# DXMT dependency reference.
# Consumed by scripts/build-deps.sh.

DEP_NAME=dxmt
DEP_REPO=https://github.com/3Shain/dxmt.git
DEP_COMMIT=a148782d431249405acdb1531dbb0c7e737bbece
DEP_RECURSIVE=1

# DXMT is a complete D3D10/D3D11 stack, but it must not overwrite the
# default GPTK DLLs in lib/wine.  Install every DXMT artifact into an
# isolated overlay instead.  The loader searches WINE_GFX_DLLPATH before
# its default DLL directory when WINE_GFX_BACKEND=dxmt.
#
# from (relative to the dependency source tree) | to (relative to Wine install)
DEP_ARTIFACTS=(
    "install/x86_64-unix/winemetal.so|lib/backends/dxmt/x86_64-unix/winemetal.so"
    "install/x86_64-windows/*.dll|lib/backends/dxmt/x86_64-windows/"
    "install/i386-windows/*.dll|lib/backends/dxmt/i386-windows/"
)
