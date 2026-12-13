/*
 * Celeritas devices: may the guest's current mode access its memory there?
 *
 * The devices read and write guest virtual memory on the guest program's
 * behalf. Their fast paths go through the guest CPU's soft TLB, which
 * honours page protection; their slow paths use the debug translation,
 * which does not. Before a slow path touches a page, this checks that
 * the guest itself could access it (mapped, and readable or writable in
 * the CPU's current mode), so a protected page makes the call fail as
 * the guest's own access would.
 *
 * Only RAM passes: a page that is I/O (TLB_MMIO, which includes ROM
 * devices on write) or read-only memory on write (TLB_DISCARD_WRITE,
 * which the probe already reports as TLB_MMIO; named for clarity) is
 * refused. Otherwise the debug access would dispatch to a device, which
 * may be the calling device's own lockless BAR (no re-entrancy guard
 * there): a request whose output is aimed at its own register would
 * recurse until the host stack overflows.
 *
 * Without TCG there is no soft TLB to ask, so nothing passes: the devices
 * refuse (the accelerator's guest library then does the work itself;
 * celfs and celeritas-net need TCG, as every Celeritas machine runs it).
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MISC_CELERITAS_GUESTMEM_H
#define HW_MISC_CELERITAS_GUESTMEM_H

#include "hw/core/cpu.h"
#include "exec/target_page.h"
#include "system/tcg.h"
#include "accel/tcg/probe.h"
#include "accel/tcg/cpu-mmu-index.h"
#include "exec/tlb-flags.h"

static inline bool celeritas_guest_can_access(CPUState *cpu, uint32_t va, uint64_t len, bool is_write)
{
    if (len == 0) {
        return true;
    }
    if (!tcg_enabled()) {
        return false;
    }
    if ((uint64_t)va + len > 0x100000000ull) {
        return false;
    }
    uint32_t page = qemu_target_page_size();
    int mmu_idx = cpu_mmu_index(cpu, false);
    uint64_t end = (uint64_t)va + len;
    for (uint64_t a = va; a < end;) {
        uint32_t l = (uint32_t)MIN(end - a, page - (a & (page - 1)));
        void *host = NULL;
        CPUTLBEntryFull *full;
        int flags = probe_access_full_mmu(cpu_env(cpu), (vaddr)a, l, is_write ? MMU_DATA_STORE : MMU_DATA_LOAD,
                                          mmu_idx, &host, &full);
        if (flags & (TLB_INVALID_MASK | TLB_MMIO | (is_write ? TLB_DISCARD_WRITE : 0))) {
            return false;
        }
        a += l;
    }
    return true;
}

#endif
