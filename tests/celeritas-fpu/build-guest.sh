#!/bin/sh
# build-guest.sh: builds fpscrtest and lsconvtest for AmigaOS 4 into build/ (walkero's
# os4-gcc15 Docker image, as amigaos/build.sh does).
# SPDX-License-Identifier: GPL-2.0-or-later
set -e
T=$(cd "$(dirname "$0")" && pwd)
nice -n 19 docker run --rm -u "$(id -u):$(id -g)" -v "$T:/t" -w /t \
  walkero/amigagccondocker:os4-gcc15-3.7.0 sh -c '
mkdir -p build
ppc-amigaos-gcc -mcrt=newlib -O2 -Wall -o build/fpscrtest fpscrtest.c
ppc-amigaos-gcc -mcrt=newlib -O2 -Wall -o build/lsconvtest lsconvtest.c
ppc-amigaos-strip build/fpscrtest build/lsconvtest'
echo "built $T/build/fpscrtest $T/build/lsconvtest"
