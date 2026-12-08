# Celeritas guest-side benchmarks and probes (not shipped in Celeritas.lha).
# Built inside walkero's os4-gcc15 Docker image (amigaos/build.sh).
# eclock.h is shared with the shipped programs and stays in amigaos/guest.
# SPDX-License-Identifier: GPL-2.0-or-later
CC = ppc-amigaos-gcc
G = ../../amigaos/guest
CC += -I$(G)

all: build/ifprobe build/copybench build/dosbench build/primbench build/allocbench build/walkbench build/dtbench build/readbench build/h2dbench

build/ifprobe: ifprobe.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ ifprobe.c
	ppc-amigaos-strip $@

build/copybench: copybench.c $(G)/eclock.h ../../include/hw/misc/celeritas_accel.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -fno-builtin -I../../include/hw/misc -o $@ copybench.c
	ppc-amigaos-strip $@

build/dosbench: dosbench.c $(G)/eclock.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ dosbench.c
	ppc-amigaos-strip $@

build/primbench: primbench.c $(G)/eclock.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ primbench.c
	ppc-amigaos-strip $@

build/allocbench: allocbench.c $(G)/eclock.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ allocbench.c
	ppc-amigaos-strip $@

build/walkbench: walkbench.c $(G)/eclock.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ walkbench.c
	ppc-amigaos-strip $@

build/dtbench: dtbench.c $(G)/eclock.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ dtbench.c -lauto
	ppc-amigaos-strip $@

build/readbench: readbench.c $(G)/eclock.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ readbench.c
	ppc-amigaos-strip $@

build/h2dbench: h2dbench.c $(G)/eclock.h ../../include/hw/misc/celeritas_accel.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -I../../include/hw/misc -o $@ h2dbench.c
	ppc-amigaos-strip $@
