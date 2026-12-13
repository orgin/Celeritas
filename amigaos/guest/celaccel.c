/*
 * celaccel.library: hands memory copies to the Celeritas accelerator device.
 * When the device is there, exec's CopyMem and CopyMemQuick are replaced
 * (SetMethod), and so are memcpy, memmove and bcopy of newlib.library and
 * clib4.library (programs call them through the libraries' shared "main"
 * interfaces): copies from a size threshold up are done by the host;
 * smaller ones, and any the device refuses, go to the original functions.
 * Without the device the library does not start and nothing changes.
 *
 * 1.2: memory fills (device version 4): memset and bzero of both C libraries,
 * and exec allocations that clear (AllocMem/AllocVec with MEMF_CLEAR,
 * AllocVecTagList with AVT_ClearWithValue): large ones are made without the
 * clearing and then cleared by the host. Copies work with any device version
 * from 1 (1.1 refused devices newer than its own header).
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <exec/exec.h>
#include <exec/interfaces.h>
#include <exec/resident.h>
#include <exec/exectags.h>
#include <expansion/pci.h>
#include <interfaces/exec.h>
#include <interfaces/expansion.h>
#include <stddef.h>
#include <stdarg.h>
#include "celeritas_accel.h"

#define LIBNAME "celaccel.library"
#define VERSION 1
#define REVISION 3
#define VSTRING "celaccel.library 1.3 (13.12.2026) Celeritas"
static const char __attribute__((used)) verstag[] = "$VER: " VSTRING;

/*
 * Smaller copies cost less on the guest CPU than the trip to the device.
 * copybench (29.11.2026): the host copy costs ~375 ns + 0.065 ns/byte; exec
 * CopyMem/CopyMemQuick and the libraries' memcpy ~100-130 ns + 1 ns/byte
 * (even at ~300 bytes); newlib's memmove ~60 ns + 0.7 ns/byte (even at
 * ~500). The thresholds sit a little above the break-even sizes.
 */
#define CA_MIN_EXEC 320
/*
 * Fills: the guest's own memset clears whole cache lines (dcbz) and does
 * ~2.3 GB/s; a host fill costs ~0.4 us + very little per byte (memtest,
 * 1.12.2026: 4 KB blocks 2.3 -> 6.4-7.1 GB/s, 64 KB+ 29-33 GB/s, but 512-byte
 * blocks 1.6-1.8 -> 0.9 GB/s). Break-even ~1 KB.
 */
#define CA_MIN_FILL 2048

struct ExecIFace *IExec;
static volatile uint32 *regs;
static int canFill;
typedef void APICALL (*CopyFn)(struct ExecIFace *, CONST_APTR, APTR, uint32);
static CopyFn oldCopyMem, oldCopyMemQuick;

/* C library functions are called straight from the programs' stubs, with the
   C arguments (no interface pointer) */
typedef void *(*MemFn)(void *, const void *, size_t);
typedef void (*BcopyFn)(const void *, void *, size_t);
typedef void *(*MemsetFn)(void *, int, size_t);
typedef void (*BzeroFn)(void *, size_t);
struct LibcPatch {
    const char *name;
    uint32 version;
    int32 off_memcpy, off_memmove, off_bcopy; /* interface offsets, from the SDK's libc stubs */
    uint32 min_memcpy, min_memmove;           /* thresholds; bcopy uses min_memmove */
    int32 off_memset, off_bzero;
    MemFn memcpy, memmove;
    BcopyFn bcopy;
    MemsetFn memset;
    BzeroFn bzero;
    BOOL patched;
};
static struct LibcPatch libcs[2] = {
    { "newlib.library", 53, 1940, 1944, 2028, 320, 512, 1948, 2032 },
    { "clib4.library", 2, 2676, 2664, 2696, 320, 320, 2680, 2700 },
};

static inline int hostcopy(CONST_APTR src, APTR dest, uint32 size)
{
    volatile uint32 cp[CA_CP_WORDS];
    cp[CA_CP_DEST] = (uint32)dest;
    cp[CA_CP_SRC] = (uint32)src;
    cp[CA_CP_LEN] = size;
    cp[CA_CP_STATUS] = CA_REFUSED;
    __asm__ volatile("sync" ::: "memory");
    regs[CA_REG_COPY / 4] = (uint32)cp;
    __asm__ volatile("sync" ::: "memory");
    return cp[CA_CP_STATUS] == CA_DONE;
}

/* len bytes at dest set to value by the host; 0 when refused (nothing written) */
static inline int hostfill(APTR dest, uint8 value, uint32 len)
{
    volatile uint32 f[CA_FL_WORDS];
    if (!canFill) {
        return 0;
    }
    f[CA_FL_DEST] = (uint32)dest;
    f[CA_FL_VALUE] = value;
    f[CA_FL_LEN] = len;
    f[CA_FL_STATUS] = CA_REFUSED;
    __asm__ volatile("sync" ::: "memory");
    regs[CA_REG_FILL / 4] = (uint32)f;
    __asm__ volatile("sync" ::: "memory");
    return f[CA_FL_STATUS] == CA_DONE;
}

/* the guest's own fill, when the device refuses (exec has no memset):
   words for the aligned middle, about four times a byte loop */
static void slowfill(uint8 *p, uint8 value, uint32 len)
{
    while (len && ((uint32)p & 3)) {
        *p++ = value;
        len--;
    }
    uint32 w = value * 0x01010101u, *q = (uint32 *)p;
    for (; len >= 32; len -= 32, q += 8) {
        q[0] = w; q[1] = w; q[2] = w; q[3] = w;
        q[4] = w; q[5] = w; q[6] = w; q[7] = w;
    }
    for (; len >= 4; len -= 4) {
        *q++ = w;
    }
    p = (uint8 *)q;
    while (len--) {
        *p++ = value;
    }
}

static void APICALL newCopyMem(struct ExecIFace *Self, CONST_APTR src, APTR dest, uint32 size)
{
    if (size < CA_MIN_EXEC || !hostcopy(src, dest, size)) {
        oldCopyMem(Self, src, dest, size);
    }
}

static void APICALL newCopyMemQuick(struct ExecIFace *Self, CONST_APTR src, APTR dest, uint32 size)
{
    if (size < CA_MIN_EXEC || !hostcopy(src, dest, size)) {
        oldCopyMemQuick(Self, src, dest, size);
    }
}

#define LIBC_WRAPPERS(n)                                                        \
    static void *memcpy##n(void *d, const void *s, size_t len)                  \
    {                                                                           \
        if (len >= libcs[n].min_memcpy && hostcopy(s, d, len)) {                \
            return d;                                                           \
        }                                                                       \
        return libcs[n].memcpy(d, s, len);                                      \
    }                                                                           \
    static void *memmove##n(void *d, const void *s, size_t len)                 \
    {                                                                           \
        if (len >= libcs[n].min_memmove && hostcopy(s, d, len)) {               \
            return d;                                                           \
        }                                                                       \
        return libcs[n].memmove(d, s, len);                                     \
    }                                                                           \
    static void bcopy##n(const void *s, void *d, size_t len)                    \
    {                                                                           \
        if (len < libcs[n].min_memmove || !hostcopy(s, d, len)) {               \
            libcs[n].bcopy(s, d, len);                                          \
        }                                                                       \
    }                                                                           \
    static void *memset##n(void *d, int c, size_t len)                          \
    {                                                                           \
        if (len >= CA_MIN_FILL && hostfill(d, (uint8)c, len)) {                 \
            return d;                                                           \
        }                                                                       \
        return libcs[n].memset(d, c, len);                                      \
    }                                                                           \
    static void bzero##n(void *d, size_t len)                                   \
    {                                                                           \
        if (len < CA_MIN_FILL || !hostfill(d, 0, len)) {                        \
            libcs[n].bzero(d, len);                                             \
        }                                                                       \
    }
LIBC_WRAPPERS(0)
LIBC_WRAPPERS(1)
static const APTR libcNew[2][5] = { { (APTR)memcpy0, (APTR)memmove0, (APTR)bcopy0, (APTR)memset0, (APTR)bzero0 },
                                    { (APTR)memcpy1, (APTR)memmove1, (APTR)bcopy1, (APTR)memset1, (APTR)bzero1 } };

/* exec allocations that clear: made without clearing, then cleared by the host */
typedef APTR APICALL (*AllocFn)(struct ExecIFace *, ULONG, ULONG);
typedef APTR APICALL (*AllocTagsFn)(struct ExecIFace *, uint32, const struct TagItem *);
static AllocFn oldAllocMem, oldAllocVec;
static AllocTagsFn oldAllocVecTagList;

static APTR APICALL newAllocMem(struct ExecIFace *Self, ULONG size, ULONG attr)
{
    if (!(attr & MEMF_CLEAR) || size < CA_MIN_FILL) {
        return oldAllocMem(Self, size, attr);
    }
    APTR p = oldAllocMem(Self, size, attr & ~MEMF_CLEAR);
    if (p && !hostfill(p, 0, size)) {
        slowfill(p, 0, size);
    }
    return p;
}

static APTR APICALL newAllocVec(struct ExecIFace *Self, ULONG size, ULONG attr)
{
    if (!(attr & MEMF_CLEAR) || size < CA_MIN_FILL) {
        return oldAllocVec(Self, size, attr);
    }
    APTR p = oldAllocVec(Self, size, attr & ~MEMF_CLEAR);
    if (p && !hostfill(p, 0, size)) {
        slowfill(p, 0, size);
    }
    return p;
}

/* a plain tag list (no TAG_MORE, TAG_SKIP or TAG_IGNORE, at most 15 tags)
   with AVT_ClearWithValue: copied without it */
static APTR APICALL newAllocVecTagList(struct ExecIFace *Self, uint32 size, const struct TagItem *tags)
{
    struct TagItem copy[16];
    int n = 0, clear = -1;
    if (size >= CA_MIN_FILL && tags) {
        for (const struct TagItem *t = tags; t->ti_Tag != TAG_DONE; t++) {
            if (t->ti_Tag == TAG_MORE || t->ti_Tag == TAG_SKIP || t->ti_Tag == TAG_IGNORE || n >= 15) {
                clear = -1;
                break;
            }
            if (t->ti_Tag == AVT_ClearWithValue) {
                clear = (uint8)t->ti_Data;
            } else {
                copy[n++] = *t;
            }
        }
    }
    if (clear < 0) {
        return oldAllocVecTagList(Self, size, tags);
    }
    copy[n].ti_Tag = TAG_DONE;
    copy[n].ti_Data = 0;
    APTR p = oldAllocVecTagList(Self, size, copy);
    if (p && !hostfill(p, (uint8)clear, size)) {
        slowfill(p, (uint8)clear, size);
    }
    return p;
}

/* AllocVecTags: exec's varargs form, which need not go through the
   interface's AllocVecTagList; its tags are an array on the stack */
static APTR APICALL VARARGS68K newAllocVecTags(struct ExecIFace *Self, uint32 size, ...)
{
    va_list ap;
    va_startlinear(ap, size);
    const struct TagItem *tags = (const struct TagItem *)__builtin_getlinearva(ap);
    APTR p = newAllocVecTagList(Self, size, tags);
    va_end(ap);
    return p;
}

static int bytesAre(const uint8 *p, const char *want, int n)
{
    for (int i = 0; i < n; i++) {
        if (p[i] != (uint8)want[i]) {
            return 0;
        }
    }
    return 1;
}

/* the original functions behave as memcpy, memmove and bcopy: a check that
   the interface offsets fit this version of the library */
static int libcCopiesBehave(struct LibcPatch *lp)
{
    uint8 a[16], b[16];
    for (int i = 0; i < 16; i++) {
        a[i] = 'a' + i;
        b[i] = '.';
    }
    if (lp->memcpy(b, a, 5) != b || !bytesAre(b, "abcde......", 11)) {
        return 0;
    }
    if (lp->memmove(a + 2, a, 6) != a + 2 || !bytesAre(a, "ababcdefi", 9)) {
        return 0;
    }
    lp->bcopy(a, b, 3); /* bcopy(src, dest) */
    return bytesAre(b, "abade......", 11);
}

/* the same for memset and bzero (checked apart: a library revision that
   moved only these keeps its copy patches) */
static int libcFillsBehave(struct LibcPatch *lp)
{
    uint8 b[16];
    for (int i = 0; i < 16; i++) {
        b[i] = '.';
    }
    if (lp->memset(b, 'x', 4) != b || !bytesAre(b, "xxxx.......", 11)) {
        return 0;
    }
    lp->bzero(b + 1, 2);
    return b[0] == 'x' && b[1] == 0 && b[2] == 0 && b[3] == 'x';
}

/* Patches a C library that is in memory. Called from libInit, so it does
   not load anything: CelProbe opens clib4.library before this library. */
static void patchLibc(int n)
{
    struct LibcPatch *lp = &libcs[n];
    struct ExecBase *SysBase = (struct ExecBase *)IExec->Data.LibBase;
    IExec->Forbid();
    struct Library *lib = (struct Library *)IExec->FindName(&SysBase->LibList, lp->name);
    struct Interface *I = NULL;
    if (lib && lib->lib_Version == lp->version) {
        I = IExec->GetInterface(lib, "main", 1, NULL);
    }
    IExec->Permit();
    if (!I) {
        IExec->DebugPrintF("[celaccel] %s: not in memory or not version %lu, left alone\n", lp->name, lp->version);
        return;
    }
    lp->memcpy = *(MemFn *)((uint8 *)I + lp->off_memcpy);
    lp->memmove = *(MemFn *)((uint8 *)I + lp->off_memmove);
    lp->bcopy = *(BcopyFn *)((uint8 *)I + lp->off_bcopy);
    lp->memset = *(MemsetFn *)((uint8 *)I + lp->off_memset);
    lp->bzero = *(BzeroFn *)((uint8 *)I + lp->off_bzero);
    if (!libcCopiesBehave(lp)) {
        IExec->DebugPrintF("[celaccel] %s %lu.%lu: copy functions not where expected, left alone\n", lp->name,
                           (uint32)lib->lib_Version, (uint32)lib->lib_Revision);
    } else {
        IExec->Forbid();
        IExec->SetMethod(I, lp->off_memcpy, libcNew[n][0]);
        IExec->SetMethod(I, lp->off_memmove, libcNew[n][1]);
        IExec->SetMethod(I, lp->off_bcopy, libcNew[n][2]);
        IExec->Permit();
        /* the fills only probed when they would be patched */
        int fills = canFill && libcFillsBehave(lp);
        if (fills) {
            IExec->Forbid();
            IExec->SetMethod(I, lp->off_memset, libcNew[n][3]);
            IExec->SetMethod(I, lp->off_bzero, libcNew[n][4]);
            IExec->Permit();
        }
        lp->patched = TRUE;
        IExec->DebugPrintF("[celaccel] %s %lu.%lu: memcpy from %lu bytes, memmove and bcopy from %lu%s go to the host\n",
                           lp->name, (uint32)lib->lib_Version, (uint32)lib->lib_Revision, lp->min_memcpy,
                           lp->min_memmove,
                           fills ? ", memset and bzero from 2048" : canFill ? " (memset and bzero not where expected)" : "");
    }
    /* the interface is shared by all openers and stays with the library */
    IExec->DropInterface(I);
}

static int startDevice(void)
{
    struct Library *ExpansionBase = IExec->OpenLibrary("expansion.library", 50);
    struct PCIIFace *IPCI =
        ExpansionBase ? (struct PCIIFace *)IExec->GetInterface(ExpansionBase, "pci", 1, NULL) : NULL;
    int ok = 0;
    if (IPCI) {
        struct PCIDevice *dev =
            IPCI->FindDeviceTags(FDT_VendorID, CA_VENDOR_ID, FDT_DeviceID, CA_DEVICE_ID, TAG_DONE);
        if (dev && dev->Lock(PCI_LOCK_SHARED)) {
            dev->WriteConfigWord(PCI_COMMAND, dev->ReadConfigWord(PCI_COMMAND) | PCI_COMMAND_MEMORY);
            uint32 phys = dev->ReadConfigLong(PCI_BASE_ADDRESS_0) & PCI_BASE_ADDRESS_MEM_MASK;
            struct PCIResourceRange *rr = dev->GetResourceRange(0);
            if (rr) {
                if (rr->Physical == phys) {
                    regs = (volatile uint32 *)rr->BaseAddress;
                }
                dev->FreeResourceRange(rr);
            }
            ok = regs && regs[CA_REG_MAGIC / 4] == CA_MAGIC && regs[CA_REG_VERSION / 4] >= 1;
            canFill = ok && regs[CA_REG_VERSION / 4] >= 4 && (regs[CA_REG_CAPS / 4] & CA_CAP_FILL);
            /* the device stays locked and in use for as long as the system runs */
        } else if (dev) {
            IPCI->FreeDevice(dev);
        }
        IExec->DropInterface((struct Interface *)IPCI);
    }
    if (ExpansionBase) {
        IExec->CloseLibrary(ExpansionBase);
    }
    if (!ok) {
        IExec->DebugPrintF("[celaccel] no Celeritas accelerator device\n");
    }
    return ok;
}

static uint32 APICALL lm_Obtain(struct LibraryManagerInterface *Self) { return ++Self->Data.RefCount; }
static uint32 APICALL lm_Release(struct LibraryManagerInterface *Self) { return --Self->Data.RefCount; }

static struct Library *APICALL lm_Open(struct LibraryManagerInterface *Self, uint32 version)
{
    struct Library *lib = Self->Data.LibBase;
    lib->lib_OpenCnt++;
    return lib;
}

static BPTR APICALL lm_Close(struct LibraryManagerInterface *Self)
{
    Self->Data.LibBase->lib_OpenCnt--;
    return 0;
}

/* never unloaded: exec calls into it */
static BPTR APICALL lm_Expunge(struct LibraryManagerInterface *Self) { return 0; }

static const APTR lib_manager_vectors[] = { (APTR)lm_Obtain, (APTR)lm_Release, NULL, NULL, (APTR)lm_Open,
                                            (APTR)lm_Close, (APTR)lm_Expunge, NULL, (APTR)-1 };
static const struct TagItem lib_managerTags[] = { { MIT_Name, (Tag) "__library" },
                                                  { MIT_VectorTable, (Tag)lib_manager_vectors },
                                                  { MIT_Version, 1 },
                                                  { TAG_DONE, 0 } };
static const CONST_APTR libInterfaces[] = { lib_managerTags, NULL };

static struct Library *libInit(struct Library *lib, BPTR seglist, struct ExecIFace *iexec)
{
    IExec = iexec;
    lib->lib_Node.ln_Type = NT_LIBRARY;
    lib->lib_Node.ln_Name = (STRPTR)LIBNAME;
    lib->lib_Flags = LIBF_SUMUSED | LIBF_CHANGED;
    lib->lib_Version = VERSION;
    lib->lib_Revision = REVISION;
    lib->lib_IdString = (STRPTR)VSTRING;
    if (!startDevice()) {
        return NULL;
    }
    IExec->Forbid();
    oldCopyMem = (CopyFn)IExec->SetMethod((struct Interface *)IExec, offsetof(struct ExecIFace, CopyMem),
                                          (APTR)newCopyMem);
    oldCopyMemQuick = (CopyFn)IExec->SetMethod((struct Interface *)IExec,
                                               offsetof(struct ExecIFace, CopyMemQuick), (APTR)newCopyMemQuick);
    if (canFill) {
        oldAllocMem = (AllocFn)IExec->SetMethod((struct Interface *)IExec, offsetof(struct ExecIFace, AllocMem),
                                                (APTR)newAllocMem);
        oldAllocVec = (AllocFn)IExec->SetMethod((struct Interface *)IExec, offsetof(struct ExecIFace, AllocVec),
                                                (APTR)newAllocVec);
        oldAllocVecTagList = (AllocTagsFn)IExec->SetMethod(
            (struct Interface *)IExec, offsetof(struct ExecIFace, AllocVecTagList), (APTR)newAllocVecTagList);
        IExec->SetMethod((struct Interface *)IExec, offsetof(struct ExecIFace, AllocVecTags), (APTR)newAllocVecTags);
    }
    IExec->Permit();
    IExec->DebugPrintF("[celaccel] %s: CopyMem and CopyMemQuick from %lu bytes go to the host%s\n", VSTRING,
                       (uint32)CA_MIN_EXEC, canFill ? "; clearing allocations from 2048 bytes too" : "");
    patchLibc(0);
    patchLibc(1);
    return lib;
}

static const struct TagItem libCreateTags[] = { { CLT_DataSize, sizeof(struct Library) },
                                                { CLT_InitFunc, (Tag)libInit },
                                                { CLT_Interfaces, (Tag)libInterfaces },
                                                { TAG_DONE, 0 } };

static const struct Resident lib_res __attribute__((used)) = {
    RTC_MATCHWORD, (struct Resident *)&lib_res, (APTR)(&lib_res + 1), RTF_NATIVE | RTF_AUTOINIT, VERSION,
    NT_LIBRARY,    0, (STRPTR)LIBNAME, (STRPTR)VSTRING, (APTR)libCreateTags };

int32 _start(void) { return RETURN_FAIL; }
