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
 * On by default on Linux and Windows x86-64 hosts for 32-bit guests (other
 * hosts: the soft TLB as always); CELERITAS_FASTMEM=0 turns it off, =check
 * checks every direct access. See docs/reference.md.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/thread.h"
#include "qemu/atomic.h"
#include "qemu/rcu.h"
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
#include "exec/page-protection.h"
#include "accel/tcg/cpu-loop.h"
#include "system/memory.h"
#include "system/address-spaces.h"
#include "system/runstate.h"
#include "system/ramlist.h"
#include "qemu/error-report.h"
#include "exec/target_page.h"

bool fastmem_on;
bool fastmem_check;
bool (*fastmem_xlate)(CPUState *cpu, vaddr addr, int mmu_idx,
                      uint64_t *phys, int *prot, uint64_t *pte);

#if (defined(__linux__) || defined(_WIN32)) && defined(__x86_64__) && \
    !defined(CONFIG_USER_ONLY)
#ifdef _WIN32
#define PROT_READ  1
#define PROT_WRITE 2
#else
#include <sys/mman.h>
#include <signal.h>
#include <ucontext.h>
#endif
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
    uint8_t *listed;      /* per page, a bit: in its class list (cls) */
    uint8_t *stale;       /* per page, a bit: mapped or unmapped since its
                             class entry's snapshot was taken */
    uint32_t nlisted;     /* entries of this arena in the class lists */
#ifdef _WIN32
    uint8_t *split;       /* per page, a bit: the page is its own placeholder */
    uint32_t lo, hi;      /* pages [lo, hi) hold every mapped page */
#endif
} FMArena;

typedef struct FMBlock {
    uintptr_t host;
    size_t size;
#ifdef _WIN32
    HANDLE section;
#else
    int fd;
#endif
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
/*
 * The 750/74xx TLB congruence classes: 64 sets, (EA >> 12) & 63. Per CPU
 * and class, the arena pages mapped since the class was last flushed,
 * each once (FMArena.listed); a page unmapped since stays listed until
 * then. Each entry keeps the page table entry that mapped the page at its
 * last check, so that the next check is one compare (fm_revalidate).
 * spare: an empty list per CPU to swap in at a flush
 */
#define FM_CLASSES 64
#define FM_NO_PTE ((uintptr_t)1)
typedef struct FMClassEnt {
    uint32_t key;       /* (mmu_idx << 20) | page */
    uintptr_t pte_host; /* host address of the page table entry; 0: none
                           yet (walk); FM_NO_PTE: no entry maps it (a BAT,
                           real mode), only a full flush changes that */
    uint64_t pte_val;   /* its 8 bytes then */
} FMClassEnt;
static GArray **cls, **cls_spare;
static bool fm_classes = true;  /* CELERITAS_FASTMEM_CLASSES=0: named pages only */
/* arenas emptied while fastmem_tlbie walks a list (fm_arena_reset) */
static uint32_t fm_walk_reset;
/* CELERITAS_FASTMEM_FAILTEST=N: every Nth unmap or protect fails (tests) */
static unsigned fm_failtest, fm_failcount;

static bool fm_fail_now(void)
{
    return fm_failtest && ++fm_failcount % fm_failtest == 0;
}

static inline void fm_bit_set(uint8_t *map, uint32_t page)
{
    map[page >> 3] |= 1 << (page & 7);
}

static inline void fm_bit_clear(uint8_t *map, uint32_t page)
{
    map[page >> 3] &= ~(1 << (page & 7));
}

static inline bool fm_bit(const uint8_t *map, uint32_t page)
{
    return map[page >> 3] & (1 << (page & 7));
}
static struct {
    uint64_t maps, unmaps, fault_maps, fault_slow, patched, tlbie, flushes, ro;
    uint64_t checked, mismatches;
    uint64_t f_absent, f_noprot, f_rightswrong, f_mapfail, f_unmapfail;
    uint64_t p_inval, p_mmio, p_ram, repeat;
    uint64_t reval_seen, reval, reval_ro, reval_drop;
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

/*
 * The host's part: reserving an arena, mapping one RAM page into it,
 * changing its rights, unmapping it, and unmapping all of an arena.
 */
#define FM_AT(a, page) ((a)->base + ((size_t)(page) << FM_PAGE_BITS))

#ifdef _WIN32
/*
 * Windows: an arena is a placeholder reservation; a page to map is split
 * off it as a placeholder of its own (once: it stays one when unmapped)
 * and replaced by a 4 KB view of the RAM block's section.
 */
#define FM_RAM_BACKEND TYPE_MEMORY_BACKEND_RAM
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER  0x00040000
#define MEM_REPLACE_PLACEHOLDER  0x00004000
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
typedef PVOID (WINAPI *FMVirtualAlloc2)(HANDLE, PVOID, SIZE_T, ULONG, ULONG,
                                        void *, ULONG);
typedef PVOID (WINAPI *FMMapViewOfFile3)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T,
                                         ULONG, ULONG, void *, ULONG);
typedef BOOL (WINAPI *FMUnmapViewOfFile2)(HANDLE, PVOID, ULONG);
static FMVirtualAlloc2 fm_va2;
static FMMapViewOfFile3 fm_mv3;
static FMUnmapViewOfFile2 fm_uv2;

static bool fm_os_init(void)
{
    HMODULE k = GetModuleHandleA("kernelbase.dll");
    if (k) {
        fm_va2 = (FMVirtualAlloc2)(void *)GetProcAddress(k, "VirtualAlloc2");
        fm_mv3 = (FMMapViewOfFile3)(void *)GetProcAddress(k, "MapViewOfFile3");
        fm_uv2 = (FMUnmapViewOfFile2)(void *)GetProcAddress(k, "UnmapViewOfFile2");
    }
    return fm_va2 && fm_mv3 && fm_uv2;
}

static void *fm_reserve(size_t size)
{
    return fm_va2(GetCurrentProcess(), NULL, size,
                  MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
}

static void *fm_zeroed(size_t size)
{
    return VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

static DWORD fm_win_prot(int prot)
{
    return prot & PROT_WRITE ? PAGE_READWRITE : PAGE_READONLY;
}

static bool fm_os_unmap(FMArena *a, uint32_t page)
{
    return fm_uv2(GetCurrentProcess(), FM_AT(a, page), MEM_PRESERVE_PLACEHOLDER);
}

/* map RAM page @h of @b at @page, replacing what is there; false: nothing is */
static bool fm_os_map(FMArena *a, uint32_t page, const FMBlock *b, uintptr_t h,
                      int prot)
{
    void *at = FM_AT(a, page);
    uint8_t bit = 1 << (page & 7);

    if (a->prot[page]) {
        fm_os_unmap(a, page);
    } else if (!(a->split[page >> 3] & bit)) {
        /*
         * fails when the page is a placeholder of its own already (both
         * neighbours split off): the view below replaces it all the same
         */
        VirtualFree(at, 1 << FM_PAGE_BITS, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    }
    /*
     * a view's rights can later go no higher than those it was mapped
     * with: map it writable, then lower them
     */
    if (fm_mv3(b->section, GetCurrentProcess(), at, b->fd_offset + (h - b->host),
               1 << FM_PAGE_BITS, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE,
               NULL, 0) != at) {
        return false;
    }
    if (!(prot & PROT_WRITE)) {
        DWORD old;
        if (!VirtualProtect(at, 1 << FM_PAGE_BITS, PAGE_READONLY, &old)) {
            fm_os_unmap(a, page);
            return false;
        }
    }
    a->split[page >> 3] |= bit;
    a->lo = MIN(a->lo, page);
    a->hi = MAX(a->hi, page + 1);
    return true;
}

static bool fm_os_protect(FMArena *a, uint32_t page, int prot)
{
    DWORD old;
    return VirtualProtect(FM_AT(a, page), 1 << FM_PAGE_BITS, fm_win_prot(prot),
                          &old);
}

/* unmap every page of the arena, and zero its prot and host */
static bool fm_os_unmap_all(FMArena *a)
{
    bool ok = true;
    for (uint32_t p = a->lo; p < a->hi; p++) {
        if (a->prot[p]) {
            ok &= fm_os_unmap(a, p);
            a->prot[p] = 0;
            a->host[p] = 0;
        }
    }
    a->lo = FM_PAGES;
    a->hi = 0;
    return ok;
}

static bool fm_os_arena(FMArena *a)
{
    a->split = fm_zeroed(FM_PAGES / 8);
    a->lo = FM_PAGES;
    a->hi = 0;
    return a->split;
}

#else  /* Linux */

#define FM_RAM_BACKEND TYPE_MEMORY_BACKEND_MEMFD

static bool fm_os_init(void)
{
    return true;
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

static bool fm_os_unmap(FMArena *a, uint32_t page)
{
    return mmap(FM_AT(a, page), 1 << FM_PAGE_BITS, PROT_NONE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED,
                -1, 0) != MAP_FAILED;
}

static bool fm_os_map(FMArena *a, uint32_t page, const FMBlock *b, uintptr_t h,
                      int prot)
{
    return mmap(FM_AT(a, page), 1 << FM_PAGE_BITS, prot, MAP_SHARED | MAP_FIXED,
                b->fd, b->fd_offset + (h - b->host)) != MAP_FAILED;
}

static bool fm_os_protect(FMArena *a, uint32_t page, int prot)
{
    return !mprotect(FM_AT(a, page), 1 << FM_PAGE_BITS, prot);
}

/*
 * one mapping over the whole arena: it needs no more of the host's mapping
 * count than the arena had, so it is the fallback when one page fails
 * (on Windows unmapping all is a page at a time as well: a page that
 * refused once likely refuses again, and fm_arena_reset then gives up)
 */
static bool fm_os_unmap_all(FMArena *a)
{
    bool ok = mmap(a->base, FM_SIZE, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED,
                   -1, 0) != MAP_FAILED;
    /* zero-fill-on-demand memory: dropping the pages zeroes them */
    if (madvise(a->prot, FM_PAGES, MADV_DONTNEED) ||
        madvise(a->host, FM_PAGES * sizeof(uintptr_t), MADV_DONTNEED)) {
        memset(a->prot, 0, FM_PAGES);
        memset(a->host, 0, FM_PAGES * sizeof(uintptr_t));
    }
    return ok;
}

static bool fm_os_arena(FMArena *a)
{
    return true;
}
#endif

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
#ifdef _WIN32
    HANDLE section;
    uint64_t section_offset;
    if (!rb || !rb->host ||
        !qemu_win32_ram_section(rb->host, &section, &section_offset)) {
        return NULL;
    }
#else
    if (!rb || rb->fd < 0) {
        return NULL;
    }
#endif
    FMBlock *b = &blocks[n];
    b->host = (uintptr_t)rb->host;
    b->size = rb->max_length;
#ifdef _WIN32
    b->section = section;
    b->fd_offset = section_offset;
#else
    b->fd = rb->fd;
    b->fd_offset = rb->fd_offset;
#endif
    qatomic_store_release(&nblocks, n + 1);
    return b;
}

/*
 * A RAM block freed (a backend deleted, a device unplugged): its entry is
 * emptied, so a block later at the same host range (or with the same fd
 * number) is looked up afresh instead of mapping the old file. The slot is
 * not reused: readers walk the table without the lock. The arenas lose the
 * pages with the TLB flush that removing the memory region brings.
 */
static void fm_block_removed(RAMBlockNotifier *n, void *host, size_t size, size_t max_size)
{
    qemu_mutex_lock(&fm_lock);
    int nb = qatomic_load_acquire(&nblocks);
    for (int i = 0; i < nb; i++) {
        if (blocks[i].host == (uintptr_t)host) {
            qatomic_set(&blocks[i].size, 0);
        }
    }
    qemu_mutex_unlock(&fm_lock);
}

static RAMBlockNotifier fm_ram_notifier = {
    .ram_block_removed = fm_block_removed,
};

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

/* page @page of arena @m was mapped anew or changed: into its class list */
static void fm_class_add(int c, int m, uint32_t page)
{
    FMArena *a = &arenas[c][m];
    if (!fm_classes || !fastmem_xlate) {
        return;
    }
    fm_bit_set(a->stale, page);
    if (!fm_bit(a->listed, page)) {
        FMClassEnt ent = { .key = (m << 20) | page };
        fm_bit_set(a->listed, page);
        a->nlisted++;
        g_array_append_val(cls[c * FM_CLASSES + page % FM_CLASSES], ent);
    }
}

/* arena @m of CPU @c is empty: its pages leave the class lists */
static void fm_class_drop_idx(int c, int m)
{
    FMArena *a = &arenas[c][m];
    fm_walk_reset |= 1u << m;
    if (!a->nlisted) {
        return;
    }
    for (int k = 0; k < FM_CLASSES; k++) {
        GArray *v = cls[c * FM_CLASSES + k];
        guint j = 0;
        for (guint i = 0; i < v->len; i++) {
            FMClassEnt ent = g_array_index(v, FMClassEnt, i);
            if ((int)(ent.key >> 20) == m) {
                fm_bit_clear(a->listed, ent.key & (FM_PAGES - 1));
            } else {
                g_array_index(v, FMClassEnt, j++) = ent;
            }
        }
        g_array_set_size(v, j);
    }
    a->nlisted = 0;
}

/*
 * empty arena @m of CPU @c. A page the arena keeps mapped after the guest
 * dropped it would be a way around the guest's MMU, so if even this fails
 * there is no safe way on
 */
static void fm_arena_reset(int c, int m)
{
    if (!fm_os_unmap_all(&arenas[c][m])) {
        error_report("celeritas fastmem: the host refused to unmap an arena; "
                     "CELERITAS_FASTMEM=0 turns fastmem off");
        abort();
    }
    g_hash_table_foreach_remove(rmap[c], rmap_drop_idx, GUINT_TO_POINTER(m));
    fm_class_drop_idx(c, m);
    st.flushes++;
}

static void fm_unmap_page(int c, int m, uint32_t page)
{
    FMArena *a = &arenas[c][m];
    if (a->prot[page]) {
        fm_bit_set(a->stale, page);
        if (fm_fail_now() || !fm_os_unmap(a, page)) {
            st.f_unmapfail++;
            fm_arena_reset(c, m);
            return;
        }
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
    if (a->prot[page] && a->host[page] == h) {
        if (!fm_os_protect(a, page, prot)) {
            fm_unmap_page(c, m, page);
            return;
        }
    } else {
        if (a->prot[page]) {
            rmap_del(c, a->host[page], (m << 20) | page);
        }
        if (!fm_os_map(a, page, b, h, prot)) {
            a->prot[page] = 1;   /* something was there: unmap for sure */
            a->host[page] = 0;
            fm_unmap_page(c, m, page);
            return;
        }
        rmap_add(c, h, (m << 20) | page);
    }
    a->prot[page] = prot;
    a->host[page] = h;
    fm_class_add(c, m, page);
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

void fastmem_flush_idx(CPUState *cpu, int mmu_idx)
{
    int c = fm_cpu_index(cpu);
    if (c < 0) {
        return;
    }
    qemu_mutex_lock(&fm_lock);
    fm_arena_reset(c, mmu_idx);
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

/*
 * A page of a flushed class that tlbie did not name (@ent, its class
 * entry): the TLB entry real hardware would drop is reloaded from the page
 * tables at once. The page stays if it maps the same host page with its
 * rights; it becomes read-only if only the write right is gone (changed
 * bit clear); else it goes (another page, no rights, referenced bit clear,
 * not RAM). True: it stays, and @ent has its page table entry now.
 * The caller has seen that the entry changed or the page did.
 */
static bool fm_revalidate(CPUState *cpu, int c, int m, uint32_t page, FMClassEnt *ent)
{
    FMArena *a = &arenas[c][m];
    uint64_t phys, pte = UINT64_MAX;
    int prot = 0, keep = 0;

    st.reval++;
    ent->pte_host = 0;
    RCU_READ_LOCK_GUARD();
    if (fastmem_xlate(cpu, (vaddr)page << FM_PAGE_BITS, m, &phys, &prot, &pte) &&
        !(prot & FASTMEM_PROT_UNREF)) {
        hwaddr xlat, l = 1 << FM_PAGE_BITS;
        MemoryRegion *mr = address_space_translate(&address_space_memory, phys,
                                                   &xlat, &l, false,
                                                   MEMTXATTRS_UNSPECIFIED);
        if (memory_region_is_ram(mr) &&
            (uintptr_t)qemu_map_ram_ptr(mr->ram_block, xlat) == a->host[page]) {
            keep = a->prot[page] & ((prot & PAGE_READ ? PROT_READ : 0) |
                                    (prot & PAGE_WRITE ? PROT_WRITE : 0));
        }
    }
    if (keep && keep != a->prot[page]) {
        if (keep != PROT_READ || fm_fail_now() || !fm_os_protect(a, page, PROT_READ)) {
            keep = 0;
        } else {
            a->prot[page] = PROT_READ;
            st.reval_ro++;
        }
    }
    if (!keep) {
        fm_unmap_page(c, m, page);
        st.reval_drop++;
        return false;
    }
    /* the entry to compare with at the next check */
    if (pte == UINT64_MAX) {
        ent->pte_host = FM_NO_PTE;
        return true;
    }
    hwaddr xlat, l = 8;
    MemoryRegion *mr = address_space_translate(&address_space_memory, pte, &xlat,
                                               &l, false, MEMTXATTRS_UNSPECIFIED);
    if (memory_region_is_ram(mr) && l >= 8) {
        void *p = qemu_map_ram_ptr(mr->ram_block, xlat);
        memcpy(&ent->pte_val, p, 8);
        ent->pte_host = (uintptr_t)p;
    }
    return true;
}

/*
 * The guest's tlbie (32-bit hash MMU, one CPU): @pages, the pages it named
 * (n <= CEL_TLBIE_PAGES), and @classes, their congruence classes as a
 * mask. On the 750/74xx a tlbie drops every entry of the class: an OS may
 * name any page of a class, or flush the TLB with one tlbie per class.
 * - the named pages leave the arena, in every MMU index (as before);
 * - every other arena page of those classes, in every index, mapped since
 *   its class was last flushed, is checked against the page tables
 *   (fm_revalidate), not dropped: dropping costs a host call per page now
 *   and a fault per page later (about 4 s of a gcc run), and most pages
 *   have not changed. A page whose page table entry is as at its last
 *   check, and which was not mapped again since, is unchanged: one
 *   compare (the segment registers, SDR1 and BAT changes flush the whole
 *   TLB, and so the arenas).
 */
void fastmem_tlbie(CPUState *cpu, uint64_t classes, const vaddr *pages, int n)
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
    if (!fm_classes || !fastmem_xlate) {
        classes = 0;
    }
    for (int k = 0; classes; k++, classes >>= 1) {
        if (!(classes & 1)) {
            continue;
        }
        /* the list is taken out first: pages still mapped go into a new one */
        GArray *v = cls[c * FM_CLASSES + k];
        GArray *keep = cls_spare[c];
        cls[c * FM_CLASSES + k] = keep;
        fm_walk_reset = 0;
        for (guint i = 0; i < v->len; i++) {
            FMClassEnt *ent = &g_array_index(v, FMClassEnt, i);
            int m = ent->key >> 20;
            uint32_t page = ent->key & (FM_PAGES - 1);
            FMArena *a = &arenas[c][m];
            st.reval_seen++;
            if (fm_walk_reset & (1u << m)) {
                /* its arena was emptied meanwhile: the entry goes too */
                fm_bit_clear(a->listed, page);
                continue;
            }
            if (!fm_bit(a->stale, page) && ent->pte_host &&
                (ent->pte_host == FM_NO_PTE ||
                 !memcmp((void *)ent->pte_host, &ent->pte_val, 8))) {
                g_array_append_val(keep, *ent);
                continue;
            }
            fm_bit_clear(a->stale, page);
            bool kept = a->prot[page] && fm_revalidate(cpu, c, m, page, ent);
            if (fm_walk_reset & (1u << m)) {
                fm_bit_clear(a->listed, page); /* emptied by the check */
            } else if (kept) {
                g_array_append_val(keep, *ent);
            } else {
                fm_bit_clear(a->listed, page);
                a->nlisted--;
            }
        }
        g_array_set_size(v, 0);
        cls_spare[c] = v;
    }
    qemu_mutex_unlock(&fm_lock);
}

/* host RAM [start, start+length) gets code to watch: its pages read-only */
void fastmem_reset_dirty(CPUState *cpu, uintptr_t start, uintptr_t length)
{
    int c = fm_cpu_index(cpu);
    if (c < 0) {
        return;
    }
    /* arenas where a page stayed writable: emptied after the walk */
    uint32_t failed = 0;
    QEMU_BUILD_BUG_ON(NB_MMU_MODES > 32);

    qemu_mutex_lock(&fm_lock);
    for (uintptr_t h = start & ~(uintptr_t)((1 << FM_PAGE_BITS) - 1);
         h < start + length; h += 1 << FM_PAGE_BITS) {
        GArray *v = g_hash_table_lookup(rmap[c], (gpointer)h);
        for (guint i = 0; v && i < v->len; i++) {
            uint32_t key = g_array_index(v, uint32_t, i);
            FMArena *a = &arenas[c][key >> 20];
            uint32_t page = key & (FM_PAGES - 1);
            if (a->prot[page] & PROT_WRITE) {
                if (fm_fail_now() || !fm_os_protect(a, page, PROT_READ)) {
                    failed |= 1u << (key >> 20);
                    continue;
                }
                a->prot[page] = PROT_READ;
                st.ro++;
            }
        }
    }
    for (int m = 0; failed; m++, failed >>= 1) {
        if (failed & 1) {
            st.f_unmapfail++;
            fm_arena_reset(c, m);
        }
    }
    qemu_mutex_unlock(&fm_lock);
}

/*
 * The fault handler. A fault inside an arena comes from a direct access in
 * generated code: map the page if its TLB entry allows this access (an
 * entry filled or made writable since), else continue at the slow path.
 */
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

/*
 * A fault at @addr by the instruction at *@rip: true when handled (retry,
 * or *@rip changed to the slow path), false when not a direct access (said
 * on stderr unless outside the arenas and @quiet_outside).
 */
static bool fm_fault(uintptr_t addr, bool is_wr, uintptr_t *rip,
                     bool quiet_outside)
{
    uintptr_t pc = *rip;
    int c, m, why = 1;
    TranslationBlock *tb = NULL;

    if (!fm_find(addr, &c, &m)) {
        if (quiet_outside) {
            return false;
        }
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
                return true;    /* retry the access */
            }
            st.f_mapfail++;
        }
    }
    /* the slow path: fill, MMIO, guest exception */
    st.fault_slow++;
    *rip = start + e[2];
    /*
     * a site whose accesses keep taking the slow path (device registers,
     * RAM the arena cannot map such as a GPU's host memory window, pages
     * the guest translation refuses) goes back to the soft TLB: device
     * pages after a few faults, any other reason after a few more
     */
    /*
     * atomic: vCPUs running the same block count on the same site. The
     * site table lies in the code buffer: with split-wx its execute view
     * (tb->tc.ptr) is read-only, so the count goes through the writable view
     */
    uint32_t inc = device ? FM_PATCH_SLOW / FM_PATCH_AFTER : 1;
    uint32_t was = qatomic_fetch_add((uint32_t *)tcg_splitwx_to_rw(&e[3]), inc);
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
    return true;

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
                         why == 3 && tb->fm_nsites > 1 ? ((uint32_t *)((uintptr_t)tb->tc.ptr + tb->fm_sites))[6] : 0,
                         why == 3 && tb->fm_nsites > 1 ? ((uint32_t *)((uintptr_t)tb->tc.ptr + tb->fm_sites))[7] : 0);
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
    return false;
}

#ifdef _WIN32
static LONG CALLBACK fm_veh(EXCEPTION_POINTERS *ep)
{
    EXCEPTION_RECORD *r = ep->ExceptionRecord;
    uintptr_t rip;

    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
        r->NumberParameters < 2) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    /*
     * any access violation of the process comes here first, some of them
     * handled further on (in libraries): only arena addresses are ours
     */
    rip = ep->ContextRecord->Rip;
    if (!fm_fault(r->ExceptionInformation[1], r->ExceptionInformation[0] == 1,
                  &rip, true)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    ep->ContextRecord->Rip = rip;
    return EXCEPTION_CONTINUE_EXECUTION;
}

static void fm_os_handler(void)
{
    AddVectoredExceptionHandler(1, fm_veh);
}

#else
static struct sigaction old_segv;

static void fm_segv(int sig, siginfo_t *si, void *ctx)
{
    ucontext_t *uc = ctx;
    uintptr_t rip = uc->uc_mcontext.gregs[REG_RIP];

    if (fm_fault((uintptr_t)si->si_addr, uc->uc_mcontext.gregs[REG_ERR] & 2,
                 &rip, false)) {
        uc->uc_mcontext.gregs[REG_RIP] = rip;
        return;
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

static void fm_os_handler(void)
{
    struct sigaction sa = { 0 };
    sa.sa_sigaction = fm_segv;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &old_segv);
}

/*
 * When the guest first runs (displays, audio and their libraries are set
 * up by then): a SIGSEGV handler installed after ours would turn every
 * arena fault into a crash. Ours goes back in front, calling that one for
 * faults that are not ours, and the change is reported.
 */
static void fm_os_check_handler(void *opaque, bool running, RunState state)
{
    static bool done;
    struct sigaction cur;
    if (!running || done) {
        return;
    }
    done = true;
    if (sigaction(SIGSEGV, NULL, &cur) == 0 && !((cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == fm_segv)) {
        warn_report("celeritas fastmem: another SIGSEGV handler was installed after fastmem's; "
                    "fastmem's is put back in front of it");
        struct sigaction sa = { 0 };
        sa.sa_sigaction = fm_segv;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER;
        sigemptyset(&sa.sa_mask);
        old_segv = cur;
        sigaction(SIGSEGV, &sa, NULL);
    }
}
#endif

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
    uint64_t pte;
    bool ok = fastmem_xlate(cpu, page, m, &phys, &prot, &pte);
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
            PRIu64 ", write to read-only entry %" PRIu64 ", map failed %" PRIu64
            "; unmap or protect failed %" PRIu64 "\n",
            st.f_absent, st.f_noprot, st.f_rightswrong, st.f_mapfail,
            st.f_unmapfail);
    fprintf(stderr, "celeritas fastmem: probes of absent pages: guest translation refused %" PRIu64
            ", device %" PRIu64 ", RAM %" PRIu64 "; repeat slow faults on a site %" PRIu64 "\n",
            st.p_inval, st.p_mmio, st.p_ram, st.repeat);
    fprintf(stderr, "celeritas fastmem: tlbie classes: %" PRIu64 " pages looked at, %"
            PRIu64 " walked: %" PRIu64 " made read-only, %" PRIu64 " dropped\n",
            st.reval_seen, st.reval, st.reval_ro, st.reval_drop);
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
    if (!fm_os_init()) {
        if (!fm_default()) {
            warn_report("celeritas fastmem: the host lacks what it needs; off");
        }
        return;
    }
    qemu_mutex_init(&fm_lock);
    fm_ncpus = current_machine && current_machine->smp.max_cpus > 0 ?
               current_machine->smp.max_cpus : 1;
    arenas = g_malloc0(sizeof(*arenas) * fm_ncpus);
    fm_cpus = g_new0(CPUState *, fm_ncpus);
    rmap = g_new0(GHashTable *, fm_ncpus);
    cls = g_new0(GArray *, fm_ncpus * FM_CLASSES);
    cls_spare = g_new0(GArray *, fm_ncpus);
    for (int i = 0; i < fm_ncpus; i++) {
        rmap[i] = g_hash_table_new(g_direct_hash, g_direct_equal);
        cls_spare[i] = g_array_new(false, false, sizeof(FMClassEnt));
        for (int k = 0; k < FM_CLASSES; k++) {
            cls[i * FM_CLASSES + k] = g_array_new(false, false, sizeof(FMClassEnt));
        }
    }
    const char *ce = getenv("CELERITAS_FASTMEM_CLASSES");
    fm_classes = !(ce && *ce == '0');
    const char *ft = getenv("CELERITAS_FASTMEM_FAILTEST");
    fm_failtest = ft ? (unsigned)atoi(ft) : 0;
    fm_os_handler();
    ram_block_notifier_add(&fm_ram_notifier);
#ifndef _WIN32
    /* a vectored handler added first (Windows) stays first */
    qemu_add_vm_change_state_handler(fm_os_check_handler, NULL);
#endif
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
     * backend on Linux, anonymous RAM (a section, oslib-win32.c) on Windows;
     * not -mem-path or another memory backend, which the arena cannot map a
     * second time. Asked for explicitly it runs anyway (the soft-TLB
     * fallback covers RAM it cannot map)
     */
    if (c == 0 && fm_default() && current_machine &&
        (!current_machine->memdev ||
         !object_dynamic_cast(OBJECT(current_machine->memdev), FM_RAM_BACKEND))) {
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
        a->listed = fm_zeroed(FM_PAGES / 8);
        a->stale = fm_zeroed(FM_PAGES / 8);
        if (!a->base || !a->prot || !a->host || !a->listed || !a->stale ||
            !fm_os_arena(a)) {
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
void fastmem_tlbie(CPUState *cpu, uint64_t classes, const vaddr *pages, int n) { }
void fastmem_reset_dirty(CPUState *cpu, uintptr_t start, uintptr_t length) { }

#endif
