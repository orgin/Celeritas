# Celeritas benchmarks

The measuring tools: the benchmark harness, the guest programs it runs and
the probes used while profiling. None of this is part of Celeritas.lha.
Exactness tests stay in `tests/celeritas-*`.

| Folder | What |
| --- | --- |
| `cpubench/` | the CPU benchmark set: `cpubench.py` (the harness, run on the host; see [cpubench/README.md](cpubench/README.md)), `jitprof.py`, `crpair.c`, `example.ini`; `cpubench/guest/` is the guest drawer (`build.sh` builds it into `cpubench/guest/build`) |
| `altivec/` | `avbench` (AltiVec benchmark, 25 kernels) and `avexact.c` (every G4 AltiVec instruction over edge-case inputs, hashed); `build.sh` builds `altivec/build/avbench` |
| `net/` | network benchmark client and its host server |
| `guest/` | AmigaOS 4 benchmarks and probes (dos.library, memory, copies, host 2D, datatypes, interfaces) |

## guest/

| File | What |
| --- | --- |
| `guest/dtbench.c` | `dtbench FILE [COUNT] [DUMP]`: loads a picture through datatypes as a viewer does (object, pixels read out as ARGB), prints ms per load; DUMP saves the pixels ("DTB1", width, height, ARGB) for comparisons (`tests/celeritas-image/cimtest` compares the host decoder with such dumps). `dtbench FLOOR W H`: picture.datatype's own cost for that size. |
| `guest/readbench.c` | `readbench [FILE]`: writes a 16 MB file (default `SYS:readbench.tmp`), then times Read() of it with 4 KB to 16 MB chunks, into a buffer the program has just written and into a fresh one; deletes the file. |
| `guest/copybench.c` | time per copy by size: the guest's own copy functions against the host copy. Run it without celaccel.library loaded. |
| `guest/h2dbench.c` | host 2D (`celeritas-accel` version 2): registers 8 MB of its own as board memory, checks a few results against the CPU's, and prints ns per operation (an empty request, fills, copies and 1-bit templates by size) for the host and for plain CPU loops. |
| `guest/ifprobe.c` | shows whether newlib's and clib4's interfaces are shared and where their copy slots point |
| `guest/dosbench.c` | time per dos.library call (Lock, Examine, Open, Read, Seek, ExamineDir, create and delete) on one volume; `tests/celeritas-ffs/dosbench-native.c` is its host counterpart |
| `guest/allocbench.c` | time per allocate-and-free of memory, DOS objects, memory pools and directory contexts (new, from a lock, reset), MatchFirst, DateToStr, VFPrintf/FPuts to NIL:, for finding what maps pages and what calls cost |
| `guest/walkbench.c` | walks a directory tree through MatchFirst/MatchNext ALL or with ExamineDir per directory; time per entry |
| `guest/primbench.c` | time per call of the exec, utility, dos and locale primitives dos.library uses most (Forbid/Permit, Disable/Enable, tag functions, semaphores, AllocVec, Supervisor) |

## net/

| File | What |
| --- | --- |
| `net/netbench.c` | network benchmark; one source for AmigaOS 4 and Linux |
| `net/netserv.c` | its server, for the host (Linux) |

## Building

`sh amigaos/build.sh` builds `net/build/netbench` and `guest/build/` with the
rest of the AmigaOS 4 side (walkero's `os4-gcc15-3.7.0` image). The server
is built on the host: `gcc -O2 -o netserv bench/net/netserv.c`.
`cpubench/guest/build.sh` and `altivec/build.sh` build their own drawers.
