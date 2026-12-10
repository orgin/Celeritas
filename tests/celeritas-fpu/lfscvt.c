/*
 * lfscvt: lfs through the host's single-to-double conversion (cvtss2sd,
 * what TCG's fcvts2d emits on x86-64), with the quiet bit of a signaling
 * NaN cleared again, against the exact conversion lfs defines, for all
 * 2^32 words. x86-64 hosts:
 *
 *   cc -O2 -mavx -o lfscvt lfscvt.c && ./lfscvt
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <immintrin.h>
static uint64_t ref(uint32_t x) {
    uint64_t s = (uint64_t)(x >> 31) << 63; uint32_t e = (x >> 23) & 0xff, f = x & 0x7fffff;
    if (e == 0xff) return s | 0x7ff0000000000000ull | (uint64_t)f << 29;
    if (e) return s | (uint64_t)(e - 127 + 1023) << 52 | (uint64_t)f << 29;
    if (!f) return s;
    int p = 31 - __builtin_clz(f);           /* leading bit, 0..22: f * 2^-149 */
    uint64_t m = ((uint64_t)f << (52 - p)) & 0xfffffffffffffull;
    return s | (uint64_t)(p - 149 + 1023) << 52 | m;
}
int main(void) {
    uint64_t bad = 0;
    for (uint64_t i = 0; i < (1ull << 32); i++) {
        uint32_t x = (uint32_t)i; float f; uint64_t d;
        memcpy(&f, &x, 4);
        __m128d r = _mm_cvtss_sd(_mm_setzero_pd(), _mm_set_ss(f));
        double dd = _mm_cvtsd_f64(r); memcpy(&d, &dd, 8);
        if ((x & 0x7fc00000) == 0x7f800000) d &= ~(1ull << 51);
        if (d != ref(x)) { if (bad < 3) printf("x %08x got %016llx ref %016llx\n", x, (unsigned long long)d, (unsigned long long)ref(x)); bad++; }
    }
    printf("lfscvt: 2^32 words, %llu differences\n", (unsigned long long)bad);
    return bad != 0;
}
