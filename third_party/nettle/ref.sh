# Nettle dependency reference.
# Consumed by scripts/build-deps.sh.
#
# Nettle is built with mini-gmp so GnuTLS does not need a separate GMP
# runtime.  This keeps the portable bundle limited to libgnutls,
# libnettle and libhogweed.

DEP_NAME=nettle
DEP_TARBALL_URL=https://ftp.gnu.org/gnu/nettle/nettle-3.10.2.tar.gz
DEP_TARBALL_SHA256=fe9ff51cb1f2abb5e65a6b8c10a92da0ab5ab6eaf26e7fc2b675c45f1fb519b5

# from (relative to the dependency source tree) | to (relative to install root)
DEP_ARTIFACTS=(
    ".dep-install/include/nettle/*|include/nettle/"
    ".dep-install/lib/*.dylib|lib/"
    ".dep-install/lib/pkgconfig/*.pc|lib/pkgconfig/"
)
