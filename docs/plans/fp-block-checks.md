# Block-level FP checking: study (phase 1)

Question: can the per-instruction checks around the inline host FP ops
(`CELERITAS_HF_INLINE`, `CELERITAS_HF_LAZY`, `CELERITAS_HF_TBCHECK`) be done
once per block or region instead, and what would that gain on the MP3 decode
benchmark (mpg123, `tools/cpubench`)?

Short answer: the checks cost about 1.9 s of MP3's 7.0 s. No exact
block-level scheme removes them cheaply, because every check is a property of
one result that can escape before the block ends. The one block-level design
that can be exact (group checks with shadow FPRs, D below) is very large work
for an uncertain part of that 1.9 s. The rest of the gain has to come from
making the per-instruction checks cheaper.

## 1. What the checks are (main, d296140)

`gen_hf_inline()` (target/ppc/translate/fp-impl.c.inc) emits, per inline
fadd/fsub/fmul/fdiv/fma (double and single):

| part | host insns (x86-64, MP3 average) |
|---|---|
| entry test: `hf_lz_ok()` once per TB into a temp, then reload + test + branch per op | 4.6 |
| FPR loads from env | 2.1 |
| gpr/xmm moves (`vmovq` ping-pong of the i64-typed values) | 5.1 |
| host FP op | 1.0 |
| `frsp` pair (`vcvtsd2ss` + `vcvtss2sd`) for singles | 1.5 |
| result checks: exponent range, single halfway, exact-sum test for fadds/fsubs, zero sum | 18.1 |
| FPR store | 1.0 |
| lazy-record stores (`hf_lz_op`, `hf_lz_in[0..2]`, `hf_lz_res`) | 4.1 |
| slow path (helper call setup, out of line) | 6.5 |

Two checks remain per op:

- **range**: the result is normal, not in the smallest binade, and finite
  (doubles), or 2^-125 <= |r| < 2^127 (singles). Exact sums of zero pass.
- **halfway** (singles only): the double result is exactly halfway between two
  singles, where rounding to double and then to single can differ from one
  rounding. For fadds/fsubs a branchless test lets the case through when the
  sum is provably exact (24-bit operands whose exponents differ by at most
  28). That test is 15 instructions.

## 2. Measurements

The VM (`vmboot-vgpu.sh`-style boot, own overlays). MP3 is `cpubench mp3`,
times in seconds.

### Profile (perf 1999 Hz, `-perfmap`, in_asm/out_asm of mpg123's code)

Shares of vCPU samples (MP3 takes 8.6 s under perf):

- FP arithmetic: 43.7%. Of that: result checks 16.1, gpr/xmm moves 7.8,
  frsp pair 5.2, lazy-record stores 4.1, helper call setup 3.7, FPR
  loads 2.0, entry test 1.8, FPR store 1.8, host FP op 1.5.
- lfs: 12.9%. stfs: 6.3%. TB prologue: 6.4%.
- Helpers: fcmpu 3.0%, fctiwz 1.5%.

Sample attribution skids. The FP op's latency lands on the next
instructions (the gpr move and the first check), so these shares do not
give the cost of each part. The direct bound below does.

Static shape:

- 1,894 TBs of mpg123, 185 of them with FP arithmetic.
- Weighted by samples, a hot FP TB holds 12 inline FP ops, all single
  precision. Half are fused (fmadds/fnmsubs), half are fadds/fsubs/fmuls.
- 19% of ops are in place (frt is a source).

Dynamic (inline-check run): about 780 M inline FP ops per MP3 run. About 2.8%
of them go to the helper: zero products (fmuls 13.8 M, fmadds 4.5 M) and the
rare halfway or eager cases.

### Direct bound: a build with checks removed (measurement only, not exact)

A throw-away build of d296140 with a `CELERITAS_FPBOUND` switch that drops
parts of the inline path. It is kept outside the repository; results may be
wrong. Two rounds per arm:

| arm | MP3 s |
|---|---|
| main as is | 6.92 / 6.99 / 6.99 / 7.02 / 7.17 / 7.45 (other runs, same day) |
| no per-op entry test | 6.91 / 6.92 |
| no lazy-record stores | 6.97 / 7.22 |
| no range check | 6.31 / 6.36 |
| no halfway check | 5.94 / 6.01 / 6.35 / 6.37 |
| no range and no halfway check | 5.69 / 5.70 |
| no checks at all (range, halfway, entry) | **5.15 / 5.27** |
| no checks, no record stores | 5.26 / 5.28 |
| zero results inline (no other change) | 6.94 / 7.13 |
| halfway sums to the helper instead of the inline exact-sum test | 7.45 / 7.47 |

**Bound: with every check free, MP3 takes about 5.2 s instead of about
7.0 s (−1.8 to −1.9 s, −26%).** The range and halfway checks are each about
0.9 s. The entry test is within the noise (≤0.1-0.3 s). The lazy-record
stores and the zero-product helper calls cost nothing measurable.

The last row matters. 18% of fadds and 16% of fsubs results land exactly
halfway (sums of singles do), so the inline exact-sum test is needed. Sending
those sums to the helper is slower than the test.

## 3. Host facts that decide the designs

Measured on the VM's x86-64 host (test programs in the study's work folder):

1. **x86 detects tininess after rounding; PowerPC (QEMU, `cpu_init.c`)
   before rounding.** A product whose exact value lies just below 2^-1022
   and rounds up to 2^-1022 raises PE but not UE, masked or unmasked (no
   trap). PowerPC sets UX. The same holds for `cvtsd2ss` at 2^-126.
   Neither host flags nor host traps see this case, so the smallest
   binade always needs its own test of the result.
2. **QNaN operands raise nothing on x86** (no flag, no trap). The PowerPC
   result must come out bit for bit:
   - 2-operand ops: x86 returns the first source's NaN. That matches
     PowerPC's `2nan_prop_ab` when fra is the first source.
   - `vsubsd` returns frB's NaN unnegated, which is right. The present
     xor-then-add form negates it, so it is wrong for NaNs and needs the
     range check that rejects NaN results.
   - FMA: x86 picks multiplicand, multiplicand, addend. PowerPC
     (`3nan_prop_acb`) picks A, addend, C. They differ when the addend and C
     are NaN and A is not.
   - `vfnmsub` keeps a NaN unnegated, which is right, but gives +0 where
     PowerPC's −(a·c+b) gives −0. Fma plus xor gets the zero right and the
     NaN wrong.

   So NaN results always need a per-result test.
3. **Unmasked SSE exceptions trap precisely** (SIGFPE; on Windows a VEH).
   fastmem already has the machinery (accel/tcg/fastmem.c: a per-site table
   in the TB, a handler that moves RIP to the site's out-of-line slow path).
   AArch64 does not have this: trapped FP exceptions are optional in ARMv8,
   Apple M-series cores ignore the trap enables, and most Cortex cores do
   too.
4. Where the results go: about 72% of ops have a possible observer before
   the next FP op (a load or store that can fault, a branch, a helper). With
   loads allowed inside a group, the stretches of FP ops between escapes
   (stfs, branch, fcmpu, helper) average 10.4 ops; 75% of ops sit in groups
   of 4 or more. With loads ending a group they average 2.3 ops.
5. A guard at TB entry ("the live-in FPRs that 2-operand single ops read hold
   singles", which would make double rounding harmless and drop their
   halfway test) needs 0.89 guarded registers per covered op. It costs as
   much as the checks it replaces.

## 4. Candidate designs

Gains are estimates against the 1.9 s bound. Every design keeps the present
path behind its switch and is checked with the existing rig: inline check
mode, hftest, fpscrtest, MP3 WAV sha256, lsconvtest, guest suite.

### A. Shorter per-op checks (not block level, exact by construction)

Fewer host instructions for the same tests:

- Range test on the high 32 bits or with one fused extract and compare (BMI
  `bextr`/`rorx` where present).
- Halfway and range on one gpr copy, sharing the extracted fields.
- fadds/fsubs: the exactness test as a short sequence on the shared fields,
  or out of line behind the halfway compare. The out-of-line form needs care:
  a branch taken 18% of the time is data-dependent and mispredicts, and
  values crossing a label spill.

| | |
|---|---|
| expected gain | 0.3-0.6 s (part of the 1.8 s; the tests themselves stay) |
| exactness | same predicates, fewer instructions; the inline check mode proves each op |
| risks | none new; translation only |
| effort | low-medium |
| portability | x86-64 (Linux, Windows, macOS Intel) and AArch64 each get their own TCG op sequence; BMI only with a runtime test |
| own-ppc | none (the env layout stays) |

### B. FP mode in the TB flags instead of the entry test

A free hflags bit (7, 11, 12, 21, 22 or 24) holds `hf_lz_ok()`: enables
clear, RN nearest, XX and FX set, no pending program exception. The test
becomes part of the TB lookup, and the per-op reload and branch go away.
Every FPSCR write that can clear the condition (mtfsf, mtfsfi, mtfsb0,
mtfsb1, mcrfs, and helpers that raise an enabled exception) recomputes
hflags and ends the TB. A helper that first sets XX/FX leaves the flag
conservatively false until the next recompute. `hreg_compute_hflags` also
runs on rfi, interrupts and migration.

| | |
|---|---|
| expected gain | ≤0.1-0.3 s (within noise in the bound) |
| exactness | exact if every FPSCR writer recomputes hflags; a missed writer runs fast code under enabled exceptions, so the fpscrtest suite must cover each writer |
| risks | TB lookups miss once per mode change; programs that toggle FPSCR enables often (exception-testing code) retranslate more |
| effort | low-medium |
| portability | all hosts |
| own-ppc | **flag**: one more hflags bit; own-ppc's own block lookup and its FPSCR writes (`.store_fpscr`, `fpscr_setbit/clrbit`) must recompute it too |

### C. Host sticky flags or traps instead of the range test

- **Sticky flags** (clear MXCSR/FPSR at TB entry, test at TB exit) cannot be
  exact. Values escape before the test, and the tininess edge and QNaN
  operands never set a flag.
- **Traps** (unmasked IE/ZE/OE/UE/DE, fastmem-style redirect of the trapping
  op to its slow path) are precise, but leave the same two holes (tininess
  edge, QNaN results). A cheaper test is still needed for "result in the
  smallest binade or NaN". In the xmm domain that is about 3 instructions
  (`vandpd`, `vucomisd` against 2^-1021, `jb`, which also catches NaN). That
  replaces the 6-instruction range test.
- MXCSR has to be switched around every helper call and on every exit from
  generated code: QEMU's own C code must not run with traps unmasked.

| | |
|---|---|
| expected gain | ~0.3-0.5 s on x86-64 only |
| exactness | arguable but delicate: x86's NaN rules in every op form, 0·Inf+QNaN, and the denormal-operand cases all need a differential test |
| risks | SIGFPE from QEMU's own code if MXCSR leaks; signal-handler interplay with fastmem; Windows VEH ordering |
| effort | high |
| portability | **not AArch64 or Apple silicon** (no FP traps), so two paths forever |
| own-ppc | its engine would need the same MXCSR discipline |

Not recommended: a large part of the gain is also reachable with A's
cheaper test, without traps.

### D. Group checks with shadow FPRs (the real block-level design)

Within a group of inline FP ops (and FP loads) between escapes, average 10.4
ops in MP3:

- each op's test result is packed into a vector (2-4 lanes);
- the range and halfway predicates are evaluated once per vector;
- there is one branch per group.

Results are written to the FPRs as now. The first write in the group to an
FPR whose old value the group still needs is preceded by a store of that old
value to a shadow slot (statically known; one store, the value is already in
a register as an input). If the group test fails, an out-of-line block,
generated statically per group:

1. restores the shadows;
2. replays the group's FP loads and FP ops in order through the exact
   helpers (the loads' values are reloaded from memory, which no store in
   the group changed);
3. continues after the group.

Integer instructions in the group are not replayed (FP ops never write
GPRs). The lazy record is written only for the group's last op. An exception
inside the group (a faulting lfs) must first validate or roll back the group.
The fastmem slow path for that site would call the group validation before
the helper.

| | |
|---|---|
| expected gain | uncertain: packing costs instructions too; perhaps 0.5-1.0 s of the 1.8 s; needs a prototype on one hot TB to measure before building |
| exactness | exact if the replay is exact. That needs no memory write inside a group (stfs ends a group), MMIO loads excluded (a reload would repeat a device read: fastmem's MMIO sites end groups), and SMP (other vCPUs writing the loaded data between the load and the replay: groups must not span loads on SMP machines, or must keep the loaded values in shadows) |
| risks | large new translator machinery; interaction with fastmem faults, interrupts (none mid-TB), SMC (none mid-TB); every replay path must be tested; spills from long-lived vectors |
| effort | very high (weeks) |
| portability | AVX2 / NEON vector predicates (Win64 uses xmm6-15 since d08ea40) |
| own-ppc | none in the env layout (shadows in a new env area); own-ppc keeps its own path |

### E. Static "inputs are singles" proof (double rounding is harmless)

For fadds/fsubs/fmuls/fdivs with single operands, rounding to double first
is exact (53 ≥ 2·24+2). Inside a TB only 13% of those ops have
statically single inputs. A TB-entry guard costs as much as the checks
(§3.5). Fused ops get no such theorem.

Gain ~0.1 s. Not recommended.

### F. Speculative block with re-execution of the whole TB

This needs undo of GPR, CR and memory stores. Hot TBs interleave stfs and
stw with the FP ops. Not feasible at a gain worth it; dropped in favour of
D, which needs no undo of anything but FPRs.

## 5. Ranking and recommendation

| rank | design | gain (of 1.8 s) | exact | effort | all hosts |
|---|---|---|---|---|---|
| 1 | A: shorter per-op checks | 0.3-0.6 s | by construction | low-medium | yes |
| 2 | B: FP mode in TB flags | ≤0.1-0.3 s | yes, with writer audit | low-medium | yes (own-ppc flag) |
| 3 | D: group checks + shadow FPRs | 0.5-1.0 s? | yes, delicate | very high | yes (vector code per host) |
| 4 | C: host traps | 0.3-0.5 s | delicate | high | x86-64 only |
| – | E, F | small / infeasible | | | |

Recommendation:

1. Build **A** first: measured bound, low risk, every host.
2. Then **B** if its own A/B shows a gain outside the noise.
3. Decide on **D** only after a hand-made prototype of one hot mpg123 TB
   (the synthesis window loop) shows what the vector packing really costs.
   Without that number it is weeks of work on a guess.
4. Do not build C.

## Appendix: reproducing the bound

The bound build is d296140 plus a measurement-only switch
(`CELERITAS_FPBOUND` bits in `gen_hf_inline()`: 1 no range test, 2 no
halfway test, 4 no record stores, 8 no entry test, 32 halfway sums to the
helper, 64 zero results pass). It gives wrong results by design and is not in
this branch.
