/*
 * fpconvtest [LFSSTEP] [STFSSTEP]: lfs of every 32-bit pattern and stfs of
 * doubles with every high word (pseudo-random low word, every second one an
 * exact single); prints a checksum of all results. Compare the output with
 * CELERITAS_FPCONV=0 and run it under CELERITAS_FPCONV=check.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

static const char version[] __attribute__((used)) = "$VER: fpconvtest 1.0 (4.12.2026)";
static inline uint64_t mix(uint64_t h, uint64_t v)
{ h ^= v; h *= 0x100000001b3ULL; return h ^ (h >> 29); }
int main(int argc, char **argv)
{
    uint32_t ls = argc > 1 ? strtoul(argv[1], 0, 0) : 1;
    uint32_t ss = argc > 2 ? strtoul(argv[2], 0, 0) : 1;
    uint64_t h1 = 0xcbf29ce484222325ULL, h2 = h1, lcg = 1;
    uint64_t u, n1 = 0, n2 = 0;
    for (u = 0; u < 0x100000000ULL; u += ls) {
        union { uint32_t i; float f; } in; union { double d; uint64_t i; } out;
        double d;
        in.i = (uint32_t)u;
        __asm__ volatile("lfs %0,%1" : "=f"(d) : "m"(in.f));
        out.d = d;
        h1 = mix(h1, out.i); n1++;
    }
    for (u = 0; u < 0x100000000ULL; u += ss) {
        union { double d; uint64_t i; } in; union { uint32_t i; float f; } out;
        lcg = lcg * 6364136223846793005ULL + 1442695040888963407ULL;
        in.i = (u << 32) | (uint32_t)(lcg >> 32);
        if (u & 1) in.i &= ~0x1fffffffULL; /* exact singles too */
        __asm__ volatile("stfs %1,%0" : "=m"(out.f) : "f"(in.d));
        h2 = mix(h2, out.i); n2++;
    }
    printf("lfs %llu values %016llx  stfs %llu values %016llx\n",
           (unsigned long long)n1, (unsigned long long)h1,
           (unsigned long long)n2, (unsigned long long)h2);
    return 0;
}
