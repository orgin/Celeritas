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
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "hw/core/cpu.h"
#include "exec/target_page.h"
#include "system/memory.h"
#include "hw/misc/celeritas_accel.h"

#define TYPE_CELERITAS_ACCEL "celeritas-accel"
OBJECT_DECLARE_SIMPLE_TYPE(CAState, CELERITAS_ACCEL)

struct CAState {
    PCIDevice parent_obj;
    MemoryRegion mmio;
    uint64_t copies, refused, bytes;
};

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

static bool ca_copy(CPUState *cpu, uint32_t dest, uint32_t src, uint32_t len)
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
    uint32_t w[CA_CP_WORDS];
    if (cpu_memory_rw_debug(cpu, val, w, sizeof w, false)) {
        return;
    }
    bool ok = ca_copy(cpu, be32_to_cpu(w[CA_CP_DEST]), be32_to_cpu(w[CA_CP_SRC]), be32_to_cpu(w[CA_CP_LEN]));
    uint32_t st = cpu_to_be32(ok ? CA_DONE : CA_REFUSED);
    cpu_memory_rw_debug(cpu, val + 4 * CA_CP_STATUS, &st, 4, true);
    if (ok) {
        s->copies++;
        s->bytes += be32_to_cpu(w[CA_CP_LEN]);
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
