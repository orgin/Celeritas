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
 * An indirect jump in translated code remembers where it went last: the
 * guest address, its translation block and the generation of the TLB class
 * of that address's page (valid while unchanged). Generated code checks
 * pc, the block's CF_INVALID and the generation and jumps straight to the
 * block; anything else goes through helper_lookup_tb_site(), which looks
 * the block up as lookup_tb_ptr does and refills the slot.
 */
typedef struct TBSite {
    uint64_t pc;
    TranslationBlock *tb;
    uint32_t *genp;
    uint32_t gen;
} TBSite;

/* the pc of an empty slot: not an address a guest can jump to */
#define TB_SITE_EMPTY UINT64_MAX

/* a new slot (empty), or NULL when none is left until the next tb_flush;
   NULL also when sites are turned off (CELERITAS_TB_SITES=0) */
TBSite *tb_site_new(void);
/* all slots free again (tb_flush) */
void tb_site_reset(void);

#endif
