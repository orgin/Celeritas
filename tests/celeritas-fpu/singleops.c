/*
 * singleops: host test of the inline path's single-operand rule
 * (gen_hf_inline() in target/ppc/translate/fp-impl.c.inc,
 * CELERITAS_HF_SINGLEOPS: fadds and fsubs by default, fmuls and fdivs with
 * =all; all four are tested here). For these operations the inline
 * path runs the operation in double precision, rounds the double to single
 * (frsp) and sends a result to the helper only when it is out of range or
 * when its double is halfway between two singles and an operand is not a
 * single. With two single operands, double rounding is harmless for
 * + - * / (53 >= 2*24+2), so the result must equal the operation done
 * directly in single precision.
 *
 * On AArch64 the rule is the instruction sequence the TCG backend emits for
 * it (and, movz + cmp + cset, orr, tst + cset, and, cbnz); elsewhere it is
 * the same steps in C. Build and run on the host (or under qemu-aarch64):
 *   cc -O2 -ffp-contract=off -o singleops singleops.c && ./singleops [millions]
 *   aarch64-linux-gnu-gcc -O2 -ffp-contract=off -static -o singleops-a64 \
 *       singleops.c && qemu-aarch64 ./singleops-a64
 * The last line must say "0 differences".
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static uint64_t rs = 0x9e3779b97f4a7c15ULL;
static uint64_t rnd(void)
{
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return rs;
}

static double dd(uint64_t x) { double d; memcpy(&d, &x, 8); return d; }
static uint64_t uu(double d) { uint64_t x; memcpy(&x, &d, 8); return x; }
static float ff(uint32_t x) { float f; memcpy(&f, &x, 4); return f; }

/* the rule: 1 = to the helper (result halfway and an operand not single) */
static int rule(uint64_t r, uint64_t a, uint64_t b)
{
#if defined(__aarch64__)
    uint64_t e, h, d, t;

    __asm__ volatile("and %[e], %[r], #0x1fffffff\n"
                     "movz %[t], #0x1000, lsl #16\n"
                     "cmp %[e], %[t]\n"
                     "cset %w[h], eq\n"
                     "orr %[d], %[a], %[b]\n"
                     "tst %[d], #0x1fffffff\n"
                     "cset %w[d], ne\n"
                     "and %[h], %[h], %[d]\n"
                     "mov %[t], #0\n"
                     "cbnz %[h], 1f\n"
                     "b 2f\n"
                     "1: mov %[t], #1\n"
                     "2:\n"
                     : [e] "=&r"(e), [h] "=&r"(h), [d] "=&r"(d), [t] "=&r"(t)
                     : [r] "r"(r), [a] "r"(a), [b] "r"(b)
                     : "cc");
    return (int)t;
#else
    return (r & 0x1fffffff) == 0x10000000 && ((a | b) & 0x1fffffff);
#endif
}

/* the inline path for single op (0 add, 1 sub, 2 mul, 3 div); -1: helper */
static int64_t inline_path(int op, uint64_t a, uint64_t b)
{
    volatile double x = dd(a), y = dd(b);
    uint64_t r, e;

    switch (op) {
    case 0: r = uu(x + y); break;
    case 1: r = uu(x + dd(b ^ (1ULL << 63))); break;
    case 2: r = uu(x * y); break;
    default: r = uu(x / y); break;
    }
    e = (r >> 52) & 0x7ff;
    if (op < 2 && !(r << 1)) {
        e = 1023;
    }
    if (e - (1023 - 125) > 251) {
        return -1;
    }
    if (rule(r, a, b)) {
        return -1;
    }
    return (int64_t)uu((double)(float)dd(r));
}

/* a single: random, all ones, few bits with the last bit, one bit, zero */
static uint32_t gsingle(int e)
{
    uint32_t m;

    switch (rnd() % 6) {
    case 0: m = rnd() & 0x7fffff; break;
    case 1: m = 0x7fffff; break;
    case 2: m = ((uint32_t)rnd() & (0x7fffffu << (rnd() % 23))) | 1; break;
    case 3: m = 1u << (rnd() % 23); break;
    case 4: m = 1; break;
    default: m = 0; break;
    }
    if (e < 1) {
        e = 1;
    } else if (e > 254) {
        e = 254;
    }
    return (uint32_t)(rnd() & 1) << 31 | (uint32_t)e << 23 | m;
}

int main(int argc, char **argv)
{
    uint64_t n = (argc > 1 ? strtoull(argv[1], NULL, 0) : 20) * 1000000;
    uint64_t i, bad = 0, fast = 0, half = 0, nonsingle_half = 0;

    for (i = 0; i < n; i++) {
        int op = rnd() % 4, e = 1 + rnd() % 254;
        int dist = rnd() & 1 ? 20 + rnd() % 11 : rnd() % 60;
        uint32_t sa = gsingle(e);
        uint32_t sb = gsingle(rnd() & 1 ? e - dist : e + dist);
        uint64_t a = uu((double)ff(sa)), b = uu((double)ff(sb));
        volatile float fa = ff(sa), fb = ff(sb), fr;
        int64_t r;

        if (rnd() % 16 == 0) {
            /* an operand that is not a single: halfway goes to the helper */
            b ^= 1ULL << (rnd() % 29);
            r = inline_path(op, a, b);
            {
                volatile double x = dd(a), y = dd(b);
                uint64_t d = op == 0 ? uu(x + y) : op == 1 ? uu(x - y) :
                             op == 2 ? uu(x * y) : uu(x / y);
                if ((d & 0x1fffffff) == 0x10000000) {
                    nonsingle_half++;
                    if (r != -1) {
                        if (bad++ < 10) {
                            printf("non-single halfway kept: op %d %016llx %016llx\n",
                                   op, (unsigned long long)a, (unsigned long long)b);
                        }
                    }
                }
            }
            continue;
        }
        r = inline_path(op, a, b);
        if (r == -1) {
            continue;
        }
        fast++;
        switch (op) {
        case 0: fr = fa + fb; break;
        case 1: fr = fa - fb; break;
        case 2: fr = fa * fb; break;
        default: fr = fa / fb; break;
        }
        {
            volatile double x = dd(a), y = dd(b);
            uint64_t d = op == 0 ? uu(x + y) : op == 1 ? uu(x - y) :
                         op == 2 ? uu(x * y) : uu(x / y);
            half += (d & 0x1fffffff) == 0x10000000;
        }
        if ((uint64_t)r != uu((double)fr)) {
            if (bad++ < 10) {
                printf("difference: op %d %08x %08x inline %016llx single %016llx\n",
                       op, sa, sb, (unsigned long long)r,
                       (unsigned long long)uu((double)fr));
            }
        }
    }
    printf("singleops (%s): %llu cases, %llu inline, %llu of them halfway "
           "doubles, %llu non-single halfway cases sent to the helper; "
           "%llu differences\n",
#if defined(__aarch64__)
           "aarch64 sequence",
#else
           "C sequence",
#endif
           (unsigned long long)n, (unsigned long long)fast,
           (unsigned long long)half, (unsigned long long)nonsingle_half,
           (unsigned long long)bad);
    return bad != 0;
}
