# AmigaOS 4 side of Celeritas

Programs and libraries that run inside the AmigaOS 4 guest and use the
Celeritas devices (`hw/misc/celeritas_net.c`, `hw/misc/celeritas_accel.c`).
Without those devices they do nothing, so the same system disk boots on
stock QEMU and on Celeritas.

## Libraries

| File | What |
| --- | --- |
| `guest/bsdsocket.c` | `bsdsocket.library` 4.901: the socket API passed through to the host (device `celeritas-net`, PCI 1b36:00ce). Name lookups run on a host thread while the calling task waits; contexts of tasks that ended without closing the library are freed. Same "main" interface as Roadshow; the vector table (`vectors.h`) is generated from the SDK's `bsdsocket.xml` by `guest/gen_vectors.py`. |
| `guest/celaccel.c` | `celaccel.library` 1.2: memory copies and fills done by the host (device `celeritas-accel`, PCI 1b36:00cf; it shares the device: a display driver may use its 2D at the same time). It replaces exec's `CopyMem`/`CopyMemQuick` and the `memcpy`, `memmove` and `bcopy` of newlib.library and clib4.library (their shared "main" interfaces) with `SetMethod`: copies from 320 bytes up go to the host (newlib's `memmove`/`bcopy`: 512). With device version 4 also `memset` and `bzero` of both libraries and exec's clearing allocations (`AllocMem`/`AllocVec` with `MEMF_CLEAR`, `AllocVecTagList` with `AVT_ClearWithValue`) from 2048 bytes (the guest's own memset does ~2.3 GB/s with dcbz). Smaller ones stay with the original functions. Accepts any device version from 1 (1.1 refused newer devices). |
| `guest/celdt.c` | `celdt.library` 1.1: host datatypes (device `celeritas-accel` version 6, `CA_REG_IMAGE`; QEMU built with libjpeg and libpng). `Install()` (CelProbe calls it) opens `jpeg.datatype` and `png.datatype` from `SYS:Classes/DataTypes`, keeps them open and puts a dispatcher in front of each class's own. A new object from a file (read through a copy of the lock datatypes.library passes) or from memory goes to the host, which decodes it exactly as the datatype does (libjpeg's exact integer IDCT without fancy upsampling; libpng with the datatype's 16-bit, palette, transparency and grey rules); the object is made by picture.datatype and given the same header, colours, names and pixels (checked pixel by pixel and attribute by attribute with `dtbench`/`dtattrs` over 28 pictures, from files and from memory). Pictures the host does not decode exactly that way (arithmetic or 12-bit JPEG, CMYK without an Adobe marker, damaged data, ...) and every other method go to the datatype's own dispatcher. 1.4-4.2 times faster loading (1080p JPEG 119 -> 56 ms). 1.1 also takes over z.library's one-shot `Uncompress`/`Uncompress2` (device version 7, `CA_REG_ZLIB`) from 256 bytes of input: icon.library inflates every PNG icon with them; loading the system's icons 2.44 -> 1.95 ms each (`zshare`), output identical; streams the host does not finish with Z_OK go to z.library's own function (`zcheck`: all results identical, error cases included). |
| `guest/celxad.c` | `celxad.library` 1: archives unpacked by the host for xadmaster.library 13.2 (device `celeritas-accel` version 8, `CA_REG_XAD`). `Install()` (CelProbe calls it) opens xadmaster.library, keeps it open and puts `xadGetInfoA`, `xadFileUnArcA` and `xadFreeInfo` behind its own (SetMethod). An archive read by LhA 1.14, LZX 1.7 (the 68k client in `LIBS:xad/`), Zip 1.12 or GZip 1.12 from a file name, file handle or memory is recorded; unpacking an entry of it runs the library's own `xadFileUnArcA` with a copy of the client whose `xc_UnArchive` sends the packed bytes to the host, checks the archive's CRC and only then writes through the library (output kinds, progress hook, user break as before). Refused entries (damaged data, encryption, other methods) go to the client's own `xc_UnArchive` with the input put back. The 68k LZX 1.7 listing and free are replaced by native copies when that client's code is exactly the checked one. File lists and unpacked data are identical to the originals (`xadcmp` over 53 test and 47 LZX archives, 36 of them real). The 74 MB tree of 595 files: LZX 30.6 -> 0.83 s, LhA 6.6-7.8 -> 1.1 s, Zip 2.8 -> 0.69 s, tar.gz 2.6 -> 0.5 s. |
| `guest/celfs.c` | `celfs-handler` 0.13 (any number of drives: one `celeritas-fs` device per drive, each partition goes to the device of its drive): Amiga file systems (DOS\0 to DOS\7: OFS, FFS, international, directory caches, long names) done by the host (device `celeritas-fs`, PCI 1b36:00d0). A file system vector port: dos.library calls its functions in the caller's task, each one call to the host, without DOS packets; packets sent directly are still answered. Inhibit, Format, Flush and Relabel work; a partition with no file system can be formatted. It also takes over Lock(), Open(MODE_OLDFILE) and ExamineObject() by name for names that lead to its volumes (the host walks the whole path in one call); everything else stays with dos.library. The ExamineData that ExamineObject() hands out are cached. MatchFirst/MatchNext/MatchEnd on its volumes are its own (patterns whose fixed part leads through celfs directories; everything else goes to dos.library): no directory contexts, one lock per level, entries in batches from the host, the same results as dos.library (checked with `matchtrace`). The calls that change the disk by name (Delete, Rename, CreateDir, SetProtection, SetComment, SetDate, Open for writing) are its own too, and it does file notification itself (FSAddNotify), with dos.library's rules (checked with `modtest` and `notifytest`). Also the Kickstart module `celfs.kmod`, which takes over the DOS\7 file system for the partitions of the device's drive (the boot partition too) and passes all others to the FastFileSystem. Global variables read when a volume starts: `celfs-packets` (packets only) `celfs-nofast` (no dos.library fast paths) `celfs-nomatch` (dos.library's own MatchFirst/Next/End) and `celfs-nomodify` (dos.library's own calls that change the disk), for comparisons; `celfs-stats` prints the ExamineData cache counts to the debug output. |
| `guest/celinstall.c` | `CelInstall [STARTUP] [KICKSTART] [UNINSTALL]` (1.3; the Installer script runs it for the startup files and the Kicklayout; without switches it copies the files too): copies the libraries to `SYS:Celeritas/` and CelProbe and celeritasprobe to `C:`, and changes `S:Network-Startup` once (original kept as `S:Network-Startup.pre-celeritas`): `C:CelProbe` first, each `AddNetInterface` line only when CelProbe returns 5. Tested end to end on a copy of a real system disk: install, Celeritas boot (network through the Celeritas socket library, pictures by the host), the same disk on plain QEMU 11.0.1 (Roadshow, nothing Celeritas started), uninstall (Network-Startup byte for byte as before). |
| `guest/celprobe.c` | `CelProbe`: run from the startup script. Loads `SYS:Celeritas/bsdsocket.library` when the socket device is there (return code 0; 5 means start Roadshow as usual), then, also without the socket device (1.1), `SYS:Celeritas/celaccel.library` when the accelerator is there, `SYS:Celeritas/celdt.library` (calling its `Install()`) when the accelerator decodes pictures, and (1.4) `SYS:Celeritas/celxad.library` (calling its `Install()`) when it decodes archives. |
| `guest/celeritasprobe.c` | `celeritasprobe [BENCHMARK] [DIR=<drawer>]`: prints every Celeritas feature and its state on this system. It covers the accelerator device (version, capabilities, how much it has been used since boot) and, with device version 5 (`CA_REG_INFO`), the host-side CPU emulation switches and which guest routines the host has recognised. It also shows celfs (device, Kickstart module, which partitions the host serves), the network device and whether the loaded `bsdsocket.library` is Celeritas's, celaccel, AmiSSL and Vividus, with the screen mode's refresh rate and how often `WaitTOF()` really returns (measured over half a second). `BENCHMARK` then times memory copies and fills, system calls, 2D drawing in a window, files in a temporary drawer in `DIR` (default `SYS:`), AES through AmiSSL (opened at run time; skipped without it) and TCP over 127.0.0.1. It runs on any AmigaOS 4.1 system and returns 5 when no Celeritas device is there. Building it needs the AmiSSL SDK for headers and stubs (`AMISSL_SDK`), like `cryptotest`. |

## Tests and measurements

| File | What |
| --- | --- |
| `guest/memtest.c` | checks CopyMem, CopyMemQuick, memcpy, memmove and bcopy against a byte loop (sizes, alignments, overlaps), memset, bzero and the clearing allocations, and times copies, fills and clearing allocations; built for newlib (`memtest`) and clib4 (`memtest4`) |
| `guest/dtbench.c` | `dtbench FILE [COUNT] [DUMP]`: loads a picture through datatypes as a viewer does (object, pixels read out as ARGB), prints ms per load; DUMP saves the pixels ("DTB1", width, height, ARGB) for comparisons (`tests/celeritas-image/cimtest` compares the host decoder with such dumps). `dtbench FLOOR W H`: picture.datatype's own cost for that size. |
| `guest/dtattrs.c` | `dtattrs FILE [MEM]`: everything a picture object carries besides its pixels (class, BitMapHeader, mode, colours, alpha, names, sizes), from the file or from memory, to compare two implementations. |
| `guest/zshare.c` | `zshare DRAWER... [ROUNDS=n]`: loads every icon in the drawers through icon.library (as Workbench does) with z.library's inflate and checksum calls timed; prints ms per icon, z.library's share and a hash over all inflated output. |
| `guest/zcheck.c` | `zcheck`: z.library's `Uncompress`/`Uncompress2` on known data (every level and size, trailing bytes, truncated and damaged streams, too little room); prints every result and a hash over all of them, to compare runs with and without host zlib. |
| `guest/xadtime.c` | `xadtime ARCHIVE info [N] / mem / dir DRAWER`: times `xadGetInfo` and unpacking every entry (to memory or files) through xadmaster.library |
| `guest/xadtrace.c` | `xadtrace ARCHIVE LOG`: the library calls a client makes while listing and unpacking (through the interface), for imitating it exactly |
| `guest/xadcmp.c` | `xadcmp OUTDIR ARCHIVE`: prints an archive's file list (every field, private data included) and unpacks every entry to memory, a file, a file handle and a hook, with progress calls, user breaks and short buffers; run with and without celxad.library and compare |
| `guest/fpconvtest.c` | `fpconvtest [LFSSTEP] [STFSSTEP]`: `lfs` of every 32-bit pattern and `stfs` of doubles with every high word, with a checksum over all results, for the inline single-precision conversion (`CELERITAS_FPCONV`): the same checksum with `=0` and `=1`, no difference under `=check`. |
| `guest/bytetest.c` | `bytetest [DIR]`: dos.library's buffered byte I/O (FGetC, FPutC, FUnGetC, FRead, seeks) in every buffer mode and size, with a hash over every result and file written, and ns per byte. 2.12.2026: ~280 ns per FGetC/FPutC call on Celeritas, nearly all of it the call and return through the DOS interface; host versions of dos.library's raw_FGetC/raw_FPutC fast paths (recognised like the AmiSSL routines) made icon loading 50% slower and were dropped. |
| `guest/readbench.c` | `readbench [FILE]`: writes a 16 MB file (default `SYS:readbench.tmp`), then times Read() of it with 4 KB to 16 MB chunks, into a buffer the program has just written and into a fresh one; deletes the file. |
| `guest/copybench.c` | time per copy by size: the guest's own copy functions against the host copy. Run it without celaccel.library loaded. |
| `guest/h2dbench.c` | host 2D (`celeritas-accel` version 2): registers 8 MB of its own as board memory, checks a few results against the CPU's, and prints ns per operation (an empty request, fills, copies and 1-bit templates by size) for the host and for plain CPU loops. |
| `guest/cryptotest.c` | AES-GCM and AES-CTR through AmiSSL (5.1 API): each message encrypted in one update (with the Celeritas AmiSSL, done by the host) and in small pieces (done by the guest), which must agree, and decrypted both ways with the tag checked; 256 bytes to 2.5 MB, all key sizes; then MB/s. `make build/cryptotest AMISSL_SDK=...` |
| `amissl/0001-celeritas-host-crypto.patch` | AmiSSL 5.27 (`git apply` on the 5.27 tag of github.com/jens-maus/amissl, Apache 2.0): AES-GCM and AES-CTR done by the host through `celeritas-accel` version 3 when the device reports `CA_CAP_CRYPTO`; without it nothing changes. See `amissl/README.md`. |
| `guest/ifprobe.c` | shows whether newlib's and clib4's interfaces are shared and where their copy slots point |
| `guest/timeit.c` | runs a command and prints its time (timer.device E-clock) to the debug output |
| `guest/crc32.c` | prints a file's size and CRC-32 to the debug output |
| `guest/treecrc.c` | walks a directory tree with ExamineDir() and prints type, size, protection, CRC, path and comment of each entry, to compare file systems |
| `guest/fsinfo.c` | lists FileSystem.resource and the DOS devices: seglist, startup, handler task and whether the port is a vector port (which file system really serves a device) |
| `guest/nametest.c` | what Lock, Open and ExamineObject give for a list of names (results, IoErr, paths, types): run with and without the fast paths, the outputs must match |
| `guest/dosbench.c` | time per dos.library call (Lock, Examine, Open, Read, Seek, ExamineDir, create and delete) on one volume; `tests/celeritas-ffs/dosbench-native.c` is its host counterpart |
| `guest/ifdump.c` | the function addresses of the dos, exec, utility and locale interfaces, with names (`ifnames.h`, generated from the SDK headers), for the profiling plugin's call counts |
| `guest/allocbench.c` | time per allocate-and-free of memory, DOS objects, memory pools and directory contexts (new, from a lock, reset), MatchFirst, DateToStr, VFPrintf/FPuts to NIL:, for finding what maps pages and what calls cost |
| `guest/matchtrace.c` | runs a fixed set of MatchFirst/MatchNext/MatchEnd cases (fixture `SYS:mt`) and prints everything a program can see after every call, to compare two implementations line by line |
| `guest/modtest.c` | runs Delete, Rename, CreateDir, SetProtection, SetComment, SetDate and Open for writing with ordinary and unusual arguments; prints results, errors and the objects afterwards |
| `guest/notifytest.c` | which notifications arrive for which changes (a file, its directory, a missing file, a subdirectory, the root, an initial notification) |
| `guest/walkbench.c` | walks a directory tree through MatchFirst/MatchNext ALL or with ExamineDir per directory; time per entry |
| `guest/dostrace.c` | runs a command and counts its dos.library calls (directory contexts with their tags, DOS objects by type, locks, matches), split into calls from programs and calls inside dos.library |
| `guest/primbench.c` | time per call of the exec, utility, dos and locale primitives dos.library uses most (Forbid/Permit, Disable/Enable, tag functions, semaphores, AllocVec, Supervisor) |
| `guest/celaddr.c`, `guest/sptest.c` | small probes used while profiling |
| `bench/netbench.c` | network benchmark; one source for AmigaOS 4 and Linux |
| `bench/netserv.c` | its server, for the host (Linux) |

## Building

`sh build.sh` builds everything in walkero's AmigaOS 4 cross-compiler image
(`walkero/amigagccondocker:os4-gcc15-3.7.0`). Output goes to
`guest/build/` and `bench/build/`. The server is built on the host:
`gcc -O2 -o netserv bench/netserv.c`.

## Installing

The user guide is [docs/setup.md](../docs/setup.md). In short:

- `AMISSL_SDK_DIR=<AmiSSL 5 SDK> sh amigaos/package/make_lha.sh` builds
  `amigaos/package/dist/Celeritas.lha`: the Installer script
  (`package/Celeritas/Install`), `Celeritas.guide`, the three libraries,
  CelProbe, celeritasprobe, CelInstall and `Kickstart/celfs.kmod`, with
  placeholder icons (`package/icons`). Every binary must have exactly one
  legal `$VER` tag, or the script stops.
- On the Amiga, `CelInstall` in the unpacked drawer copies the libraries to
  `SYS:Celeritas/` and the commands to `C:`, puts `C:CelProbe` in
  `S:Startup-Sequence` before the DOS drivers are mounted (so the Celeritas
  `bsdsocket.library` is loaded before any handler opens one), and in
  `S:Network-Startup` starts Roadshow only when CelProbe returns 5 (no
  Celeritas network device). Originals are kept; `CelInstall UNINSTALL`
  restores them.
- celfs goes into the Kickstart: `tools/mkkick.py SRC.zip DST.zip` adds
  `build/celfs-handler` as `Kickstart/celfs.kmod` after fastfilesystem.
- QEMU: `-device celeritas-accel`, `-nic none -device celeritas-net`, and
  `-device celeritas-fs,drive=ID,unit=N` per disk.
