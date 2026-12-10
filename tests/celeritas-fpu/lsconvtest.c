/*
 * lsconvtest: AmigaOS guest test for the single-precision load and store
 * conversions (lfs, lfsx, lfsu, stfs, stfsx, stfsu).
 *
 * lfs turns every 32-bit word (normal, zero, denormal, Inf, NaN) into a
 * double without rounding; stfs turns every double into a 32-bit word
 * without rounding (bits and, below the single normal range, a shift).
 * The test loads edge words and random words of every class with lfs,
 * and stores edge and random doubles (every exponent region a single
 * can or cannot hold) with stfs, and hashes the results and the updated
 * base registers. The hash must not depend on how the emulator converts:
 * compare runs with CELERITAS_FPCONV=0 (helpers), CELERITAS_FPLS2=0 and
 * the default, and on real hardware.
 *
 *   lsconvtest [count] [seed]   prints "LSCONVTEST seed S count N hash H"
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
        hash = (hash ^ (v & 0xff)) * 16777619u;
        v >>= 8;
    }
}

static void mix64(uint64_t v)
{
    mix32((uint32_t)(v >> 32));
    mix32((uint32_t)v);
}

/* a 32-bit word of a random class */
static uint32_t rword(void)
{
    uint64_t r = rnd();
    uint32_t sign = (uint32_t)(r >> 63) << 31, frac = (uint32_t)r & 0x7fffff;

    switch ((r >> 40) & 7) {
    case 0:
        return sign;                                    /* zero */
    case 1:
        return sign | (frac ? frac : 1);                /* denormal */
    case 2:
        return sign | 0x7f800000;                       /* Inf */
    case 3:
        return sign | 0x7f800000 | (frac ? frac : 1);   /* NaN */
    default:
        return (uint32_t)(r >> 8);                      /* anything */
    }
}

/* a double whose exponent is in or near a single's ranges */
static uint64_t rdouble(void)
{
    uint64_t r = rnd(), sign = r & 0x8000000000000000ull;
    uint64_t frac = rnd() & 0xfffffffffffffull, e;

    switch ((r >> 40) & 7) {
    case 0:
        return sign;                                    /* zero */
    case 1:
        return sign | (frac ? frac : 1);                /* double denormal */
    case 2:
        return sign | 0x7ff0000000000000ull;            /* Inf */
    case 3:
        return sign | 0x7ff0000000000000ull | (frac ? frac : 1);
    case 4:                                             /* single denormal */
        e = 1023 - 160 + (r >> 8) % 40;
        break;
    case 5:                                             /* around 2^-126 */
        e = 1023 - 130 + (r >> 8) % 8;
        break;
    case 6:                                             /* single normal */
        e = 1023 - 126 + (r >> 8) % 254;
        break;
    default:                                            /* too large */
        e = 1023 + 120 + (r >> 8) % 900;
        if (e > 2046) {
            e = 2046;
        }
        break;
    }
    return sign | e << 52 | frac;
}

static uint32_t wbuf[4];

static void load_word(uint32_t w)
{
    uint64_t d;
    uint32_t *p = &wbuf[1];
    double f;

    wbuf[1] = w;
    __asm__ volatile("lfs %0,0(%1)" : "=f"(f) : "b"(p) : "memory");
    memcpy(&d, &f, 8);
    mix64(d);
    __asm__ volatile("lfsx %0,%1,%2" : "=f"(f) : "b"(wbuf), "r"(4) : "memory");
    memcpy(&d, &f, 8);
    mix64(d);
    p = &wbuf[0];
    __asm__ volatile("lfsu %0,4(%1)" : "=f"(f), "+b"(p) : : "memory");
    memcpy(&d, &f, 8);
    mix64(d);
    mix32((uint32_t)((char *)p - (char *)wbuf));
}

static void store_double(uint64_t d)
{
    double f;
    uint32_t *p;

    memcpy(&f, &d, 8);
    __asm__ volatile("stfs %0,4(%1)" : : "f"(f), "b"(wbuf) : "memory");
    mix32(wbuf[1]);
    wbuf[2] = 0;
    __asm__ volatile("stfsx %0,%1,%2" : : "f"(f), "b"(wbuf), "r"(8)
                     : "memory");
    mix32(wbuf[2]);
    wbuf[3] = 0;
    p = &wbuf[2];
    __asm__ volatile("stfsu %1,4(%0)" : "+b"(p) : "f"(f) : "memory");
    mix32(wbuf[3]);
    mix32((uint32_t)((char *)p - (char *)wbuf));
}

int main(int argc, char **argv)
{
    static const uint32_t words[] = {
        0, 0x80000000u, 1, 0x80000001u, 0x007fffffu, 0x807fffffu,
        0x00800000u, 0x80800000u, 0x3f800000u, 0xbf800000u, 0x7f7fffffu,
        0xff7fffffu, 0x7f800000u, 0xff800000u, 0x7f800001u, 0x7fc00000u,
        0xffffffffu, 0x00400000u, 0x80000002u,
    };
    static const uint64_t doubles[] = {
        0, 0x8000000000000000ull, 1, 0x3ff0000000000000ull,
        0x3810000000000000ull, 0x380fffffffffffffull, 0x36a0000000000000ull,
        0x369fffffffffffffull, 0x47efffffe0000000ull, 0x47f0000000000000ull,
        0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000000ull,
        0x7ff0000000000001ull, 0x0010000000000000ull, 0x000fffffffffffffull,
    };
    long n = argc > 1 ? atol(argv[1]) : 1000000;
    unsigned long seed = argc > 2 ? strtoul(argv[2], NULL, 0) : 1;
    long i;
    unsigned k;

    rs = 0x9e3779b97f4a7c15ull ^ seed;
    if (!rs) {
        rs = 1;
    }
    for (k = 0; k < sizeof(words) / sizeof(words[0]); k++) {
        load_word(words[k]);
    }
    for (k = 0; k < sizeof(doubles) / sizeof(doubles[0]); k++) {
        store_double(doubles[k]);
        store_double(doubles[k] ^ 0x8000000000000000ull);
    }
    for (i = 0; i < n; i++) {
        load_word(rword());
        store_double(rdouble());
    }
    printf("LSCONVTEST seed %lu count %ld hash %08lx\n", seed, n,
           (unsigned long)hash);
    return 0;
}
