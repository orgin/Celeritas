/*
 * copybench: time per copy, by size, of the guest's own copy functions
 * (exec CopyMem/CopyMemQuick, newlib memcpy/memmove, clib4 memcpy/memmove)
 * and of the Celeritas accelerator doing the same copy on the host. Run it
 * on a guest where celaccel.library is NOT loaded (the device must be free
 * and the functions unpatched). Prints "COPYBENCH" lines (ns per copy) to
 * the console and the debug output; where the host line drops below a
 * function's line is that function's threshold.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/expansion.h>
#include <expansion/pci.h>
#include <interfaces/expansion.h>
#include "celeritas_accel.h"
#include "eclock.h"

typedef void *(*LibcCopy)(void *, const void *, size_t);
static volatile uint32 *regs;

static void out(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    printf("%s", line);
    IExec->DebugPrintF("%s", line);
}

static int hostcopy(const void *src, void *dest, uint32 size)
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

static struct PCIDevice *findDevice(struct PCIIFace *IPCI)
{
    struct PCIDevice *dev = IPCI->FindDeviceTags(FDT_VendorID, CA_VENDOR_ID, FDT_DeviceID, CA_DEVICE_ID, TAG_DONE);
    if (!dev || !dev->Lock(PCI_LOCK_EXCLUSIVE)) {
        return NULL;
    }
    dev->WriteConfigWord(PCI_COMMAND, dev->ReadConfigWord(PCI_COMMAND) | PCI_COMMAND_MEMORY);
    struct PCIResourceRange *rr = dev->GetResourceRange(0);
    if (rr) {
        regs = (volatile uint32 *)rr->BaseAddress;
        dev->FreeResourceRange(rr);
    }
    if (!regs || regs[CA_REG_MAGIC / 4] != CA_MAGIC) {
        dev->Unlock();
        return NULL;
    }
    return dev;
}

enum { F_COPYMEM, F_COPYMEMQUICK, F_NEWLIB_MEMCPY, F_NEWLIB_MEMMOVE, F_CLIB4_MEMCPY, F_CLIB4_MEMMOVE, F_HOST, F_N };
static const char *fname[F_N] = { "CopyMem", "CopyMemQuick", "newlib-memcpy", "newlib-memmove",
                                  "clib4-memcpy", "clib4-memmove", "host" };
static LibcCopy libc[F_N];

#define BUF (512 * 1024)
static unsigned char *srcbuf, *dstbuf;

/* ns per copy of n bytes with function f; offsets walk through 512 KB */
static double timeone(int f, uint32 n)
{
    uint32 reps = 0, off = 0;
    double t0 = eclock_now(), t1;
    /* at least 30 ms and 200 copies */
    do {
        for (int k = 0; k < 50; k++) {
            unsigned char *s = srcbuf + off, *d = dstbuf + off;
            switch (f) {
            case F_COPYMEM: IExec->CopyMem(s, d, n); break;
            case F_COPYMEMQUICK: IExec->CopyMemQuick(s, d, n); break;
            case F_HOST: hostcopy(s, d, n); break;
            default: libc[f](d, s, n); break;
            }
            off = (off + n + 64) & ~31u;
            if (off + n > BUF) {
                off = 0;
            }
        }
        reps += 50;
        t1 = eclock_now();
    } while (reps < 200 || t1 - t0 < 0.03);
    return (t1 - t0) * 1e9 / reps;
}

int main(int argc, char **argv)
{
    int hostonly = argc > 1; /* for profiling: only host copies of 16 bytes, 10 s */
    struct Library *nl = IExec->OpenLibrary("newlib.library", 53);
    struct Interface *INl = nl ? IExec->GetInterface(nl, "main", 1, NULL) : NULL;
    struct Library *cl = IExec->OpenLibrary("clib4.library", 2);
    struct Interface *ICl = cl ? IExec->GetInterface(cl, "main", 1, NULL) : NULL;
    if (INl) {
        libc[F_NEWLIB_MEMCPY] = *(LibcCopy *)((char *)INl + 1940);
        libc[F_NEWLIB_MEMMOVE] = *(LibcCopy *)((char *)INl + 1944);
    }
    if (ICl) {
        libc[F_CLIB4_MEMCPY] = *(LibcCopy *)((char *)ICl + 2676);
        libc[F_CLIB4_MEMMOVE] = *(LibcCopy *)((char *)ICl + 2664);
    }
    struct Library *ExpansionBase = IExec->OpenLibrary("expansion.library", 50);
    struct PCIIFace *IPCI = ExpansionBase ? (struct PCIIFace *)IExec->GetInterface(ExpansionBase, "pci", 1, NULL) : NULL;
    struct PCIDevice *dev = IPCI ? findDevice(IPCI) : NULL;
    srcbuf = IExec->AllocVecTags(BUF, AVT_Type, MEMF_SHARED, AVT_Alignment, 32, TAG_DONE);
    dstbuf = IExec->AllocVecTags(BUF, AVT_Type, MEMF_SHARED, AVT_Alignment, 32, TAG_DONE);
    if (!srcbuf || !dstbuf) {
        out("COPYBENCH no memory\n");
        return 20;
    }
    memset(srcbuf, 0x5a, BUF);
    memset(dstbuf, 0, BUF);
    if (dev && !hostcopy(srcbuf, dstbuf, 4096)) {
        out("COPYBENCH host copy refused\n");
        dev = NULL;
    }
    if (hostonly && dev) {
        double t0 = eclock_now();
        uint32 n = 0;
        while (eclock_now() - t0 < 10) {
            for (int k = 0; k < 1000; k++) hostcopy(srcbuf, dstbuf, 16);
            n += 1000;
        }
        out("COPYBENCH hostonly %lu copies\n", (unsigned long)n);
        dev->Unlock();
        IPCI->FreeDevice(dev);
        return 0;
    }
    out("COPYBENCH ns per copy; device %s, newlib %s, clib4 %s\n", dev ? "yes" : "no", INl ? "yes" : "no",
        ICl ? "yes" : "no");
    static const uint32 sizes[] = { 16, 32, 64, 128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 3072, 4096, 8192, 16384, 65536 };
    for (unsigned si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
        char line[256];
        int p = snprintf(line, sizeof line, "COPYBENCH %6lu", (unsigned long)sizes[si]);
        for (int f = 0; f < F_N; f++) {
            int have = f <= F_COPYMEMQUICK || (f == F_HOST ? dev != NULL : libc[f] != NULL);
            p += snprintf(line + p, sizeof line - p, " %s=%.0f", fname[f], have ? timeone(f, sizes[si]) : -1.0);
        }
        out("%s\n", line);
    }
    out("COPYBENCH done\n");
    if (dev) {
        dev->Unlock();
        IPCI->FreeDevice(dev);
    }
    return 0;
}
