# cpubench: the CPU benchmark set

A fixed set of everyday AmigaOS 4 workloads for comparing CPU-emulation
changes (and real machines):

| Workload | What runs | Result |
| --- | --- | --- |
| boot | QEMU start to the guest being ready (`[MCPd] ready` on the serial log, or whatever your boot hook waits for) | seconds |
| coremark | EEMBC CoreMark, integer CPU (gcc 15 -O2, newlib) | iterations/s (higher is better) |
| gcc | gcc 8.3.0 (AmigaOS SDK 53.34) compiling the 32 Lua 5.4.7 sources with -O2, from RAM: | seconds |
| mp3 | mpg123 `-t` decoding `bench.mp3` (240 s of generated sound, 192 kbit/s CBR, CC0) | seconds |
| drawers | ARexx: Workbench opens and closes ten drawers ten times, until drawn | seconds |
| odyssey | Odyssey 4.1 loading a saved Wikipedia page from a local web server, until drawn | seconds |
| altivec | `avbench bench` (`amigaos/bench/altivec`): 25 AltiVec kernels, each best of 3; G4 guests only (`altivec-scalar`: their scalar versions, `av-*`: each kernel) | seconds |

`gcc2`, `drawers2` and `odyssey2` repeat the workload right after the first
run in the same boot: the first run includes translating the guest code
(cold), the repeat shows the steady state (warm). The harness runs both;
the guest script's default (what testers run) is the cold set.

The guest side lives in `amigaos/bench/cpubench` (`build.sh` builds it into
`amigaos/bench/cpubench/build`). Every workload is timed inside the guest by
`benchtime`, the same way on emulators and on real machines; see
`amigaos/bench/cpubench/README.amiga` for how the "until drawn" part works.

## Running it on emulators

`cpubench.py CONFIG` boots each variant (a QEMU binary) and runs the set.
Rounds alternate the order of the variants (A B, B A, A B, ...), so slow drifts
of the host hit every variant alike. Use at least 3 rounds; the table gives
the mean, the standard deviation, the change against the first variant and,
for workloads with a native counterpart, the distance to the host.

```
amigaos/bench/cpubench/build.sh
cp tools/cpubench/example.ini ~/my-cpubench.ini   # fill in the hooks
tools/cpubench/cpubench.py ~/my-cpubench.ini
tools/cpubench/cpubench.py ~/my-cpubench.ini --table cpubench-results.txt
tools/cpubench/cpubench.py ~/my-cpubench.ini --variant new=build/qemu-system-ppc --rounds 1
```

The machine-specific parts are shell hooks in the INI file:

- `boot`: starts QEMU (`$QEMU`) with the guest disks (fresh overlays or
  `-snapshot`, so each boot starts from the same state), waits until the guest
  takes commands, prints `boot SECONDS`.
- `stop`: quits QEMU normally (QMP `quit` or SIGTERM; a profile-generating
  build writes its profiles at exit).
- `guest_cmd`: runs the AmigaDOS command `$CMD` in the guest and prints its
  output (for example through a command daemon in the guest).
- `guest_put` (`$SRC` to `$DST`) or `guest_putdir` (a whole drawer): copies
  the benchmark drawer to `RAM:cpubench`.
- `guest_prepare`: AmigaDOS lines run after each boot, before the workloads:
  assigns for gcc (`GCC:`, `SDK:`) and the `CPUBENCH_*` variables (gcc,
  mpg123, Odyssey and the page's URL).
- `setup`: optional; one line describing the machine (load, which QEMU runs
  the guest, ...), logged before and after the run. A setup that changed
  in between makes the run invalid.
- `steal` and `steal_limit`: host interference (below).
- `native`: the native host numbers for the table (below).
- `kit_drawer` and `kit`: optional, the real-hardware testers' own ARexx
  scripts, run in the same boot after the other workloads and shown as
  `kit-*` rows (each prints its own time), to check that their numbers and
  the harness's agree.
- `hook_timeout` (default 120) and `test_timeout` (default 600): hard limits
  in seconds for a plain guest command and for each workload in one. A hook
  that runs over is killed with everything it started (its process group),
  the boot is INVALID, and the next boot starts fresh. Every INVALID boot
  (timeout, failed boot, QEMU changed) is run once more at the end, so an
  invalid round is rerun instead of being left out.

The guest needs gcc 8.3.0 with the SDK, mpg123 and Odyssey 4.1 installed, and
the page served at the URL (10.0.2.2 is the host in QEMU's user-mode network;
`python3 -m http.server 8180` in the saved page's directory serves it).

## Host interference (steal)

On a virtual machine, other load on its host takes CPU time from the
vCPUs: the guest's numbers vary with it. Every workload runs as its own
guest command, and the harness reads the steal time of the machine that
runs QEMU around it (`steal = local`: this machine's `/proc/stat`, the
default; a shell command for another machine; `off` on bare metal). Each
counted result gets a `STEAL round variant workload percent` line in the
results file (percent of one CPU, all CPUs summed), and the table shows the
highest one per cell (`st≤1.2%`).

A workload whose steal was above `steal_limit` (default 2.5%) is not
counted (a `# ... not counted, rerun` line). After the rounds, the variant
boots once more for just those workloads (with the first run in front
of a repeat: gcc before gcc2), and that result counts whatever its steal.
Boot times are reported only. `--steal-limit 0` turns the reruns off for
one run; steal is still recorded.

Steal shows CPU time taken by the host, not every kind of interference (a
busy host can also lower the clock or evict caches), so a quiet host is
still the better fix.

## Native numbers

The native column runs the same operation on the host, single-threaded:

- coremark: the same CoreMark sources built for the host with `gcc -O2`
  (posix port), its iterations/s;
- gcc: the host's gcc compiling the same 32 Lua sources with `-O2`
  (a different compiler version and target: an indication, not a match);
- mp3: the host's mpg123 `-t -q` on `bench.mp3` (its default decoder).

Boot, drawers and Odyssey have no native counterpart.

## Real machines

Real-machine numbers show what "faster than real hardware" means for each
workload. Build the drawer (`build.sh`, with LHa for UNIX installed it also
makes `build/cpubench.lha`), give the archive to the machine's owner, and ask
for the steps in `README.amiga`: install gcc 8.3.0 (SDK 53.34), mpg123 and
Odyssey 4.1, serve the saved page from any machine on their network, then
`Execute CPUBENCH:cpubench` three times and send `T:cpubench.log` of each
run with the machine's details (model, CPU and clock, memory, graphics card,
AmigaOS version) and a watch-timed boot. The page itself is not in the
repository (third-party images); hand it out as a separate archive.

## Profiling tools

For the upper-bound measurements of the CPU-speed plan
(`docs/plans/cpu-upper-bounds.md`):

- `jitprof.py`: maps `perf` samples of the vCPU onto the generated host
  code of a `-d in_asm,out_asm` log (TLB checks, register traffic to env,
  guest instruction classes, hottest blocks).
- `crpair.c`: a TCG plugin counting executed guest instructions by class
  (compares, branches, CR and XER work, AltiVec), compare-branch pairs and
  whether their CR field is read again, and translations (fresh, again).
