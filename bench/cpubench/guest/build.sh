#!/bin/sh
# Builds the AmigaOS 4 parts of the CPU benchmark set in walkero's os4-gcc15
# Docker image (walkero/amigagccondocker:os4-gcc15-3.7.0): benchtime and
# CoreMark (fetched at a fixed commit, unmodified, its POSIX port), and adds
# the inputs: the Lua 5.4.7 sources (checked tarball) and the test MP3
# (bench.mp3: 240 s of generated sound, 192 kbit/s, CC0; the file the
# real-hardware testers use).
# Output: build/ (the drawer the harness copies to RAM:cpubench) and, when
# LHa for UNIX is installed (LHA=path, default lha; Lhasa only extracts),
# build/cpubench.lha (the same drawer for real machines).
# SPDX-License-Identifier: GPL-2.0-or-later
set -e
A=$(dirname "$(readlink -f "$0")")
R=$(dirname "$(dirname "$(dirname "$A")")")
COREMARK_COMMIT=1f483d5b8316753a742cbf5590caf5bd0a4e4777
mkdir -p "$A/build"
if [ ! -d "$A/build/coremark-src" ]; then
    git clone -q https://github.com/eembc/coremark.git "$A/build/coremark-src"
fi
git -C "$A/build/coremark-src" -c advice.detachedHead=false checkout -q "$COREMARK_COMMIT"
nice -n 19 docker run --rm -u "$(id -u):$(id -g)" -v "$R:/r" -w /r/bench/cpubench/guest \
  walkero/amigagccondocker:os4-gcc15-3.7.0 sh -c '
set -e
export PATH=/opt/ppc-amigaos/bin:$PATH
ppc-amigaos-gcc -mcrt=newlib -O2 -Wall -o build/benchtime benchtime.c
ppc-amigaos-strip build/benchtime
C=build/coremark-src
ppc-amigaos-gcc -mcrt=newlib -O2 -I$C -I$C/posix -DPERFORMANCE_RUN=1 -DITERATIONS=0 \
  "-DFLAGS_STR=\"-O2 -mcrt=newlib\"" -o build/coremark \
  $C/core_list_join.c $C/core_main.c $C/core_matrix.c $C/core_state.c $C/core_util.c $C/posix/core_portme.c
ppc-amigaos-strip build/coremark
' < /dev/null
cp "$A/cpubench" "$A/luabuild" "$A/drawers.rexx" "$A/build/"
# avbench: the AltiVec kernels (workload altivec, G4 only)
"$A/../../altivec/build.sh" > /dev/null
cp "$A/../../altivec/build/avbench" "$A/build/"
LUA_SHA256=9fbf5e28ef86c69858f6d3d34eccc32e911c1a28b4120ff3e84aaa70cfbf1e30
if [ ! -d "$A/build/lua" ]; then
    curl -sSL -o "$A/build/lua-5.4.7.tar.gz" https://www.lua.org/ftp/lua-5.4.7.tar.gz
    echo "$LUA_SHA256  $A/build/lua-5.4.7.tar.gz" | sha256sum -c --quiet
    tar xzf "$A/build/lua-5.4.7.tar.gz" -C "$A/build"
    mkdir -p "$A/build/lua"
    cp "$A"/build/lua-5.4.7/src/*.c "$A"/build/lua-5.4.7/src/*.h "$A"/build/lua-5.4.7/src/*.hpp "$A/build/lua/"
    cp "$A/build/lua-5.4.7/README" "$A/build/lua/README.lua"
    rm -rf "$A/build/lua-5.4.7" "$A/build/lua-5.4.7.tar.gz"
fi
rm -f "$A/build/cpubench.mp3"
cp "$A/bench.mp3" "$A/build/bench.mp3"
LHA=${LHA:-lha}
if "$LHA" --help 2>&1 | grep -q "LHa for UNIX"; then
    rm -rf "$A/build/pkg" "$A/build/cpubench.lha"
    mkdir -p "$A/build/pkg/cpubench"
    cp -r "$A/build/benchtime" "$A/build/coremark" "$A/build/cpubench" "$A/build/luabuild" "$A/build/avbench" \
        "$A/build/drawers.rexx" "$A/build/lua" "$A/build/bench.mp3" "$A/build/pkg/cpubench/"
    cp "$A/README.amiga" "$A/build/pkg/cpubench/README"
    (cd "$A/build/pkg" && "$LHA" -aq ../cpubench.lha cpubench)
    rm -rf "$A/build/pkg"
fi
ls -l "$A/build"
