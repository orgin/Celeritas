/*
 * Celeritas: the guest time base from the virtual clock without a 128-bit
 * divide. Plain C, so tests/celeritas-timebase can check it.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_PPC_CELERITAS_TB_H
#define HW_PPC_CELERITAS_TB_H

#include <stdint.h>

/*
 * muldiv64(ns, freq, 10^9), i.e. (__int128)ns * freq / 10^9 cut to 64 bits,
 * which is a libgcc call (__divti3) on every mftb and mftbu. With
 * ns = s * 10^9 + r (r < 2^30) the quotient is s * freq + r * freq / 10^9:
 * r * freq < 2^62, and s * freq * 10^9 divides exactly, so this is the same
 * value modulo 2^64 for every ns and freq. Both divides are 64-bit ones by
 * a constant, which compilers turn into multiplies.
 */
static inline uint64_t celeritas_ns_to_tb(uint32_t freq, uint64_t ns)
{
    uint64_t s = ns / 1000000000u, r = ns % 1000000000u;
    return s * freq + r * freq / 1000000000u;
}

#endif
