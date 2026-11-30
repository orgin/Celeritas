/*
 * Celeritas accelerator device: memory copies the guest hands to the host.
 * The guest's celaccel.library sends exec's CopyMem/CopyMemQuick here; the
 * host copies with its own memmove instead of the emulated CPU copying word
 * by word. See include/hw/misc/celeritas_accel.h.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "migration/vmstate.h"
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "hw/core/cpu.h"
#include "exec/target_page.h"
#include "system/memory.h"
#include "system/tcg.h"
#include "accel/tcg/probe.h"
#include "accel/tcg/cpu-mmu-index.h"
#include "exec/tlb-flags.h"
#include "hw/misc/celeritas_accel.h"
#include "hw/misc/celeritas_guestmem.h"

#define TYPE_CELERITAS_ACCEL "celeritas-accel"
OBJECT_DECLARE_SIMPLE_TYPE(CAState, CELERITAS_ACCEL)

struct CAState {
    PCIDevice parent_obj;
    MemoryRegion mmio;
    uint64_t copies, refused, bytes, slow;
};

/*
 * Fast path: the guest addresses go through the CPU's own soft TLB, as the
 * guest's loads and stores would (filled from the page tables on a miss,
 * never raising an exception). A write probe also marks the bytes dirty and
 * drops translated code there. Only plain RAM (no flags left) is used;
 * anything else goes the slow way below, or is refused.
 */
static void *tlb_host(CPUState *cpu, int mmu_idx, uint32_t va, int len, bool is_write)
{
    void *host = NULL;
    CPUTLBEntryFull *full;
    int flags = probe_access_full_mmu(cpu_env(cpu), va, len, is_write ? MMU_DATA_STORE : MMU_DATA_LOAD,
                                      mmu_idx, &host, &full);
    return flags == 0 ? host : NULL;
}

/* every page of [va, va+len) is RAM in the soft TLB */
static bool tlb_all_ram(CPUState *cpu, int mmu_idx, uint32_t va, uint32_t len, bool is_write)
{
    size_t page = qemu_target_page_size();
    while (len > 0) {
        uint32_t l = MIN(len, page - (va & (page - 1)));
        if (!tlb_host(cpu, mmu_idx, va, l, is_write)) {
            return false;
        }
        va += l;
        len -= l;
    }
    return true;
}

/* the whole copy through the soft TLB; false (nothing written) when some
   page is not plain RAM there */
static bool tlb_copy(CPUState *cpu, uint32_t dest, uint32_t src, uint32_t len)
{
    size_t page = qemu_target_page_size();
    int mmu_idx = cpu_mmu_index(cpu, false);
    if (!tlb_all_ram(cpu, mmu_idx, src, len, false) || !tlb_all_ram(cpu, mmu_idx, dest, len, true)) {
        return false;
    }
    bool back = dest > src && dest < src + len;
    uint32_t done = 0;
    while (done < len) {
        uint32_t left = len - done, l, s, d;
        if (!back) {
            s = src + done;
            d = dest + done;
            l = MIN(left, MIN(page - (s & (page - 1)), page - (d & (page - 1))));
        } else {
            uint32_t se = src + left, de = dest + left;
            l = MIN(left, MIN(((se - 1) & (page - 1)) + 1, ((de - 1) & (page - 1)) + 1));
            s = se - l;
            d = de - l;
        }
        void *ps = tlb_host(cpu, mmu_idx, s, l, false);
        void *pd = tlb_host(cpu, mmu_idx, d, l, true);
        if (!ps || !pd) {
            return false; /* cannot happen after tlb_all_ram() */
        }
        memmove(pd, ps, l);
        done += l;
    }
    return true;
}

/* One page-sized (or smaller) piece of guest virtual memory as host memory;
   NULL when it is not plain RAM. */
static void *map_piece(CPUState *cpu, uint32_t va, hwaddr len, bool is_write)
{
    size_t page = qemu_target_page_size();
    hwaddr pa = cpu_get_phys_page_debug(cpu, va & ~(page - 1));
    if (pa == -1) {
        return NULL;
    }
    pa += va & (page - 1);
    MemoryRegion *mr;
    hwaddr xlat, l = len;
    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(cpu->as, pa, &xlat, &l, is_write, MEMTXATTRS_UNSPECIFIED);
    if (l < len || !memory_region_is_ram(mr) || (is_write && memory_region_is_rom(mr))) {
        return NULL;
    }
    hwaddr ml = len;
    void *p = address_space_map(cpu->as, pa, &ml, is_write, MEMTXATTRS_UNSPECIFIED);
    if (p && ml < len) {
        address_space_unmap(cpu->as, p, ml, is_write, 0);
        return NULL;
    }
    return p;
}

/* Checks that every page of [va, va+len) can be mapped, before anything is
   written: a copy is done completely or not at all. */
static bool all_ram(CPUState *cpu, uint32_t va, uint32_t len, bool is_write)
{
    size_t page = qemu_target_page_size();
    while (len > 0) {
        uint32_t l = MIN(len, page - (va & (page - 1)));
        void *p = map_piece(cpu, va, l, is_write);
        if (!p) {
            return false;
        }
        address_space_unmap(cpu->as, p, l, is_write, 0);
        va += l;
        len -= l;
    }
    return true;
}

/* slow path: page tables walked by the debug translation, memory mapped
   through the address space */
static bool slow_copy(CPUState *cpu, uint32_t dest, uint32_t src, uint32_t len)
{
    size_t page = qemu_target_page_size();
    if (len == 0) {
        return true;
    }
    if ((uint64_t)dest + len > 0x100000000ull || (uint64_t)src + len > 0x100000000ull) {
        return false;
    }
    if (!all_ram(cpu, src, len, false) || !all_ram(cpu, dest, len, true)) {
        return false;
    }
    /* overlapping with dest after src: copy from the end, like memmove */
    bool back = dest > src && dest < src + len;
    uint32_t done = 0;
    while (done < len) {
        uint32_t left = len - done, l, s, d;
        if (!back) {
            s = src + done;
            d = dest + done;
            l = MIN(left, MIN(page - (s & (page - 1)), page - (d & (page - 1))));
        } else {
            /* the last bytes not yet copied, up to page starts */
            uint32_t se = src + left, de = dest + left;
            uint32_t ps = (se - 1) & (page - 1), pd = (de - 1) & (page - 1);
            l = MIN(left, MIN(ps + 1, pd + 1));
            s = se - l;
            d = de - l;
        }
        void *ps = map_piece(cpu, s, l, false);
        void *pd = map_piece(cpu, d, l, true);
        if (ps && pd) {
            memmove(pd, ps, l);
        }
        if (ps) {
            address_space_unmap(cpu->as, ps, l, false, l);
        }
        if (pd) {
            /* marks the bytes dirty: translated code there is dropped,
               the display sees changes in video memory */
            address_space_unmap(cpu->as, pd, l, true, l);
        }
        if (!ps || !pd) {
            return false; /* cannot happen after all_ram() */
        }
        done += l;
    }
    return true;
}

/* CELERITAS_ACCEL_TLB=0: always the slow path (for comparisons) */
static bool use_tlb(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("CELERITAS_ACCEL_TLB");
        on = tcg_enabled() && !(e && *e == '0');
    }
    return on;
}

static bool ca_copy(CAState *s, CPUState *cpu, uint32_t dest, uint32_t src, uint32_t len)
{
    if (len == 0) {
        return true;
    }
    if ((uint64_t)dest + len > 0x100000000ull || (uint64_t)src + len > 0x100000000ull) {
        return false;
    }
    if (use_tlb() && tlb_copy(cpu, dest, src, len)) {
        return true;
    }
    if (!celeritas_guest_can_access(cpu, src, len, false) || !celeritas_guest_can_access(cpu, dest, len, true)) {
        s->refused++;
        return false; /* the guest's own copy then faults as it should */
    }
    s->slow++;
    return slow_copy(cpu, dest, src, len);
}

static uint64_t ca_read(void *opaque, hwaddr addr, unsigned size)
{
    switch (addr) {
    case CA_REG_MAGIC:
        return CA_MAGIC;
    case CA_REG_VERSION:
        return CA_VERSION;
    }
    return 0;
}

static void ca_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    CAState *s = opaque;
    CPUState *cpu = current_cpu;
    if (addr != CA_REG_COPY || !cpu) {
        return;
    }
    uint32_t w[CA_CP_WORDS], dest, src, len;
    /* the request block (on the guest's stack): through the soft TLB when
       it is RAM within one page, else the debug way */
    uint8_t *blk = NULL;
    int mmu_idx = cpu_mmu_index(cpu, false);
    if (use_tlb() && (val & (qemu_target_page_size() - 1)) + sizeof w <= qemu_target_page_size()) {
        blk = tlb_host(cpu, mmu_idx, val, sizeof w, true);
    }
    if (blk) {
        dest = ldl_be_p(blk + 4 * CA_CP_DEST);
        src = ldl_be_p(blk + 4 * CA_CP_SRC);
        len = ldl_be_p(blk + 4 * CA_CP_LEN);
    } else {
        if (cpu_memory_rw_debug(cpu, val, w, sizeof w, false)) {
            return;
        }
        dest = be32_to_cpu(w[CA_CP_DEST]);
        src = be32_to_cpu(w[CA_CP_SRC]);
        len = be32_to_cpu(w[CA_CP_LEN]);
    }
    bool ok = ca_copy(s, cpu, dest, src, len);
    uint32_t st = ok ? CA_DONE : CA_REFUSED;
    if (blk) {
        stl_be_p(blk + 4 * CA_CP_STATUS, st);
    } else {
        st = cpu_to_be32(st);
        cpu_memory_rw_debug(cpu, val + 4 * CA_CP_STATUS, &st, 4, true);
    }
    if (ok) {
        s->copies++;
        s->bytes += len;
    } else {
        s->refused++;
    }
}

static const MemoryRegionOps ca_ops = {
    .read = ca_read,
    .write = ca_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void ca_realize(PCIDevice *dev, Error **errp)
{
    CAState *s = CELERITAS_ACCEL(dev);
    memory_region_init_io(&s->mmio, OBJECT(s), &ca_ops, s, "celeritas-accel", 0x1000);
    pci_register_bar(dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->mmio);
}

/* no state of its own besides the PCI device (the counters are statistics) */
static const VMStateDescription ca_vmstate = {
    .name = "celeritas-accel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, CAState),
        VMSTATE_END_OF_LIST()
    },
};

static void ca_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    k->realize = ca_realize;
    k->vendor_id = CA_VENDOR_ID;
    k->device_id = CA_DEVICE_ID;
    k->revision = 1;
    k->class_id = PCI_CLASS_OTHERS;
    dc->desc = "Celeritas accelerator (memory copies done by the host)";
    dc->vmsd = &ca_vmstate;
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo ca_info = {
    .name = TYPE_CELERITAS_ACCEL,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(CAState),
    .class_init = ca_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void ca_register_types(void)
{
    type_register_static(&ca_info);
}

type_init(ca_register_types)
