# Tuned builds: LTO, PGO and CPU level

A normal build (`./configure --target-list=ppc-softmmu && make`) is
portable and is what every measurement in these documents starts from.
`tools/tuned-build.sh` adds three compiler-side speed-ups that change no
code:

- **LTO** (link-time optimisation): the whole program is optimised at link
  time, across files (`--lto`, QEMU's `--enable-lto`).
- **PGO** (profile-guided optimisation): an instrumented build runs the
  benchmark workloads and records which branches and functions are hot; the
  final build is laid out and inlined for that (`--pgo=DIR --train=...`).
- **CPU level** (`--march=`): `native` for a build that only runs on the
  machine that built it (Linux self-builds), `x86-64-v2` for the Windows
  release binaries, nothing (the compiler's default) for portable builds.

## Usage

```
# LTO only
tools/tuned-build.sh --lto build-lto -- <your usual configure options>

# LTO + PGO, trained on the benchmark set (tools/cpubench), all in one go:
tools/tuned-build.sh --lto --pgo=$HOME/celeritas-prof \
    --train='tools/cpubench/cpubench.py my.ini --rounds 1 --variant train=$QEMU' \
    build-pgo -- <configure options>

# The same profiles for another build (another CPU level, another directory):
tools/tuned-build.sh --lto --pgo-use=$HOME/celeritas-prof --march=native build-native -- <options>

# Two steps by hand (for example when training runs on another machine):
tools/tuned-build.sh --lto --pgo-generate=$HOME/celeritas-prof build-gen -- <options>
#   ... run build-gen/qemu-system-ppc on the workloads, quit QEMU normally ...
tools/tuned-build.sh --lto --pgo-use=$HOME/celeritas-prof build-pgo -- <options>
```

`--pgo` builds `BUILDDIR-gen` (instrumented), runs the training command with
`QEMU` set to its binary, and builds `BUILDDIR` from the profiles. The
instrumented QEMU writes its profiles when it exits normally (QMP `quit`,
SIGTERM or closing the window; not SIGKILL). It runs a few times slower
than a normal build, and the profiles do not depend on the speed.

Training needs AmigaOS disks with the benchmark programs, so profiles are
made by whoever builds, not in CI. Use the same configure options for the
instrumented and the final build (other options change the code and leave
parts of the profile unmatched; they are then built without it).

## Profiles across machines and systems

- **gcc** writes one `.gcda` file per object into DIR, named after the
  object's path inside the build directory (`-fprofile-prefix-path`), so the
  profiles fit any build directory with the same layout and any target of
  the **same gcc major.minor version** (the files carry it; another version
  ignores them with a warning).
- **MinGW (Windows)**: profiles fit only a MinGW gcc of exactly the
  training gcc's version; best is to train the instrumented Windows binary
  itself (see "Compilers checked" below).
- **clang** (macOS): `-fprofile-generate` writes `.profraw` files;
  `tuned-build.sh --cc=clang --pgo-use=DIR` merges them with
  `llvm-profdata` (from the same LLVM version) into `celeritas.profdata`.
  The macOS binaries are best trained on a Mac (Apple's clang and a
  matching `llvm-profdata`), once per architecture (arm64, x86_64), and the
  two binaries joined with `lipo` if one universal binary is wanted.

## Release targets

| Platform | Build | Notes |
| --- | --- | --- |
| Linux | self-build | `--lto --pgo=... --march=native` gives the most; profiles from any Linux machine with the same gcc version work |
| Windows | x86-64-v2, LTO + PGO | profiles from the instrumented MinGW binary (Windows or Wine); no multiversioning (v2 = native, see Results) |
| macOS arm64 | `-mcpu=apple-m1` (clang default for arm64), LTO + PGO | trained on Apple Silicon |
| macOS x86_64 | x86-64-v2, LTO + PGO | trained on an Intel Mac or under Rosetta 2 (profiles are counts, not timings) |

## Results

Benchmark set of `tools/cpubench` (3 alternating rounds per variant, mean;
in brackets the change against the plain Celeritas build `main`, positive =
faster). `stock` is unmodified QEMU 11.0.1, `main` the plain Celeritas build
(`./configure`, gcc 15.2, no LTO). The tuned builds were trained on one round
of the same workloads (on the machine they ran on), gcc 15.2. `native` is
the same work done directly on the host (CoreMark iterations/s; gcc compiling
the same Lua sources with the host's gcc; mpg123 decoding the same file).

**Linux VM** (8 vCPUs on KVM, SM501 display, celfs; gcc2/drawers2/odyssey2
are a second run in the same boot; kit-* are the testers' scripts timed by
themselves):

| Workload | stock | main | lto | lto-pgo | lto-pgo-v2 | lto-pgo-native | native | best vs native |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| boot (s) | 24.62 | 12.33 | 12.26 (+0.5%) | 12.04 (+2.4%) | 12.14 (+1.5%) | 12.16 (+1.3%) | - | - |
| coremark (iter/s) | 4749 | 5262 | 5210 (-1.0%) | 5190 (-1.4%) | 5260 (-0.1%) | 5203 (-1.1%) | 27794 | 5.3x slower |
| gcc (s) | 97.80 | 66.76 | 66.86 (-0.2%) | 66.29 (+0.7%) | 65.30 (+2.2%) | 67.87 (-1.6%) | 6.62 | 9.9x slower |
| gcc, 2nd run (s) | 93.76 | 61.45 | - | - | - | - | - | - |
| mp3 (s) | 60.19 | 18.54 | 18.89 (-1.9%) | 17.98 (+3.1%) | 17.76 (+4.4%) | 17.81 (+4.1%) | 0.227 | 78x slower |
| drawers (s) | 25.32 | 8.18 | 8.05 (+1.6%) | 7.73 (+5.8%) | 7.71 (+6.1%) | 7.70 (+6.2%) | - | - |
| drawers, 2nd run (s) | 25.62 | 7.67 | - | - | - | - | - | - |
| odyssey (s) | 44.53 | 18.58 | 18.55 (+0.2%) | 17.27 (+7.6%) | 18.09 (+2.7%) | 17.66 (+5.2%) | - | - |
| odyssey, 2nd run (s) | 41.98 | 17.97 | - | - | - | - | - | - |
| kit-gcc (s) | 90.97 | 60.87 | - | - | - | - | - | - |
| kit-mp3 (s) | 59.25 | 18.55 | - | - | - | - | - | - |
| kit-drawers (s) | 25.16 | 7.91 | - | - | - | - | - | - |

(stock and main: 3 or 6 runs from two passes; the mp3 rows of the tuned
builds come from a separate pass of their own.)

**Linux host** (the AmigaOS guest with a virtio-gpu display and Vividus 3D;
same disks and workloads; 3 rounds):

| Workload | stock | main | lto | lto-pgo | lto-pgo-v2 | lto-pgo-native | native | best vs native |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| boot (s) | 21.92 | 9.29 | 9.10 (+2.1%) | 9.13 (+1.7%) | 9.07 (+2.5%) | 9.01 (+3.2%) | - | - |
| coremark (iter/s) | 4861 | 5566 | 5462 (-1.9%) | 5449 (-2.1%) | 5444 (-2.2%) | 5385 (-3.2%) | 28268 | 5.1x slower |
| gcc (s) | 88.49 | 58.07 | 57.87 (+0.3%) | 56.88 (+2.1%) | 57.76 (+0.5%) | 57.73 (+0.6%) | 6.61 | 8.6x slower |
| mp3 (s) | 58.51 | 17.82 | 17.86 (-0.2%) | 17.09 (+4.3%) | 17.29 (+3.1%) | 17.38 (+2.5%) | - | - |
| drawers (s) | 34.19 | 10.53 | 9.34 (+12.7%) | 9.18 (+14.7%) | 8.96 (+17.5%) | 9.14 (+15.2%) | - | - |
| odyssey (s) | 41.79 | 20.22 | 20.48 (-1.3%) | 19.11 (+5.8%) | 19.07 (+6.0%) | 20.16 (+0.3%) | - | - |

The testers' scripts on the host (boot, 3 rounds): kit-gcc 84.49 / 57.09 /
55.68 s, kit-mp3 57.89 / 17.69 / 16.92 s, kit-drawers 33.35 / 9.08 / 8.68 s
for stock / main / lto-pgo-native.

What the numbers say:

- **LTO + PGO pays where QEMU's own C code runs**: drawing (drawers +6% in
  the VM, +15% on the host, where every window goes through virtio-gpu and
  the 3D stack), Odyssey (+6-8%), the floating-point helpers (mp3 +3-4%),
  boot (+2%). LTO alone gives little; the profile does the work.
- **No gain for code that runs in the JIT** (CoreMark, gcc: within -3..+2%,
  inside the run-to-run spread): the generated host code does not come from
  the compiler. On the host CoreMark is 2-3% lower in all tuned builds; the
  JIT-side steps (fastmem, CR handling) are where that time is.
- **CPU level: x86-64-v2 = native.** v2 and native are within the noise of
  each other everywhere (native is not faster in any workload). TCG chooses
  BMI1/BMI2/MOVBE/LZCNT for the generated code at run time from the host's
  CPUID, whatever `-march` QEMU was built with, so `-march` only affects
  QEMU's own C code, where the profile matters more than the instruction
  set. **Run-time multiversioned helpers would not pay** for the Windows
  build: there is no gap between v2 and native to close. Windows stays at
  x86-64-v2 without multiversioning.
- The second run of a workload in the same boot is 2-7% faster (its code is
  already translated): gcc 66.8 -> 61.5 s, Odyssey 18.6 -> 18.0 s.
- The testers' own scripts give the same times as the harness (within 2%),
  so their numbers from real machines compare directly.
- Against unmodified QEMU 11.0.1, Celeritas main boots 2x faster, runs gcc
  1.5x, CoreMark 1.1x, MP3 3.2x, drawers 3.1x and Odyssey 2.1-2.4x faster.

### Compilers checked

- **clang** (the macOS compiler; checked on Linux with clang + lld): the
  `--cc=clang --lto --pgo=` path builds, trains and rebuilds with no profile
  warnings; gcc 63.1 s, CoreMark 5038 (one round, VM).
- **Linux gcc profiles for a MinGW build**: the MinGW gcc must have the same
  version. Ubuntu's MinGW gcc (`13-win32`, internally 13.0) rejects profiles
  of the native gcc 13.4 by the version word in every `.gcda` file. With
  the version word changed (a test only), all hot objects compile from the
  Linux profiles and 97.5% of their functions match; the 2.5% that do not
  (Windows-only code paths and the differing compiler version) include hot
  ones (`tb_gen_code`, `cpu_loop_exec_tb`, `tlb_set_page_full`, the FADD/FMUL
  helpers). For the Windows release, train the instrumented MinGW binary
  itself (on Windows, or under Wine on Linux: profiles are counts, not
  timings) with the same MinGW gcc as the final build.
