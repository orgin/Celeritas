/*
 * Celeritas accelerator device: work the guest hands to the host. Memory
 * copies (the guest's celaccel.library sends exec's CopyMem/CopyMemQuick
 * here), 2D drawing for a board driver, and bulk encryption for the TLS/SSH
 * libraries. See include/hw/misc/celeritas_accel.h.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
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
#include "hw/misc/celeritas_2d.h"
#include "hw/misc/celeritas_crypto.h"
#include "hw/misc/celeritas_image.h"
#include "hw/misc/celeritas_xad.h"
#include "hw/misc/celeritas_clip.h"
#include <zlib.h>
#include "system/physmem.h"
#include "exec/translation-block.h"
#include "qemu/rcu.h"
#include "qemu/timer.h"
#include "qemu/atomic.h"
#include "qemu/seqlock.h"

#define TYPE_CELERITAS_ACCEL "celeritas-accel"
#define CA_REGIONS 8
OBJECT_DECLARE_SIMPLE_TYPE(CAState, CELERITAS_ACCEL)

struct CAState {
    PCIDevice parent_obj;
    MemoryRegion mmio;      /* BAR0: COPY, BLIT, CRYPTO, IMAGE, ZLIB, XAD, INFO and the
                               read-only registers, without the BQL */
    MemoryRegion mmio_reg;  /* REGION, under the BQL (over mmio) */
    MemoryRegion mmio_clip; /* CLIP and CLIPSEQ, under the BQL (over mmio) */
    uint64_t copies, refused, bytes, slow, fills;
    /* host 2D: board memories (regions), see celeritas_accel.h */
    /*
     * Changed under the BQL (region register, memory listener, reset),
     * read by blits without it: a blit copies one under 'seq' and works
     * on the copy, so a region removed meanwhile cannot tear it
     */
    struct CARegion2D {
        C2DRegion r;
        MemoryRegion *mr;   /* its memory region (not referenced: the listener drops it) */
        ram_addr_t ram;     /* its ram address (dirty marking) */
        bool valid;
        struct CAState *s;
        QemuSeqLock seq;
    } reg[CA_REGIONS];
    MemoryListener listener;
    uint64_t blits, blit_refused;
    /* test switch CELERITAS_2D_REFUSE_EVERY=N (docs/reference.md): refuse every Nth */
    uint32_t refuse_every, refuse_n;
    uint64_t cryptos, crypto_refused, crypto_bytes;
    uint64_t images, zlibs, xads;
    /* CELERITAS_ACCEL_STATS=1: where a blit's time goes, printed every 20000 blits */
    uint64_t st_n, st_slowreq, st_ns_req, st_ns_run, st_ns_dirty, st_inval;
};
static int ca_stats = -1;
static bool req_slow; /* the request block went the debug way (statistics) */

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
    TranslateForDebugResult tr;
    if (!cpu_translate_for_debug(cpu, va & ~(page - 1), &tr)) {
        return NULL;
    }
    hwaddr pa = tr.physaddr;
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

/* memset of guest virtual memory: all or nothing (every page checked first) */
static bool ca_fill(CPUState *cpu, uint32_t dest, uint8_t value, uint32_t len)
{
    size_t page = qemu_target_page_size();
    if (len == 0) {
        return true;
    }
    if ((uint64_t)dest + len > 0x100000000ull) {
        return false;
    }
    int mmu_idx = cpu_mmu_index(cpu, false);
    if (use_tlb() && tlb_all_ram(cpu, mmu_idx, dest, len, true)) {
        while (len > 0) {
            uint32_t l = MIN(len, page - (dest & (page - 1)));
            void *p = tlb_host(cpu, mmu_idx, dest, l, true);
            if (!p) {
                return false; /* cannot happen after tlb_all_ram() */
            }
            memset(p, value, l);
            dest += l;
            len -= l;
        }
        return true;
    }
    if (!celeritas_guest_can_access(cpu, dest, len, true) || !all_ram(cpu, dest, len, true)) {
        return false;
    }
    while (len > 0) {
        uint32_t l = MIN(len, page - (dest & (page - 1)));
        void *p = map_piece(cpu, dest, l, true);
        if (!p) {
            return false; /* cannot happen after all_ram() */
        }
        memset(p, value, l);
        address_space_unmap(cpu->as, p, l, true, l);
        dest += l;
        len -= l;
    }
    return true;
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

/* ---- host 2D (version 2) ---- */

/* bytes of the region written: translated code there is dropped and the
   dirty clients see them, as for a store by the guest CPU */
static void c2d_dirty(void *opaque, uint64_t off, uint64_t len)
{
    struct CARegion2D *g = opaque;
    if (len == 0) {
        return;
    }
    int64_t t0 = ca_stats > 0 ? get_clock() : 0;
    uint8_t mask = memory_region_get_dirty_log_mask(g->mr);
    ram_addr_t a = g->ram + off;
    if (mask) {
        mask = physical_memory_range_includes_clean(a, len, mask);
    }
    if (mask & (1 << DIRTY_MEMORY_CODE)) {
        tb_invalidate_phys_range(NULL, a, a + len - 1);
        mask &= ~(1 << DIRTY_MEMORY_CODE);
        g->s->st_inval++;
    }
    physical_memory_set_dirty_range(a, len, mask);
    if (ca_stats > 0) {
        g->s->st_ns_dirty += get_clock() - t0;
    }
}

/* guest memory outside the region (templates, patterns): through the soft
   TLB, else the debug way after a permission check */
static int c2d_read(void *opaque, uint32_t va, uint8_t *buf, uint32_t len)
{
    CPUState *cpu = current_cpu;
    if (!cpu || (uint64_t)va + len > 0x100000000ull) {
        return -1;
    }
    size_t page = qemu_target_page_size();
    int mmu_idx = cpu_mmu_index(cpu, false);
    uint32_t done = 0;
    while (done < len) {
        uint32_t a = va + done, l = MIN(len - done, page - (a & (page - 1)));
        void *h = use_tlb() ? tlb_host(cpu, mmu_idx, a, l, false) : NULL;
        if (h) {
            memcpy(buf + done, h, l);
        } else if (!celeritas_guest_can_access(cpu, a, l, false) ||
                   cpu_memory_rw_debug(cpu, a, buf + done, l, false)) {
            return -1;
        }
        done += l;
    }
    return 0;
}

static void ca_drop(struct CARegion2D *g)
{
    seqlock_write_begin(&g->seq);
    g->valid = false;
    g->mr = NULL;
    g->r.mem = NULL;
    g->r.size = 0;
    seqlock_write_end(&g->seq);
}

/*
 * The archive sessions, their memory budget and the decoder's coroutine
 * state are global, and the BAR is lockless: one request at a time, also
 * with more than one vCPU (guest_rw does not leave by longjmp)
 */
static QemuMutex ca_xad_lock;

static void ca_drop_all(CAState *s)
{
    /* archive sessions: host memory of the old boot */
    qemu_mutex_lock(&ca_xad_lock);
    cxa_reset();
    qemu_mutex_unlock(&ca_xad_lock);
    for (int i = 0; i < CA_REGIONS; i++) {
        ca_drop(&s->reg[i]);
    }
}

/* a board memory: va..va+size must be writable RAM to the guest now and one
   block of guest physical memory in one RAM region. A region with the same
   base is replaced; size 0 removes it. */
static bool ca_set_region(CAState *s, CPUState *cpu, uint32_t va, uint32_t size)
{
    struct CARegion2D *g = NULL;
    for (int i = 0; i < CA_REGIONS; i++) {
        if (s->reg[i].mr && s->reg[i].r.base == va) {
            g = &s->reg[i];
            ca_drop(g);
        }
    }
    if (size == 0) {
        return true;
    }
    for (int i = 0; !g && i < CA_REGIONS; i++) {
        if (!s->reg[i].mr) {
            g = &s->reg[i];
        }
    }
    if (!g || (uint64_t)va + size > 0x100000000ull || !tcg_enabled()) {
        return false;
    }
    size_t page = qemu_target_page_size();
    int mmu_idx = cpu_mmu_index(cpu, false);
    hwaddr pa0 = 0;
    for (uint64_t a = va; a < (uint64_t)va + size;) {
        uint32_t l = MIN((uint64_t)va + size - a, page - (a & (page - 1)));
        void *host = NULL;
        CPUTLBEntryFull *full;
        int flags = probe_access_full_mmu(cpu_env(cpu), a, l, MMU_DATA_STORE, mmu_idx, &host, &full);
        if (flags & TLB_INVALID_MASK) {
            return false;
        }
        hwaddr pa = (full->phys_addr & ~(hwaddr)(page - 1)) | (a & (page - 1));
        if (a == va) {
            pa0 = pa;
        } else if (pa != pa0 + (a - va)) {
            return false; /* not one physical block */
        }
        a += l;
    }
    RCU_READ_LOCK_GUARD();
    hwaddr xlat, l = size;
    MemoryRegion *mr = address_space_translate(cpu->as, pa0, &xlat, &l, true, MEMTXATTRS_UNSPECIFIED);
    if (l < size || !memory_region_is_ram(mr) || memory_region_is_rom(mr) ||
        memory_region_get_ram_addr(mr) == RAM_ADDR_INVALID) {
        return false;
    }
    seqlock_write_begin(&g->seq);
    g->s = s;
    g->mr = mr;
    g->ram = memory_region_get_ram_addr(mr) + xlat;
    g->r.mem = (uint8_t *)memory_region_get_ram_ptr(mr) + xlat;
    g->r.base = va;
    g->r.size = size;
    g->r.read = c2d_read;
    g->r.dirty = c2d_dirty;
    g->valid = true;
    seqlock_write_end(&g->seq);
    return true;
}

/* the region's memory leaves the address space (a blob unmapped, a reset) */
static void ca_region_del(MemoryListener *l, MemoryRegionSection *sec)
{
    CAState *s = container_of(l, CAState, listener);
    for (int i = 0; i < CA_REGIONS; i++) {
        if (s->reg[i].mr && sec->mr == s->reg[i].mr) {
            ca_drop(&s->reg[i]);
        }
    }
}

/* the request block: words in, results out (through the soft TLB when it is
   RAM within one page, else the debug way) */
static bool req_io(CPUState *cpu, uint32_t va, uint32_t *w, int n, bool out)
{
    int mmu_idx = cpu_mmu_index(cpu, false);
    uint8_t *blk = NULL;
    if (use_tlb() && (va & (qemu_target_page_size() - 1)) + 4 * n <= qemu_target_page_size()) {
        blk = tlb_host(cpu, mmu_idx, va, 4 * n, true);
    }
    if (blk) {
        for (int i = 0; i < n; i++) {
            if (out) {
                stl_be_p(blk + 4 * i, w[i]);
            } else {
                w[i] = ldl_be_p(blk + 4 * i);
            }
        }
        return true;
    }
    req_slow = true;
    uint32_t t[CA_B_WORDS];
    assert(n <= CA_B_WORDS);
    if (out) {
        for (int i = 0; i < n; i++) {
            t[i] = cpu_to_be32(w[i]);
        }
        return !celeritas_guest_can_access(cpu, va, 4 * n, true) ? false
                                                                 : !cpu_memory_rw_debug(cpu, va, t, 4 * n, true);
    }
    if (!celeritas_guest_can_access(cpu, va, 4 * n, false) || cpu_memory_rw_debug(cpu, va, t, 4 * n, false)) {
        return false;
    }
    for (int i = 0; i < n; i++) {
        w[i] = be32_to_cpu(t[i]);
    }
    return true;
}

static void ca_blit(CAState *s, CPUState *cpu, uint32_t va)
{
    uint32_t b[CA_B_WORDS];
    if (ca_stats < 0) {
        const char *e = getenv("CELERITAS_ACCEL_STATS");
        ca_stats = e && *e == '1';
    }
    int64_t t0 = ca_stats > 0 ? get_clock() : 0;
    req_slow = false;
    if (!req_io(cpu, va, b, CA_B_WORDS, false)) {
        return;
    }
    int64_t t1 = ca_stats > 0 ? get_clock() : 0;
    int rc = -1;
    if ((b[CA_B_OP] & 0xff) == CA_OP_NOP) {
        rc = 0;
    } else if (unlikely(s->refuse_every) && ++s->refuse_n >= s->refuse_every) {
        s->refuse_n = 0; /* refused, nothing written: the guest draws it itself */
    } else {
        /* RCU keeps the region's RAM and MemoryRegion while the blit runs */
        RCU_READ_LOCK_GUARD();
        /* the region holding the destination; sources must lie in it too */
        for (int i = 0; i < CA_REGIONS; i++) {
            struct CARegion2D *g = &s->reg[i], loc;
            unsigned sq;
            do {
                sq = seqlock_read_begin(&g->seq);
                loc.r = g->r;
                loc.mr = g->mr;
                loc.ram = g->ram;
                loc.valid = g->valid;
                loc.s = g->s;
            } while (seqlock_read_retry(&g->seq, sq));
            if (loc.valid && b[CA_B_DST] - loc.r.base < loc.r.size) {
                /* the region was writable when it was registered; the
                   destination's page must still be, in the caller's mode
                   (one TLB probe: the rest of the rectangle is trusted to
                   the same mapping) */
                if (celeritas_guest_can_access(cpu, b[CA_B_DST], 1, true)) {
                    loc.r.opaque = &loc; /* c2d_dirty: this copy's mr and ram */
                    rc = c2d_run(&loc.r, b);
                }
                break;
            }
        }
    }
    if (ca_stats > 0) {
        int64_t t2 = get_clock();
        s->st_n++;
        s->st_slowreq += req_slow;
        s->st_ns_req += t1 - t0;
        s->st_ns_run += t2 - t1;
        if (s->st_n % 20000 == 0) {
            fprintf(stderr, "celeritas-accel: %" PRIu64 " blits: request reads %.2f us (slow %" PRIu64 "), run %.2f us "
                    "(dirty %.2f us, %" PRIu64 " invalidations)\n", s->st_n, s->st_ns_req / 1e3 / 20000, s->st_slowreq,
                    s->st_ns_run / 1e3 / 20000, s->st_ns_dirty / 1e3 / 20000, s->st_inval);
            s->st_ns_req = s->st_ns_run = s->st_ns_dirty = 0;
            s->st_slowreq = s->st_inval = 0;
        }
    }
    b[CA_B_STATUS] = rc ? CA_REFUSED : CA_DONE;
    if (rc) {
        s->blit_refused++;
    } else {
        s->blits++;
    }
    /* status, and the line's box */
    req_io(cpu, va + 4 * CA_B_STATUS, b + CA_B_STATUS, 1, true);
    if (!rc && (b[CA_B_OP] & 0xff) == CA_OP_LINE) {
        req_io(cpu, va + 4 * CA_B_BOX, b + CA_B_BOX, 4, true);
    }
}

/* ---- host crypto (version 3) ---- */

/* guest virtual memory read or written in full, or not at all (false); the
   caller has checked the whole range first */
static bool guest_rw(CPUState *cpu, uint32_t va, uint8_t *buf, uint32_t len, bool is_write)
{
    size_t page = qemu_target_page_size();
    int mmu_idx = cpu_mmu_index(cpu, false);
    if ((uint64_t)va + len > 0x100000000ull) {
        return false;
    }
    if (use_tlb() && tlb_all_ram(cpu, mmu_idx, va, len, is_write)) {
        while (len > 0) {
            uint32_t l = MIN(len, page - (va & (page - 1)));
            void *p = tlb_host(cpu, mmu_idx, va, l, is_write);
            if (!p) {
                return false; /* cannot happen after tlb_all_ram() */
            }
            if (is_write) {
                memcpy(p, buf, l);
            } else {
                memcpy(buf, p, l);
            }
            va += l;
            buf += l;
            len -= l;
        }
        return true;
    }
    if (!celeritas_guest_can_access(cpu, va, len, is_write)) {
        return false;
    }
    return !cpu_memory_rw_debug(cpu, va, buf, len, is_write);
}

/* the output range can be written (checked before anything is) */
static bool guest_writable(CPUState *cpu, uint32_t va, uint32_t len)
{
    if ((uint64_t)va + len > 0x100000000ull) {
        return false;
    }
    if (use_tlb() && tlb_all_ram(cpu, cpu_mmu_index(cpu, false), va, len, true)) {
        return true;
    }
    return celeritas_guest_can_access(cpu, va, len, true);
}

/* per vCPU thread buffers for the data (grown as needed, up to CA_X_MAXLEN) */
static uint8_t *crypto_buf(uint32_t len)
{
    static __thread uint8_t *buf;
    static __thread uint32_t size;
    if (len > size) {
        g_free(buf);
        size = MAX(len, 64 * 1024);
        buf = g_malloc(size);
    }
    return buf;
}

static int ca_crypto_run(CPUState *cpu, const uint32_t *x)
{
    uint32_t op = x[CA_X_OP], bits = x[CA_X_KEYBITS], len = x[CA_X_LEN];
    uint8_t key[32], iv[16], xi[16];
    if ((bits != 128 && bits != 192 && bits != 256) || len % 16 || len > CA_X_MAXLEN) {
        return -1;
    }
    if (op != CA_XOP_AES_CTR32 && op != CA_XOP_AES_GCM_ENC && op != CA_XOP_AES_GCM_DEC) {
        return -1;
    }
    bool gcm = op != CA_XOP_AES_CTR32;
    if (!guest_rw(cpu, x[CA_X_KEY], key, bits / 8, false) || !guest_rw(cpu, x[CA_X_IV], iv, 16, false) ||
        (gcm && !guest_rw(cpu, x[CA_X_XI], xi, 16, false))) {
        return -1;
    }
    if (len == 0) {
        return 0;
    }
    uint8_t *buf = crypto_buf(len);
    if (!guest_rw(cpu, x[CA_X_IN], buf, len, false) || !guest_writable(cpu, x[CA_X_OUT], len) ||
        (gcm && (!guest_writable(cpu, x[CA_X_IV], 16) || !guest_writable(cpu, x[CA_X_XI], 16)))) {
        return -1;
    }
    /* in place in the host buffer (the functions allow in == out) */
    int rc = gcm ? ccr_aes_gcm(op == CA_XOP_AES_GCM_ENC, key, bits, iv, xi, buf, buf, len)
                 : ccr_aes_ctr32(key, bits, iv, buf, buf, len / 16);
    if (rc) {
        return -1;
    }
    if (!guest_rw(cpu, x[CA_X_OUT], buf, len, true)) {
        return -1; /* cannot happen after guest_writable() */
    }
    if (gcm && (!guest_rw(cpu, x[CA_X_IV], iv, 16, true) || !guest_rw(cpu, x[CA_X_XI], xi, 16, true))) {
        return -1;
    }
    return 0;
}

static void ca_crypto(CAState *s, CPUState *cpu, uint32_t va)
{
    uint32_t x[CA_X_WORDS];
    if (!req_io(cpu, va, x, CA_X_WORDS, false)) {
        return;
    }
    int rc = ca_crypto_run(cpu, x);
    if (rc) {
        s->crypto_refused++;
    } else {
        s->cryptos++;
        s->crypto_bytes += x[CA_X_LEN];
    }
    x[CA_X_STATUS] = rc ? CA_REFUSED : CA_DONE;
    req_io(cpu, va + 4 * CA_X_STATUS, x + CA_X_STATUS, 1, true);
}

/* routines recognised so far (target/ppc/celeritas_funcs.c; absent in
   builds without it) */
extern uint32_t celeritas_funcs_found __attribute__((weak));

/* a CELERITAS_* switch that is on unless set to 0, read as its user reads it */
static bool env_on(const char *name)
{
    const char *e = getenv(name);
    return !(e && *e == '0');
}

static int env_bits(const char *name, int dflt, int lo)
{
    const char *e = getenv(name);
    int bits = e ? atoi(e) : dflt;
    return MAX(MIN(bits, 20), lo); /* 32 - TARGET_PAGE_BITS on this target */
}

static void ca_hostinfo(CAState *s, CPUState *cpu, uint32_t va)
{
    uint32_t w[CA_I_WORDS] = { 0 };
    /* the guest's buffer size, if it says (CA_I_LEN) */
    uint32_t len = CA_I_WORDS_V8;
    if (!req_io(cpu, va, w, CA_I_HOSTFEAT + 1, false)) {
        return;
    }
    if (CA_I_LEN_OK(w[CA_I_HOSTFEAT])) {
        len = MIN(w[CA_I_HOSTFEAT] & 0xffff, CA_I_WORDS);
    }
    if (len <= CA_I_NAME) {
        return; /* too small for the name: nothing written, status stays */
    }
    memset(w, 0, sizeof w);
    const char *e = getenv("CELERITAS_FS_SYNC");
    w[CA_I_STATUS] = CA_DONE;
    w[CA_I_HOSTFEAT] = (tcg_enabled() && env_on("CELERITAS_IDLE") ? CA_HF_IDLE : 0) |
                       (tcg_enabled() && env_on("CELERITAS_FAST_SC") ? CA_HF_FAST_SC : 0) |
                       (tcg_enabled() && env_on("CELERITAS_MSRSC") ? CA_HF_MSRSC : 0) |
                       (tcg_enabled() && env_on("CELERITAS_TLB_CLASSES") ? CA_HF_TLB_CLASSES : 0) |
                       (tcg_enabled() && env_on("CELERITAS_FUNCS") ? CA_HF_FUNCS : 0) |
                       (tcg_enabled() && env_on("CELERITAS_VIRTIO_FASTNOTIFY") ? CA_HF_FASTNOTIFY : 0) |
                       (!(e && *e == '1') ? CA_HF_FS_ASYNC : 0);
    w[CA_I_FUNCS] = &celeritas_funcs_found ? qatomic_read(&celeritas_funcs_found) : 0;
    w[CA_I_TLBMIN] = env_bits("CELERITAS_TLB_MIN_BITS", 10, 6);
    w[CA_I_TLBMAX] = MAX(env_bits("CELERITAS_TLB_MAX_BITS", 12, 6), (int)w[CA_I_TLBMIN]);
    w[CA_I_COPIES] = s->copies;
    w[CA_I_FILLS] = s->fills;
    w[CA_I_BLITS] = s->blits;
    w[CA_I_CRYPTOS] = s->cryptos;
    w[CA_I_IMAGES] = s->images;
    w[CA_I_ZLIB] = s->zlibs;
    w[CA_I_XAD] = s->xads;
    char name[CA_I_NAMELEN] = { 0 };
    snprintf(name, sizeof name, "Celeritas %s, %s", QEMU_VERSION, __DATE__);
    for (int i = 0; i < CA_I_NAMELEN / 4; i++) {
        w[CA_I_NAME + i] = ldl_be_p(name + 4 * i);
    }
    req_io(cpu, va, w, MIN(len, CA_I_WORDS), true);
}

/* every request goes through req_io's on-stack buffer of CA_B_WORDS */
QEMU_BUILD_BUG_ON(CA_I_WORDS > CA_B_WORDS || CA_CL_WORDS > CA_B_WORDS || CA_CP_WORDS > CA_B_WORDS ||
                  CA_FL_WORDS > CA_B_WORDS || CA_IM_WORDS > CA_B_WORDS || CA_RG_WORDS > CA_B_WORDS ||
                  CA_XD_WORDS > CA_B_WORDS || CA_X_WORDS > CA_B_WORDS || CA_Z_WORDS > CA_B_WORDS);

/* host datatypes: a picture probed or decoded (CA_REG_IMAGE) */
static void ca_image(CAState *s, CPUState *cpu, uint32_t va)
{
    uint32_t m[CA_IM_WORDS];
    if (!req_io(cpu, va, m, CA_IM_WORDS, false)) {
        return;
    }
    uint32_t op = m[CA_IM_OP], len = m[CA_IM_SRCLEN];
    bool ok = false;
    CIInfo info;
    g_autofree uint8_t *src = NULL;
    g_autofree uint8_t *px = NULL;
    if ((op == CA_IMOP_PROBE || op == CA_IMOP_DECODE) && cim_available() && len >= 8 && len <= CA_IM_MAXSRC) {
        src = g_try_malloc(len); /* up to 64 MB: a failure refuses, it does not abort */
        ok = src && guest_rw(cpu, m[CA_IM_SRC], src, len, false) && cim_probe(src, len, &info) == 0;
    }
    if (ok && op == CA_IMOP_DECODE) {
        size_t need = (size_t)info.w * info.h * cim_bpp(info.kind);
        ok = m[CA_IM_DSTLEN] >= need && guest_writable(cpu, m[CA_IM_DST], need);
        if (ok) {
            px = g_try_malloc(need);
            ok = px && cim_decode(src, len, &info, px, need) == 0 && guest_rw(cpu, m[CA_IM_DST], px, need, true);
        }
        if (ok) {
            s->images++;
        }
    }
    if (ok && m[CA_IM_PAL] && info.ncolors) {
        ok = guest_rw(cpu, m[CA_IM_PAL], info.pal, sizeof info.pal, true);
    }
    if (ok) {
        m[CA_IM_FORMAT] = info.format;
        m[CA_IM_W] = info.w;
        m[CA_IM_H] = info.h;
        m[CA_IM_KIND] = info.kind;
        m[CA_IM_DEPTH] = info.depth;
        m[CA_IM_NCOLORS] = info.ncolors;
        m[CA_IM_MASKING] = info.masking;
        m[CA_IM_TRANS] = info.trans;
    }
    m[CA_IM_STATUS] = ok ? CA_DONE : CA_REFUSED;
    req_io(cpu, va, m, CA_IM_WORDS, true);
}

/* z.library's Uncompress()/Uncompress2() on the host (CA_REG_ZLIB):
   inflating is exact, so only whole valid streams are done here */
static void ca_zlib(CAState *s, CPUState *cpu, uint32_t va)
{
    uint32_t m[CA_Z_WORDS];
    if (!req_io(cpu, va, m, CA_Z_WORDS, false)) {
        return;
    }
    uint32_t sl = m[CA_Z_SRCLEN], room = m[CA_Z_DSTLEN];
    bool ok = false;
    if (sl > 0 && sl <= CA_Z_MAXLEN && room > 0 && room <= CA_Z_MAXLEN && guest_writable(cpu, m[CA_Z_DST], room)) {
        g_autofree uint8_t *src = g_try_malloc(sl);
        g_autofree uint8_t *dst = g_try_malloc(room);
        if (src && dst && guest_rw(cpu, m[CA_Z_SRC], src, sl, false)) {
            uLongf dl = room;
            uLong used = sl;
            if (uncompress2(dst, &dl, src, &used) == Z_OK && guest_rw(cpu, m[CA_Z_DST], dst, dl, true)) {
                m[CA_Z_DSTLEN] = dl;
                m[CA_Z_SRCLEN] = used;
                ok = true;
                s->zlibs++;
            }
        }
    }
    m[CA_Z_STATUS] = ok ? CA_DONE : CA_REFUSED;
    req_io(cpu, va, m, CA_Z_WORDS, true);
}

/* archive streams decoded on the host (CA_REG_XAD), for celxad.library */
#define CA_XAD_SLICE_NS 5000000 /* one DECODE request holds the guest CPU at most this long */

static void ca_xad_locked(CAState *s, CPUState *cpu, uint32_t va);

static void ca_xad(CAState *s, CPUState *cpu, uint32_t va)
{
    qemu_mutex_lock(&ca_xad_lock);
    ca_xad_locked(s, cpu, va);
    qemu_mutex_unlock(&ca_xad_lock);
}

static void ca_xad_locked(CAState *s, CPUState *cpu, uint32_t va)
{
    uint32_t m[CA_XD_WORDS];
    if (!req_io(cpu, va, m, CA_XD_WORDS, false)) {
        return;
    }
    uint32_t id = m[CA_XD_SESSION], len = m[CA_XD_LEN];
    uint64_t pos = (uint64_t)m[CA_XD_POSHI] << 32 | m[CA_XD_POSLO];
    uint32_t st = CA_REFUSED;
    switch (m[CA_XD_OP]) {
    case CA_XDOP_OPEN:
        if (env_on("CELERITAS_XAD")) {
            id = cxa_open(m[CA_XD_OWNER], m[CA_XD_METHOD], m[CA_XD_PARAM],
                          (uint64_t)m[CA_XD_SIZEHI] << 32 | m[CA_XD_SIZELO]);
            if (id) {
                m[CA_XD_SESSION] = id;
                st = CA_DONE;
            }
        }
        break;
    case CA_XDOP_FEED:
        if (len && len <= CA_XD_MAXFEED) {
            g_autofree uint8_t *b = g_try_malloc(len);
            if (b && guest_rw(cpu, m[CA_XD_BUF], b, len, false) && cxa_feed(id, b, len) == 0) {
                st = CA_DONE;
            }
        }
        break;
    case CA_XDOP_DECODE: {
        bool now_done = false;
        int rc = cxa_decode(id, CA_XAD_SLICE_NS, &now_done);
        st = rc == 0 ? CA_DONE : rc > 0 ? CA_XD_MORE : CA_REFUSED;
        if (now_done) {
            s->xads++;
        }
        break;
    }
    case CA_XDOP_CHECK: {
        const uint8_t *p = cxa_output(id, pos, len);
        if (p && m[CA_XD_PARAM] == 16) {
            m[CA_XD_CRC] = cxa_crc16(0, p, len);
            st = CA_DONE;
        } else if (p && m[CA_XD_PARAM] == 32) {
            m[CA_XD_CRC] = cxa_crc32(~0u, p, len) ^ ~0u;
            st = CA_DONE;
        }
        break;
    }
    case CA_XDOP_READ: {
        const uint8_t *p = len && len <= CA_XD_MAXFEED ? cxa_output(id, pos, len) : NULL;
        if (p && guest_rw(cpu, m[CA_XD_BUF], (uint8_t *)p, len, true)) {
            st = CA_DONE;
        }
        break;
    }
    case CA_XDOP_NEXT: {
        uint64_t n = cxa_next(id, pos);
        if (n) {
            m[CA_XD_LEN] = n > CA_XD_MAXFEED ? CA_XD_MAXFEED : (uint32_t)n;
            st = CA_DONE;
        }
        break;
    }
    case CA_XDOP_CLOSE:
        cxa_close(id);
        st = CA_DONE;
        break;
    case CA_XDOP_DROP:
        cxa_drop_owner(m[CA_XD_OWNER]);
        st = CA_DONE;
        break;
    }
    m[CA_XD_STATUS] = st;
    req_io(cpu, va, m, CA_XD_WORDS, true);
}

static void ca_reg_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    CAState *s = opaque;
    CPUState *cpu = current_cpu;
    uint32_t w[CA_RG_WORDS];
    if (!cpu || !req_io(cpu, val, w, CA_RG_WORDS, false)) {
        return;
    }
    w[CA_RG_STATUS] = ca_set_region(s, cpu, w[CA_RG_BASE], w[CA_RG_SIZE]) ? CA_DONE : CA_REFUSED;
    req_io(cpu, val + 4 * CA_RG_STATUS, w + CA_RG_STATUS, 1, true);
}

static uint64_t ca_reg_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static const MemoryRegionOps ca_reg_ops = {
    .read = ca_reg_read,
    .write = ca_reg_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* the shared clipboard (CA_REG_CLIP, CA_REG_CLIPSEQ), under the BQL */
static void ca_clip_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    CPUState *cpu = current_cpu;
    uint32_t m[CA_CL_WORDS];
    if (addr != CA_REG_CLIP - CA_REG_CLIP || !cpu || !req_io(cpu, val, m, CA_CL_WORDS, false)) {
        return;
    }
    uint32_t st = CA_REFUSED, len = m[CA_CL_LEN];
    if (m[CA_CL_OP] == CA_CLOP_GET && ccl_enabled()) {
        uint32_t n, seq;
        const uint8_t *p = ccl_text(&n, &seq);
        m[CA_CL_SEQ] = seq;
        m[CA_CL_LEN] = n;
        if (n <= CA_CL_MAX && n <= len && (n == 0 || guest_rw(cpu, m[CA_CL_BUF], (uint8_t *)p, n, true))) {
            st = CA_DONE;
        }
    } else if (m[CA_CL_OP] == CA_CLOP_SET && ccl_enabled() && len <= CA_CL_MAX) {
        g_autofree uint8_t *b = g_try_malloc(len + 1);
        if (b && (len == 0 || guest_rw(cpu, m[CA_CL_BUF], b, len, false)) && ccl_set(b, len) == 0) {
            st = CA_DONE;
        }
        m[CA_CL_SEQ] = ccl_seq();
    }
    m[CA_CL_STATUS] = st;
    req_io(cpu, val, m, CA_CL_WORDS, true);
}

static uint64_t ca_clip_read(void *opaque, hwaddr addr, unsigned size)
{
    return addr == CA_REG_CLIPSEQ - CA_REG_CLIP ? ccl_seq() : 0;
}

static const MemoryRegionOps ca_clip_ops = {
    .read = ca_clip_read,
    .write = ca_clip_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t ca_read(void *opaque, hwaddr addr, unsigned size)
{
    switch (addr) {
    case CA_REG_MAGIC:
        return CA_MAGIC;
    case CA_REG_VERSION:
        return CA_VERSION;
    case CA_REG_CAPS:
        return CA_CAP_COPY | CA_CAP_FILL | (tcg_enabled() ? CA_CAP_2D : 0) |
               (tcg_enabled() && ccr_available() ? CA_CAP_CRYPTO : 0) | (cim_available() && env_on("CELERITAS_IMAGE") ? CA_CAP_IMAGE : 0) |
               (env_on("CELERITAS_ZLIB") ? CA_CAP_ZLIB : 0) | (env_on("CELERITAS_XAD") ? CA_CAP_XAD : 0) |
               (ccl_enabled() ? CA_CAP_CLIP : 0);
    }
    return 0;
}

static void ca_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    CAState *s = opaque;
    CPUState *cpu = current_cpu;
    if (!cpu) {
        return;
    }
    if (addr == CA_REG_BLIT) {
        ca_blit(s, cpu, val);
        return;
    }
    if (addr == CA_REG_CRYPTO) {
        ca_crypto(s, cpu, val);
        return;
    }
    if (addr == CA_REG_ZLIB) {
        ca_zlib(s, cpu, val);
        return;
    }
    if (addr == CA_REG_IMAGE) {
        ca_image(s, cpu, val);
        return;
    }
    if (addr == CA_REG_XAD) {
        ca_xad(s, cpu, val);
        return;
    }
    if (addr == CA_REG_INFO) {
        ca_hostinfo(s, cpu, val);
        return;
    }
    if (addr == CA_REG_FILL) {
        uint32_t f[CA_FL_WORDS];
        if (!req_io(cpu, val, f, CA_FL_WORDS, false)) {
            return;
        }
        bool ok = ca_fill(cpu, f[CA_FL_DEST], f[CA_FL_VALUE], f[CA_FL_LEN]);
        if (ok) {
            s->fills++;
            s->bytes += f[CA_FL_LEN];
        } else {
            s->refused++;
        }
        f[CA_FL_STATUS] = ok ? CA_DONE : CA_REFUSED;
        req_io(cpu, val + 4 * CA_FL_STATUS, f + CA_FL_STATUS, 1, true);
        return;
    }
    if (addr != CA_REG_COPY) {
        return;
    }
    uint32_t w[CA_CP_WORDS], dest, src, len;
    /* the request block (on the guest's stack): through the soft TLB when
       it is RAM within one page, else the debug way after the guest's own
       permission check (req_io) */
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
        if (!req_io(cpu, val, w, CA_CP_WORDS, false)) {
            return;
        }
        dest = w[CA_CP_DEST];
        src = w[CA_CP_SRC];
        len = w[CA_CP_LEN];
    }
    bool ok = ca_copy(s, cpu, dest, src, len);
    uint32_t st = ok ? CA_DONE : CA_REFUSED;
    if (blk) {
        stl_be_p(blk + 4 * CA_CP_STATUS, st);
    } else {
        req_io(cpu, val + 4 * CA_CP_STATUS, &st, 1, true);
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
    static bool xad_lock_ready;
    if (!xad_lock_ready) {
        qemu_mutex_init(&ca_xad_lock);
        xad_lock_ready = true;
    }
    for (int i = 0; i < CA_REGIONS; i++) {
        seqlock_init(&s->reg[i].seq);
    }
    const char *every = getenv("CELERITAS_2D_REFUSE_EVERY");
    s->refuse_every = every ? strtoul(every, NULL, 0) : 0;
    s->refuse_n = 0;
    if (s->refuse_every) {
        warn_report("celeritas-accel: test switch: every %u. host 2D request is refused", s->refuse_every);
    }
    memory_region_init_io(&s->mmio, OBJECT(s), &ca_ops, s, "celeritas-accel", 0x1000);
    /*
     * No BQL for BAR0's requests, so they do not wait for the main
     * thread's work (virgl). They touch guest RAM through the vCPU's own
     * soft TLB, host state of their own (XAD sessions: ca_xad_lock) and
     * the 2D regions (copied under their seqlock); what the main thread
     * changes (regions, reset) it changes under those
     */
    memory_region_enable_lockless_io(&s->mmio);
    memory_region_init_io(&s->mmio_reg, OBJECT(s), &ca_reg_ops, s, "celeritas-accel-region", 4);
    memory_region_add_subregion_overlap(&s->mmio, CA_REG_REGION, &s->mmio_reg, 1);
    memory_region_init_io(&s->mmio_clip, OBJECT(s), &ca_clip_ops, s, "celeritas-accel-clip", 8);
    memory_region_add_subregion_overlap(&s->mmio, CA_REG_CLIP, &s->mmio_clip, 1);
    ccl_init();
    pci_register_bar(dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->mmio);
    s->listener = (MemoryListener) {
        .name = "celeritas-accel",
        .region_del = ca_region_del,
        .priority = MEMORY_LISTENER_PRIORITY_MIN,
    };
    memory_listener_register(&s->listener, &address_space_memory);
}

static void ca_unrealize(PCIDevice *dev)
{
    CAState *s = CELERITAS_ACCEL(dev);
    memory_listener_unregister(&s->listener);
    ca_drop_all(s);
}

static void ca_reset(DeviceState *dev)
{
    ca_drop_all(CELERITAS_ACCEL(dev));
}

/* a new boot (the guest's warm reboot resets no PCI device, but sets the
   BARs up again): the old board memory is gone */
static void ca_config_write(PCIDevice *dev, uint32_t addr, uint32_t val, int len)
{
    pci_default_write_config(dev, addr, val, len);
    if (ranges_overlap(addr, len, PCI_BASE_ADDRESS_0, 4) ||
        (ranges_overlap(addr, len, PCI_COMMAND, 2) && !(dev->config[PCI_COMMAND] & PCI_COMMAND_MEMORY))) {
        ca_drop_all(CELERITAS_ACCEL(dev));
    }
}

/* no state of its own besides the PCI device (the counters are statistics;
   the 2D region is host pointers: it is dropped on load, the guest's driver
   then draws by itself) */
static int ca_post_load(void *opaque, int version_id)
{
    ca_drop_all(opaque);
    return 0;
}

static const VMStateDescription ca_vmstate = {
    .name = "celeritas-accel",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = ca_post_load,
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
    k->exit = ca_unrealize;
    k->config_write = ca_config_write;
    device_class_set_legacy_reset(dc, ca_reset);
    k->vendor_id = CA_VENDOR_ID;
    k->device_id = CA_DEVICE_ID;
    k->revision = 1;
    k->class_id = PCI_CLASS_OTHERS;
    dc->desc = "Celeritas accelerator (memory copies and fills, 2D drawing, encryption, JPEG/PNG decoding, zlib and archives done by the host; shared clipboard)";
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
