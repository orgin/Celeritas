#!/bin/sh
# Builds avbench (AltiVec benchmark and exactness suite) in walkero's os4-gcc15
# Docker image (walkero/amigagccondocker:os4-gcc15-3.7.0), at the lowest priority.
# Output: build/avbench.
# SPDX-License-Identifier: GPL-2.0-or-later
set -e
A=$(dirname "$(readlink -f "$0")")
R=$(dirname "$(dirname "$(dirname "$A")")")
mkdir -p "$A/build"
nice -n 19 docker run --rm -u "$(id -u):$(id -g)" -v "$R:/r" -w /r/amigaos/bench/altivec \
  walkero/amigagccondocker:os4-gcc15-3.7.0 sh -c '
set -e
export PATH=/opt/ppc-amigaos/bin:$PATH
ppc-amigaos-gcc -mcrt=newlib -O2 -mcpu=7450 -maltivec -Wall -o build/avbench avbench.c avexact.c -lm
ppc-amigaos-strip build/avbench
' < /dev/null
ls -l "$A/build/avbench"
