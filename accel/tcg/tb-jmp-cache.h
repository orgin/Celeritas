/*
 * The per-CPU TranslationBlock jump cache.
 *
 *  Copyright (c) 2003 Fabrice Bellard
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef ACCEL_TCG_TB_JMP_CACHE_H
#define ACCEL_TCG_TB_JMP_CACHE_H

#include "qemu/rcu.h"
#include "exec/cpu-common.h"

/*
 * Celeritas: 16 bits (QEMU: 12). With 4096 entries a large program (gcc
 * building Lua) kept missing and went to the hash table for 3% of the vCPU;
 * 65536 entries (1.5 MB per CPU) bring that to 1%.
 */
#define TB_JMP_CACHE_BITS 16
#define TB_JMP_CACHE_SIZE (1 << TB_JMP_CACHE_BITS)

/*
 * Invalidated in parallel; all accesses to 'tb' must be atomic.
 * A valid entry is read/written by a single CPU, therefore there is
 * no need for qatomic_rcu_read() and pc is always consistent with a
 * non-NULL value of 'tb'.  Strictly speaking pc is only needed for
 * CF_PCREL, but it's used always for simplicity.
 */
/*
 * Celeritas (2026-11-29): an entry is only valid while the generation of its
 * page's TLB class (page number & 63) is still the one it was stored with;
 * tlb_flush_page_classes() bumps the generation instead of scanning the
 * array. See tb_jmp_class().
 */
#define TB_JMP_CLASSES 64

typedef struct CPUJumpCache {
    struct rcu_head rcu;
    struct {
        TranslationBlock *tb;
        vaddr pc;
        uint64_t gen;
    } array[TB_JMP_CACHE_SIZE];
    uint64_t class_gen[TB_JMP_CLASSES]; /* 64 bits: never wraps */
} CPUJumpCache;

#endif /* ACCEL_TCG_TB_JMP_CACHE_H */
