# Celeritas FPU exactness tests

Celeritas runs PowerPC floating point on the host FPU where the result,
FPSCR and softfloat flags are provably the same as QEMU's softfloat
(`target/ppc/fpu_hardfloat.c.inc`). These tools check that claim.

## hftest (host)

    sh build.sh BUILD_DIR      # a ppc-softmmu build of this tree
    ./hftest [MILLIONS]        # default 10

Runs random operations (all arithmetic forms, frsp, fctiw[z], fcmpu, with
special values and every exponent range) three ways: the hardfloat helpers,
the hardfloat helpers in check mode, and plain softfloat. It compares
results, FPSCR and flags after an FPSCR sync. Half the cases run another
operation first, so a lazy FPSCR record is pending when the operation
starts. That covers the lazy path and its softfloat replay of records whose
operands are outside the eager band. It prints per-operation fast and lazy
rates; the last line must say `0 mismatches`.

A fourth CPU runs the inline path the translator emits (`gen_hf_inline()`,
modelled operation by operation) and the helper where that path falls back,
with the same comparison. A quarter of the fadds/fsubs/fmuls/fdivs cases use
two singles at any exponent distance, so halfway results of single operands
(kept inline by `CELERITAS_HF_SINGLEOPS`: fadds and fsubs by default,
fmuls and fdivs too with `=all`) are covered; their count is printed.
`CELERITAS_HF_SINGLEOPS=0` models the code before that rule.
`HFTEST_BREAK=1` applies the rule to the fused forms too, which is wrong: the
run must then stop with a record that does not replay (a control that the
test sees the difference).

## singleops (host, any architecture)

    cc -O2 -ffp-contract=off -o singleops singleops.c && ./singleops [MILLIONS]
    aarch64-linux-gnu-gcc -O2 -ffp-contract=off -static -o singleops-a64 singleops.c
    qemu-aarch64 ./singleops-a64

The single-operand rule of the inline path (a halfway double goes to the
helper only when an operand is not a single; fadds and fsubs by default,
fmuls and fdivs with `CELERITAS_HF_SINGLEOPS=all`), for all four operations,
against the operation done directly in single precision. On AArch64 the rule
is the instruction sequence the TCG backend emits for it. The last line must
say `0 differences`.

## hfchk (host, x86-64 and AArch64)

    cc -O2 -mavx -o hfchk hfchk.c && ./hfchk [MILLIONS]
    aarch64-linux-gnu-gcc -O2 -static -o hfchk-a64 hfchk.c
    qemu-aarch64 ./hfchk-a64

The result checks of the inline path as one TCG op (hfchk, on by default;
`CELERITAS_HF_CHECKOPS=0` gives the integer TCG ops, as other hosts always
do). The instruction sequences the x86-64 and AArch64 backends emit for it,
copied as inline asm, against the integer tests, for every kind of the op
(single or double, zero sum, operand test), on edge and random values; on
x86-64 with random bits in the high halves of the xmm registers. The last
line must say `0 differences`.

## lfscvt (host, x86-64)

    cc -O2 -mavx -o lfscvt lfscvt.c && ./lfscvt

lfs through the host's single-to-double conversion (TCG's fcvts2d) with the
signaling-NaN fixup, against the exact conversion, for all 2^32 words; the
last line must say `0 differences`.

## fpscrtest (guest)

    sh build-guest.sh          # AmigaOS 4 binary in build/
    fpscrtest [ITERATIONS] [SEED]

Random arithmetic mixed with mffs, mcrfs, record forms, mtfsb0/mtfsb1,
mtfsf, mtfsfi, fcmpu, fctiw[z] and frsp, with the FPSCR hashed after each
step. The hash must be the same with `CELERITAS_HARDFLOAT=0` (softfloat),
`CELERITAS_HF_LAZY=0`, `CELERITAS_HF_INLINE=0`, `CELERITAS_HF_SINGLEOPS=0`,
`CELERITAS_HF_CHECKOPS=0`
and the default.

## lsconvtest (guest)

    sh build-guest.sh          # builds lsconvtest too
    lsconvtest [COUNT] [SEED]

lfs, lfsx, lfsu, stfs, stfsx and stfsu on edge and random values of every
class (zero, denormal, Inf, NaN, and doubles in, below and above the single
range), with the results and updated base registers hashed. The hash must
be the same with `CELERITAS_FPCONV=0` (helpers), `CELERITAS_FPLS2=0` and the
default.

## Check modes (guest)

- `CELERITAS_HARDFLOAT=check`: every operation runs on softfloat as well,
  and so does what a later sync would make of each lazy record. QEMU
  aborts on the first difference and prints per-operation rates at exit.
  The inline path is off in this mode.
- `CELERITAS_HF_INLINE=check`: every operation that the translator emits
  as host FP TCG ops is checked against the helper's lazy path, and the
  inline path's fallbacks are counted. At exit QEMU prints
  `inline check: no differences` with the counts.

Decoding the same MP3 to a WAV under every mode and comparing sha256 sums
is a quick end-to-end check.
