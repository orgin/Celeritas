/*
 * celaccel.library: hands memory copies to the Celeritas accelerator device.
 * When the device is there, exec's CopyMem and CopyMemQuick are replaced
 * (SetMethod), and so are memcpy, memmove and bcopy of newlib.library and
 * clib4.library (programs call them through the libraries' shared "main"
 * interfaces): copies from a size threshold up are done by the host;
 * smaller ones, and any the device refuses, go to the original functions.
 * Without the device the library does not start and nothing changes.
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
#include "celeritas_accel.h"

#define LIBNAME "celaccel.library"
#define VERSION 1
#define REVISION 1
#define VSTRING "celaccel.library 1.1 (29.11.2026) Celeritas"

/*
 * Smaller copies cost less on the guest CPU than the trip to the device.
 * copybench (29.11.2026): the host copy costs ~375 ns + 0.065 ns/byte; exec
 * CopyMem/CopyMemQuick and the libraries' memcpy ~100-130 ns + 1 ns/byte
 * (even at ~300 bytes); newlib's memmove ~60 ns + 0.7 ns/byte (even at
 * ~500). The thresholds sit a little above the break-even sizes.
 */
#define CA_MIN_EXEC 320

struct ExecIFace *IExec;
static volatile uint32 *regs;
typedef void APICALL (*CopyFn)(struct ExecIFace *, CONST_APTR, APTR, uint32);
static CopyFn oldCopyMem, oldCopyMemQuick;

/* C library functions are called straight from the programs' stubs, with the
   C arguments (no interface pointer) */
typedef void *(*MemFn)(void *, const void *, size_t);
typedef void (*BcopyFn)(const void *, void *, size_t);
struct LibcPatch {
    const char *name;
    uint32 version;
    int32 off_memcpy, off_memmove, off_bcopy; /* interface offsets, from the SDK's libc stubs */
    uint32 min_memcpy, min_memmove;           /* thresholds; bcopy uses min_memmove */
    MemFn memcpy, memmove;
    BcopyFn bcopy;
    BOOL patched;
};
static struct LibcPatch libcs[2] = {
    { "newlib.library", 53, 1940, 1944, 2028, 320, 512 },
    { "clib4.library", 2, 2676, 2664, 2696, 320, 320 },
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
    }
LIBC_WRAPPERS(0)
LIBC_WRAPPERS(1)
static const APTR libcNew[2][3] = { { (APTR)memcpy0, (APTR)memmove0, (APTR)bcopy0 },
                                    { (APTR)memcpy1, (APTR)memmove1, (APTR)bcopy1 } };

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
static int libcBehaves(struct LibcPatch *lp)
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
    if (!libcBehaves(lp)) {
        IExec->DebugPrintF("[celaccel] %s %lu.%lu: copy functions not where expected, left alone\n", lp->name,
                           (uint32)lib->lib_Version, (uint32)lib->lib_Revision);
    } else {
        IExec->Forbid();
        IExec->SetMethod(I, lp->off_memcpy, libcNew[n][0]);
        IExec->SetMethod(I, lp->off_memmove, libcNew[n][1]);
        IExec->SetMethod(I, lp->off_bcopy, libcNew[n][2]);
        IExec->Permit();
        lp->patched = TRUE;
        IExec->DebugPrintF("[celaccel] %s %lu.%lu: memcpy from %lu bytes, memmove and bcopy from %lu go to the host\n",
                           lp->name, (uint32)lib->lib_Version, (uint32)lib->lib_Revision, lp->min_memcpy,
                           lp->min_memmove);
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
        if (dev && dev->Lock(PCI_LOCK_EXCLUSIVE)) {
            dev->WriteConfigWord(PCI_COMMAND, dev->ReadConfigWord(PCI_COMMAND) | PCI_COMMAND_MEMORY);
            uint32 phys = dev->ReadConfigLong(PCI_BASE_ADDRESS_0) & PCI_BASE_ADDRESS_MEM_MASK;
            struct PCIResourceRange *rr = dev->GetResourceRange(0);
            if (rr) {
                if (rr->Physical == phys) {
                    regs = (volatile uint32 *)rr->BaseAddress;
                }
                dev->FreeResourceRange(rr);
            }
            ok = regs && regs[CA_REG_MAGIC / 4] == CA_MAGIC && regs[CA_REG_VERSION / 4] == CA_VERSION;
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
    IExec->Permit();
    IExec->DebugPrintF("[celaccel] %s: CopyMem and CopyMemQuick from %lu bytes go to the host\n", VSTRING,
                       (uint32)CA_MIN_EXEC);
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
