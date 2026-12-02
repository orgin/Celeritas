/*
 * Celeritas: per-site caches for indirect jumps (see accel/tcg/cpu-exec.c).
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef EXEC_TB_SITE_H
#define EXEC_TB_SITE_H

#include "exec/translation-block.h"

/*
 * An indirect jump in translated code remembers where it went last (and
 * the target before that): the guest address, its translation block and
 * the generation of the TLB class of that address's page (valid while
 * unchanged). Generated code checks
 * pc, the block's CF_INVALID and the generation and jumps straight to the
 * block; anything else goes through helper_lookup_tb_site(), which looks
 * the block up as lookup_tb_ptr does and refills the slot.
 */
typedef struct TBSite {
    uint64_t pc;
    TranslationBlock *tb;
    uint64_t *genp;
    uint64_t gen;
    /* the target before (a return alternating between two callers, an
       interface call with two targets): tried when the first misses */
    uint64_t pc2;
    TranslationBlock *tb2;
    uint64_t *genp2;
    uint64_t gen2;
    uint64_t from;   /* guest address of the jump (statistics) */
    uint64_t misses; /* statistics (CELERITAS_TB_STATS=1) */
} TBSite;

/*
 * Behind every site: one direct-mapped table for all indirect jumps,
 * indexed by target address, checked in generated code when both of a
 * site's entries miss (a return to one of eight callers, an unrolled loop
 * calling one function). Filled by helper_lookup_tb_site, emptied with the
 * sites (tb_flush). CELERITAS_TB_TABLE=0 turns it off.
 */
typedef struct TBEntry {
    uint64_t pc;
    TranslationBlock *tb;
    uint64_t *genp;
    uint64_t gen;
} TBEntry;
#define TB_TABLE_BITS 12
extern TBEntry tb_table[1 << TB_TABLE_BITS];
int tb_table_on(void);

/* the pc of an empty slot: not an address a guest can jump to */
#define TB_SITE_EMPTY UINT64_MAX

/* a new slot (empty), or NULL when none is left until the next tb_flush;
   NULL also when sites are turned off (CELERITAS_TB_SITES=0) */
TBSite *tb_site_new(void);
/* all slots free again (tb_flush) */
void tb_site_reset(void);

#endif
