/*
 * hfchk: host test of the instruction sequences the TCG backends emit for
 * the hfchk op (include/tcg/tcg-opc.h; tgen_hfchk() in
 * tcg/x86_64/tcg-target.c.inc and tcg/aarch64/tcg-target.c.inc). Each
 * sequence is copied here as inline asm and must take the same decision as
 * the integer tests gen_hf_inline() emits without the op
 * (target/ppc/translate/fp-impl.c.inc), for every kind:
 *   SINGLE 1, ZERO 2, OPS 4 (see TCG_HFCHK_* in include/tcg/tcg-op-common.h)
 * On x86-64 the high halves of the xmm registers hold random bits, as they
 * may in generated code. Values: edges (both range limits +-1 ulp, +-0,
 * denormals, Inf, QNaN, SNaN, halfway patterns, high-word-only zeros) and
 * random bits.
 *   cc -O2 -mavx -o hfchk hfchk.c && ./hfchk [millions]
 *   aarch64-linux-gnu-gcc -O2 -static -o hfchk-a64 hfchk.c && \
 *       qemu-aarch64 ./hfchk-a64 [millions]
 * The last line must say "0 differences".
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

#define SINGLE 1
#define ZERO   2
#define OPS    4

static uint64_t rs = 0x9e3779b97f4a7c15ULL;
static uint64_t rnd(void)
{
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return rs;
}

/* 1: to the helper. The integer tests of gen_hf_inline(). */
static int ref(unsigned kind, uint64_t r, uint64_t a, uint64_t b)
{
    uint64_t e = (r >> 52) & 0x7ff;

    if ((kind & ZERO) && !(r << 1)) {
        e = 1023;
    }
    if (kind & SINGLE) {
        if (e - (1023 - 125) > 251) {
            return 1;
        }
        if ((r & 0x1fffffff) == 0x10000000) {
            return (kind & OPS) ? ((a | b) & 0x1fffffff) != 0 : 1;
        }
        return 0;
    }
    return e - 2 > 0x7fe - 2;
}

#if defined(__x86_64__)
#define SEQ "x86-64 xmm sequence"
static const uint64_t c_abs[2] __attribute__((aligned(16))) = { INT64_MAX, 0 };
static const uint64_t c_half[2] __attribute__((aligned(16))) = { 0x10000000, 0 };
static const uint64_t c_m29[2] __attribute__((aligned(16))) = { 0x1fffffff, 0 };
static const uint64_t c_zero[2] __attribute__((aligned(16))) = { 0, 0 };
static const uint64_t c_lo_s = 0x3820000000000000ULL, c_hi_s = 0x47dfffffffffffffULL;
static const uint64_t c_lo_d = 0x0020000000000000ULL, c_hi_d = 0x7fefffffffffffffULL;

/* r, a, b in xmm0-2 with random high halves; t = xmm5 as TCG_TMP_VEC */
#define LOAD \
    "vmovq %[r], %%xmm0\n vpinsrq $1, %[g0], %%xmm0, %%xmm0\n" \
    "vmovq %[a], %%xmm1\n vpinsrq $1, %[g1], %%xmm1, %%xmm1\n" \
    "vmovq %[b], %%xmm2\n vpinsrq $1, %[g2], %%xmm2, %%xmm2\n" \
    "vandpd %[abs], %%xmm0, %%xmm5\n vucomisd %[lo], %%xmm5\n"
#define RANGE_Z "jae 1f\n vptest %%xmm5, %%xmm5\n jne 8f\n 1:\n"
#define RANGE   "jb 8f\n"
#define HI      "vucomisd %[hi], %%xmm5\n ja 8f\n"
#define HALF    "vpxor %[half], %%xmm0, %%xmm5\n"
#define HALF1   "vptest %[m29], %%xmm5\n je 8f\n"
#define HALFO   "vpand %[m29], %%xmm5, %%xmm5\n" \
                "vpcmpeqq %[zero], %%xmm5, %%xmm5\n" \
                "vpand %[m29], %%xmm5, %%xmm5\n" \
                "vptest %%xmm1, %%xmm5\n jne 8f\n" \
                "vptest %%xmm2, %%xmm5\n jne 8f\n"
#define END "xor %k[f], %k[f]\n jmp 9f\n 8: mov $1, %k[f]\n 9:\n"
#define ARGS(LO_, HI_) \
    : [f] "=&r"(f) \
    : [r] "r"(r), [a] "r"(a), [b] "r"(b), \
      [g0] "r"(rnd()), [g1] "r"(rnd()), [g2] "r"(rnd()), \
      [abs] "m"(c_abs), [half] "m"(c_half), [m29] "m"(c_m29), \
      [zero] "m"(c_zero), [lo] "m"(LO_), [hi] "m"(HI_) \
    : "xmm0", "xmm1", "xmm2", "xmm5", "cc"

static int seq(unsigned kind, uint64_t r, uint64_t a, uint64_t b)
{
    int f;

    switch (kind) {
    case 0:
        __asm__ volatile(LOAD RANGE HI END ARGS(c_lo_d, c_hi_d));
        break;
    case ZERO:
        __asm__ volatile(LOAD RANGE_Z HI END ARGS(c_lo_d, c_hi_d));
        break;
    case SINGLE:
    case SINGLE | OPS:      /* the backend: OPS only matters at halfway */
        if (kind & OPS) {
            __asm__ volatile(LOAD RANGE HI HALF HALFO END
                             ARGS(c_lo_s, c_hi_s));
        } else {
            __asm__ volatile(LOAD RANGE HI HALF HALF1 END
                             ARGS(c_lo_s, c_hi_s));
        }
        break;
    case SINGLE | ZERO:
        __asm__ volatile(LOAD RANGE_Z HI HALF HALF1 END ARGS(c_lo_s, c_hi_s));
        break;
    case SINGLE | ZERO | OPS:
        __asm__ volatile(LOAD RANGE_Z HI HALF HALFO END ARGS(c_lo_s, c_hi_s));
        break;
    default:
        /* OPS without SINGLE: the backend ignores OPS for doubles */
        return seq(kind & ~OPS, r, a, b);
    }
    return f;
}

#elif defined(__aarch64__)
#define SEQ "aarch64 sequence"
/* r, a, b in d0-d2; x16, x17, x30, v31 as TCG_REG_TMP0-2, TCG_VEC_TMP0 */
#define LOAD "fmov d0, %[r]\n fmov d1, %[a]\n fmov d2, %[b]\n mov x16, v0.d[0]\n"
#define ZTEST "tst x16, #0x7fffffffffffffff\n b.eq 7f\n"
#define RANGE_S "ubfx x17, x16, #52, #11\n sub x17, x17, #898\n" \
                "cmp x17, #251\n b.hi 8f\n"
#define RANGE_D "ubfx x17, x16, #52, #11\n sub x17, x17, #2\n" \
                "cmp x17, #0x7fc\n b.hi 8f\n"
#define HALF "eor x17, x16, #0x10000000\n tst x17, #0x1fffffff\n"
#define HALF1 "b.eq 8f\n"
#define HALFO "orr v31.8b, v1.8b, v2.8b\n mov x30, v31.d[0]\n" \
              "csel x30, x30, xzr, eq\n tst x30, #0x1fffffff\n b.ne 8f\n"
#define END "7: mov %w[f], #0\n b 9f\n 8: mov %w[f], #1\n 9:\n"
#define ARGS \
    : [f] "=&r"(f) \
    : [r] "r"(r), [a] "r"(a), [b] "r"(b) \
    : "x16", "x17", "x30", "v0", "v1", "v2", "v31", "cc"

static int seq(unsigned kind, uint64_t r, uint64_t a, uint64_t b)
{
    int f;

    switch (kind & ~(kind & SINGLE ? 0 : OPS)) {
    case 0:
        __asm__ volatile(LOAD RANGE_D END ARGS);
        break;
    case ZERO:
        __asm__ volatile(LOAD ZTEST RANGE_D END ARGS);
        break;
    case SINGLE:
        __asm__ volatile(LOAD RANGE_S HALF HALF1 END ARGS);
        break;
    case SINGLE | OPS:
        __asm__ volatile(LOAD RANGE_S HALF HALFO END ARGS);
        break;
    case SINGLE | ZERO:
        __asm__ volatile(LOAD ZTEST RANGE_S HALF HALF1 END ARGS);
        break;
    default:
        __asm__ volatile(LOAD ZTEST RANGE_S HALF HALFO END ARGS);
        break;
    }
    return f;
}

#else
#error "hfchk: the op has sequences for x86-64 and AArch64 only"
#endif

/* edge-heavy values */
static uint64_t gval(void)
{
    static const uint64_t edge[] = {
        0, 0x0000000000004000ULL, 1, 0x000fffffffffffffULL,
        0x0010000000000000ULL, 0x001fffffffffffffULL, 0x0020000000000000ULL,
        0x0020000000000001ULL, 0x381fffffffffffffULL, 0x3820000000000000ULL,
        0x3820000000000001ULL, 0x47dfffffffffffffULL, 0x47e0000000000000ULL,
        0x7fefffffffffffffULL, 0x7ff0000000000000ULL, 0x7ff8000000000000ULL,
        0x7ff0000000000001ULL, 0x7ff4000000000000ULL, 0x3ff0000010000000ULL,
        0x3ff0000000000000ULL, 0x0000000100000000ULL, 0x8000000000000000ULL,
    };
    uint64_t v;

    switch (rnd() % 8) {
    case 0:
        v = edge[rnd() % (sizeof(edge) / sizeof(edge[0]))];
        break;
    case 1:     /* halfway pattern, random rest */
        v = (rnd() & ~0x1fffffffULL) | 0x10000000;
        break;
    case 2:     /* a single (low 29 bits zero) */
        v = rnd() & ~0x1fffffffULL;
        break;
    case 3:     /* near a limit, a few ulps off */
        v = edge[rnd() % (sizeof(edge) / sizeof(edge[0]))] +
            (rnd() % 5) - 2;
        break;
    case 4:     /* exponent near the single range */
        v = (rnd() & 0x800fffffffffffffULL) |
            (uint64_t)(0x37e + rnd() % 8 + (rnd() & 1) * 0xfc) << 52;
        break;
    case 5:     /* low word only, or high word only */
        v = rnd() & 1 ? rnd() & 0xffffffffULL : rnd() << 32;
        break;
    default:
        v = rnd();
        break;
    }
    return v ^ (rnd() & 1 ? 0x8000000000000000ULL : 0);
}

int main(int argc, char **argv)
{
    uint64_t n = (argc > 1 ? strtoull(argv[1], NULL, 0) : 20) * 1000000;
    uint64_t i, bad = 0, fail[8] = { 0 }, cnt[8] = { 0 };
    unsigned k;

    for (i = 0; i < n; i++) {
        uint64_t r = gval(), a = gval(), b = gval();

        k = rnd() % 8;
        cnt[k]++;
        int x = ref(k, r, a, b), y = seq(k, r, a, b);
        fail[k] += x;
        if (x != y && bad++ < 10) {
            printf("difference: kind %u r %016llx a %016llx b %016llx: "
                   "integer %d, sequence %d\n", k, (unsigned long long)r,
                   (unsigned long long)a, (unsigned long long)b, x, y);
        }
    }
    for (k = 0; k < 8; k++) {
        printf("kind %u: %llu cases, %llu to the helper\n", k,
               (unsigned long long)cnt[k], (unsigned long long)fail[k]);
    }
    printf("hfchk (%s): %llu cases; %llu differences\n", SEQ,
           (unsigned long long)n, (unsigned long long)bad);
    return bad != 0;
}
