# CPU-speed plan: upper bounds before building

Measured 2026-12-05 on Celeritas main (39af964), G3 guest (`-cpu g3`),
the workloads of `bench/cpubench` in the Linux VM. Nothing here is built
into Celeritas; these numbers say how much each planned step could gain
at most, so the order of the steps follows the gain.

## Method

Two independent measurements:

1. **Where the time goes (perf):** a Celeritas build with the capstone
   disassembler runs each workload with `-d in_asm,out_asm` (every
   translated block: guest instructions, and the host code for each guest
   instruction) while `perf record` samples the vCPU thread at 2 kHz.
   `bench/cpubench/jitprof.py` maps every sample in generated code to the
   host instruction and to the guest instruction it was generated for, and
   classifies:
   - host instructions: the inline softmmu TLB check (the 9-instruction
     sequence before each guest load/store: `shr`, `and mask(%rbp)`,
     `add table(%rbp)`, `and`, `cmp`, `jne slow`, load of the addend), the
     guest memory access itself, loads/stores of guest registers in `env`
     (GPR, LR/CTR, CR fields, XER parts, other: FPRs, ...), and the rest;
   - guest instructions: compares, conditional branches, CR moves/logic,
     record forms (Rc=1), CA producers;
   - samples outside generated code by QEMU function (softmmu slow path:
     TLB fill, MMU, load/store helpers; MMIO dispatch; translation; ...).
   Samples spent writing the log itself are left out. Percentages are of
   the remaining vCPU samples. Code that was retranslated after a flush
   cannot always be mapped ("not in log": 6-7% for gcc and drawers, more
   for boot and Odyssey), so ranges are given: mapped samples only, and
   the same shares applied to the unmapped ones.
2. **What runs (instruction counts):** a TCG plugin
   (`bench/cpubench/crpair.c`) counts every executed guest instruction by
   class, and follows each CR field at run time: after a compare (or a
   record form) that is directly followed by a conditional branch on the
   same field, it records whether the next access to that field reads it
   (the CR value was needed) or overwrites it (the CR value was dead). It
   also counts translations (fresh, again with the same bytes, again with
   changed bytes) next to HMP `info jit` (TB invalidations and flushes).

## Step 2: direct memory access (fastmem)

Share of vCPU time in the inline TLB check, plus the softmmu slow path
(TLB fills, MMU walks, load/store helpers; not MMIO, which stays):

| Workload | inline TLB check | slow path (TLB fill, MMU, helpers) | upper bound |
| --- | --- | --- | --- |
| boot | 3.0-8.1% | 2.1% | 5-10% |
| coremark | 21.4% | 0.6% | 22% |
| gcc | 12.1-13.4% | 3.5% | 16-17% |
| mp3 | 6.0% | 0.5% | 6.5% |
| drawers | 9.1-10.0% | 5.7% | 15-16% |
| odyssey | 3.6-6.0% | 3.4% | 7-9% |

The bound assumes every check disappears and fills become free; a
host-MMU scheme keeps the faults for MMIO, unaligned and page-crossing
accesses and pays for page protection changes (code pages for SMC,
display pages for dirty tracking), so expect a part of it. A guest load
or store is 23-48% of all executed instructions (gcc 35%, mp3 48%).

Platform notes:

- **Windows**: no SIGSEGV; faults arrive through a vectored exception
  handler (`AddVectoredExceptionHandler`), which sees the faulting host PC
  and registers like a signal handler and can resume at a changed PC. The
  reservation is `VirtualAlloc(MEM_RESERVE)` with `PAGE_NOACCESS` and
  commits/protections per page; mapping the same RAM block at a second
  address needs a section object (`CreateFileMapping` + `MapViewOfFile3`
  with placeholders, Windows 10 1803+).
- **Apple Silicon**: 16 KB host pages vs 4 KB guest pages. A guest page
  can only be mapped directly when all four guest pages of a host page
  have the same protection and map contiguously; mixed host pages (MMIO
  next to RAM, a code page next to a data page, guest page-table changes
  inside 16 KB) must fall back to the slow path for the whole 16 KB. On
  AmigaOS (single address space, RAM mapped mostly 1:1 in large blocks)
  most RAM qualifies; the fallback must be per host page. JIT on macOS also
  needs `MAP_JIT` and the per-thread write/execute switch (QEMU already
  handles that for its code buffer).

### Step 2 built (branch fastmem, on by default)

On by default on Linux x86-64 hosts for 32-bit guests since 2026-12-06 (the
user's decision after the results below); `CELERITAS_FASTMEM=0` turns it
off, `=check` checks it. By default it stays off with guest RAM from `-mem-path` or the user's own memory backend. gdb users:
`handle SIGSEGV nostop noprint` (the arena's faults are normal) or `=0`.
(accel/tcg/fastmem.c, docs/reference.md):

- **Arena:** a 4 GB host range per CPU and MMU index (reserved, no
  memory). Guest RAM and the other RAM blocks are memfd-backed then, so a
  RAM page can be mapped a second time, at the guest's virtual address in
  the arena, with the rights its soft-TLB entry gives (read; write only for
  plain writable RAM: a page with translated code stays read-only).
- **Generated code:** a load or store of 1-8 bytes without an alignment
  requirement is `movl addr,%esi; mov fm_base[idx](env),%rdi;` and the
  access through `(%rdi,%rsi)`, instead of the 9-instruction TLB check and
  the addend load. Aligned accesses (`lwarx`, ...), 128-bit accesses and
  the atomic helpers keep the soft TLB.
- **Faults:** a block's direct accesses are listed after its code (start,
  end, slow path). The SIGSEGV handler maps the page when its TLB entry
  allows the access and retries; otherwise it continues at the access's own
  slow path (TLB fill, which maps the page; MMIO; guest exceptions), with
  the address taken from the copy in %esi. A site whose faults keep
  hitting device memory becomes a jump to its slow path after 16 faults.
  Faults on unmapped RAM or on read-only code pages never count. When the
  page is not in the soft TLB at all, the handler first looks it up with
  `probe_access_full` (non-faulting: no guest exception, a RAM fill maps
  it in the arena), so a device page is recognised even when its TLB entry
  is gone again by the next access (the first build did not, and drawers,
  which polls I/O ports at 0xfe000000, was 2.4 times slower). Any other
  reason a site keeps taking the slow path counts too, and the site is
  patched after 64 such faults: on the host guest's standard setup
  (virtio-gpu with blob resources) the GPU's host memory window is RAM
  without a file descriptor, which the arena cannot map, and the build
  without this took 127 million slow faults in drawers (99 s instead of
  9 s; boot 121 s instead of 9 s). With it: 66 thousand slow faults in a
  boot plus drawers (1,107 sites patched; repeat faults are at most 64 per
  site by design), boot 10.3 s, drawers 10.2 s. The first VM runs had not
  shown it: they kept the sm501 as Workbench card next to the virtio-gpu, so
  the GPU window was hardly touched (207 thousand slow faults). With the
  virtio-gpu as the only card, as on the host (Vividus on Workbench, blob
  active), the VM shows the same pattern: 53 thousand slow faults and 847
  patched sites in a boot plus drawers.
- **What empties it:** a TLB flush of an index (all of it), of a page or a
  range; the pages a guest `tlbie` names (recorded per batch, up to 16;
  more empties all indexes); a page getting translated code (read-only).
  The soft TLB keeps its class flushes (see below why the arena does not).

Why not follow the class flushes: AmigaOS 4 issues 1,000-8,000 tlbie
batches a second in these workloads (gcc 6,300/s, drawers 8,300/s,
Odyssey 5,000/s, CoreMark 1,150/s) and the soft TLB refills 36,000-57,000
entries a second after them. The pages named are the same few over and
over (runs of 4-16 pages, each flushed 250-2,500 times in a run, most
likely task-private memory on task switches). Unmapping a whole class
(1/64 of all mapped pages) per batch would be hundreds of thousands of
syscalls a second.

**Check mode** (`CELERITAS_FASTMEM=check`): before every direct access a
helper walks the guest's page tables (BATs and hash table, no exception,
no changed-bit update) and compares physical page and rights with what the
arena maps; a mismatch is reported with the guest PC and the page unmapped.
Run over a boot, the benchmark set (one round, until the harness's 30
minute limit: the check makes everything 50-100 times slower), CoreMark,
the Lua build, MP3 and the drawers script running at the same time plus an
Odyssey page load, and the program suite on the full AmigaOS 4.1 system
(network, SFTP/FTP/WebDAV handlers, all transfers CRC-checked and
correct): 23 billion accesses checked, **0 mismatches**. Again with the
host's graphics setup (virtio-gpu blob as the only card, Vividus on
Workbench) and 5a0e84d: the benchmark set for one hour (CoreMark, gcc),
the programs running at once, and boot plus drawers on their own: 27.5
billion accesses checked, 0 mismatches, 500-1,070 sites patched per boot
and running their inline soft-TLB check. AmigaOS 4 names
every page whose translation it changes in a `tlbie` (or flushes more),
in all of these.

**Results, host guest** (the user's standard setup: virtio-gpu blob 256 MB,
Vividus 1920x1080x32 composited; cpubench, main d4d0c77 against fastmem
5a0e84d, 2 rounds each, 2026-12-06; seconds unless noted):

| Workload | main | fastmem | change |
| --- | --- | --- | --- |
| boot | 9.01 | 8.91 | +1% |
| CoreMark (iter/s) | 5753 | 7616 | +32% |
| gcc (Lua build) | 56.60 | 50.56 | +11% |
| gcc, again | 53.57 | 47.21 | +12% |
| MP3 | 17.98 | 17.00 | +5.5% |
| drawers | 9.18 | 8.68 | +5.5% |
| drawers, again | 9.05 | 8.32 | +8% |
| Odyssey | 19.77 | 18.54 | +6% |
| Odyssey, again | 18.58 | 17.88 | +4% |
| kit lua-build | 52.77 | 45.72 | +13% |

The build before 5a0e84d (patched sites jumped straight to the helper
call, 3 rounds) had boot 14% and drawers 10% slower than main: a patched
site's RAM and GPU-window accesses then always paid the call. A patched
site now jumps to its own inline soft-TLB check instead (on a hit the
TLB's addend replaces the arena base and the same access instruction
runs; on a miss the helper), so it costs what main costs.

**Results, VM** (the same setup in the Linux VM: virtio-gpu-gl blob 256 MB as
the only card, Vividus 1920x1080x32; main d4d0c77 against fastmem 5a0e84d,
3 rounds, mean ± standard deviation, 2026-12-06; a difference within the
spread counts as equal):

| Workload | main | fastmem | change |
| --- | --- | --- | --- |
| boot | 8.87 ±0.16 | 8.84 ±0.24 | equal |
| CoreMark (iter/s) | 5761 ±44 | 7689 ±35 | +33.5% |
| gcc (Lua build) | 63.31 ±3.34 | 55.41 ±0.06 | +14% |
| gcc, again | 59.23 ±2.74 | 51.80 ±0.42 | +14% |
| MP3 | 18.08 ±0.23 | 17.09 ±0.27 | +5.8% |
| drawers | 13.30 ±0.31 | 13.05 ±0.10 | equal (+1.9%) |
| drawers, again | 12.82 ±0.21 | 12.84 ±0.28 | equal |
| Odyssey | 18.46 ±0.37 | 17.88 ±0.41 | +3.2% |
| Odyssey, again | 17.72 ±0.52 | 16.84 ±0.86 | +5.2% |
| kit lua-build | 55.79 ±1.12 | 51.76 ±2.33 | +7.8% |
| kit MP3 | 17.82 ±0.09 | 17.01 ±0.15 | +4.8% |
| kit drawers | 12.50 ±0.08 | 12.74 ±0.25 | equal (-1.9%) |

The earlier VM A/B (boot -5.6%, Odyssey -3..6%) ran an older build on the
sm501 setup: no patching of sites that keep faulting on RAM the arena cannot
map, so those accesses took a fault plus the slow path every time. Since
5a0e84d such a site gets its inline soft-TLB check, and with the host's
setup both are equal or faster.

**Windows x86-64** (on by default, as on Linux): guest RAM is a
pagefile-backed section (`CreateFileMapping`, in `qemu_anon_ram_alloc`);
the arena a placeholder reservation (`VirtualAlloc2` with
`MEM_RESERVE_PLACEHOLDER`); a page is split off once into a placeholder of
its own (a 4 KB placeholder cannot be split again; a bitmap remembers it)
and mapped with `MapViewOfFile3(..., MEM_REPLACE_PLACEHOLDER)`, given back
with `UnmapViewOfFile2(..., MEM_PRESERVE_PLACEHOLDER)` (Windows 10 1803 or
later, looked up at run time). A view mapped read-only cannot be raised to
read-write later (`VirtualProtect` fails with error 87), so views are
mapped read-write and lowered. Faults through a vectored exception handler
(`ExceptionInformation[0]` = write, `[1]` = address; continue by setting
`ContextRecord->Rip`). The backend part is the same x86-64 code.

macOS (not built; a known limitation for now: `CELERITAS_FASTMEM` is
ignored there and the soft TLB is used; what a port needs):

- **macOS arm64:** 16 KB host pages. An arena page holds four guest pages,
  so it can be mapped only when all four translate to one 16 KB-aligned
  RAM chunk with the same rights; otherwise it stays unmapped and those
  accesses take the slow path. RAM from `mach_vm_allocate` remapped with
  `mach_vm_remap` (or a shm object); faults as SIGBUS/SIGSEGV with the PC
  in `uc_mcontext->__ss.__pc`; the AArch64 backend needs the same
  arena-base load and access plus the site table. The site patch writes a
  `b` to the slow path (with the JIT write-protect switch).

**Several CPUs (SMP).** AmigaOS 4 is getting SMP, so fastmem must not
assume one CPU. There is no SMP guest yet; this is a code review, not a
test (2026-12-06):

- **Per CPU:** the arenas and the reverse map are per CPU (a block's site
  counters are shared and counted atomically); the table has as many slots as the machine's maximum CPU count (it was a
  fixed 4). Address space only: 4 GB + 1 MB per MMU index (22) and CPU,
  about 88 GB per CPU of the 128 TB a Linux process has.
- **Flushes reach every CPU:** the arena is emptied where the soft TLB is,
  in the same calls (`tlb_flush_*`, `tlb_flush_page*`, ranges), so QEMU's
  `*_all_cpus_synced` paths flush every CPU's arena on its own thread, as
  they do its TLB. The per-page tlbie shortcut (and the soft TLB's class
  flush) only run with one CPU; with more, `check_tlb_flush` falls back to
  the full flush, which empties every CPU's arenas. Correct, but slow:
  open below.
- **Code pages:** `tlb_reset_dirty` runs for every CPU, so a page that gets
  translated code turns read-only in every CPU's arena (under the fastmem
  lock).
- **Fault handler:** a fault arrives on the thread that took it; the arena
  it hit names the CPU, so the handler needs no thread-local state. It
  takes the fastmem lock only to map a page; generated code never runs with
  the lock held.
- **Site patching** (fixed now): the 5 patched bytes lie inside one aligned
  8-byte word (the backend pads with up to 4 bytes of nops) and are written
  with one atomic 8-byte store, so another vCPU running the block sees the
  old or the new instruction, never a mix (the same guarantee goto_tb
  patching relies on). The site's fault counter is an atomic add, so a site
  is patched exactly once.

SMP: open.

- **Lock:** one fastmem lock for all CPUs; fills of different CPUs contend.
  The reverse map is per CPU, so per-CPU locks are possible (the code-page
  marking from another thread would then take the target CPU's lock).
- **tlbie on SMP:** a global tlbie becomes full flushes of every CPU (the
  soft TLB's class flush has the same one-CPU limit). A broadcast of the
  recorded pages to every CPU (`async_run_on_cpu` + the synced barrier)
  would keep the arenas.
- **Statistics** counters are plain (approximate with several CPUs).
- **CPU hotplug** after start: no slot beyond the maximum (an error).
- **Other machines:** OS4 SMP will probably come first on the X5000 (e5500,
  a 64-bit core) and the A1222 (P1022, e500v2), not on our AmigaOne. Fastmem
  covers 32-bit guest addresses only (`addr_type == TCG_TYPE_I32` in the
  backend), so a 64-bit target model gets the soft TLB unless the arena
  scheme grows (e.g. an arena per 4 GB window or a 32-bit effective-address
  mode check), and the e500 MMU (software-loaded TLB, no hash table) needs
  its own page walk for check mode and its own tlbie recording.

## Step 3: condition register and XER

Dynamic counts (share of executed guest instructions) and the run-time CR
analysis:

| Workload | compares | cmp directly followed by bc on the same field | of those, CR field dead afterwards | record forms (Rc=1) | rc followed by bc on CR0 / dead | cond. branches | mfcr | mtcrf | CA producers | OE forms |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| boot | 14.5% | 66% | 91.2% | 1.0% | 76% / 99.1% | 15.7% | 0.06% | 0.01% | 1.9% | 55 in total |
| coremark | 12.3% | 84% | 99.3% | 4.2% | 46% / 100% | 14.7% | 0.01% | 0.03% | 1.3% | 0 |
| gcc | 11.2% | 76% | 96.6% | 2.1% | 78% / 95.6% | 13.5% | 0.13% | 0.18% | 0.6% | 0 |
| mp3 | 4.8% | 49% | 99.4% | 0.4% | 28% / 99.2% | 5.2% | 0.00% | 0.00% | 0.7% | 0 |
| drawers | 8.7% | 76% | 98.6% | 1.4% | 73% / 96.1% | 9.8% | 0.24% | 0.06% | 0.3% | 88k |
| odyssey | 7.5% | 65% | 97.0% | 1.1% | 66% / 98.8% | 8.7% | 0.07% | 0.06% | 0.5% | 0 |

When the field is read again after a pair, the reader is the next
conditional branch (44-96%) or an `mfcr` (4-55%, gcc and drawers: function
prologues saving CR). So 50-83% of all compares are "compare, branch on
it, never look at the CR field again".

Host code today (average over all translations): a compare is 13-14 host
instructions (the setcond chain for LT/GT/EQ, `or` with XER[SO] loaded
from env, store of the field), a record form adds ~12 host instructions to
the plain operation (`andi.` 14.9 vs ~3), a conditional branch 26-28
(most of it is the TB exit: the CR test is ~3), `mfcr` 23.

Time shares (perf, % of vCPU time):

| Workload | compares | cond. branches | record-form CR0 part | CA part | CR stores to env | XER[SO] loads | all CR/XER work | gain if fused (estimate) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| boot | 3.2% | 1.1% | 0.1% | 0.1% | 0.2% | 0.4% | 4.5-12% | 2-5% |
| coremark | 18.5% | 6.5% | ~1.7% | 0.4% | 0.9% | 2.9% | 25% | ~14% |
| gcc | 7.3% | 4.4% | ~0.9% | 0.2% | 0.6% | 0.9% | 12-14% | ~6% |
| mp3 | 0.9% | 0.6% | 0.1% | 0.1% | 0.1% | 0.1% | 1.7% | <1% |
| drawers | 5.4% | 2.2% | ~0.8% | 0.0% | 0.4% | 0.6% | 8-9% | ~5% |
| odyssey | 1.5% | 0.8% | ~0.2% | 0.1% | 0.1% | 0.2% | 2.6-4.4% | 1-2% |

"Gain if fused": compare + branch kept in host flags (host `cmp` + `jcc`,
~3 instructions instead of ~13 + 3) for the fusable share (pair and
dead field), record forms likewise; the CR field still has to be
materialised for the readers that remain (lazily, when it is read or at
the TB exit). The compares are in the "all CR/XER work" column with their
whole host code; the CR stores to env (including the syncs before every
guest load/store, which TCG does because a load may fault) and the SO
loads are part of the compare/branch shares and listed separately.

- **CR syncs before loads/stores are cheap**: all stores of CR fields to
  env together are 0.1-0.9% of the time.
- **XER[SO] costs more than it is used**: every compare loads env->so and
  ORs it into the field (0.9-2.9% in coremark/gcc), but instructions that
  can set SO (OE=1 forms, `mtxer`) are almost never executed (0 in four of
  six workloads, 88k in drawers). Tracking "SO is known zero" (cleared by
  the OE forms and mtxer that set it) would drop the load and the OR.
- **CA**: producers 0.3-1.9% of instructions; the CA part of their host
  code is 0.0-0.4% of the time. Not worth a step of its own.

### Step 3 built (branch cr-fuse)

Two exact changes, each with a switch (docs/reference.md):

- **Compare and branch fused** (`CELERITAS_CR_FUSE`): a compare or record
  form directly followed by a conditional branch on a bit of its CR field
  (`bc`, `bclr`, `bcctr` without CTR decrement, not the SO bit) is one
  host comparison and jump; the branch then writes the CR field on each
  path from what the outcome says (one bit is known, the other two need one
  more comparison on one path), so the field in env is what the compare
  would have written. The compare's ~13 host instructions are gone; the
  branch adds a constant store on one path and a `cmov` on the other.
  When the branch does not follow in the same block (block end, single
  step, page end) the compare computes the field as before.
- **XER[SO] known per block** (`CELERITAS_SO_FLAG`): SO is part of the
  block key (cs_base), so every compare and record form ORs a constant
  instead of loading XER; instructions that can change SO end their block.

Checks: `amigaos/tests/crtest` (5.4 million compare/record-form + branch
cases on all fields, both paths, SO clear and set, `bclr`/`bcctr`, SO
changed inside a block) gives the same hashes on standard QEMU 11.0.1 and
on cr-fuse with the switches on, off, and with one instruction per block
(`-accel tcg,one-insn-per-tb=on`, which splits every pair); the program
suite on the full AmigaOS 4.1 system (wget HTTP/HTTPS, FTP, SFTP, FTP and
WebDAV handlers, MCPd; transfers checked by CRC) passes as on main.

Results (3 alternating rounds, cold and warm runs, the testers' kit;
`off` is the same binary with both switches off):

| Workload | host: main | host: cr-fuse | host: off | VM: main | VM: cr-fuse | VM: off |
| --- | --- | --- | --- | --- | --- | --- |
| coremark (iter/s) | 5595 | 5992 (+7.1%) | 5646 | 5524 | 5703 (+3.2%) | 5545 |
| gcc (s) | 56.39 | 54.46 (+3.5%) | 56.61 | 60.63 | 58.70 (+3.3%) | 59.87 |
| gcc, 2nd run (s) | 52.67 | 52.05 (+1.2%) | 52.57 | 57.96 | 54.87 (+5.6%) | 56.12 |
| mp3 (s) | 17.58 | 17.20 (+2.2%) | 17.30 | 17.96 | 17.68 (+1.6%) | 17.73 |
| drawers (s) | 9.39 | 9.11 (+3.0%) | 9.07 | 7.42 | 7.03 (+5.6%) | 7.10 |
| drawers, 2nd run (s) | 9.17 | 8.75 (+4.8%) | 8.85 | 7.27 | 7.30 (-0.4%) | 6.94 |
| kit-gcc (s) | 52.42 | 50.80 (+3.2%) | 53.27 | 55.81 | 54.14 (+3.1%) | 55.52 |
| kit-mp3 (s) | 17.12 | 17.07 (+0.3%) | 17.76 | 17.93 | 17.43 (+2.8%) | 17.59 |
| kit-drawers (s) | 8.95 | 8.47 (+5.7%) | 9.02 | 6.81 | 6.96 (-2.2%) | 7.00 |
| boot (s) | 9.16 | 9.09 | 9.29 | 12.12 | 12.19 | 12.12 |

(VM main: 2 boots; its first boot ran while another session's guest used
the VM and is left out. Odyssey is not in the table: on the host single
runs ranged from 11.4 to 22 s in every variant, in the VM all three were
within 1-5% of each other, inside that spread.)

The gain is CoreMark +3..7%, gcc +3..6%, drawers and the kit scripts up
to +6%, MP3 +1..2%: about half of the estimate above. The VM numbers move
by ±3% between boots of the same binary (the switched-off build is within
that of main).

## Point 5: register spills vs memory checks in generated code

Share of the samples in mapped generated code by host instruction kind:

| Workload | TLB check | guest GPR stores to env | guest GPR loads from env | LR/CTR | CR | XER | other env (FPRs ...) | guest memory access | rest (the operations) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| boot | 16.9% | 8.5% | 6.3% | 1.4% | 1.2% | 2.4% | 1.4% | 1.4% | 59.8% |
| coremark | 22.6% | 12.8% | 8.4% | 0.4% | 1.1% | 3.2% | 1.5% | 1.7% | 48.3% |
| gcc | 18.0% | 12.2% | 2.8% | 0.5% | 1.0% | 1.3% | 1.2% | 2.1% | 60.7% |
| mp3 | 16.0% | 2.1% | 3.1% | 0.1% | 0.2% | 0.2% | 10.7% | 0.8% | 66.7% |
| drawers | 14.1% | 9.0% | 2.9% | 7.3% | 0.8% | 1.0% | 1.4% | 1.9% | 61.3% |
| odyssey | 12.9% | 7.2% | 1.9% | 9.1% | 0.4% | 0.6% | 2.4% | 1.3% | 64.0% |

Memory checks and register traffic are of the same size: the TLB check
13-23%, guest registers moved between host registers and env 9-21% (GPRs;
FPRs in mp3 another 11%). This register share is the input for step 5
(keeping guest registers in host registers across instructions and blocks).

The hottest blocks show the same picture: in gcc and coremark a typical
5-9 instruction block spends 18-31% in TLB checks and 20-38% in register
stores. In drawers and Odyssey one block stands out: a single `bdnz` that
branches to itself (guest 0x7f98004c) takes 18% of drawers and 10% of
Odyssey.

That loop is the benchmark's own idle meter, not guest work (found
2026-12-06 from an `-d in_asm` dump of the region): `li r9,500; mtctr r9;
bdnz .`, then a call to the clock and `addi r30,r30,2000` is `benchtime`'s
spinner (`for (k = 0; k < 2000; k++) count++;` unrolled by four), the
priority -100 process that only runs when nothing else wants the CPU and
tells benchtime when the machine has gone quiet. It costs the measured
workloads no wall time (it is preempted as soon as anything else is
ready, and the time benchtime reports ends where the quiet began), and
there is nothing to skip. Its share is the guest's idle time inside the
profiled runs (mostly benchtime's own 2-second quiet check after each
drawer and the page load); the percentages of drawers and Odyssey in the
tables above are therefore of a total that includes 18% resp. 10% idle,
and their shares of the busy time are about 1.2 resp. 1.1 times higher.

## Stores to pages with translated code (the `tcg-notdirty-writes` patches)

Stefan Reinauer's branch `tcg-notdirty-writes` (github.com/reinauer/qemu)
speeds up QEMU's path for a store into a page that holds translated code
(`notdirty_write`: dirty-bitmap queries, the page lock, the TB lookup and
invalidation). Its upper bound here is the share of vCPU time in that
path: `notdirty_write`, `tb_invalidate_phys_*`, `page_collection_*`,
`page_trylock_add`, `physical_memory_*dirty*`, `physical_memory_is_clean`,
`bitmap_set_atomic` (perf, the G3 profiles above and the G4 profiles of
step 6):

| Workload | share of vCPU time |
| --- | --- |
| boot | 0.03% |
| gcc | 0.06% (G4: 0.08%) |
| mp3 | 0.00% |
| drawers | 0.20% (G4: 0.22%) |
| odyssey | 0.03% (G4: 0.08%) |

Stores into code pages are rare in these workloads: the soft TLB marks a
page for watching (`tlb_reset_dirty`, when code is first translated in it)
17 times in the CoreMark run, 2,588 times in gcc (77 s), 60 in drawers,
6,788 in Odyssey (26 s), 56 in MP3; each costs one trip through the slow
path for the next store to that page. At most 0.22% of the time, so the
patches are not taken (nothing to gain above 1%).

For fastmem the same numbers bound the cost of mixed code/data pages: a
watched page is read-only in the arena, so its next store faults once
(about 3-5 µs: signal, slow path, then the page is writable again until
code is translated in it again). That is at most 270 faults a second
(Odyssey), about 0.1% of the time, and these faults do not count towards
turning a site into a permanent slow path (only faults on device memory
do).

## Point 3: Odyssey's translation time

During the Odyssey page load: 273,201 fresh translations (1.69 million
guest instructions), 1,862 retranslations of unchanged code, 109
retranslations of changed code; 1,150 TB invalidations, no TB flushes.
So the translation time is a large amount of cold code (Odyssey's own
binary and libraries run once), not a JavaScript JIT or self-modifying
code: changed code is 0.04% of the translations. gcc, for comparison,
translates 212,197 blocks fresh and 246 again. Faster translation (or a
persistent translation cache) is the lever for Odyssey and the first run
of gcc, not SMC handling.

## Step 6: G4 and AltiVec

**Does AmigaOS 4 run as a G4?** Yes, on the amigaone machine with
`-cpu 7457` (QEMU's default for amigaone; alias `apollo7`), `-cpu 7447`
and `-cpu 7450`: it boots and exec reports the CPU and the vector unit
(GetCPUInfo: "Motorola MPC 7447/7457 Apollo" resp. "MPC 7441/7451 Vger",
GCIT_VectorUnit = AltiVec; Version: Kickstart 54.57, Workbench 53.21).
`-cpu 7400` and `-cpu 7448` also boot, but exec does not know their PVRs
("Unknown", no vector unit), so AltiVec stays unused there. The standard
setups use `-cpu g3` (PowerPC 750CXe).

**Celeritas and Vividus parts on a G4:** in the VM (Celeritas build,
`-cpu 7457`) celfs, the dos.library fast paths and celaccel load as on the
G3 and all workloads finish (rc 0). On the host guest (stock QEMU,
`-cpu 7457`, the standard Vividus setup) vividusprobe reports everything
active (3D, blob, interrupts, compositor, 0 host errors) and Seascape runs
at the same speed as on the G3 (two runs each: 220-244 fps G4, 217-246 fps
G3). One of three G4 benchmark boots in the VM hung inside a workload
script (no answer for 30 minutes; the harness dropped that boot); none of
about 45 G3 boots in the VM did that today (one G3 boot on the host hung the
same way), so this is not shown to be G4-specific.

**Who uses AltiVec?** In the benchmark set, nobody: the plugin counts
0.00% AltiVec instructions in boot, CoreMark, gcc, MP3 and drawers and
0.02% in Odyssey (G4 guest, all AltiVec opcodes and vector loads/stores
counted). The mpg123 on the test disk (a 2010 build) has only its generic
decoder (`--list-cpu`: generic); `--cpu altivec` falls back to it (25.0 s
vs 25.1 s). So with today's software AltiVec work is a fraction of a
percent of the time, and fast host versions of the AltiVec helpers would
gain nothing measurable on these workloads. AltiVec-enabled builds of
players/decoders (newer mpg123 with its AltiVec synth, ffmpeg-based
players) would have to be installed and measured before this step can
pay.

**AltiVec builds of the same software:** none found for MP3 (checked
2026-12-05): Aminet's `mpg123.library` 52.3 (libmpg123 1.19.0 for
ppc-amigaos) carries libmpg123's decoder name table, AltiVec included, but
its code contains no AltiVec instruction (no `lvx`, `vmaddfp`, `vperm`), so
it was built without the AltiVec synth; AmigaAMP's OS4 decoding engine 2.24
has none either. The one AltiVec user known in the guest software is AmiSSL
(AES with `vperm`, vpaes): on the full test system HTTPS took 3.8 s on a G4
against 3.1 s on a G3 after `vperm` was sped up (16.8 s before), so even
there the G4 path is slower than the scalar G3 path. Step 6 stays parked.

**G3 vs G4 speed (VM, Celeritas main, G3 3 boots, G4 2 valid boots):**

| Workload | G3 (750CXe) | G4 (7457) |
| --- | --- | --- |
| boot (s) | 12.27 | 12.43 (-1.3%) |
| coremark (iter/s) | 5338 | 5364 (+0.5%) |
| gcc (s) | 64.13 | 63.83 (+0.5%) |
| mp3 (s) | 18.54 | 18.16 (+2.1%) |
| drawers (s) | 7.78 | 8.83 (-12%) |
| odyssey (s) | 17.63 | 17.98 (-2.0%) |

No gain from the G4 itself; drawers is slower. One cause is visible in
the translation counts: MSR[VR] is part of QEMU's TB flags (`HFLAGS_VR`),
and AmigaOS switches it per task, so the same code is translated once per
value (boot: 54k retranslations of unchanged code on the G4 vs 32k on the
G3; drawers 1,668 vs 759) and looked up under two keys.

**Where AltiVec time would go in QEMU** (target/ppc): integer vector
operations (add/sub/logic/shifts/compares/splats) are TCG gvec operations
and become host SSE/AVX2 or NEON code directly; vector float operations
(`vaddfp`, `vmaddfp`, `vrefp`, `vrsqrtefp`, conversions) are helpers that
loop over four elements with softfloat and `vec_status` (non-Java mode
flushing); `vperm` and `vsldoi` are C helpers. `vrefp`/`vrsqrtefp` are
exact `float32_div`/`float32_sqrt` in QEMU, not estimate tables, so a host
version must give the same IEEE results under the same flush rules. With
no AltiVec in the workloads, the measured upper bound of host SIMD
versions is ~0% today (AltiVec helpers 0.00-0.01% of vCPU time in the G4
profiles of drawers, Odyssey and MP3).

### Step 6 with our own AltiVec code (`bench/altivec`)

Since no installed program uses AltiVec, `avbench` (in
`bench/altivec`) supplies it: 25 kernels, each in scalar C and with
AltiVec intrinsics on the same input (memory copy/fill/unaligned
load/store, strlen, saturating integer arithmetic, pack/unpack,
compare/select, rotates/shifts, vperm byte swap, a Q15 FIR over vsldoi
windows, vector float arithmetic, estimates, conversions and compares,
alpha blending, pixel-format conversion, float FIR and biquad filters, an
8x8 integer IDCT, matrix work and an MP3-style polyphase synthesis), plus
an exactness mode that runs every G4 AltiVec instruction over edge cases
(207 hashes). Measured 2026-12-05 in the VM, `-cpu 7457_v1.2`, best of 3:

- **Exactness:** all 207 hashes, and every result hash of the benchmark,
  are identical on standard QEMU 11.0.1 and Celeritas main.
- **Total time of the AltiVec kernels:** standard QEMU 3.54 s, Celeritas
  main 3.08 s; the scalar versions 13.09 s vs 9.71 s (main's FPU
  hardfloat). On main the vector-float kernels are now slower than their
  scalar versions (saxpy 0.81x, gamma 0.62x): every vector float operation
  is a helper call looping over four softfloat operations, while scalar
  floating point runs on the host FPU.

Where the time of each AltiVec kernel goes on Celeritas main (`perf` of
the guest's QEMU, all threads, one kernel per recording; "helpers" are
out-of-line vector helpers, including QEMU's generic gvec helpers and
vperm; the bound is the speed-up if helpers and softfloat cost nothing):

| Kernel | ms | generated code | vector helpers | softfloat | upper bound | hottest |
| --- | --- | --- | --- | --- | --- | --- |
| copy | 164 | 83% | 0% | 0% | 1.0x | generated code |
| copy-u | 44 | 41% | 28% | 0% | 1.4x | vperm 25% |
| store-u | 72 | 44% | 31% | 0% | 1.4x | vperm 30% |
| fill | 117 | 79% | 2% | 0% | 1.0x | generated code |
| strlen | 104 | 74% | 6% | 0% | 1.1x | generated code |
| adds-u8 | 157 | 83% | 1% | 0% | 1.0x | generated code |
| mix-s16 | 158 | 47% | 38% | 0% | 1.6x | vmhaddshs 37% |
| pack | 153 | 24% | 57% | 0% | 2.4x | vpkshus 30%, 16-bit shifts 10%, merges 15% |
| select | 157 | 58% | 25% | 0% | 1.3x | 16-bit arithmetic shift 24% |
| mixhash | 138 | 80% | 1% | 0% | 1.0x | generated code |
| bswap | 44 | 37% | 30% | 0% | 1.4x | vperm 28% |
| fir-s16 | 164 | 13% | 70% | 0% | 3.5x | vsldoi 44%, vmhraddshs 27% |
| saxpy | 174 | 12% | 9% | 64% | 3.8x | vmaxfp/vminfp 35% |
| recip | 148 | 10% | 14% | 56% | 3.3x | vmaddfp 47% |
| gamma | 126 | 8% | 2% | 72% | 4.0x | vlogefp 21%, vexptefp 38% |
| conv | 169 | 11% | 12% | 58% | 3.6x | vctsxs, vcfsx |
| fcmp | 169 | 20% | 26% | 35% | 2.7x | float compares |
| blend | 117 | 24% | 46% | 0% | 1.9x | vmuleub/vmuloub 32%, 16-bit shifts 14% |
| pixfmt | 147 | 56% | 28% | 0% | 1.4x | vpkpx 13%, merges, vpkuwum |
| fir-f | 154 | 13% | 28% | 36% | 3.0x | vmaddfp 47%, vsldoi 19% |
| biquad | 147 | 13% | 14% | 53% | 3.1x | vmaddfp/vnmsubfp |
| idct | 156 | 32% | 50% | 0% | 2.0x | vmhraddshs 44% |
| xform | 151 | 13% | 10% | 32% | 1.8x | vmaddfp 40%, softmmu slow path 14% |
| matmul | 151 | 26% | 11% | 38% | 2.0x | vmaddfp 48% |
| synth | 136 | 19% | 13% | 49% | 2.6x | vmaddfp 53% |

The rest is QEMU's other threads and the kernel (about 7%), TB lookup and
the softmmu slow path (2-4%, xform 14%: its two 64 KB buffers collide in
the soft TLB). So:

- **Vector float on the host** (vaddfp, vsubfp, vmaddfp, vnmsubfp,
  vrefp, vrsqrtefp, vmaxfp, vminfp, the float compares, vctsxs/vctuxs,
  vcfsx/vcfux, vrfi*): 33-72% of the float kernels, bound 1.8-4.0x;
  realistically less, the helper call stays. vexptefp/vlogefp are
  softfloat's own algorithms (no host equivalent with the same results):
  only gamma uses them.
- **Out-of-line integer helpers** (vsldoi, vmhaddshs/vmhraddshs,
  vmule*/vmulo*, packs, merges, the 16-bit variable shifts of QEMU's gvec
  fallback): 25-70% of the integer kernels, bound 1.3-3.5x. vsldoi can be
  inline TCG code on every host; the others become SSE versions behind a
  run-time check.
- **vperm** (already an SSSE3 helper): 25-30% of the unaligned and
  permute kernels, bound 1.4x; inline code needs a TCG shuffle operation.
- **MSR[VR] in the TB flags:** costs no AltiVec time but makes every G4
  translate shared code once per MSR[VR] value; bound = the measured G4 vs
  G3 gap (drawers 12%, boot 1.3%, Odyssey 2%).

For everyday software today the bound stays ~0% (no AltiVec users); for
AltiVec code like these kernels it is 1.0-4.0x per kernel, about 2x over
the whole set.

### Step 6 results (branch `altivec`)

What was built, each behind a switch in [reference.md](../reference.md):

- **Vector float on the host FPU** (`CELERITAS_VFLOAT`): vaddfp, vsubfp,
  vmaxfp, vminfp, vmaddfp, vnmsubfp, vrefp, vrsqrtefp, vrfi*, vcfsx/vcfux,
  vctsxs/vctuxs and the float compares as 128-bit SSE/NEON code (FMA where
  the host has it, checked at run time on x86-64). Any lane whose result
  could differ from softfloat (NaN operands, results that the NJ flush
  would touch, denormal inputs without NJ) sends the whole vector to the
  softfloat helper, so results, VSCR[SAT] and CR6 stay bit-exact.
  vexptefp/vlogefp stay softfloat.
- **Integer helpers in host SIMD** (`CELERITAS_VMX_INLINE`): vmhaddshs,
  vmhraddshs, vmladduhm, vmsumshm, the even/odd multiplies, merges, packs,
  vpkpx and the averages with SSE2 (baseline x86-64) or NEON; vsldoi as
  inline TCG code (funnel shifts) on every host.
- **MSR[VR] out of the TB flags** (`CELERITAS_VR_RUNTIME=1`, opt-in): the
  vector-unit enable bit checked once per translated block at run time.
  Measured, keeping it in the flags costs nothing on everyday programs
  (they never enable the unit, so nothing is translated twice), while the
  check slows tight vector loops (copy, fill) by about 20% on the Coffee
  Lake test machine. So the default stays as in standard QEMU.

**Exactness:** all 207 `avbench exact` hashes are identical to standard
QEMU 11.0.1 (`EXACT total 29092f426501cc2b`) in the VM and on the host
guest, with the default switches, in check mode (each host result compared
with softfloat, no mismatch), with all switches off and with
`CELERITAS_VR_RUNTIME=1`. Host tests (`tests/celeritas-vmx`): 300 million
edge-heavy random vectors each for the 24 float and 31 integer helpers, 0
differences.

**AltiVec kernels on the host guest** (`-cpu 7457_v1.2`, median of 3
boots, final default; main = main's QEMU code as of bc940ce, the branch
base, without cr-fuse):

| Kernel | stock ms | main ms | branch ms | branch vs main | branch vs stock |
| --- | --- | --- | --- | --- | --- |
| copy | 134 | 131 | 131 | 1.00x | 1.02x |
| copy-u | 137 | 38 | 39 | 1.00x | 3.53x |
| store-u | 141 | 62 | 61 | 1.01x | 2.30x |
| fill | 101 | 99 | 99 | 1.01x | 1.02x |
| strlen | 129 | 90 | 90 | 1.00x | 1.43x |
| adds-u8 | 134 | 133 | 131 | 1.01x | 1.02x |
| mix-s16 | 141 | 137 | 124 | 1.12x | 1.14x |
| pack | 132 | 134 | 62 | 2.15x | 2.13x |
| select | 136 | 136 | 135 | 1.01x | 1.01x |
| mixhash | 114 | 112 | 112 | 1.00x | 1.01x |
| bswap | 135 | 39 | 38 | 1.02x | 3.54x |
| fir-s16 | 133 | 131 | 47 | 2.79x | 2.84x |
| saxpy | 148 | 145 | 21 | 6.83x | 7.02x |
| recip | 144 | 143 | 42 | 3.30x | 3.39x |
| gamma | 112 | 113 | 110 | 1.02x | 1.01x |
| conv | 146 | 141 | 17 | 8.18x | 8.43x |
| fcmp | 144 | 142 | 60 | 2.37x | 2.42x |
| blend | 144 | 97 | 60 | 1.62x | 2.41x |
| pixfmt | 126 | 124 | 123 | 1.00x | 1.02x |
| fir-f | 143 | 140 | 31 | 4.46x | 4.58x |
| biquad | 148 | 143 | 40 | 3.56x | 3.71x |
| idct | 130 | 127 | 98 | 1.30x | 1.33x |
| xform | 146 | 142 | 74 | 1.90x | 1.96x |
| matmul | 146 | 140 | 57 | 2.45x | 2.54x |
| synth | 132 | 128 | 41 | 3.13x | 3.24x |
| **all kernels (s)** | 3.41 | 2.96 | 1.84 | 1.61x | 1.85x |
| scalar versions (s) | 12.56 | 9.44 | 9.03 | 1.04x | 1.39x |

The vector-float kernels reach or pass the upper bounds above (the bounds
assumed the helper call stays; the 128-bit host code also made the
remaining work cheaper). The integer kernels without host-SIMD helpers
(copy, fill, adds-u8, select, mixhash, pixfmt) are unchanged, as bounded;
vperm (copy-u, store-u, bswap) stays an SSSE3 helper.

**Everyday workloads on the host guest** (G3 and G4, 3 boots each; branch
G4 with the run-time MSR[VR] check, "default" = the final default from the
separate MSR[VR] A/B):

| Workload | stock G3 | main G3 | branch G3 | stock G4 | main G4 | branch G4 | default G4 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| boot (s) | 21.36 | 9.16 | 8.87 | 21.36 | 9.17 | 9.15 | 9.17 |
| coremark (iter/s) | 5116 | 5794 | 5884 | 5096 | 5620 | 5707 | - |
| gcc (s) | 81.93 | 52.59 | 53.04 | 82.90 | 54.23 | 54.77 | - |
| gcc2 (s) | 78.12 | 49.62 | 49.66 | 78.74 | 50.80 | 51.31 | - |
| mp3 (s) | 56.31 | 16.88 | 16.83 | 56.20 | 17.05 | 16.89 | - |
| drawers (s) | 31.94 | 8.71 | 8.59 | 31.70 | 8.84 | 8.72 | 8.57 |
| drawers2 (s) | 31.73 | 8.48 | 8.36 | 31.39 | 8.55 | 8.47 | 8.46 |
| odyssey (s) | 39.02 | 18.04 | 18.05 | 38.60 | 18.46 | 18.23 | 18.29 |
| odyssey2 (s) | 39.98 | 17.74 | 17.23 | 36.54 | 17.48 | 17.11 | 17.47 |

No workload is slower than main beyond the boot-to-boot spread (gcc
±0.4-1.0 s). Programs without AltiVec code run the same generated code as on
main, G3 or G4. The G4 vs G3 gap that the MSR[VR] bound above assumed did not show
on the host (drawers 8.84 vs 8.71 s).

**The same in the VM** (final default, 3 boots per variant, 2026-12-06;
the VM's boot-to-boot spread is larger, so only differences beyond it
count; one stock G3 boot hung at its first guest command and was dropped):

| Workload | stock G3 | main G3 | branch G3 | stock G4 | main G4 | branch G4 |
| --- | --- | --- | --- | --- | --- | --- |
| boot (s) | 24.00 | 11.99 | 12.03 | 24.36 | 12.25 | 12.36 |
| coremark (iter/s) | 4879 | 5544 ±169 | 5582 ±116 | 4923 | 5543 ±110 | 5467 ±290 |
| gcc (s) | 90.41 | 60.12 ±2.87 | 58.90 ±1.60 | 90.66 | 58.78 ±2.23 | 59.58 ±1.43 |
| gcc2 (s) | 85.05 | 55.98 | 56.30 | 85.89 | 55.16 | 55.93 |
| mp3 (s) | 57.52 | 17.64 | 17.91 | 57.14 | 17.51 | 17.75 |
| drawers (s) | 22.56 | 7.17 | 7.24 | 23.01 | 7.13 ±0.22 | 7.28 ±0.35 |
| drawers2 (s) | 22.28 | 6.99 | 6.95 | 22.33 | 6.87 | 7.11 |
| odyssey (s) | 40.31 | 16.80 | 16.99 | 41.45 | 16.76 | 17.08 |
| odyssey2 (s) | 38.34 | 15.96 | 15.84 | 31.90 | 15.99 | 16.15 |
| AltiVec kernels (s) | - | - | - | 3.47 | 3.08 | 1.93 |
| scalar versions (s) | - | - | - | 12.93 | 9.74 | 9.41 |

All everyday workloads are within 2% of main, inside the spread; copy and
fill are at main's speed again (0.14 and 0.10-0.11 s).

**Open (not built):**

- **vperm as inline code:** stays an SSSE3 helper; inline code needs a TCG
  shuffle operation. Bound about 1.4x on the unaligned and permute kernels
  (copy-u, store-u, bswap: vperm 25-30%).
- **vexptefp/vlogefp on the host:** they stay softfloat's own algorithms,
  since a host version must give the same results; only gamma uses them
  (60% of its time).

## Failed: single-operand test for fadds/fsubs (removed 2026-12-12)

The inline hardfloat path sends a double result that lies halfway between
two singles to a 15-op exact-sum test (fadds, fsubs) or to the helper
(fmuls, fdivs). With two single operands double rounding is harmless
(53 >= 2*24+2), so a cheaper test on the operands' low 29 bits was tried
(commits 48fdea3 and df053f6, reverted). It was exact in every check, but
its speed was mixed. A/B on the same binary in a quiet window, default
against `CELERITAS_HF_SINGLEOPS=0`, medians of 2-3 rounds:

| Workload | off | on | change |
| --- | --- | --- | --- |
| boot (s) | 8.80 | 8.92 | -2.0% |
| coremark (iter/s) | 7352 | 7469 | +1.6% |
| gcc (s) | 54.09 | 54.63 | -1.0% |
| gcc2 (s) | 50.51 | 50.69 | -0.4% |
| mp3 (s) | 6.53 | 6.31 | +3.4% |
| drawers (s) | 12.73 | 13.11 | -3.0% |
| drawers2 (s) | 12.35 | 12.54 | -1.5% |
| odyssey (s) | 16.96 | 17.15 | -1.1% |
| odyssey2 (s) | 16.77 | 18.16 | -6 to -8% |

MP3 gained, the general workloads lost, so it was removed. Applying the
test to fmuls and fdivs as well was slower still (MP3 6.78 s against 6.65 s
for sums only). Do not retry this without first explaining the losses in
workloads that do little single-precision arithmetic.
