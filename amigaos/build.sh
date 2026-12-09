#!/bin/sh
# Builds the AmigaOS 4 side of Celeritas in walkero's os4-gcc15 Docker image
# (walkero/amigagccondocker:os4-gcc15-3.7.0), at the lowest priority.
# Output: guest/build/, ../bench/net/build/ and ../bench/guest/build/.
# SPDX-License-Identifier: GPL-2.0-or-later
A=$(dirname "$(readlink -f "$0")")
R=$(dirname "$A")
nice -n 19 docker run --rm -u "$(id -u):$(id -g)" -v "$R:/r" -w /r/amigaos \
  walkero/amigagccondocker:os4-gcc15-3.7.0 sh -c '
set -e
export PATH=/opt/ppc-amigaos/bin:$PATH
python3 guest/gen_vectors.py /opt/ppc-amigaos/ppc-amigaos/SDK/include/interfaces/bsdsocket.xml \
  guest/bsdsocket.c guest/vectors.h
mkdir -p ../bench/net/build
ppc-amigaos-gcc -mcrt=newlib -O2 -Wall -o ../bench/net/build/netbench ../bench/net/netbench.c
ppc-amigaos-strip ../bench/net/build/netbench
make -C guest
make -C ../bench/guest
' < /dev/null
