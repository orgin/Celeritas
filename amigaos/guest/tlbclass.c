/*
 * tlbclass: a tlbie drops its whole TLB congruence class (750/74xx: 64
 * sets, the low 6 bits of the page number), also in Celeritas' fastmem
 * arena (the 12-13 review's item 13).
 *
 * A page V of this program's memory is read once (fastmem maps it in the
 * arena). Then, in supervisor mode with interrupts off, V's page table
 * entry is pointed at another physical page, and tlbie names not V but
 * V ^ 0x40000: another page of the same class. A read of V must now see
 * the other page, as on real hardware. Before the fix the arena kept V's
 * old mapping (only the named page left it) and the read saw the old page.
 * The entry is then put back (tlbie V) and V must read as before.
 *
 * Then the referenced and changed bits: both cleared in V's entry, and a
 * tlbie of another page of V's class. The next load from V must set R
 * again (and leave C clear), the next store C, as a TLB reload does on
 * real hardware; a tlbie of another page of the class with the entry
 * unchanged leaves V as it is.
 *
 * Prints "TLBCLASS ok|FAIL|skip ..." and returns RETURN_OK when it passed.
 * For a test machine: it changes the page table directly.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <exec/exec.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include <proto/dos.h>

static const char __attribute__((used)) verstag[] = "\0$VER: tlbclass 1.0 (13.12.2026) Celeritas test";

static uint32 mfsrin(uint32 ea)
{
    uint32 sr;
    __asm__ volatile("mfsrin %0,%1" : "=r"(sr) : "r"(ea));
    return sr;
}

static uint32 mfsdr1(void)
{
    uint32 v;
    __asm__ volatile("mfspr %0,25" : "=r"(v));
    return v;
}

/* a word of physical memory: data translation off for two instructions */
static uint32 phys_read(uint32 pa)
{
    uint32 msr, off, v;
    __asm__ volatile("mfmsr %0\n\t"
                     "rlwinm %1,%0,0,28,26\n\t" /* MSR[DR] off */
                     "sync\n\t"
                     "mtmsr %1\n\t"
                     "isync\n\t"
                     "lwz %2,0(%3)\n\t"
                     "sync\n\t"
                     "mtmsr %0\n\t"
                     "isync"
                     : "=&r"(msr), "=&r"(off), "=&r"(v) : "b"(pa) : "memory");
    return v;
}

static void phys_write(uint32 pa, uint32 v)
{
    uint32 msr, off;
    __asm__ volatile("mfmsr %0\n\t"
                     "rlwinm %1,%0,0,28,26\n\t"
                     "sync\n\t"
                     "mtmsr %1\n\t"
                     "isync\n\t"
                     "stw %2,0(%3)\n\t"
                     "sync\n\t"
                     "mtmsr %0\n\t"
                     "isync"
                     : "=&r"(msr), "=&r"(off) : "r"(v), "b"(pa) : "memory");
}

static void tlbie(uint32 ea)
{
    __asm__ volatile("sync\n\ttlbie %0\n\teieio\n\ttlbsync\n\tsync\n\tisync" : : "r"(ea) : "memory");
}

/* the physical address of V's page table entry's second word, or 0 */
static uint32 find_pte(uint32 v)
{
    uint32 vsid = mfsrin(v) & 0xffffff;
    uint32 sdr1 = mfsdr1(), org = sdr1 & 0xffff0000, mask = sdr1 & 0x1ff;
    uint32 pi = (v >> 12) & 0xffff, api = (v >> 22) & 0x3f;
    uint32 hash = (vsid & 0x7ffff) ^ pi;
    for (int h = 0; h < 2; h++, hash = ~hash) {
        uint32 pteg = org | ((((hash >> 10) & mask)) << 16) | ((hash & 0x3ff) << 6);
        uint32 want = 0x80000000 | (vsid << 7) | (h << 6) | api;
        for (int i = 0; i < 8; i++) {
            if (phys_read(pteg + 8 * i) == want) {
                return pteg + 8 * i + 4;
            }
        }
    }
    return 0;
}

static volatile uint32 sink;

static void write_v(volatile uint32 *p, uint32 x)
{
    for (int i = 0; i < 4; i++) {
        p[i & 1 ? 1 : 0] = x;
    }
}

static uint32 read_v(volatile uint32 *p)
{
    uint32 x = 0;
    for (int i = 0; i < 4; i++) { /* the same load site, several times */
        x = p[i & 1 ? 1 : 0];
    }
    return x;
}

int main(void)
{
    struct MMUIFace *IMMU = (struct MMUIFace *)IExec->GetInterface((struct Library *)SysBase, "mmu", 1, NULL);
    uint32 *a = IExec->AllocVecTags(4096, AVT_Alignment, 4096, AVT_Contiguous, TRUE, AVT_Lock, TRUE, TAG_END);
    uint32 *b = IExec->AllocVecTags(4096, AVT_Alignment, 4096, AVT_Contiguous, TRUE, AVT_Lock, TRUE, TAG_END);
    int rc = RETURN_FAIL;
    if (!IMMU || !a || !b) {
        IDOS->Printf("TLBCLASS skip no memory or no MMU interface\n");
        goto out;
    }
    for (int i = 0; i < 1024; i++) {
        a[i] = 0xaaaaaaaa;
        b[i] = 0xbbbbbbbb;
    }
    uint32 before = read_v(a), during, after;

    IExec->Disable();
    APTR stack = IExec->SuperState();
    /* in supervisor mode: the kernel's GetPhysicalAddress uses mfsrin */
    uint32 pb = (uint32)IMMU->GetPhysicalAddress(b);
    uint32 pte = find_pte((uint32)a), old = pte ? phys_read(pte) : 0;
    if (pte && pb) {
        phys_write(pte, (old & 0xfff) | (pb & ~0xfffu));
        tlbie((uint32)a ^ 0x40000); /* another page of a's class */
    }
    if (stack) {
        IExec->UserState(stack);
    }
    during = read_v(a);
    stack = IExec->SuperState();
    if (pte) {
        phys_write(pte, old);
        tlbie((uint32)a);
    }
    if (stack) {
        IExec->UserState(stack);
    }
    after = read_v(a);

    /* R and C */
    uint32 rc_load = 0, rc_store = 0, x = 0, same = 0;
    write_v(a, 0xaaaaaaaa); /* mapped writable, C set */
    stack = IExec->SuperState();
    if (pte) {
        phys_write(pte, phys_read(pte) & ~0x180u);
        tlbie((uint32)a ^ 0x40000);
    }
    if (stack) {
        IExec->UserState(stack);
    }
    x = read_v(a);
    stack = IExec->SuperState();
    rc_load = pte ? phys_read(pte) : 0;
    if (stack) {
        IExec->UserState(stack);
    }
    write_v(a, 0xaaaaaaaa);
    stack = IExec->SuperState();
    rc_store = pte ? phys_read(pte) : 0;
    if (pte) {
        tlbie((uint32)a ^ 0x40000); /* the entry as it is */
    }
    if (stack) {
        IExec->UserState(stack);
    }
    same = read_v(a);
    IExec->Enable();

    if (!pte || !pb) {
        IDOS->Printf("TLBCLASS skip no page table entry for %08lx (a BAT?)\n", (uint32)a);
        rc = RETURN_WARN;
    } else if (before == 0xaaaaaaaa && during == 0xbbbbbbbb && after == 0xaaaaaaaa) {
        IDOS->Printf("TLBCLASS ok read %08lx, after a tlbie of a page of its class %08lx, put back %08lx\n",
                     before, during, after);
        rc = RETURN_OK;
    } else {
        IDOS->Printf("TLBCLASS FAIL read %08lx, after a tlbie of a page of its class %08lx (must be bbbbbbbb), "
                     "put back %08lx\n", before, during, after);
    }
    if (pte && pb) {
        BOOL ok = x == 0xaaaaaaaa && same == 0xaaaaaaaa && (rc_load & 0x100) && !(rc_load & 0x80) &&
                  (rc_store & 0x80);
        IDOS->Printf("TLBCLASS %s R and C cleared, a tlbie of a page of the class: after a load R %ld C %ld "
                     "(must be 1 0), after a store C %ld (must be 1); unchanged entry: read %08lx\n",
                     ok ? "ok" : "FAIL", (rc_load >> 8) & 1, (rc_load >> 7) & 1, (rc_store >> 7) & 1, same);
        if (!ok) {
            rc = RETURN_FAIL;
        }
    }
out:
    sink = 0;
    IExec->FreeVec(a);
    IExec->FreeVec(b);
    if (IMMU) {
        IExec->DropInterface((struct Interface *)IMMU);
    }
    return rc;
}
