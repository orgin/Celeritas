# Built inside walkero's os4-gcc15 Docker image (../build.sh).
# SPDX-License-Identifier: GPL-2.0-or-later
CC = ppc-amigaos-gcc
SDK = /opt/ppc-amigaos/ppc-amigaos/SDK/include
LIBFLAGS = -O2 -Wall -Wno-unused-parameter -fno-builtin -nostdlib -nostartfiles \
	-I../../include/hw/misc -I$(SDK)/netinclude

all: build/bsdsocket.library build/celaccel.library build/celdt.library build/CelProbe build/CelInstall build/timeit build/crc32 build/memtest build/memtest4 build/celfs-handler build/treecrc build/fsinfo build/nametest build/ifdump build/dostrace build/matchtrace build/notifytest build/dirnotify build/linktest build/modtest build/dtattrs build/zshare build/zcheck build/bytetest build/xadtime build/xadtrace build/xadcmp build/celxad.library build/fpconvtest build/celclip build/cliptest build/sectest build/tlbclass build/dismounttest build/reaptest build/xadevict build/notifyhook build/errinherit build/sharetest build/hosttest

# needs the AmiSSL 5 SDK (AMISSL_SDK=.../AmiSSL/Developer); not part of 'all'
AMISSL_SDK ?= /amissl-sdk/AmiSSL/Developer

build/bsdsocket.library: bsdsocket.c vectors.h ../../include/hw/misc/celeritas_net.h
	@mkdir -p build
	$(CC) $(LIBFLAGS) -o $@.debug bsdsocket.c -lgcc
	ppc-amigaos-strip --strip-all -R .comment -o $@ $@.debug

build/celdt.library: celdt.c ../../include/hw/misc/celeritas_accel.h
	@mkdir -p build
	$(CC) $(LIBFLAGS) -o $@.debug celdt.c -lgcc
	ppc-amigaos-strip --strip-all -R .comment -o $@ $@.debug

build/CelInstall: celinstall.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ celinstall.c
	ppc-amigaos-strip $@

build/celclip: celclip.c ../../include/hw/misc/celeritas_accel.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -Wno-unused-parameter -I../../include/hw/misc -o $@ celclip.c
	ppc-amigaos-strip $@

build/cliptest: cliptest.c celclip.c ../../include/hw/misc/celeritas_accel.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -Wno-unused-parameter -Wno-unused-function -I../../include/hw/misc -o $@ cliptest.c
	ppc-amigaos-strip $@

build/sectest: sectest.c ../../include/hw/misc/celeritas_accel.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -Wno-unused-parameter -I../../include/hw/misc -I$(SDK)/netinclude -o $@ sectest.c
	ppc-amigaos-strip $@

build/reaptest: reaptest.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ reaptest.c
	ppc-amigaos-strip $@

build/dismounttest: dismounttest.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ dismounttest.c
	ppc-amigaos-strip $@

build/tlbclass: tlbclass.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ tlbclass.c
	ppc-amigaos-strip $@

build/CelProbe: celprobe.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ celprobe.c
	ppc-amigaos-strip $@

build/timeit: timeit.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ timeit.c
	ppc-amigaos-strip $@

build/crc32: crc32.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ crc32.c
	ppc-amigaos-strip $@

build/celaccel.library: celaccel.c ../../include/hw/misc/celeritas_accel.h
	@mkdir -p build
	$(CC) $(LIBFLAGS) -o $@.debug celaccel.c -lgcc
	ppc-amigaos-strip --strip-all -R .comment -o $@ $@.debug

build/memtest: memtest.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -fno-builtin -o $@ memtest.c
	ppc-amigaos-strip $@

build/memtest4: memtest.c
	@mkdir -p build
	$(CC) -mcrt=clib4 -O2 -Wall -fno-builtin -o $@ memtest.c
	ppc-amigaos-strip $@

build/celfs-handler: celfs.c ../../include/hw/misc/celeritas_fs.h
	@mkdir -p build
	$(CC) $(LIBFLAGS) -o $@.debug celfs.c -lgcc
	ppc-amigaos-strip --strip-all -R .comment -o $@ $@.debug

build/treecrc: treecrc.c eclock.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ treecrc.c
	ppc-amigaos-strip $@

build/fsinfo: fsinfo.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ fsinfo.c
	ppc-amigaos-strip $@

build/nametest: nametest.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ nametest.c
	ppc-amigaos-strip $@

build/ifdump: ifdump.c ifnames.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ ifdump.c
	ppc-amigaos-strip $@

build/dostrace: dostrace.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ dostrace.c
	ppc-amigaos-strip $@

build/matchtrace: matchtrace.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ matchtrace.c
	ppc-amigaos-strip $@

build/linktest: linktest.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ linktest.c
	ppc-amigaos-strip $@

build/dirnotify: dirnotify.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ dirnotify.c
	ppc-amigaos-strip $@

build/notifytest: notifytest.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ notifytest.c
	ppc-amigaos-strip $@

build/modtest: modtest.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ modtest.c
	ppc-amigaos-strip $@

build/fpconvtest: fpconvtest.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ fpconvtest.c
	ppc-amigaos-strip $@

build/dtattrs: dtattrs.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ dtattrs.c -lauto
	ppc-amigaos-strip $@

build/zshare: zshare.c eclock.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ zshare.c -lauto
	ppc-amigaos-strip $@

build/zcheck: zcheck.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ zcheck.c -lauto
	ppc-amigaos-strip $@

build/bytetest: bytetest.c eclock.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ bytetest.c
	ppc-amigaos-strip $@

# the same against the AmiSSL 6 SDK (AMISSL6_SDK=...): uses amissl_v41x
AMISSL6_SDK ?= /amissl6-sdk/AmiSSL/Developer
build/cryptotest6: cryptotest.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -DAMISSL6 -I$(AMISSL6_SDK)/include -o $@ cryptotest.c \
		-L$(AMISSL6_SDK)/lib/AmigaOS4/newlib -L$(AMISSL6_SDK)/lib/AmigaOS4 -lamisslstubs -lamisslauto
	ppc-amigaos-strip $@

# the feature/status program; AmiSSL is opened at run time (the SDK only for
# headers and stubs), so it starts without AmiSSL
build/celeritasprobe: celeritasprobe.c eclock.h ../../include/hw/misc/celeritas_accel.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -I../../include/hw/misc -I$(AMISSL_SDK)/include -I$(SDK)/netinclude \
		-o $@ celeritasprobe.c -L$(AMISSL_SDK)/lib/AmigaOS4/newlib -L$(AMISSL_SDK)/lib/AmigaOS4 -lamisslstubs -lauto
	ppc-amigaos-strip $@

build/cryptotest: cryptotest.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -I$(AMISSL_SDK)/include -o $@ cryptotest.c \
		-L$(AMISSL_SDK)/lib/AmigaOS4/newlib -L$(AMISSL_SDK)/lib/AmigaOS4 -lamisslstubs -lamisslauto
	ppc-amigaos-strip $@

build/xadtime: xadtime.c eclock.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ xadtime.c
	ppc-amigaos-strip $@

build/xadtrace: xadtrace.c xadlayout.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ xadtrace.c
	ppc-amigaos-strip $@

build/errinherit: errinherit.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -Wno-unused-parameter -o $@ errinherit.c
	ppc-amigaos-strip $@

build/notifyhook: notifyhook.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ notifyhook.c
	ppc-amigaos-strip $@

build/xadevict: xadevict.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ xadevict.c
	ppc-amigaos-strip $@

build/xadcmp: xadcmp.c xadlayout.h
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ xadcmp.c
	ppc-amigaos-strip $@

build/celxad.library: celxad.c xadlayout.h ../../include/hw/misc/celeritas_accel.h
	@mkdir -p build
	$(CC) $(LIBFLAGS) -o $@.debug celxad.c -lgcc
	ppc-amigaos-strip --strip-all -R .comment -o $@ $@.debug

build/sharetest: sharetest.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -Wno-unused-parameter -o $@ sharetest.c
	ppc-amigaos-strip $@

build/hosttest: hosttest.c
	@mkdir -p build
	$(CC) -mcrt=newlib -O2 -Wall -o $@ hosttest.c
	ppc-amigaos-strip $@
