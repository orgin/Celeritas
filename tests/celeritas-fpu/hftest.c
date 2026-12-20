/*
 * hftest: host test for Celeritas hardfloat (target/ppc/fpu_hardfloat.c.inc).
 *
 * Every instruction with a host FPU fast path runs on the same random and
 * edge-case operands and FPSCR states twice: once through its hardfloat
 * helper (helper_HF_*, fast path on) and once through the helper sequence
 * standard QEMU generates (reset_fpstatus, the softfloat helper, the FPR
 * write, compute_fprf_float64, float_check_status). The target FPR, the whole
 * FPSCR, the softfloat status, CR and the pending exception must be equal.
 * A third run in check mode counts how often the fast path was taken (and
 * checks again, aborting on a difference).
 *
 * Lazy FPSCR (CELERITAS_HF_LAZY, on by default): a fast operation with
 * FPSCR[XX] and [FX] already set may leave FI, FPRF and the inexact flag
 * pending; the hardfloat run is followed by celeritas_fpscr_sync() before
 * comparing, and half the cases first run another random operation on all
 * three CPUs, so a pending record meets every next path (lazy, eager fast
 * path, softfloat, fcmpu, fctiw*).
 *
 * It links the objects of a QEMU build, so it tests the code as compiled:
 *   sh tests/celeritas-fpu/build.sh BUILD_DIR && ./hftest [millions] [seed]
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "internal.h"
#include "fpu/softfloat.h"

#include <float.h>
#include <math.h>

/* not reached: MSR[FE0,FE1] stay 0, so no FP exception is raised */
void ppc_store_fpscr(CPUPPCState *env, target_ulong val)
{
    abort();
}

G_NORETURN void raise_exception_err_ra(CPUPPCState *env, uint32_t exception,
                                       uint32_t error_code, uintptr_t raddr)
{
    fprintf(stderr, "unexpected exception %u/%u\n", exception, error_code);
    abort();
}

static uint64_t rs;
static uint64_t rnd(void)
{
    rs ^= rs >> 12;
    rs ^= rs << 25;
    rs ^= rs >> 27;
    return rs * 0x2545F4914F6CDD1DULL;
}
static uint64_t rr(uint64_t n) { return rnd() % n; }

static double dd(uint64_t x) { double d; memcpy(&d, &x, 8); return d; }
static uint64_t uu(double d) { uint64_t x; memcpy(&x, &d, 8); return x; }

static uint64_t mk(uint64_t sign, int64_t uexp, uint64_t mant)
{
    return (sign << 63) | ((uint64_t)(uexp + 1023) << 52) |
           (mant & 0xfffffffffffffULL);
}

/* a random mantissa: random, few bits, all ones, near ties for singles */
static uint64_t gmant(void)
{
    switch (rr(8)) {
    case 0:
        return 0;
    case 1:
        return 0xfffffffffffffULL;
    case 2: /* few significant bits: exact results */
        return rnd() & (0xfffffffffffffULL << (52 - rr(12)));
    case 3: /* a single, exactly */
        return rnd() & (0x7fffffULL << 29);
    case 4: { /* a single plus a pattern in the 29 dropped bits */
        static const uint64_t low[] = { 0x10000000, 0x0fffffff, 0x10000001,
                                        1, 0x1fffffff };
        return (rnd() & (0x7fffffULL << 29)) | low[rr(5)];
    }
    default:
        return rnd();
    }
}

static const int64_t edge_exp[] = {
    -1022, -1021, -1000, -970, -960, -481, -480, -479, -150, -149, -127,
    -126, -125, -124, -1, 0, 1, 29, 30, 31, 32, 51, 52, 53, 126, 127, 128,
    479, 480, 481, 960, 1000, 1022, 1023,
};

static uint64_t gval(void)
{
    uint64_t s = rnd() & 1;

    switch (rr(32)) {
    case 0:
        return s << 63; /* zero */
    case 1:
        return (s << 63) | (rnd() & 0xfffffffffffffULL) | 1; /* denormal */
    case 2:
        return (s << 63) | 0x7ff0000000000000ULL; /* infinity */
    case 3:
        return (s << 63) | 0x7ff8000000000000ULL | (rnd() & 0x7ffffffffffffULL);
    case 4:
        return (s << 63) | 0x7ff0000000000000ULL |
               ((rnd() & 0x7ffffffffffffULL) | 1); /* sNaN */
    case 5:
        return mk(s, (int64_t)rr(2046) - 1022, gmant()); /* any normal */
    case 6: case 7: case 8:
        return mk(s, edge_exp[rr(ARRAY_SIZE(edge_exp))], gmant());
    case 9: case 10: { /* integers, halves and near them */
        double d = (double)(int64_t)(rr(1ull << rr(33)));
        switch (rr(4)) {
        case 0: d += 0.5; break;
        case 1: d = nextafter(d, 1e300); break;
        case 2: d = nextafter(d + 0.5, -1e300); break;
        }
        return uu(s ? -d : d);
    }
    case 11: { /* float limits */
        static const double lim[] = { FLT_MIN, FLT_MAX, DBL_MIN, DBL_MAX,
                                      0x1p-125, 0x1p127, 0x1p-480, 0x1p480 };
        uint64_t x = uu(lim[rr(ARRAY_SIZE(lim))]);
        return (s << 63) | (x + rr(3) - 1);
    }
    default: /* everyday numbers */
        return mk(s, (int64_t)rr(80) - 40, gmant());
    }
}

/* b related to a: cancellation, ties, scaling */
static uint64_t grel(uint64_t a)
{
    switch (rr(8)) {
    case 0:
        return a ^ (1ull << 63);
    case 1:
        return (a ^ (1ull << 63)) + rr(5) - 2;
    case 2:
        return a + rr(5) - 2;
    case 3: { /* a shifted by 1..60 binades: carries into the rounding bits */
        int64_t e = ((a >> 52) & 0x7ff) - (int64_t)rr(60) - 1;
        if (e <= 0) {
            return a;
        }
        return (a & ~(0x7ffULL << 52)) | ((uint64_t)e << 52) |
               ((rnd() & 1) << 63);
    }
    case 4: /* the same as a single */
        return uu((double)(float)dd(a));
    default:
        return gval();
    }
}

enum { O_ADD, O_ADDS, O_SUB, O_SUBS, O_MUL, O_MULS, O_DIV, O_DIVS,
       O_MADD, O_MADDS, O_MSUB, O_MSUBS, O_NMADD, O_NMADDS, O_NMSUB,
       O_NMSUBS, O_FRSP, O_FCTIW, O_FCTIWZ, O_FCMPU, O_COUNT };
static const char *const names[O_COUNT] = {
    "fadd", "fadds", "fsub", "fsubs", "fmul", "fmuls", "fdiv", "fdivs",
    "fmadd", "fmadds", "fmsub", "fmsubs", "fnmadd", "fnmadds", "fnmsub",
    "fnmsubs", "frsp", "fctiw", "fctiwz", "fcmpu",
};

#define FRT 5
#define BF 3

static void setup(CPUPPCState *env, uint64_t fpscr, int excp, int flags)
{
    static const FloatRoundMode rm[4] = {
        float_round_nearest_even, float_round_to_zero, float_round_up,
        float_round_down,
    };
    CPUState *cs = env_cpu(env);

    env->msr = 0; /* FE0 = FE1 = 0: exceptions are not taken */
    env->fpscr = fpscr;
    set_float_rounding_mode(rm[fpscr & 3], &env->fp_status);
    env->fp_status.rebias_overflow = !!(fpscr & FP_OE);
    env->fp_status.rebias_underflow = !!(fpscr & FP_UE);
    set_float_exception_flags(flags, &env->fp_status);
    cs->exception_index = excp;
    env->error_code = excp == POWERPC_EXCP_PROGRAM ? POWERPC_EXCP_FP | 0x10 : 0;
    *cpu_fpr_ptr(env, FRT) = 0x123456789abcdefULL;
    memset(env->crf, 0, sizeof(env->crf));
}

static void init_status(CPUPPCState *env)
{
    memset(&env->fp_status, 0, sizeof(env->fp_status));
    set_float_detect_tininess(float_tininess_before_rounding, &env->fp_status);
    set_float_ftz_detection(float_ftz_before_rounding, &env->fp_status);
    set_float_2nan_prop_rule(float_2nan_prop_ab, &env->fp_status);
    set_float_3nan_prop_rule(float_3nan_prop_acb, &env->fp_status);
    set_float_infzeronan_rule(float_infzeronan_dnan_never, &env->fp_status);
    set_float_default_nan_pattern(0b01000000, &env->fp_status);
}

/* the sequence standard QEMU generates (translate/fp-impl.c.inc) */
static void reference(CPUPPCState *env, int op, uint64_t a, uint64_t b,
                      uint64_t c)
{
    uint64_t r;
    bool fprf = true;

    HELPER(reset_fpstatus)(env);
    switch (op) {
    case O_ADD: r = HELPER(FADD)(env, a, b); break;
    case O_ADDS: r = HELPER(FADDS)(env, a, b); break;
    case O_SUB: r = HELPER(FSUB)(env, a, b); break;
    case O_SUBS: r = HELPER(FSUBS)(env, a, b); break;
    case O_MUL: r = HELPER(FMUL)(env, a, b); break;
    case O_MULS: r = HELPER(FMULS)(env, a, b); break;
    case O_DIV: r = HELPER(FDIV)(env, a, b); break;
    case O_DIVS: r = HELPER(FDIVS)(env, a, b); break;
    case O_MADD: r = HELPER(FMADD)(env, a, b, c); break;
    case O_MADDS: r = HELPER(FMADDS)(env, a, b, c); break;
    case O_MSUB: r = HELPER(FMSUB)(env, a, b, c); break;
    case O_MSUBS: r = HELPER(FMSUBS)(env, a, b, c); break;
    case O_NMADD: r = HELPER(FNMADD)(env, a, b, c); break;
    case O_NMADDS: r = HELPER(FNMADDS)(env, a, b, c); break;
    case O_NMSUB: r = HELPER(FNMSUB)(env, a, b, c); break;
    case O_NMSUBS: r = HELPER(FNMSUBS)(env, a, b, c); break;
    case O_FRSP: r = HELPER(FRSP)(env, a); break;
    case O_FCTIW: r = HELPER(FCTIW)(env, a); fprf = false; break;
    case O_FCTIWZ: r = HELPER(FCTIWZ)(env, a); fprf = false; break;
    case O_FCMPU:
        HELPER(FCMPU)(env, a, b, BF);
        HELPER(float_check_status)(env);
        return;
    default:
        abort();
    }
    *cpu_fpr_ptr(env, FRT) = r;
    if (fprf) {
        HELPER(compute_fprf_float64)(env, r);
    }
    HELPER(float_check_status)(env);
}

static void hardfloat(CPUPPCState *env, int op, uint64_t a, uint64_t b,
                      uint64_t c)
{
    switch (op) {
    case O_ADD: HELPER(HF_FADD)(env, a, b, FRT); break;
    case O_ADDS: HELPER(HF_FADDS)(env, a, b, FRT); break;
    case O_SUB: HELPER(HF_FSUB)(env, a, b, FRT); break;
    case O_SUBS: HELPER(HF_FSUBS)(env, a, b, FRT); break;
    case O_MUL: HELPER(HF_FMUL)(env, a, b, FRT); break;
    case O_MULS: HELPER(HF_FMULS)(env, a, b, FRT); break;
    case O_DIV: HELPER(HF_FDIV)(env, a, b, FRT); break;
    case O_DIVS: HELPER(HF_FDIVS)(env, a, b, FRT); break;
    case O_MADD: HELPER(HF_FMADD)(env, a, b, c, FRT); break;
    case O_MADDS: HELPER(HF_FMADDS)(env, a, b, c, FRT); break;
    case O_MSUB: HELPER(HF_FMSUB)(env, a, b, c, FRT); break;
    case O_MSUBS: HELPER(HF_FMSUBS)(env, a, b, c, FRT); break;
    case O_NMADD: HELPER(HF_FNMADD)(env, a, b, c, FRT); break;
    case O_NMADDS: HELPER(HF_FNMADDS)(env, a, b, c, FRT); break;
    case O_NMSUB: HELPER(HF_FNMSUB)(env, a, b, c, FRT); break;
    case O_NMSUBS: HELPER(HF_FNMSUBS)(env, a, b, c, FRT); break;
    case O_FRSP: HELPER(HF_FRSP)(env, a, FRT); break;
    case O_FCTIW: HELPER(HF_FCTIW)(env, a, FRT); break;
    case O_FCTIWZ: HELPER(HF_FCTIWZ)(env, a, FRT); break;
    case O_FCMPU: HELPER(HF_FCMPU)(env, a, b, BF); break;
    default:
        abort();
    }
}

static PowerPCCPU cpus[3];

int main(int argc, char **argv)
{
    uint64_t millions = argc > 1 ? strtoull(argv[1], NULL, 0) : 40;
    uint64_t n = millions * 1000000, i, bad = 0, total_fast = 0;
    uint64_t pairs = 0, lazy_before = 0, lazy_after = 0, total_lazy = 0;
    CPUPPCState *ef = &cpus[0].env, *es = &cpus[1].env, *ec = &cpus[2].env;
    int k;

    rs = argc > 2 ? strtoull(argv[2], NULL, 0) : 0x5eed1234abcdULL;
    if (!rs) {
        rs = 1;
    }
    if (celeritas_hardfloat_mode() == 0) {
        fprintf(stderr, "hardfloat is off (CELERITAS_HARDFLOAT=0 or no host fma)\n");
        return 2;
    }
    init_status(ef);
    init_status(es);
    init_status(ec);

    for (i = 0; i < n; i++) {
        int op = rr(O_COUNT);
        uint64_t a = gval();
        uint64_t b = rr(3) ? grel(a) : gval();
        uint64_t c, fpscr, cr1;
        int excp = rr(64) ? POWERPC_EXCP_NONE : POWERPC_EXCP_PROGRAM;
        int flags = rr(4) ? 0 : (int)(rnd() & 0x7fff);

        if (op >= O_MADD && op <= O_NMSUBS && rr(2)) {
            /* c near -(a*b): cancellation and exact results */
            double p = dd(a) * dd(b);
            c = uu(rr(2) ? -p : -(double)(float)p) + rr(5) - 2;
        } else {
            c = rr(2) ? grel(b) : gval();
        }
        /* sticky and status bits at random; enables and RN sometimes */
        fpscr = rnd() & 0xffffff00ULL;
        if (rr(8) == 0) {
            fpscr |= rnd() & (FP_ENABLES | FP_NI);
        }
        if (rr(16) == 0) {
            fpscr |= rnd() & FP_RN;
        }
        if (rr(2)) {
            fpscr &= ~(uint64_t)0xffffff00ULL | (rnd() & 0xff000000ULL);
        }

        setup(ef, fpscr, excp, flags);
        setup(es, fpscr, excp, flags);
        setup(ec, fpscr, excp, flags);
        ef->hf_lz_op = 0;
        if (excp == POWERPC_EXCP_NONE && rr(2)) {
            /* a preceding operation, often lazy (XX and FX set) */
            int op0 = rr(O_COUNT);
            uint64_t a0 = rr(2) ? grel(a) : gval(), b0 = grel(a0);
            uint64_t c0 = rr(2) ? grel(b0) : gval();

            celeritas_hf_mode = 1;
            hardfloat(ef, op0, a0, b0, c0);
            if (ef->hf_lz_op) {
                lazy_before++;
            }
            reference(es, op0, a0, b0, c0);
            celeritas_hf_mode = 2;
            hardfloat(ec, op0, a0, b0, c0);
            pairs++;
        }
        celeritas_hf_mode = 1;
        hardfloat(ef, op, a, b, c);
        if (ef->hf_lz_op) {
            lazy_after++;
        }
        /* a record form reads CR1 = FPSCR[FX FEX VX OX] without a sync */
        cr1 = (ef->fpscr >> 28) & 0xf;
        celeritas_fpscr_sync(ef);
        reference(es, op, a, b, c);
        celeritas_hf_mode = 2;
        hardfloat(ec, op, a, b, c);

        if (*cpu_fpr_ptr(ef, FRT) != *cpu_fpr_ptr(es, FRT) ||
            ef->fpscr != es->fpscr || cr1 != ((es->fpscr >> 28) & 0xf) ||
            memcmp(&ef->fp_status, &es->fp_status, sizeof(es->fp_status)) ||
            memcmp(ef->crf, es->crf, sizeof(es->crf)) ||
            env_cpu(ef)->exception_index != env_cpu(es)->exception_index ||
            ef->error_code != es->error_code) {
            if (bad++ < 20) {
                printf("MISMATCH %s a=%016" PRIx64 " b=%016" PRIx64
                       " c=%016" PRIx64 " fpscr=%08" PRIx64 "\n"
                       "  hf  frt=%016" PRIx64 " fpscr=%08" PRIx64
                       " flags=%04x cr=%x\n"
                       "  ref frt=%016" PRIx64 " fpscr=%08" PRIx64
                       " flags=%04x cr=%x\n",
                       names[op], a, b, c, fpscr,
                       *cpu_fpr_ptr(ef, FRT), (uint64_t)ef->fpscr,
                       get_float_exception_flags(&ef->fp_status), ef->crf[BF],
                       *cpu_fpr_ptr(es, FRT), (uint64_t)es->fpscr,
                       get_float_exception_flags(&es->fp_status), es->crf[BF]);
            }
        }
    }

    printf("%-8s %12s %12s %7s %7s\n", "op", "cases", "fast", "fast%",
           "lazy%");
    for (k = 0; k < O_COUNT; k++) {
        uint64_t f = celeritas_hf_stat_fast[k], t = f + celeritas_hf_stat_slow[k];
        uint64_t l = celeritas_hf_stat_lazy[k];
        total_fast += f;
        total_lazy += l;
        printf("%-8s %12" PRIu64 " %12" PRIu64 " %6.1f%% %6.1f%%\n", names[k],
               t, f, t ? 100.0 * f / t : 0.0, t ? 100.0 * l / t : 0.0);
    }
    printf("%" PRIu64 " cases (%" PRIu64 " after another operation), %" PRIu64
           " on the fast path, %" PRIu64 " lazy (check mode); records left "
           "pending: %" PRIu64 " by the first operation, %" PRIu64
           " by the second; %" PRIu64 " mismatches\n", n, pairs, total_fast,
           total_lazy, lazy_before, lazy_after, bad);
    return bad ? 1 : 0;
}
