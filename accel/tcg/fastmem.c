/*
 * Celeritas fastmem: guest loads and stores straight into an arena.
 *
 * Each MMU index of each CPU has a 4 GB host arena (32-bit guests). A guest
 * page is mapped there (from its RAM block's memfd, at the guest's virtual
 * address) with the rights its soft-TLB entry gives: read, and write only
 * when the entry is plain writable RAM (no code in the page to watch, no
 * MMIO, no watchpoint). Generated code accesses arena + guest address
 * directly (tcg/x86_64: prepare_host_addr). Anything not mapped, or not
 * mapped for that kind of access, faults; the fault handler maps the page
 * when its TLB entry allows the access and retries, and otherwise continues
 * at the access's normal slow path, which does what the soft TLB always
 * did (fill, MMIO, guest exceptions; a fill maps the page). A site that
 * keeps faulting (device registers, RAM the arena cannot map) goes back to
 * an inline soft-TLB check.
 *
 * The arena keeps pages the soft TLB evicts: a mapping goes when the
 * translation may have changed: a flush of the index (all of it), of the
 * page or a range, a guest tlbie of the page (fastmem_tlbie), or code in
 * the page to watch (tlb_reset_dirty: read-only until written through the
 * slow path).
 *
 * On by default on Linux x86-64 hosts for 32-bit guests (other hosts: the
 * soft TLB as always); CELERITAS_FASTMEM=0 turns it off, =check checks every
 * direct access. See docs/reference.md.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/thread.h"
#include "qemu/atomic.h"
#include "hw/core/cpu.h"
#include "exec/cputlb.h"
#include "accel/tcg/probe.h"
#include "exec/tlb-common.h"
#include "exec/tlb-flags.h"
#include "exec/translation-block.h"
#include "exec/fastmem.h"
#include "system/ramblock.h"
#include "tcg/tcg.h"
#include "exec/helper-proto-common.h"
#include "exec/cpu-common.h"
#include "system/memory.h"
#include "system/address-spaces.h"
#include "exec/target_page.h"

bool fastmem_on;
bool fastmem_check;
bool (*fastmem_xlate)(CPUState *cpu, vaddr addr, int mmu_idx,
                      uint64_t *phys, int *prot);

#if defined(__linux__) && defined(__x86_64__) && !defined(CONFIG_USER_ONLY)
#include <sys/mman.h>
#include <signal.h>
#include <ucontext.h>
#include "hw/core/boards.h"
#include "system/hostmem.h"

#define FM_PAGE_BITS   12
#define FM_PAGES       (1u << (32 - FM_PAGE_BITS))
#define FM_SIZE        ((uint64_t)1 << 32)
#define FM_GUARD       ((size_t)1 << 20)
#define FM_MAX_BLOCKS  64
#define FM_PATCH_AFTER 16    /* device faults before a site goes back to the soft TLB */
#define FM_PATCH_SLOW 64     /* slow-path faults of any kind before the same */

typedef struct FMArena {
    uint8_t *base;
    uint8_t *prot;        /* per page: 0, PROT_READ, PROT_READ|PROT_WRITE */
    uintptr_t *host;      /* per page: host address of the mapped RAM page */
} FMArena;

typedef struct FMBlock {
    uintptr_t host;
    size_t size;
    int fd;
    uint64_t fd_offset;
} FMBlock;

/* per CPU (as many slots as the machine's maximum CPU count) */
static int fm_ncpus;
static FMArena (*arenas)[NB_MMU_MODES];
static CPUState **fm_cpus;
static FMBlock blocks[FM_MAX_BLOCKS];
static int nblocks;
static QemuMutex fm_lock;
/* host RAM page -> arena pages mapping it ((mmu_idx << 20) | page, per CPU) */
static GHashTable **rmap;
static struct {
    uint64_t maps, unmaps, fault_maps, fault_slow, patched, tlbie, flushes, ro;
    uint64_t checked, mismatches;
    uint64_t f_absent, f_noprot, f_rightswrong, f_mapfail;
    uint64_t p_inval, p_mmio, p_ram, repeat;
} st;

static int fm_cpu_index(CPUState *cpu)
{
    for (int i = 0; i < fm_ncpus; i++) {
        if (fm_cpus[i] == cpu) {
            return i;
        }
    }
    return -1;
}

static void *fm_reserve(size_t size)
{
    void *p = mmap(NULL, size, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

static void *fm_zeroed(size_t size)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

/* the RAM block holding host page h; look_up: may ask the memory API */
static const FMBlock *fm_block(uintptr_t h, bool look_up)
{
    int n = qatomic_load_acquire(&nblocks);
    for (int i = 0; i < n; i++) {
        if (h - blocks[i].host < blocks[i].size) {
            return &blocks[i];
        }
    }
    if (!look_up || n == FM_MAX_BLOCKS) {
        return NULL;
    }
    ram_addr_t ofs;
    RAMBlock *rb = qemu_ram_block_from_host((void *)h, false, &ofs);
    if (!rb || rb->fd < 0) {
        return NULL;
    }
    FMBlock *b = &blocks[n];
    b->host = (uintptr_t)rb->host;
    b->size = rb->max_length;
    b->fd = rb->fd;
    b->fd_offset = rb->fd_offset;
    qatomic_store_release(&nblocks, n + 1);
    return b;
}

static void rmap_add(int c, uintptr_t h, uint32_t key)
{
    GArray *v = g_hash_table_lookup(rmap[c], (gpointer)h);
    if (!v) {
        v = g_array_sized_new(false, false, sizeof(uint32_t), 2);
        g_hash_table_insert(rmap[c], (gpointer)h, v);
    }
    g_array_append_val(v, key);
}

static void rmap_del(int c, uintptr_t h, uint32_t key)
{
    GArray *v = g_hash_table_lookup(rmap[c], (gpointer)h);
    if (!v) {
        return;
    }
    for (guint i = 0; i < v->len; i++) {
        if (g_array_index(v, uint32_t, i) == key) {
            g_array_remove_index_fast(v, i);
            break;
        }
    }
    if (!v->len) {
        g_hash_table_remove(rmap[c], (gpointer)h);
    }
}

static void fm_unmap_page(int c, int m, uint32_t page)
{
    FMArena *a = &arenas[c][m];
    if (a->prot[page]) {
        mmap(a->base + ((size_t)page << FM_PAGE_BITS), 1 << FM_PAGE_BITS,
             PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED,
             -1, 0);
        rmap_del(c, a->host[page], (m << 20) | page);
        a->prot[page] = 0;
        a->host[page] = 0;
        st.unmaps++;
    }
}

/* guest page @page of index @m at host RAM page @h with @prot (0: none) */
static void fm_set_page(int c, int m, uint32_t page, uintptr_t h, int prot,
                        bool look_up)
{
    FMArena *a = &arenas[c][m];
    if (!prot) {
        fm_unmap_page(c, m, page);
        return;
    }
    if (a->prot[page] == prot && a->host[page] == h) {
        return;
    }
    const FMBlock *b = fm_block(h, look_up);
    if (!b) {
        fm_unmap_page(c, m, page);
        return;
    }
    void *at = a->base + ((size_t)page << FM_PAGE_BITS);
    if (a->prot[page] && a->host[page] == h) {
        if (mprotect(at, 1 << FM_PAGE_BITS, prot)) {
            fm_unmap_page(c, m, page);
            return;
        }
    } else {
        if (a->prot[page]) {
            rmap_del(c, a->host[page], (m << 20) | page);
        }
        if (mmap(at, 1 << FM_PAGE_BITS, prot, MAP_SHARED | MAP_FIXED, b->fd,
                 b->fd_offset + (h - b->host)) == MAP_FAILED) {
            a->prot[page] = 1;   /* something was there: unmap for sure */
            a->host[page] = 0;
            fm_unmap_page(c, m, page);
            return;
        }
        rmap_add(c, h, (m << 20) | page);
    }
    a->prot[page] = prot;
    a->host[page] = h;
    st.maps++;
}

/* the rights a TLB entry gives the arena: plain RAM only */
static int fm_entry_prot(const CPUTLBEntry *e, const CPUTLBEntryFull *full,
                         uint64_t page)
{
    int prot = 0;

    if (e->addr_read == page && !(full->slow_flags[MMU_DATA_LOAD])) {
        prot = PROT_READ;
        if (e->addr_write == page && !full->slow_flags[MMU_DATA_STORE]) {
            prot |= PROT_WRITE;
        }
    }
    return prot;
}

void fastmem_fill(CPUState *cpu, int mmu_idx, vaddr page,
                  const CPUTLBEntry *e, const CPUTLBEntryFull *full)
{
    int c = fm_cpu_index(cpu);
    if (c < 0 || page >= FM_SIZE) {
        return;
    }
    int prot = fm_entry_prot(e, full, page);
    qemu_mutex_lock(&fm_lock);
    fm_set_page(c, mmu_idx, page >> FM_PAGE_BITS,
                prot ? (uintptr_t)(page + e->addend) : 0, prot, true);
    qemu_mutex_unlock(&fm_lock);
}

static gboolean rmap_drop_idx(gpointer k, gpointer v, gpointer m)
{
    GArray *a = v;
    for (guint i = 0; i < a->len;) {
        if ((g_array_index(a, uint32_t, i) >> 20) == GPOINTER_TO_UINT(m)) {
            g_array_remove_index_fast(a, i);
        } else {
            i++;
        }
    }
    return a->len == 0;
}

void fastmem_flush_idx(CPUState *cpu, int mmu_idx)
{
    int c = fm_cpu_index(cpu);
    if (c < 0) {
        return;
    }
    FMArena *a = &arenas[c][mmu_idx];
    qemu_mutex_lock(&fm_lock);
    mmap(a->base, FM_SIZE, PROT_NONE,
         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    /* zero-fill-on-demand memory: dropping the pages zeroes them */
    madvise(a->prot, FM_PAGES, MADV_DONTNEED);
    madvise(a->host, FM_PAGES * sizeof(uintptr_t), MADV_DONTNEED);
    g_hash_table_foreach_remove(rmap[c], rmap_drop_idx, GUINT_TO_POINTER(mmu_idx));
    st.flushes++;
    qemu_mutex_unlock(&fm_lock);
}

void fastmem_flush_page(CPUState *cpu, int mmu_idx, vaddr page)
{
    int c = fm_cpu_index(cpu);
    if (c < 0 || page >= FM_SIZE) {
        return;
    }
    qemu_mutex_lock(&fm_lock);
    fm_unmap_page(c, mmu_idx, page >> FM_PAGE_BITS);
    qemu_mutex_unlock(&fm_lock);
}

void fastmem_flush_range(CPUState *cpu, int mmu_idx, vaddr addr, vaddr len)
{
    int c = fm_cpu_index(cpu);
    if (c < 0) {
        return;
    }
    if (len >= ((vaddr)1 << 26)) {
        fastmem_flush_idx(cpu, mmu_idx);
        return;
    }
    qemu_mutex_lock(&fm_lock);
    for (vaddr p = addr & ~(vaddr)((1 << FM_PAGE_BITS) - 1);
         p < addr + len && p < FM_SIZE; p += 1 << FM_PAGE_BITS) {
        fm_unmap_page(c, mmu_idx, p >> FM_PAGE_BITS);
    }
    qemu_mutex_unlock(&fm_lock);
}

void fastmem_tlbie(CPUState *cpu, const vaddr *pages, int n)
{
    int c = fm_cpu_index(cpu);
    if (c < 0) {
        return;
    }
    qemu_mutex_lock(&fm_lock);
    for (int i = 0; i < n; i++) {
        if (pages[i] < FM_SIZE) {
            for (int m = 0; m < NB_MMU_MODES; m++) {
                fm_unmap_page(c, m, pages[i] >> FM_PAGE_BITS);
            }
        }
    }
    st.tlbie += n;
    qemu_mutex_unlock(&fm_lock);
}

/* host RAM [start, start+length) gets code to watch: its pages read-only */
void fastmem_reset_dirty(CPUState *cpu, uintptr_t start, uintptr_t length)
{
    int c = fm_cpu_index(cpu);
    if (c < 0) {
        return;
    }
    qemu_mutex_lock(&fm_lock);
    for (uintptr_t h = start & ~(uintptr_t)((1 << FM_PAGE_BITS) - 1);
         h < start + length; h += 1 << FM_PAGE_BITS) {
        GArray *v = g_hash_table_lookup(rmap[c], (gpointer)h);
        for (guint i = 0; v && i < v->len; i++) {
            uint32_t key = g_array_index(v, uint32_t, i);
            FMArena *a = &arenas[c][key >> 20];
            uint32_t page = key & (FM_PAGES - 1);
            if (a->prot[page] & PROT_WRITE) {
                mprotect(a->base + ((size_t)page << FM_PAGE_BITS),
                         1 << FM_PAGE_BITS, PROT_READ);
                a->prot[page] = PROT_READ;
                st.ro++;
            }
        }
    }
    qemu_mutex_unlock(&fm_lock);
}

/*
 * The fault handler. A fault inside an arena comes from a direct access in
 * generated code: map the page if its TLB entry allows this access (an
 * entry filled or made writable since), else continue at the slow path.
 */
static struct sigaction old_segv;

static bool fm_find(uintptr_t a, int *c, int *m)
{
    for (int i = 0; i < fm_ncpus && fm_cpus[i]; i++) {
        for (int j = 0; j < NB_MMU_MODES; j++) {
            uintptr_t b = (uintptr_t)arenas[i][j].base;
            if (b && a - b < FM_SIZE + FM_GUARD) {
                *c = i;
                *m = j;
                return true;
            }
        }
    }
    return false;
}

static void fm_segv(int sig, siginfo_t *si, void *ctx)
{
    ucontext_t *uc = ctx;
    uintptr_t addr = (uintptr_t)si->si_addr;
    uintptr_t pc = uc->uc_mcontext.gregs[REG_RIP];
    bool is_wr = uc->uc_mcontext.gregs[REG_ERR] & 2;
    int c, m, why = 1;
    TranslationBlock *tb = NULL;

    if (!fm_find(addr, &c, &m)) {
        goto other;
    }
    why = 2;
    tb = tcg_tb_lookup(pc);
    if (!tb || !tb->fm_nsites) {
        goto other;
    }
    why = 3;
    uintptr_t start = (uintptr_t)tb->tc.ptr;
    uint32_t *site = (uint32_t *)(start + tb->fm_sites);
    uint32_t *e = NULL;
    for (int i = 0; i < tb->fm_nsites; i++, site += 6) {
        if (pc >= start + site[0] && pc < start + site[1]) {
            e = site;
            break;
        }
    }
    if (!e) {
        goto other;
    }
    uint64_t page = (addr - (uintptr_t)arenas[c][m].base) & ~(uint64_t)0xfff;
    bool device = false;   /* in the TLB, but not RAM the arena can map */
    if (page < FM_SIZE) {
        CPUState *cpu = fm_cpus[c];
        CPUTLBDescFast *f = cpu_tlb_fast(cpu, m);
        uintptr_t idx = (page >> TARGET_PAGE_BITS) & (f->mask >> CPU_TLB_ENTRY_BITS);
        CPUTLBEntry *te = &f->table[idx];
        CPUTLBEntryFull *full = &cpu->neg.tlb.d[m].fulltlb[idx];
        uint64_t cmp = is_wr ? te->addr_write : te->addr_read;
        if ((cmp & TARGET_PAGE_MASK) != page) {
            /*
             * not in the TLB: look the page up without side effects on the
             * guest (no exception; a fill of RAM maps it in the arena), so
             * a device page is known as one
             */
            void *host;
            CPUTLBEntryFull *pf;
            int fl = probe_access_full(cpu_env(cpu), page, 0,
                                       is_wr ? MMU_DATA_STORE : MMU_DATA_LOAD,
                                       m, true, &host, &pf, 0);
            if (fl & TLB_MMIO) {
                device = true;
                st.p_mmio++;
            } else if (fl & TLB_INVALID_MASK) {
                st.p_inval++;
            } else {
                st.p_ram++;
            }
            f = cpu_tlb_fast(cpu, m);
            idx = (page >> TARGET_PAGE_BITS) & (f->mask >> CPU_TLB_ENTRY_BITS);
            te = &f->table[idx];
            full = &cpu->neg.tlb.d[m].fulltlb[idx];
            cmp = is_wr ? te->addr_write : te->addr_read;
        }
        int prot = fm_entry_prot(te, full, page);
        device = device || ((cmp & TARGET_PAGE_MASK) == page &&
                 (full->slow_flags[is_wr] & TLB_MMIO || cmp & TLB_MMIO ||
                  !fm_block((uintptr_t)(page + te->addend), false)));
        if ((cmp & TARGET_PAGE_MASK) != page) {
            if (st.f_absent++ < 40 && getenv("CELERITAS_FASTMEM_DEBUG")) {
                char msg[200];
                int n = snprintf(msg, sizeof(msg), "fm absent: idx %d page %08" PRIx64
                                 " %s tlb[%" PRIuPTR "] read %08" PRIx64 " write %08" PRIx64
                                 " arena prot %d\n", m, page, is_wr ? "W" : "R", idx,
                                 (uint64_t)te->addr_read, (uint64_t)te->addr_write,
                                 arenas[c][m].prot[page >> FM_PAGE_BITS]);
                if (write(2, msg, n) < 0) {
                }
            }
        } else if (!prot) {
            st.f_noprot++;
        } else if (is_wr && !(prot & PROT_WRITE)) {
            st.f_rightswrong++;
        }
        if ((prot & PROT_READ) && (!is_wr || (prot & PROT_WRITE))) {
            qemu_mutex_lock(&fm_lock);
            fm_set_page(c, m, page >> FM_PAGE_BITS,
                        (uintptr_t)(page + te->addend), prot, false);
            bool ok = (arenas[c][m].prot[page >> FM_PAGE_BITS] & prot) == prot;
            qemu_mutex_unlock(&fm_lock);
            if (ok) {
                st.fault_maps++;
                return;    /* retry the access */
            }
            st.f_mapfail++;
        }
    }
    /* the slow path: fill, MMIO, guest exception */
    st.fault_slow++;
    uc->uc_mcontext.gregs[REG_RIP] = start + e[2];
    /*
     * a site whose accesses keep taking the slow path (device registers,
     * RAM the arena cannot map such as a GPU's host memory window, pages
     * the guest translation refuses) goes back to the soft TLB: device
     * pages after a few faults, any other reason after a few more
     */
    /* atomic: vCPUs running the same block count on the same site */
    uint32_t inc = device ? FM_PATCH_SLOW / FM_PATCH_AFTER : 1;
    uint32_t was = qatomic_fetch_add(&e[3], inc);
    if (was) {
        st.repeat++;   /* this site took the slow path before */
    }
    if (was < FM_PATCH_SLOW && was + inc >= FM_PATCH_SLOW) {
        /*
         * the arena base load before the access (at least 5 bytes, inside
         * one aligned 8-byte word: tcg-target.c.inc) becomes a jmp rel32 to
         * the site's soft-TLB check, which runs the access with the TLB's
         * addend on a hit and the helper on a miss. One aligned 8-byte
         * store, so another vCPU running this block sees the old or the
         * new instruction, never a mix (as goto_tb patching relies on).
         */
        uintptr_t at = start + e[4];
        uint64_t *w = (uint64_t *)tcg_splitwx_to_rw((void *)(at & ~(uintptr_t)7));
        int sh = (at & 7) * 8;
        int32_t rel = (int32_t)((start + e[5]) - (at + 5));
        uint64_t j = 0xe9 | ((uint64_t)(uint32_t)rel << 8);
        uint64_t mask = 0xffffffffffull << sh;
        qatomic_set(w, (qatomic_read(w) & ~mask) | (j << sh));
        st.patched++;
    }
    return;

other:
    {
        /* not ours (or not a direct-access site): say so, then as before */
        char msg[256];
        int n = snprintf(msg, sizeof(msg), "celeritas fastmem: SIGSEGV at %"
                         PRIxPTR " (pc %" PRIxPTR "), not a direct access (%d, tb %p %"
                         PRIxPTR " sites %d: %x/%x %x/%x)\n", addr, pc, why, (void *)tb,
                         tb ? (uintptr_t)tb->tc.ptr : 0, tb ? tb->fm_nsites : -1,
                         why == 3 ? ((uint32_t *)((uintptr_t)tb->tc.ptr + tb->fm_sites))[0] : 0,
                         why == 3 ? ((uint32_t *)((uintptr_t)tb->tc.ptr + tb->fm_sites))[1] : 0,
                         why == 3 ? ((uint32_t *)((uintptr_t)tb->tc.ptr + tb->fm_sites))[6] : 0,
                         why == 3 ? ((uint32_t *)((uintptr_t)tb->tc.ptr + tb->fm_sites))[7] : 0);
        if (write(2, msg, n) < 0) {
            /* nothing to do */
        }
        if (why == 3) {
            uint8_t *b = (uint8_t *)pc - 12;
            n = snprintf(msg, sizeof(msg), "bytes from pc-12:");
            for (int i = 0; i < 24; i++) {
                n += snprintf(msg + n, sizeof(msg) - n, " %02x", b[i]);
            }
            msg[n++] = '\n';
            if (write(2, msg, n) < 0) {
            }
        }
    }
    /* as before this handler */
    if (old_segv.sa_flags & SA_SIGINFO && old_segv.sa_sigaction) {
        old_segv.sa_sigaction(sig, si, ctx);
    } else if (old_segv.sa_handler != SIG_DFL && old_segv.sa_handler != SIG_IGN) {
        old_segv.sa_handler(sig);
    } else {
        signal(SIGSEGV, SIG_DFL);   /* the fault repeats and ends QEMU */
    }
}

/*
 * CELERITAS_FASTMEM=check: before a direct access, the arena's page is
 * compared with a fresh walk of the guest's page tables; a page that maps
 * other memory or more rights than the walk gives is reported (the first
 * 50, with the guest PC) and unmapped, so the access takes the slow path.
 */
void HELPER(fastmem_check)(CPUArchState *env, uint64_t addr, uint32_t oi)
{
    CPUState *cpu = env_cpu(env);
    int c = fm_cpu_index(cpu);
    int m = get_mmuidx(oi);
    bool is_wr = false;
    uint64_t page = addr & ~(uint64_t)((1 << FM_PAGE_BITS) - 1);

    if (c < 0 || page >= FM_SIZE || !fastmem_xlate) {
        return;
    }
    FMArena *a = &arenas[c][m];
    uint32_t pg = page >> FM_PAGE_BITS;
    int ap = a->prot[pg];
    if (!ap) {
        return;    /* not mapped: the access faults into the slow path */
    }
    st.checked++;
    uint64_t phys = 0;
    int prot = 0;
    uintptr_t want = 0;
    bool ok = fastmem_xlate(cpu, page, m, &phys, &prot);
    if (ok) {
        hwaddr xlat, l = 1 << FM_PAGE_BITS;
        MemoryRegion *mr = address_space_translate(&address_space_memory,
                                                   phys, &xlat, &l, is_wr,
                                                   MEMTXATTRS_UNSPECIFIED);
        if (memory_region_is_ram(mr)) {
            want = (uintptr_t)qemu_map_ram_ptr(mr->ram_block, xlat);
        }
    }
    if (ok && want == a->host[pg] && !((ap & PROT_WRITE) && !(prot & PAGE_WRITE)) &&
        !((ap & PROT_READ) && !(prot & PAGE_READ))) {
        return;
    }
    if (st.mismatches++ < 50) {
        uintptr_t ra = GETPC();
        cpu_restore_state(cpu, ra);
        fprintf(stderr, "celeritas fastmem check: pc %08" PRIx64 " ea %08" PRIx64
                " mmu_idx %d: arena %s host %" PRIxPTR ", page tables %s phys %08"
                PRIx64 " host %" PRIxPTR " rights %c%c\n",
                (uint64_t)cpu->cc->get_pc(cpu), addr, m,
                ap & PROT_WRITE ? "rw" : "r", a->host[pg],
                ok ? "give" : "fail,", phys, want,
                prot & PAGE_READ ? 'r' : '-', prot & PAGE_WRITE ? 'w' : '-');
    }
    qemu_mutex_lock(&fm_lock);
    fm_unmap_page(c, m, pg);
    qemu_mutex_unlock(&fm_lock);
}

static void fm_stats(void)
{
    fprintf(stderr, "celeritas fastmem: %" PRIu64 " maps, %" PRIu64 " unmaps, "
            "%" PRIu64 " read-only, faults: %" PRIu64 " mapped, %" PRIu64
            " slow path, %" PRIu64 " sites patched; %" PRIu64 " tlbie pages, %"
            PRIu64 " index flushes; checked %" PRIu64 ", %" PRIu64 " mismatches\n",
            st.maps, st.unmaps, st.ro, st.fault_maps, st.fault_slow, st.patched,
            st.tlbie, st.flushes, st.checked, st.mismatches);
    fprintf(stderr, "celeritas fastmem: slow faults: not in TLB %" PRIu64 ", TLB entry not RAM %"
            PRIu64 ", write to read-only entry %" PRIu64 ", map failed %" PRIu64 "\n",
            st.f_absent, st.f_noprot, st.f_rightswrong, st.f_mapfail);
    fprintf(stderr, "celeritas fastmem: probes of absent pages: guest translation refused %" PRIu64
            ", device %" PRIu64 ", RAM %" PRIu64 "; repeat slow faults on a site %" PRIu64 "\n",
            st.p_inval, st.p_mmio, st.p_ram, st.repeat);
}

/* CELERITAS_FASTMEM unset or empty: the default (on, where it can work) */
static bool fm_default(void)
{
    const char *e = getenv("CELERITAS_FASTMEM");
    return !e || !*e;
}

bool fastmem_wanted(void)
{
    static int w = -1;
    if (w < 0) {
        const char *e = getenv("CELERITAS_FASTMEM");
        w = fm_default() || strcmp(e, "0") != 0;
    }
    return w;
}

/* called once at TCG start, before any code is generated */
void fastmem_global_init(void)
{
    if (!fastmem_wanted()) {
        return;
    }
    qemu_mutex_init(&fm_lock);
    fm_ncpus = current_machine && current_machine->smp.max_cpus > 0 ?
               current_machine->smp.max_cpus : 1;
    arenas = g_malloc0(sizeof(*arenas) * fm_ncpus);
    fm_cpus = g_new0(CPUState *, fm_ncpus);
    rmap = g_new0(GHashTable *, fm_ncpus);
    for (int i = 0; i < fm_ncpus; i++) {
        rmap[i] = g_hash_table_new(g_direct_hash, g_direct_equal);
    }
    struct sigaction sa = { 0 };
    sa.sa_sigaction = fm_segv;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &old_segv);
    const char *e = getenv("CELERITAS_FASTMEM_STATS");
    fastmem_check = !fm_default() && !strcmp(getenv("CELERITAS_FASTMEM"), "check");
    if ((e && *e == '1') || fastmem_check) {
        atexit(fm_stats);
    }
    fastmem_on = true;
}

/* per CPU: the arenas, and their bases where generated code reads them */
void fastmem_cpu_init(CPUState *cpu)
{
    if (!fastmem_on) {
        return;
    }
    int c = 0;
    while (c < fm_ncpus && fm_cpus[c]) {
        c++;
    }
    /*
     * by default only where it works as intended: guest RAM from the memfd
     * backend (not -mem-path or a user's memory backend, which the arena
     * cannot map a second time); asked for explicitly it runs anyway (the
     * soft-TLB fallback covers RAM it cannot map)
     */
    if (c == 0 && fm_default() && current_machine &&
        (!current_machine->memdev ||
         !object_dynamic_cast(OBJECT(current_machine->memdev), TYPE_MEMORY_BACKEND_MEMFD))) {
        fastmem_on = false;
        return;
    }
    if (c == fm_ncpus) {
        error_report("celeritas fastmem: more CPUs than the machine's maximum (%d)", fm_ncpus);
        exit(1);
    }
    /* address space only: 4 GB per MMU index and CPU, reserved, no memory */
    for (int m = 0; m < NB_MMU_MODES; m++) {
        FMArena *a = &arenas[c][m];
        a->base = fm_reserve(FM_SIZE + FM_GUARD);
        a->prot = fm_zeroed(FM_PAGES);
        a->host = fm_zeroed(FM_PAGES * sizeof(uintptr_t));
        if (!a->base || !a->prot || !a->host) {
            error_report("celeritas fastmem: no address space for the arenas "
                         "(CELERITAS_FASTMEM=0 turns it off)");
            exit(1);
        }
        cpu->neg.fm_base[m] = (uintptr_t)a->base;
    }
    fm_cpus[c] = cpu;
}

#else  /* other hosts: not yet */

void HELPER(fastmem_check)(CPUArchState *env, uint64_t addr, uint32_t oi) { }

bool fastmem_wanted(void) { return false; }
void fastmem_global_init(void) { }
void fastmem_cpu_init(CPUState *cpu) { }
void fastmem_fill(CPUState *cpu, int mmu_idx, vaddr page,
                  const CPUTLBEntry *e, const CPUTLBEntryFull *full) { }
void fastmem_flush_idx(CPUState *cpu, int mmu_idx) { }
void fastmem_flush_page(CPUState *cpu, int mmu_idx, vaddr page) { }
void fastmem_flush_range(CPUState *cpu, int mmu_idx, vaddr addr, vaddr len) { }
void fastmem_tlbie(CPUState *cpu, const vaddr *pages, int n) { }
void fastmem_reset_dirty(CPUState *cpu, uintptr_t start, uintptr_t length) { }

#endif
