/*
 * fpscrtest: AmigaOS guest test for the FPSCR as programs see it.
 *
 * Random floating-point operations (zeros, denormals, infinities, NaNs and
 * ordinary numbers, double and single forms) are mixed with every way a
 * program reads or changes the FPSCR: mffs, mcrfs, record forms (CR1),
 * mtfsb0/mtfsb1 (FX, XX, FI), mtfsf (save and restore), mtfsfi (rounding
 * mode), fcmpu, fctiw/fctiwz and frsp. Every result, FPSCR value and CR field
 * read goes into a hash. The hash must not depend on how the emulator
 * computes the FPSCR: run it with Celeritas' hardfloat and lazy FPSCR on,
 * with them off (CELERITAS_HF_LAZY=0, CELERITAS_HARDFLOAT=0) and on real
 * hardware, and compare. Several copies at once (different seeds) put task
 * switches, which save and restore the FPSCR, between the operations.
 *
 * No exception is ever enabled (VE OE UE ZE XE stay 0).
 *
 *   fpscrtest [iterations] [seed]   prints "FPSCRTEST seed S iterations N hash H"
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t rs;
static uint32_t hash = 2166136261u;

static uint64_t rnd(void)
{
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return rs;
}

static void mix32(uint32_t v)
{
    int i;

    for (i = 0; i < 4; i++) {
        hash ^= (v >> (i * 8)) & 0xff;
        hash *= 16777619u;
    }
}

static uint64_t bits(double d)
{
    uint64_t u;

    memcpy(&u, &d, 8);
    return u;
}

static double dbl(uint64_t u)
{
    double d;

    memcpy(&d, &u, 8);
    return d;
}

static void mixd(double d)
{
    uint64_t u = bits(d);

    mix32((uint32_t)(u >> 32));
    mix32((uint32_t)u);
}

static uint32_t mffs(void)
{
    double d;

    __asm__ volatile("mffs %0" : "=f"(d));
    return (uint32_t)bits(d);
}

static uint32_t mfcr(void)
{
    uint32_t cr;

    __asm__ volatile("mfcr %0" : "=r"(cr));
    return cr;
}

/* operands: mostly ordinary numbers (the fast paths), some special ones */
static double val(void)
{
    uint64_t r = rnd();
    int64_t m;

    switch (r % 24) {
    case 0:
        return 0.0;
    case 1:
        return -0.0;
    case 2: /* denormal */
        return dbl((rnd() & 0x800fffffffffffffULL) | 1);
    case 3:
        return dbl(0x7ff0000000000000ULL | (r & 0x8000000000000000ULL));
    case 4: /* quiet NaN */
        return dbl(0x7ff8000000000000ULL | (rnd() & 0xffff));
    case 5: /* signalling NaN */
        return dbl(0x7ff0000000000001ULL | (rnd() & 0xffff0));
    case 6:
        return (double)(int32_t)(rnd() % 2001) - 1000.0;
    case 7:
        return (r & 1) ? 1e300 : 1e-300;
    case 8:
        return (r & 1) ? 3.0e38 : 1.0e-38;
    case 9: /* a single */
        return (double)(float)((double)(int64_t)(rnd() >> 11) / 9007199254740992.0);
    default:
        m = (int64_t)(rnd() >> 11) - (1LL << 52);
        return (double)m / 4503599627370496.0 * (double)(1 << (rnd() % 24));
    }
}

#define OP2(ins, a, b) do { double d_; \
    __asm__ volatile(ins " %0,%1,%2" : "=f"(d_) : "f"(a), "f"(b)); mixd(d_); \
} while (0)
#define OP3(ins, a, b, c) do { double d_; \
    __asm__ volatile(ins " %0,%1,%2,%3" : "=f"(d_) : "f"(a), "f"(b), "f"(c)); \
    mixd(d_); } while (0)
#define OP1(ins, a) do { double d_; \
    __asm__ volatile(ins " %0,%1" : "=f"(d_) : "f"(a)); mixd(d_); } while (0)

static void arith(void)
{
    double a = val(), b = val(), c = val();

    switch (rnd() % 16) {
    case 0: OP2("fadd", a, b); break;
    case 1: OP2("fadds", a, b); break;
    case 2: OP2("fsub", a, b); break;
    case 3: OP2("fsubs", a, b); break;
    case 4: OP2("fmul", a, c); break;
    case 5: OP2("fmuls", a, c); break;
    case 6: OP2("fdiv", a, b); break;
    case 7: OP2("fdivs", a, b); break;
    case 8: OP3("fmadd", a, c, b); break;
    case 9: OP3("fmadds", a, c, b); break;
    case 10: OP3("fmsub", a, c, b); break;
    case 11: OP3("fmsubs", a, c, b); break;
    case 12: OP3("fnmadd", a, c, b); break;
    case 13: OP3("fnmadds", a, c, b); break;
    case 14: OP3("fnmsub", a, c, b); break;
    default: OP3("fnmsubs", a, c, b); break;
    }
}

/* a record form: CR1 = FPSCR[FX FEX VX OX] right after the operation */
static void record_form(void)
{
    double a = val(), b = val(), c = val(), d;

    switch (rnd() % 4) {
    case 0:
        __asm__ volatile("fadds. %0,%1,%2" : "=f"(d) : "f"(a), "f"(b) : "cr1");
        break;
    case 1:
        __asm__ volatile("fmul. %0,%1,%2" : "=f"(d) : "f"(a), "f"(c) : "cr1");
        break;
    case 2:
        __asm__ volatile("fmadds. %0,%1,%2,%3" : "=f"(d) : "f"(a), "f"(c), "f"(b)
                         : "cr1");
        break;
    default:
        __asm__ volatile("fnmsub. %0,%1,%2,%3" : "=f"(d) : "f"(a), "f"(c), "f"(b)
                         : "cr1");
        break;
    }
    mixd(d);
    mix32((mfcr() >> 24) & 0xf);
}

static void fpscr_op(void)
{
    double a = val(), b = val(), d;
    uint32_t cr;

    switch (rnd() % 12) {
    case 0:
    case 1:
        mix32(mffs());
        break;
    case 2: /* mcrfs: copies a field to CR2 and clears its exception bits */
        switch (rnd() % 4) {
        case 0: __asm__ volatile("mcrfs 2,0" ::: "cr2"); break;
        case 1: __asm__ volatile("mcrfs 2,1" ::: "cr2"); break;
        case 2: __asm__ volatile("mcrfs 2,3" ::: "cr2"); break; /* FI FR */
        default: __asm__ volatile("mcrfs 2,4" ::: "cr2"); break; /* FPRF */
        }
        mix32((mfcr() >> 20) & 0xf);
        break;
    case 3: /* clear XX, FX or FI */
        switch (rnd() % 3) {
        case 0: __asm__ volatile("mtfsb0 6"); break;
        case 1: __asm__ volatile("mtfsb0 0"); break;
        default: __asm__ volatile("mtfsb0 14"); break;
        }
        break;
    case 4:
        if (rnd() & 1) {
            __asm__ volatile("mtfsb1 6");
        } else {
            __asm__ volatile("mtfsb1 0");
        }
        break;
    case 5: /* save, run some operations, restore */
    {
        double saved;
        int n = rnd() % 6, i;

        __asm__ volatile("mffs %0" : "=f"(saved));
        for (i = 0; i < n; i++) {
            arith();
        }
        mix32(mffs());
        __asm__ volatile("mtfsf 0xff,%0" :: "f"(saved));
        break;
    }
    case 6: /* round toward zero / +inf for a few operations */
    {
        int n = rnd() % 4, i;

        if (rnd() & 1) {
            __asm__ volatile("mtfsfi 7,1");
        } else {
            __asm__ volatile("mtfsfi 7,2");
        }
        for (i = 0; i < n; i++) {
            arith();
        }
        __asm__ volatile("mtfsfi 7,0");
        break;
    }
    case 7:
        __asm__ volatile("fcmpu 3,%0,%1" :: "f"(a), "f"(b) : "cr3");
        cr = mfcr();
        mix32((cr >> 16) & 0xf);
        break;
    case 8:
        __asm__ volatile("fctiwz %0,%1" : "=f"(d) : "f"(a));
        mixd(d);
        break;
    case 9:
        __asm__ volatile("fctiw %0,%1" : "=f"(d) : "f"(a));
        mixd(d);
        break;
    case 10:
        OP1("frsp", a);
        break;
    default:
        record_form();
        break;
    }
}

int main(int argc, char **argv)
{
    unsigned long iters = argc > 1 ? strtoul(argv[1], NULL, 0) : 2000000;
    unsigned long seed = argc > 2 ? strtoul(argv[2], NULL, 0) : 1;
    unsigned long i;

    rs = 0x9e3779b97f4a7c15ULL ^ ((uint64_t)seed * 0x2545f4914f6cdd1dULL);
    if (!rs) {
        rs = 1;
    }
    __asm__ volatile("mtfsfi 6,0"); /* VE OE UE ZE XE off */
    __asm__ volatile("mtfsfi 7,0"); /* round to nearest */
    for (i = 0; i < iters; i++) {
        /* bursts of arithmetic (lazy records pile up), then a reader */
        if (rnd() % 4) {
            arith();
        } else {
            fpscr_op();
        }
    }
    mix32(mffs());
    printf("FPSCRTEST seed %lu iterations %lu hash %08lx\n", seed, iters,
           (unsigned long)hash);
    return 0;
}
