#!/bin/sh
# Builds virglrenderer 1.3.0 with Celeritas's security backport
# (virglrenderer-1.x-check-iov-bounds.patch) for Linux and Windows (MSYS2
# MINGW64), and installs it to a prefix of its own. macOS has
# tools/macos/build-deps.sh, which applies the same patch.
#
#   tools/virglrenderer/build.sh [PREFIX]
#
# PREFIX defaults to $CELERITAS_VIRGL_PREFIX, else ~/.local/celeritas-virgl.
# Then configure Celeritas with the prefix first on pkg-config's path:
#
#   export PKG_CONFIG_PATH=PREFIX/lib/pkgconfig
#   ./configure ... --extra-ldflags=-Wl,-rpath,PREFIX/lib     (Linux)
#
# On Windows, copy PREFIX/bin/libvirglrenderer-1.dll next to
# qemu-system-ppc.exe (or put PREFIX/bin first on PATH).
#
# Not part of the normal build: run it by hand, again when this folder
# changes. Needs: curl, meson, ninja, pkg-config, python3 with pyyaml, a C
# compiler, libepoxy (and libgbm and libdrm on Linux).
set -eu

ver=1.3.0
sha=065bc56e89e6f631f96101cd62eba0748e48eb888b434edc86e89d05395e76f3
url=https://gitlab.freedesktop.org/virgl/virglrenderer/-/archive/$ver/virglrenderer-$ver.tar.gz

here=$(cd "$(dirname "$0")" && pwd)
prefix=${1:-${CELERITAS_VIRGL_PREFIX:-$HOME/.local/celeritas-virgl}}
src=$prefix/src
mkdir -p "$src"

sha256() {
    if command -v sha256sum > /dev/null 2>&1; then
        sha256sum "$1" | cut -d' ' -f1
    else
        shasum -a 256 "$1" | cut -d' ' -f1
    fi
}

tgz=$src/virglrenderer-$ver.tar.gz
if [ ! -f "$tgz" ]; then
    curl -sfL -o "$tgz.part" "$url"
    mv "$tgz.part" "$tgz"
fi
got=$(sha256 "$tgz")
if [ "$got" != "$sha" ]; then
    echo "checksum mismatch for $tgz: $got" >&2
    rm -f "$tgz"
    exit 1
fi

work=$src/virglrenderer-$ver
rm -rf "$work"
tar -xzf "$tgz" -C "$src"
(cd "$work" && for p in "$here"/*.patch; do patch -p1 -F0 < "$p"; done)
case $(uname -s) in
MINGW* | MSYS*) # build fixes from MSYS2's own package
    (cd "$work" && for p in "$here"/windows/*.patch; do patch -p1 -F0 < "$p"; done) ;;
esac

cd "$work"
meson setup build --prefix="$prefix" --libdir=lib --buildtype=release -Dtests=false
ninja -C build
ninja -C build install
echo "virglrenderer $ver with Celeritas's patches installed to $prefix"
