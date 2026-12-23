#!/bin/sh
# Builds the upstream libepoxy and virglrenderer with Celeritas's macOS patches
# (tools/macos/patches), for the OpenGL and virgl parts of Celeritas on macOS.
#
#   tools/macos/build-deps.sh
#
# Needs: meson, ninja, pkg-config, python3 with pyyaml (for virglrenderer),
# and Homebrew's mesa (its libEGL is loaded at run time for the GL display).
#
# Environment:
#   CELERITAS_DEPS_PREFIX  install prefix (default ~/.local/celeritas-deps)
#   CELERITAS_DEPS_SRC     download and build area (default ~/.cache/celeritas-deps)
set -eu

here=$(cd "$(dirname "$0")" && pwd)
patches=$here/patches
root=$(cd "$here/../.." && pwd)
prefix=${CELERITAS_DEPS_PREFIX:-$HOME/.local/celeritas-deps}
src=${CELERITAS_DEPS_SRC:-$HOME/.cache/celeritas-deps}
brew=$(brew --prefix)
mesa_lib=$(brew --prefix mesa)/lib/libEGL.dylib

for t in meson ninja pkg-config patch shasum; do
    command -v "$t" >/dev/null || { echo "missing tool: $t" >&2; exit 1; }
done
[ -f "$mesa_lib" ] || { echo "missing $mesa_lib (brew install mesa)" >&2; exit 1; }
python3 -c 'import yaml' 2>/dev/null || { echo "missing python3 yaml (python3 -m pip install --user pyyaml)" >&2; exit 1; }

mkdir -p "$src"

# name version url sha256 patch [more patches, paths from the source root]
fetch_build() {
    name=$1; ver=$2; url=$3; sha=$4; patch=$5
    shift 5
    tgz=$src/$name-$ver.tar.gz
    if [ ! -f "$tgz" ]; then
        curl -sfL -o "$tgz.part" "$url"
        mv "$tgz.part" "$tgz"
    fi
    got=$(shasum -a 256 "$tgz" | cut -d' ' -f1)
    # sha may list several known good checksums, one per line: GitLab
    # regenerates archives with a new top folder name (same files)
    printf '%s\n' "$sha" | grep -qx "$got" || { echo "checksum mismatch for $tgz" >&2; rm -f "$tgz"; exit 1; }

    work=$src/$name-$ver
    rm -rf "$work"
    mkdir -p "$work"
    tar -xzf "$tgz" -C "$work" --strip-components=1
    (cd "$work" && patch -p1 < "$patches/$patch")
    for p in "$@"; do
        (cd "$work" && patch -p1 -F0 < "$root/$p")
    done
    (cd "$work" && rm -rf build)
}

# libepoxy: EGL on Apple; the Mesa libEGL path is passed in CFLAGS
fetch_build libepoxy 1.5.10 \
    https://github.com/anholt/libepoxy/archive/refs/tags/1.5.10.tar.gz \
    a7ced37f4102b745ac86d6a70a9da399cc139ff168ba6b8002b4d8d43c900c15 \
    libepoxy-1.5.10-apple-egl.patch
(cd "$src/libepoxy-1.5.10" && \
    CFLAGS="-I$brew/include -DEGL_LIB=\\\"$mesa_lib\\\"" \
    meson setup build --prefix="$prefix" -Degl=yes -Dx11=false -Dglx=no \
        -Dtests=false -Ddocs=false && \
    ninja -C build && ninja -C build install)

# virglrenderer: GLSL 1.50 and later emit no ARB_fragment_coord_conventions;
# RGTC formats are offered on GL 3.0 and later (macOS does not list the ARB names)
fetch_build virglrenderer 1.3.0 \
    https://gitlab.freedesktop.org/virgl/virglrenderer/-/archive/1.3.0/virglrenderer-1.3.0.tar.gz \
    "065bc56e89e6f631f96101cd62eba0748e48eb888b434edc86e89d05395e76f3
56170f8caa1bb642a2624b649e3bcca095ec2834814e5c308efc8a85a709e4ce" \
    virglrenderer-1.3.0-macos.patch \
    tools/virglrenderer/virglrenderer-1.x-check-iov-bounds.patch
(cd "$src/virglrenderer-1.3.0" && \
    PKG_CONFIG_PATH="$prefix/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}" \
    meson setup build --prefix="$prefix" && \
    ninja -C build && ninja -C build install)

echo "installed to $prefix"
# openssl@3 and jpeg-turbo are keg-only: not found by pkg-config by
# themselves (QEMU then builds without host crypto or image decoding)
echo "configure QEMU with:"
echo "  export PKG_CONFIG_PATH=$prefix/lib/pkgconfig:$(brew --prefix openssl@3)/lib/pkgconfig:$(brew --prefix jpeg-turbo)/lib/pkgconfig"
echo "  ./configure ..."
