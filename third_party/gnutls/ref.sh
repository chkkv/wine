# GnuTLS dependency reference.
# Consumed by scripts/build-deps.sh.
#
# GnuTLS provides Wine's schannel (TLS/SSL) backend and parts of bcrypt.
# It is built with its bundled libtasn1/unistring and mini-nettle so the
# only runtime dependencies are libnettle and libhogweed from
# third_party/nettle.

DEP_NAME=gnutls
DEP_TARBALL_URL=https://www.gnupg.org/ftp/gcrypt/gnutls/v3.8/gnutls-3.8.13.tar.xz
DEP_TARBALL_SHA256=ffed8ec1bf09c2426d4f14aae377de4753b53e537d685e604e99a8b16ca9c97e

# from (relative to the dependency source tree) | to (relative to install root)
DEP_ARTIFACTS=(
    ".dep-install/include/gnutls/*|include/gnutls/"
    ".dep-install/lib/*.dylib|lib/"
    ".dep-install/lib/pkgconfig/*.pc|lib/pkgconfig/"
)
