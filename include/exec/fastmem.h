/*
 * Celeritas fastmem: guest loads and stores straight into a host arena
 * (accel/tcg/fastmem.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef EXEC_FASTMEM_H
#define EXEC_FASTMEM_H

#include "exec/tlb-common.h"
#include "exec/vaddr.h"


/* set at TCG start unless CELERITAS_FASTMEM=0 (Linux and Windows x86-64 hosts) */
extern bool fastmem_on;

/* CELERITAS_FASTMEM=check: every direct access is checked first */
extern bool fastmem_check;
/*
 * the target's page-table walk for the check, without side effects (no
 * referenced/changed bits, no exception): physical address and PAGE_* rights
 */
extern bool (*fastmem_xlate)(CPUState *cpu, vaddr addr, int mmu_idx,
                             uint64_t *phys, int *prot);

bool fastmem_wanted(void);
void fastmem_global_init(void);
void fastmem_cpu_init(CPUState *cpu);
void fastmem_fill(CPUState *cpu, int mmu_idx, vaddr page,
                  const CPUTLBEntry *e, const CPUTLBEntryFull *full);
void fastmem_flush_idx(CPUState *cpu, int mmu_idx);
void fastmem_flush_page(CPUState *cpu, int mmu_idx, vaddr page);
void fastmem_flush_range(CPUState *cpu, int mmu_idx, vaddr addr, vaddr len);
void fastmem_tlbie(CPUState *cpu, const vaddr *pages, int n);
void fastmem_reset_dirty(CPUState *cpu, uintptr_t start, uintptr_t length);

#endif
