/*
 * Celeritas file system device: the guest's celfs handler sends AmigaDOS
 * file system work here, and the host does it on the disk image with the
 * FFS engine (hw/misc/celeritas_ffs.c). The disk is the same block backend
 * the emulated IDE drive uses (property "drive", the -drive id), so stock
 * QEMU and Celeritas run from the same image. See
 * include/hw/misc/celeritas_fs.h.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "hw/core/cpu.h"
#include "hw/core/qdev-properties.h"
#include "exec/target_page.h"
#include "system/block-backend.h"
#include "system/tcg.h"
#include "accel/tcg/probe.h"
#include "accel/tcg/cpu-mmu-index.h"
#include "exec/tlb-flags.h"
#include "hw/misc/celeritas_fs.h"
#include "hw/misc/celeritas_ffs.h"

#define TYPE_CELERITAS_FS "celeritas-fs"
OBJECT_DECLARE_SIMPLE_TYPE(CFState, CELERITAS_FS)

struct CFState {
    PCIDevice parent_obj;
    MemoryRegion mmio;
    char *drive;
    char *devname;      /* the AmigaOS device and unit the drive is */
    uint32_t unit;
    BlockBackend *blk;
    FFSVol *vol[CF_MAX_VOLUMES];
    uint64_t calls;
};

/* ---- guest memory, through the guest CPU's MMU ---- */

static void *guest_page(CPUState *cpu, uint32_t va, uint32_t len, bool write)
{
    if (!tcg_enabled()) {
        return NULL;
    }
    void *host = NULL;
    CPUTLBEntryFull *full;
    int flags = probe_access_full_mmu(cpu_env(cpu), va, len,
                                      write ? MMU_DATA_STORE : MMU_DATA_LOAD,
                                      cpu_mmu_index(cpu, false), &host, &full);
    return flags == 0 ? host : NULL;
}

static bool guest_rw(CPUState *cpu, uint32_t va, void *buf, uint32_t len, bool write)
{
    uint32_t page = qemu_target_page_size();
    uint8_t *b = buf;
    while (len > 0) {
        uint32_t n = MIN(len, page - (va & (page - 1)));
        void *h = guest_page(cpu, va, n, write);
        if (h) {
            if (write) {
                memcpy(h, b, n);
            } else {
                memcpy(b, h, n);
            }
        } else if (cpu_memory_rw_debug(cpu, va, b, n, write)) {
            return false;
        }
        va += n;
        b += n;
        len -= n;
    }
    return true;
}

static bool guest_string(CPUState *cpu, uint32_t va, char *out, uint32_t size)
{
    for (uint32_t i = 0; i < size; i++) {
        if (!guest_rw(cpu, va + i, &out[i], 1, false)) {
            return false;
        }
        if (!out[i]) {
            return true;
        }
    }
    out[size - 1] = 0;
    return false;
}

/* ---- disk ---- */

static int disk_io(void *opaque, uint64_t off, void *buf, uint32_t len, bool write)
{
    CFState *s = opaque;
    int r = write ? blk_pwrite(s->blk, off, len, buf, 0) : blk_pread(s->blk, off, len, buf, 0);
    return r < 0 ? -1 : 0;
}

static void put_info(CPUState *cpu, uint32_t va, const FFSInfo *fi)
{
    uint8_t b[CF_IN_BYTES];
    memset(b, 0, sizeof b);
    uint32_t w[11] = { fi->key, (uint32_t)fi->type, fi->real_key, fi->protect,
                       (uint32_t)(fi->size >> 32), (uint32_t)fi->size, fi->blocks,
                       fi->date.days, fi->date.mins, fi->date.ticks, fi->parent };
    for (int i = 0; i < 11; i++) {
        stl_be_p(b + 4 * i, w[i]);
    }
    memcpy(b + CF_IN_NAME_OFF, fi->name, sizeof fi->name);
    memcpy(b + CF_IN_COMMENT_OFF, fi->comment, sizeof fi->comment);
    guest_rw(cpu, va, b, sizeof b, true);
}

/* ---- calls ---- */

static int cf_call(CFState *s, CPUState *cpu, uint32_t *rq)
{
    uint32_t op = rq[CF_RQ_OP], vi = rq[CF_RQ_VOL];
    uint32_t *a = &rq[CF_RQ_A0], *r = &rq[CF_RQ_R0];
    char name[512];
    FFSInfo fi;
    int e;

    if (op == CF_OP_MOUNT) {
        if (!s->blk) {
            s->blk = blk_by_name(s->drive ? s->drive : "");
            if (!s->blk) {
                error_report("celeritas-fs: no drive '%s'", s->drive ? s->drive : "");
                return FFS_ERR_NOT_A_DOS_DISK;
            }
        }
        /* only partitions of our drive: the guest's device name and unit */
        char dev[64];
        if (!guest_string(cpu, rq[CF_RQ_NAME], dev, sizeof dev) ||
            strcasecmp(dev, s->devname ? s->devname : "a1ide.device") || (a[5] >> 8) != s->unit) {
            return FFS_ERR_NO_DISK;
        }
        for (vi = 0; vi < CF_MAX_VOLUMES && s->vol[vi]; vi++) {
        }
        if (vi == CF_MAX_VOLUMES) {
            return FFS_ERR_NO_FREE_STORE;
        }
        uint64_t off = ((uint64_t)a[0] << 32) | a[1];
        FFSVol *v = ffs_mount(disk_io, s, off, a[2], a[3], a[4], (a[5] & CF_MOUNT_READONLY) != 0, &e);
        if (!v) {
            return e;
        }
        s->vol[vi] = v;
        r[0] = vi;
        r[1] = ffs_dostype(v);
        r[2] = ffs_root_key(v);
        return FFS_OK;
    }
    if (vi >= CF_MAX_VOLUMES || !s->vol[vi]) {
        return FFS_ERR_NOT_A_DOS_DISK;
    }
    FFSVol *v = s->vol[vi];
    switch (op) {
    case CF_OP_UNMOUNT:
        ffs_unmount(v);
        s->vol[vi] = NULL;
        return FFS_OK;
    case CF_OP_VOLINFO: {
        uint32_t tot, used, bs;
        memset(&fi, 0, sizeof fi);
        e = ffs_volume_info(v, fi.name, sizeof fi.name, &fi.date, &tot, &used, &bs);
        if (e) {
            return e;
        }
        fi.key = ffs_root_key(v);
        fi.type = FFS_ST_ROOT;
        fi.size = tot;
        fi.blocks = used;
        r[0] = bs;
        r[1] = ffs_writable(v);
        put_info(cpu, rq[CF_RQ_BUF], &fi);
        return FFS_OK;
    }
    case CF_OP_LOCATE:
        if (!guest_string(cpu, rq[CF_RQ_NAME], name, sizeof name)) {
            return FFS_ERR_INVALID_COMPONENT_NAME;
        }
        return ffs_locate(v, a[0], name, &r[0]);
    case CF_OP_EXAMINE:
        e = ffs_examine(v, a[0], &fi);
        if (!e) {
            put_info(cpu, rq[CF_RQ_BUF], &fi);
        }
        return e;
    case CF_OP_DIRNEXT: {
        uint64_t cur = ((uint64_t)a[1] << 32) | a[2];
        e = ffs_dir_next(v, a[0], &cur, &fi);
        if (!e) {
            r[0] = cur >> 32;
            r[1] = (uint32_t)cur;
            put_info(cpu, rq[CF_RQ_BUF], &fi);
        }
        return e;
    }
    case CF_OP_PARENT:
        return ffs_parent(v, a[0], &r[0]);
    case CF_OP_READ: {
        uint64_t pos = ((uint64_t)a[1] << 32) | a[2];
        uint32_t len = rq[CF_RQ_LEN], va = rq[CF_RQ_BUF], total = 0;
        uint32_t csize = MIN(len, 1u << 20);
        g_autofree uint8_t *chunk = g_malloc(csize ? csize : 1);
        r[0] = 0;
        while (len > 0) {
            uint32_t n = MIN(len, csize), done;
            e = ffs_read(v, a[0], pos, chunk, n, &done);
            if (e) {
                return e;
            }
            if (done && !guest_rw(cpu, va, chunk, done, true)) {
                return FFS_ERR_NO_FREE_STORE;
            }
            total += done;
            r[0] = total;
            if (done < n) {
                break;
            }
            pos += done;
            va += done;
            len -= done;
        }
        return FFS_OK;
    }
    case CF_OP_READLINK: {
        char link[1024];
        e = ffs_read_softlink(v, a[0], link, sizeof link);
        if (e) {
            return e;
        }
        uint32_t n = strlen(link) + 1;
        if (n > rq[CF_RQ_LEN]) {
            return FFS_ERR_OBJECT_TOO_LARGE;
        }
        guest_rw(cpu, rq[CF_RQ_BUF], link, n, true);
        return FFS_OK;
    }
    }

    /* ---- writing ---- */
    FFSDate now = { a[3], a[4], a[5] };
    uint32_t parent;
    const char *leaf;
    switch (op) {
    case CF_OP_CREATE:
        if (!guest_string(cpu, rq[CF_RQ_NAME], name, sizeof name)) {
            return FFS_ERR_INVALID_COMPONENT_NAME;
        }
        e = ffs_split_path(v, a[0], name, &parent, &leaf);
        return e ? e : ffs_create(v, parent, leaf, (int32_t)a[1], &now, &r[0]);
    case CF_OP_WRITE: {
        uint64_t pos = ((uint64_t)a[1] << 32) | a[2];
        uint32_t len = rq[CF_RQ_LEN], va = rq[CF_RQ_BUF], total = 0;
        uint8_t chunk[65536];
        r[0] = 0;
        while (len > 0) {
            uint32_t n = MIN(len, (uint32_t)sizeof chunk), done;
            if (!guest_rw(cpu, va, chunk, n, false)) {
                return FFS_ERR_NO_FREE_STORE;
            }
            e = ffs_write(v, a[0], pos, chunk, n, &now, &done);
            total += done;
            r[0] = total;
            if (e) {
                return e;
            }
            pos += done;
            va += done;
            len -= done;
        }
        return FFS_OK;
    }
    case CF_OP_SETSIZE:
        return ffs_set_size(v, a[0], ((uint64_t)a[1] << 32) | a[2], &now);
    case CF_OP_DELETE:
        if (!guest_string(cpu, rq[CF_RQ_NAME], name, sizeof name)) {
            return FFS_ERR_INVALID_COMPONENT_NAME;
        }
        e = ffs_split_path(v, a[0], name, &parent, &leaf);
        return e ? e : ffs_delete(v, parent, leaf, &now);
    case CF_OP_RENAME: {
        char name2[512];
        uint32_t parent2;
        const char *leaf2;
        if (!guest_string(cpu, rq[CF_RQ_NAME], name, sizeof name) ||
            !guest_string(cpu, rq[CF_RQ_NAME2], name2, sizeof name2)) {
            return FFS_ERR_INVALID_COMPONENT_NAME;
        }
        e = ffs_split_path(v, a[0], name, &parent, &leaf);
        if (!e) {
            e = ffs_split_path(v, a[1], name2, &parent2, &leaf2);
        }
        return e ? e : ffs_rename(v, parent, leaf, parent2, leaf2, &now);
    }
    case CF_OP_SETPROT:
        return ffs_set_protect(v, a[0], a[1]);
    case CF_OP_SETCOMMENT:
        if (!guest_string(cpu, rq[CF_RQ_NAME], name, sizeof name)) {
            return FFS_ERR_OBJECT_TOO_LARGE;
        }
        return ffs_set_comment(v, a[0], name);
    case CF_OP_SETDATE:
        return ffs_set_date(v, a[0], &now);
    case CF_OP_MAKELINK: {
        char text[512];
        if (!guest_string(cpu, rq[CF_RQ_NAME], name, sizeof name)) {
            return FFS_ERR_INVALID_COMPONENT_NAME;
        }
        if (a[2] && !guest_string(cpu, rq[CF_RQ_NAME2], text, sizeof text)) {
            return FFS_ERR_OBJECT_TOO_LARGE;
        }
        e = ffs_split_path(v, a[0], name, &parent, &leaf);
        return e ? e : ffs_make_link(v, parent, leaf, a[1], a[2] ? text : NULL, &now, &r[0]);
    }
    case CF_OP_RELABEL:
        if (!guest_string(cpu, rq[CF_RQ_NAME], name, sizeof name)) {
            return FFS_ERR_INVALID_COMPONENT_NAME;
        }
        return ffs_relabel(v, name, &now);
    }
    return FFS_ERR_ACTION_NOT_KNOWN;
}

static uint64_t cf_read(void *opaque, hwaddr addr, unsigned size)
{
    switch (addr) {
    case CF_REG_MAGIC:
        return CF_MAGIC;
    case CF_REG_VERSION:
        return CF_VERSION;
    }
    return 0;
}

static void cf_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    CFState *s = opaque;
    CPUState *cpu = current_cpu;
    uint32_t rq[CF_RQ_WORDS];
    if (addr != CF_REG_CALL || !cpu) {
        return;
    }
    if (!guest_rw(cpu, val, rq, sizeof rq, false)) {
        return;
    }
    for (int i = 0; i < CF_RQ_WORDS; i++) {
        rq[i] = be32_to_cpu(rq[i]);
    }
    rq[CF_RQ_ERROR] = cf_call(s, cpu, rq);
    s->calls++;
    for (int i = 0; i < CF_RQ_WORDS; i++) {
        rq[i] = cpu_to_be32(rq[i]);
    }
    /* only the result words go back */
    guest_rw(cpu, val + 4 * CF_RQ_ERROR, &rq[CF_RQ_ERROR], 4, true);
    guest_rw(cpu, val + 4 * CF_RQ_R0, &rq[CF_RQ_R0], 6 * 4, true);
}

static const MemoryRegionOps cf_ops = {
    .read = cf_read,
    .write = cf_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void cf_realize(PCIDevice *dev, Error **errp)
{
    CFState *s = CELERITAS_FS(dev);
    memory_region_init_io(&s->mmio, OBJECT(s), &cf_ops, s, "celeritas-fs", 0x1000);
    pci_register_bar(dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->mmio);
}

static void cf_exit(PCIDevice *dev)
{
    CFState *s = CELERITAS_FS(dev);
    for (int i = 0; i < CF_MAX_VOLUMES; i++) {
        ffs_unmount(s->vol[i]);
        s->vol[i] = NULL;
    }
}

static const Property cf_props[] = {
    DEFINE_PROP_STRING("drive", CFState, drive),
    DEFINE_PROP_STRING("devname", CFState, devname),
    DEFINE_PROP_UINT32("unit", CFState, unit, 0),
};

static void cf_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    k->realize = cf_realize;
    k->exit = cf_exit;
    k->vendor_id = CF_VENDOR_ID;
    k->device_id = CF_DEVICE_ID;
    k->revision = 1;
    k->class_id = PCI_CLASS_OTHERS;
    dc->desc = "Celeritas file system (AmigaDOS file systems done by the host)";
    device_class_set_props(dc, cf_props);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo cf_info = {
    .name = TYPE_CELERITAS_FS,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(CFState),
    .class_init = cf_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void cf_register_types(void)
{
    type_register_static(&cf_info);
}

type_init(cf_register_types)
