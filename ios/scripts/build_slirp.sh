#!/bin/zsh
# Builds libslirp for iOS into ios/deps (lib/libslirp.a and include/slirp), with the cross file and the glib of a
# built Husk checkout. Husk's own libslirp is older than host/net_slirp.c takes.
set -e
VERSION=v4.9.9
COMMIT=822342ad49160b59d73de802f2b93cb9d6ed0acc
HUSK=${HUSK:-$HOME/Documents/Coding/Husk}
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
DEPS="$ROOT/ios/deps"
SRC="$ROOT/build/libslirp-$VERSION"
export PKG_CONFIG_LIBDIR="$HUSK/build/ios-arm64/sysroot/lib/pkgconfig"
unset PKG_CONFIG_PATH
if [ ! -d "$SRC" ]; then
    git -c advice.detachedHead=false clone -q --depth 1 --branch $VERSION https://gitlab.freedesktop.org/slirp/libslirp.git "$SRC.part"
    mv "$SRC.part" "$SRC"
fi
if [ "$(git -C "$SRC" rev-parse HEAD)" != $COMMIT ]; then
    echo "libslirp $VERSION is not commit $COMMIT" >&2
    exit 1
fi
rm -rf "$SRC/build-ios"
meson setup "$SRC/build-ios" "$SRC" --cross-file "$HUSK/build/ios-arm64/cross-darwin.meson" --prefix="$DEPS" --libdir=lib \
    --buildtype=release --default-library=static
meson install -C "$SRC/build-ios"
