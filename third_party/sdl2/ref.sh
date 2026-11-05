# SDL2 dependency reference.
# Consumed by scripts/build-deps.sh.
#
# SDL2 is loaded at runtime by winebus (dlopen), so it has to match the
# x86_64 architecture of the Wine build rather than the host architecture.

DEP_NAME=sdl2
DEP_TARBALL_URL=https://github.com/libsdl-org/SDL/releases/download/release-2.32.10/SDL2-2.32.10.tar.gz
DEP_TARBALL_SHA256=5f5993c530f084535c65a6879e9b26ad441169b3e25d789d83287040a9ca5165

# from (relative to the dependency source tree) | to (relative to install root)
DEP_ARTIFACTS=(
    ".dep-install/lib/libSDL2-2.0.0.dylib|lib/"
    ".dep-install/include/SDL2/*|include/SDL2/"
    ".dep-install/lib/pkgconfig/sdl2.pc|lib/pkgconfig/"
)
