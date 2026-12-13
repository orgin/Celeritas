#!/bin/sh
# tuned-build.sh: configures and builds Celeritas with link-time optimisation
# (LTO), profile-guided optimisation (PGO) and/or a chosen CPU level.
# See docs/tuned-build.md.
#
# tuned-build.sh [options] BUILDDIR [-- configure options...]
#   --lto              link-time optimisation (configure --enable-lto)
#   --march=LEVEL      CPU level: native (self-builds only), x86-64-v2 (the
#                      Windows release level), x86-64-v3, armv8.4-a, ...
#                      Default: the compiler's default (portable).
#   --pgo-generate=DIR instrumented build; running it writes profiles to DIR
#   --pgo-use=DIR      optimised build from the profiles in DIR
#   --pgo=DIR          both, with training in between: builds BUILDDIR-gen
#                      instrumented, runs the training command with
#                      QEMU=<instrumented binary> in the environment, then
#                      builds BUILDDIR from the profiles
#   --train='COMMAND'  training command for --pgo (e.g. the benchmark
#                      harness: bench/cpubench/cpubench.py my.ini --rounds 1
#                      --only train, where the variant "train" is $QEMU)
#   --cc=COMPILER      gcc (default) or clang (also the macOS compiler)
#   -jN                parallel build jobs (default: nproc)
#
# Profiles are tied to the compiler version (gcc: .gcda files, one per object,
# named after the object's path inside the build directory; clang: one merged
# .profdata), not to the operating system or the build directory. The same
# DIR feeds a build in any directory and a cross build (e.g. MinGW) of the
# same compiler version; see docs/tuned-build.md.
# SPDX-License-Identifier: GPL-2.0-or-later
set -e
SRC=$(cd "$(dirname "$0")/.." && pwd -P) # no readlink -f (macOS)
lto="" march="" gen="" use="" pgo="" train="" cc=gcc
jobs=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)
while [ $# -gt 0 ]; do
    case "$1" in
    --lto) lto=1 ;;
    --march=*) march="${1#--march=}" ;;
    --pgo-generate=*) gen="${1#--pgo-generate=}" ;;
    --pgo-use=*) use="${1#--pgo-use=}" ;;
    --pgo=*) pgo="${1#--pgo=}" ;;
    --train=*) train="${1#--train=}" ;;
    --cc=*) cc="${1#--cc=}" ;;
    -j*) jobs="${1#-j}" ;;
    -h|--help) sed -n '2,28p' "$0"; exit 0 ;;
    -*) echo "unknown option $1" >&2; exit 2 ;;
    *) break ;;
    esac
    shift
done
[ $# -ge 1 ] || { echo "usage: tuned-build.sh [options] BUILDDIR [-- configure options]" >&2; exit 2; }
BUILD=$1; shift
[ "${1:-}" = "--" ] && shift
abspath() { mkdir -p "$1" && cd "$1" && pwd; }

if [ -n "$pgo" ]; then
    [ -n "$train" ] || { echo "--pgo needs --train='COMMAND'" >&2; exit 2; }
    pgo=$(abspath "$pgo")
    # only old profiles (gcc nests .gcda in folders): --pgo=. or a folder
    # with other files is safe
    find "$pgo" -type f \( -name '*.gcda' -o -name '*.profraw' -o -name '*.profdata' \) -exec rm -f {} +
    a=""; [ -n "$lto" ] && a="--lto"
    [ -n "$march" ] && a="$a --march=$march"
    "$0" $a --cc="$cc" -j"$jobs" --pgo-generate="$pgo" "$BUILD-gen" -- "$@"
    echo "== training: $train"
    QEMU=$(abspath "$BUILD-gen")/qemu-system-ppc sh -c "$train"
    "$0" $a --cc="$cc" -j"$jobs" --pgo-use="$pgo" "$BUILD" -- "$@"
    exit 0
fi

BUILD=$(abspath "$BUILD")
cflags="" ldflags="" opts=""
[ -n "$lto" ] && opts="--enable-lto"
if [ -n "$march" ]; then
    case "$march" in
    native) cflags="-march=native" ;;
    x86-64*) cflags="-march=$march -mtune=generic" ;;
    *) cflags="-march=$march" ;;
    esac
fi
case "$cc" in
gcc*|*-gcc*)
    if [ -n "$gen" ]; then
        gen=$(abspath "$gen")
        # prefer-atomic: the vCPU, I/O and main threads update the counters at once
        cflags="$cflags -fprofile-generate=$gen -fprofile-update=prefer-atomic -fprofile-prefix-path=$BUILD"
        ldflags="$ldflags -fprofile-generate=$gen"
    elif [ -n "$use" ]; then
        use=$(abspath "$use")
        # correction: the counters of the threads race a little; partial-training:
        # code the training never ran stays optimised for speed (not for size);
        # a function whose code differs from the trained build (another --march
        # takes other paths in host/ crypto and vector helpers, another OS other
        # #ifdefs) is built without its profile: a warning, not an error
        cflags="$cflags -fprofile-use=$use -fprofile-prefix-path=$BUILD -fprofile-correction -fprofile-partial-training -Wno-missing-profile -Wno-error=coverage-mismatch"
    fi
    ;;
clang*|*-clang*)
    # LTO objects are LLVM bitcode: GNU ld needs the LLVM plugin, lld reads them
    # directly (macOS's own linker does too, and there is no ld.lld there)
    if [ -n "$lto" ] && [ "$(uname)" != Darwin ] && command -v ld.lld > /dev/null; then
        ldflags="$ldflags -fuse-ld=lld"
    fi
    if [ -n "$gen" ]; then
        gen=$(abspath "$gen")
        cflags="$cflags -fprofile-generate=$gen"
        ldflags="$ldflags -fprofile-generate=$gen"
    elif [ -n "$use" ]; then
        use=$(abspath "$use")
        if ls "$use"/*.profraw > /dev/null 2>&1; then
            # macOS: Xcode's llvm-profdata, through xcrun
            if command -v llvm-profdata > /dev/null; then
                llvm-profdata merge -o "$use/celeritas.profdata" "$use"/*.profraw
            else
                xcrun llvm-profdata merge -o "$use/celeritas.profdata" "$use"/*.profraw
            fi
        fi
        cflags="$cflags -fprofile-use=$use/celeritas.profdata -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date"
    fi
    ;;
esac
# LTO and PGO let gcc see across files and through profiles, which brings
# false warnings (e.g. -Wstringop-overflow on qatomic_read in virtio-pci.c
# with gcc 15): they must not stop the build
opts="$opts --disable-werror"
cd "$BUILD"
echo "== configure $BUILD: cc=$cc $opts cflags='$cflags'"
CC=$cc "$SRC/configure" --target-list=ppc-softmmu $opts \
    ${cflags:+--extra-cflags="$cflags"} ${ldflags:+--extra-ldflags="$ldflags"} "$@" > configure.log 2>&1 ||
    { tail -20 configure.log; exit 1; }
nice ninja -j"$jobs" > build.log 2>&1 || { tail -30 build.log; exit 1; }
echo "== built $BUILD/qemu-system-ppc"
