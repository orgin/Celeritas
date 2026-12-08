/*
 * tbtest: checks celeritas_ns_to_tb (include/hw/ppc/celeritas_tb.h), the
 * time base from the virtual clock, against QEMU's muldiv64 formula,
 * (__int128)ns * freq / 10^9 cut to 64 bits:
 *   - edge values of ns (0, around multiples of 10^9, 2^31, 2^32, 2^62,
 *     2^63, 2^64 - 1) with edge and common time base frequencies;
 *   - random ns (every bit length) and random frequencies.
 *
 *   cc -O2 -Iinclude -o tbtest tests/celeritas-timebase/tbtest.c
 *   ./tbtest [ROUNDS]
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include "hw/ppc/celeritas_tb.h"

static unsigned long long seed = 88172645463325252ull;
static uint64_t rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed;
}

static uint64_t ref(uint32_t freq, uint64_t ns)
{
    return (__int128_t)ns * freq / 1000000000;   /* QEMU's muldiv64 */
}

static long bad;
static void check(uint32_t freq, uint64_t ns)
{
    uint64_t a = celeritas_ns_to_tb(freq, ns), b = ref(freq, ns);
    if (a != b && bad++ < 10) {
        printf("freq %u ns %llu: %llu, muldiv64 %llu\n", freq, (unsigned long long)ns, (unsigned long long)a,
               (unsigned long long)b);
    }
}

int main(int argc, char **argv)
{
    long rounds = argc > 1 ? atol(argv[1]) : 100000000;
    static const uint32_t freqs[] = { 1, 2, 999999999, 1000000000, 1000000001, 16666666, 25000000, 33333333,
                                      33333000, 41666666, 50000000, 66666666, 100000000, 512000000,
                                      0x7fffffff, 0x80000000u, 0xfffffffeu, 0xffffffffu };
    long n = 0;
    for (unsigned f = 0; f < sizeof freqs / sizeof freqs[0]; f++) {
        for (int k = 0; k < 64; k++) {
            uint64_t p = 1ull << k;
            for (int d = -3; d <= 3; d++) {
                check(freqs[f], p + d);
                check(freqs[f], -p + d);
                n += 2;
            }
        }
        for (uint64_t s = 0; s < 100000; s++) {
            for (int d = -2; d <= 2; d++) {
                check(freqs[f], s * 1000000000ull + d);
                check(freqs[f], (rnd() >> 30) * 1000000000ull + d);
                n += 2;
            }
        }
    }
    for (long i = 0; i < rounds; i++) {
        uint64_t ns = rnd() >> (rnd() % 64);
        uint32_t freq = (uint32_t)(rnd() >> (rnd() % 32 + 32));
        check(freq, ns);
        n++;
    }
    printf("%ld values checked, %ld differ\n%s\n", n, bad, bad ? "FAILED" : "ALL PASSED");
    return bad != 0;
}
