# Working on Celeritas

How the tree is organised, how to build and test each part, and the rules
the code follows. For users see [setup.md](setup.md); for every option and
switch see [reference.md](reference.md).

## Rules every change follows

1. **Exact results.** Work done by the host gives exactly what the guest's
   own code gives: the same bytes, pixels, attributes, return codes and
   error behaviour. Prove it with a comparison test (original against
   Celeritas, byte for byte) before relying on it.
2. **Refuse instead of guessing.** Anything the host cannot do exactly
   (unusual input, damaged data, memory that is not plain RAM) is refused,
   and the guest's own code does it. A refusal must leave nothing changed.
3. **Always a fallback.** Every device and AmigaOS part is optional. AmigaOS
   parts start only when their device is there; the same disk must boot on
   standard QEMU and on real hardware.
4. **Programs run unmodified.** Speed-ups go below the programs: in QEMU, in
   AmigaOS libraries' interfaces (`SetMethod`), in class dispatchers, or in
   Kickstart modules. No program needs a change.
5. **Measure first, keep what pays.** Profile before optimising; keep a
   change only if it is faster in A/B runs (several boots each way) and
   correct. Every speed-up gets a switch to turn it off (reference.md).
6. **Single CPU where it matters.** Several caches assume one guest CPU (the
   AmigaOne has one) and switch themselves off otherwise.

## Branches

- `main` is the release version. It gets fixes only: crashes, hangs, lost
  data, wrong results, or something clearly slower than standard QEMU.
- `development` is the next version. All other work goes there, and fixes
  made on `main` are merged into it.

## Tree layout

| Path | What |
| --- | --- |
| `hw/misc/celeritas_accel.c` | the accelerator device: copies, fills, 2D, crypto, pictures, zlib, status |
| `hw/misc/celeritas_2d.c` | host 2D drawing (the board driver's operations, exactly) |
| `hw/misc/celeritas_crypto.c` | AES-CTR/GCM with libcrypto and a PCLMULQDQ GHASH |
| `hw/misc/celeritas_image.c` | JPEG/PNG decoding with the datatypes' exact rules |
| `hw/misc/celeritas_net.c` | the socket device |
| `hw/misc/celeritas_fs.c`, `celeritas_ffs.c` | the file system device and the FFS engine (plain C, no QEMU types) |
| `include/hw/misc/celeritas_*.h` | the device interfaces, shared with the AmigaOS side: registers, request words, versions |
| `target/ppc/celeritas_funcs.c` | routine recognition (masked code hash) and the host versions of those routines |
| `target/ppc/translate.c`, `tcg-excp_helper.c`, `helper_regs.c` | the PowerPC speed-ups (search for "Celeritas") |
| `accel/tcg/cputlb.c`, `cpu-exec.c`, `tcg/tcg-op.c`, `include/exec/tb-site.h` | TLB classes, jump site caches and the shared jump table |
| `hw/virtio/virtio-pci.c`, `hw/display/virtio-gpu-base.c`, `ui/sdl2.c`, `ui/egl-headless.c` | virtio notifications, refresh rate, GL readback |
| `amigaos/guest/` | the AmigaOS parts and test programs (see `amigaos/README.md`) |
| `amigaos/package/` | `Celeritas.lha` (`make_lha.sh`, the readme) |
| `amigaos/amissl/` | the AmiSSL patch for host crypto through the device |
| `tests/celeritas-*` | host tests (below) |
| `tools/trim.py`, `tools/keep.txt` | how this tree was cut from upstream QEMU |
| `tools/mkkick.py` | adds `celfs.kmod` to a Kickstart zip |

Celeritas changes in upstream files are mostly marked with a "Celeritas:"
comment explaining what and why (search for it); small glue such as helper
declarations is not. `git log -p -- FILE` shows every change with its
reasoning in the commit message. Upstream files that were only restored
after trimming (for example some crypto backends, PipeWire audio) are
unchanged.

## Building

**QEMU:** see setup.md section 2. libcrypto, libjpeg and libpng are found
with pkg-config; each missing one only switches its feature off
(`hw/misc/meson.build`).

**AmigaOS parts:** `sh amigaos/build.sh` builds everything in walkero's
AmigaOS 4 cross-compiler image (`walkero/amigagccondocker:os4-gcc15-3.7.0`,
Docker). Output in `amigaos/guest/build/`. Programs that need the AmiSSL SDK
(`celeritasprobe`, `cryptotest`) are built with
`make -C amigaos/guest build/celeritasprobe AMISSL_SDK=...` inside that
image, or by `amigaos/package/make_lha.sh`.

**Kickstart:** `tools/mkkick.py SRC.zip DST.zip` after building
`celfs-handler`.

**Package:** `AMISSL_SDK_DIR=... sh amigaos/package/make_lha.sh` (checks
that every binary has a legal `$VER` tag).

Version strings follow the Amiga style guide: `$VER: name version.revision
(d.m.yyyy)`, version and revision are separate integers, no third number.

## Host tests

The tests that need no guest and no input files run with

```
meson test -C build --suite celeritas
```

c2dtest, tbtest, ffserror, ffshostile, xadbudget, cctest (with libcrypto),
cimleak (with libjpeg and libpng), lfscvt (x86-64 hosts), and hftest,
vfptest and vinttest (against the build's own ppc-softmmu objects).
A plain build does not build them. By hand, from the tree's root:

| Test | Build and run | Checks |
| --- | --- | --- |
| `tests/celeritas-2d/c2dtest.c` | `cc -O2 -Iinclude -o c2dtest tests/celeritas-2d/c2dtest.c hw/misc/celeritas_2d.c && ./c2dtest` | every 2D operation against the board driver's own C code on byte-swapped images; refusals write nothing |
| `tests/celeritas-crypto/cctest.c` | `cc -O2 -Iinclude -DCELERITAS_HAVE_LIBCRYPTO -o cctest tests/celeritas-crypto/cctest.c hw/misc/celeritas_crypto.c -lcrypto && ./cctest` | GHASH, AES-GCM and AES-CTR against libcrypto |
| `tests/celeritas-image/cimtest.c` | `sh tests/celeritas-image/build.sh && tests/celeritas-image/cimtest DUMPDIR PICTURES...` | the picture decoder against dumps of the AmigaOS datatypes' own output (`dtbench ... DUMP` in the guest) |
| `tests/celeritas-xad/xadtest.c` | `cc -O2 -DCXA_STANDALONE -Iinclude -o xadtest tests/celeritas-xad/xadtest.c hw/misc/celeritas_xad.c -lz && ./xadtest [-t] ARCHIVES...` | the archive decoders (LhA, Zip, gzip, LZX) against the archives' own CRCs |
| `tests/celeritas-fpu/hftest.c` | `sh tests/celeritas-fpu/build.sh BUILD_DIR && tests/celeritas-fpu/hftest [MILLIONS] [SEED]` | every host-FPU instruction helper against standard QEMU's softfloat helper sequence on random and edge-case operands and FPSCR states, with the build's own objects: target FPR, FPSCR, softfloat status, CR and pending exception must be equal |
| `tests/celeritas-ffs/ffstest.c` | `cc -O2 -Iinclude -o ffstest tests/celeritas-ffs/ffstest.c hw/misc/celeritas_ffs.c` | the FFS engine on a disk image: `ffstest IMAGE info / ls / tree / cat / put / rm / mv ...` |
| `tests/celeritas-ffs/stress.py` | `stress.py FFSTEST XDFTOOL IMAGE BLOCKSIZE OPS SEED` | random writes against a shadow copy, then amitools' fsck and xdftool must agree |

## Guest tests

The AmigaOS test programs are in `amigaos/guest/` (list in
`amigaos/README.md`). The useful pattern: run a program on the original
code and on the Celeritas path, and compare the outputs, which are hashes or
dumps meant for exactly that. For example:

- `dtbench FILE COUNT DUMP` + `dtattrs FILE [MEM]`: pictures, pixel by pixel
  and attribute by attribute (`CELERITAS_IMAGE=0` gives the originals);
- `zcheck`, `zshare`: z.library results and icon loading;
- `xadcmp OUTDIR ARCHIVE`: an archive's file list (every field, private
  data included) and every entry unpacked to memory, a file, a file handle
  and a hook, with progress calls, breaks and short buffers
  (`CELERITAS_XAD=0` gives the originals); `xadtime` for timings;
- `bytetest`, `readbench`, `memtest`, `nametest`, `matchtrace`, `modtest`,
  `notifytest`, `treecrc`: DOS, memory and file system behaviour;
- `celeritasprobe BENCHMARK`: broad timing.

## Finding where time goes

- **perf with `-perfmap`:** QEMU writes `/tmp/perf-<pid>.map` for translated
  code; `perf record -p <pid>` then attributes samples to guest addresses,
  which MCPd's `debug.symbol` or a module's symbol table turns into
  functions. Kickstart modules keep their symbols (`ppc-amigaos-nm`); their
  `.text` starts at offset 0x74.
- **Jump caches:** `CELERITAS_TB_STATS=1` (why they miss),
  `CELERITAS_TB_STATS_DIR` with `tbdump.req` (which jumps miss most),
  `CELERITAS_TB_TRACE_FROM=addr` (where one jump goes).
- **Routine recognition:** `CELERITAS_FUNCS_STATS=1`.
- **Devices:** `CELERITAS_ACCEL_STATS=1`, `CELERITAS_FS_STATS=1`.

Results that did not pay are recorded in the commit messages and code
comments where they were tried (for example: host versions of short
dos.library routines like `FGetC` cost more than the translated code;
a return-address stack for `blr` cost more than it saved).

## Adding a recognised routine

`target/ppc/celeritas_funcs.c` recognises a routine by its first word and a
masked FNV hash of its machine code (`lis`/`addi` immediates and branch
displacements masked, so relocation does not matter), checked when a
translation block starts at it; a negative cache keeps the cost low. The
helper does the routine's work and returns 1 (the block then returns to
LR), or 0 to run the guest's code. Measure first: for short routines the
helper call costs more than the guest code (see above).

## Device interface conventions

- Requests are guest virtual addresses of word arrays, big-endian, written
  to a register; the device does the work before the write returns and
  sets a status word (done or refused).
- Guest memory is reached through the guest CPU's soft TLB (plain RAM
  only); anything else falls back to a checked slow path or is refused.
- A guest checks `version >= what it needs` and the capability bits; newer
  devices keep every older register.
- Version numbers and capabilities are documented in the header next to the
  registers.

## Graphics drivers

Celeritas's graphics cards (`sm501`, `ati-vga`, virtio-gpu) work as on standard QEMU.
Vividus (a separate AmigaOS 4 driver for virtio-gpu, not part of this
repository: [vividus-virtualis](https://github.com/orgin/vividus-virtualis)) is the user of host 2D
(`celeritas-accel` version 2), the SDL refresh rate in the EDID and the
egl-headless/virtio changes. It works on standard QEMU too; Celeritas
changes for graphics must keep both working without each other.
