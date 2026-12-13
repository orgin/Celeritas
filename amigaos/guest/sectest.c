/*
 * sectest: guest-side checks that a guest program cannot make the
 * Celeritas devices act on memory or hosts it may not reach itself (the
 * 12-13 review's security findings that need a running guest).
 *
 *   sectest [PORT/N]
 *
 *   COPY      a CA_REG_COPY request block on a read-only page: the device
 *             must not write its status word there (it did, through the
 *             debug path, before the fix).
 *   REENTRY   a ZLIB request whose output is aimed at the device's own
 *             CA_REG_ZLIB register, the output being that request's
 *             address: refused (before the fix each write started the
 *             request again, until QEMU's stack overflowed).
 *   LOOPBACK  with PORT: a TCP connect to 0.0.0.0:PORT. Run QEMU with
 *             celeritas-net,host-loopback=off and a host listener on
 *             127.0.0.1:PORT: the connect must fail (EACCES).
 *
 * Prints "SECTEST <name> ok|FAIL|skip ..." lines; RETURN_OK when none
 * failed.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <exec/exec.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <expansion/pci.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/expansion.h>
#include <proto/bsdsocket.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <stdio.h>
#include <string.h>
#include "celeritas_accel.h"

static const char __attribute__((used)) verstag[] = "\0$VER: sectest 1.0 (13.12.2026) Celeritas test";

struct Library *SocketBase;
struct SocketIFace *ISocket;

static int fails;

static void report(const char *name, int ok, const char *fmt, uint32 a)
{
    char msg[160];
    snprintf(msg, sizeof msg, fmt, a);
    IDOS->Printf("SECTEST %s %s %s\n", name, ok > 0 ? "ok" : ok < 0 ? "skip" : "FAIL", msg);
    IExec->DebugPrintF("SECTEST %s %s %s\n", name, ok > 0 ? "ok" : ok < 0 ? "skip" : "FAIL", msg);
    fails += ok == 0;
}

static volatile uint32 *find_regs(void)
{
    volatile uint32 *regs = NULL;
    struct Library *ExpansionBase = IExec->OpenLibrary("expansion.library", 50);
    struct PCIIFace *IPCI =
        ExpansionBase ? (struct PCIIFace *)IExec->GetInterface(ExpansionBase, "pci", 1, NULL) : NULL;
    struct PCIDevice *dev =
        IPCI ? IPCI->FindDeviceTags(FDT_VendorID, CA_VENDOR_ID, FDT_DeviceID, CA_DEVICE_ID, TAG_DONE) : NULL;
    if (dev) {
        struct PCIResourceRange *rr = dev->GetResourceRange(0);
        if (rr) {
            regs = (volatile uint32 *)rr->BaseAddress;
            dev->FreeResourceRange(rr);
        }
        IPCI->FreeDevice(dev);
    }
    if (IPCI) {
        IExec->DropInterface((struct Interface *)IPCI);
    }
    IExec->CloseLibrary(ExpansionBase);
    return regs && regs[CA_REG_MAGIC / 4] == CA_MAGIC ? regs : NULL;
}

static void sync_io(void)
{
    __asm__ volatile("sync" ::: "memory");
}

/* a COPY request block on a page the program may only read */
static void test_copy(volatile uint32 *regs)
{
    struct MMUIFace *IMMU = (struct MMUIFace *)IExec->GetInterface((struct Library *)SysBase, "mmu", 1, NULL);
    uint32 *page = IExec->AllocVecTags(4096, AVT_Type, MEMF_SHARED, AVT_Alignment, 4096, AVT_Lock, TRUE,
                                       AVT_ClearWithValue, 0, TAG_DONE);
    if (!IMMU || !page) {
        report("COPY", -1, "(no mmu interface or memory)", 0);
        goto out;
    }
    page[CA_CP_DEST] = (uint32)(page + 64);
    page[CA_CP_SRC] = (uint32)(page + 128);
    page[CA_CP_LEN] = 0;
    page[CA_CP_STATUS] = 0x5a5a5a5a;
    uint32 old = IMMU->GetMemoryAttrs(page, 0);
    IMMU->SetMemoryAttrs(page, 4096, (old & ~MEMATTRF_RW_MASK) | MEMATTRF_READ_ONLY);
    sync_io();
    regs[CA_REG_COPY / 4] = (uint32)page;
    sync_io();
    uint32 st = page[CA_CP_STATUS];
    IMMU->SetMemoryAttrs(page, 4096, old);
    report("COPY", st == 0x5a5a5a5a, "status word on the read-only page: %08lx (must stay 5a5a5a5a)", st);
out:
    IExec->FreeVec(page);
    if (IMMU) {
        IExec->DropInterface((struct Interface *)IMMU);
    }
}

static uint32 adler32(const uint8 *p, uint32 n)
{
    uint32 a = 1, b = 0;
    for (uint32 i = 0; i < n; i++) {
        a = (a + p[i]) % 65521;
        b = (b + a) % 65521;
    }
    return b << 16 | a;
}

/* a ZLIB request that inflates its own address into the ZLIB register */
static void test_reentry(volatile uint32 *regs)
{
    if (!(regs[CA_REG_CAPS / 4] & CA_CAP_ZLIB)) {
        report("REENTRY", -1, "(no host zlib on this host: CELERITAS_ZLIB)", 0);
        return;
    }
    static uint32 req[CA_Z_WORDS] __attribute__((aligned(32)));
    static uint8 z[2 + 5 + 4 + 4];
    uint8 *data = z + 7;
    uint32 va = (uint32)req;
    data[0] = va >> 24, data[1] = va >> 16, data[2] = va >> 8, data[3] = va;
    z[0] = 0x78, z[1] = 0x01;                         /* zlib header, no dictionary */
    z[2] = 0x01, z[3] = 4, z[4] = 0, z[5] = 0xfb, z[6] = 0xff; /* last stored block, 4 bytes */
    uint32 ad = adler32(data, 4);
    z[11] = ad >> 24, z[12] = ad >> 16, z[13] = ad >> 8, z[14] = ad;
    req[CA_Z_STATUS] = 0x5a5a5a5a;
    req[CA_Z_DST] = (uint32)regs + CA_REG_ZLIB;
    req[CA_Z_DSTLEN] = 4;
    req[CA_Z_SRC] = (uint32)z;
    req[CA_Z_SRCLEN] = sizeof z;
    sync_io();
    regs[CA_REG_ZLIB / 4] = va;
    sync_io();
    report("REENTRY", req[CA_Z_STATUS] == CA_REFUSED, "output into the device's own register: status %lu (must be 1, refused)",
           req[CA_Z_STATUS]);
}

static void test_loopback(int port)
{
    SocketBase = IExec->OpenLibrary("bsdsocket.library", 4);
    ISocket = SocketBase ? (struct SocketIFace *)IExec->GetInterface(SocketBase, "main", 1, NULL) : NULL;
    if (!ISocket) {
        report("LOOPBACK", -1, "(no bsdsocket.library)", 0);
        goto out;
    }
    int s = ISocket->socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_len = sizeof sa;
    sa.sin_family = AF_INET;
    sa.sin_port = port;
    sa.sin_addr.s_addr = 0; /* 0.0.0.0 */
    int r = ISocket->connect(s, (struct sockaddr *)&sa, sizeof sa);
    int e = ISocket->Errno();
    ISocket->CloseSocket(s);
    report("LOOPBACK", r < 0 && e == 13, "connect to 0.0.0.0 with host-loopback=off: errno %lu (must be 13, EACCES)",
           r < 0 ? (uint32)e : 0);
out:
    if (ISocket) {
        IExec->DropInterface((struct Interface *)ISocket);
    }
    IExec->CloseLibrary(SocketBase);
}

int main(void)
{
    int32 port = 0;
    int32 *args[1] = { NULL };
    struct RDArgs *rda = IDOS->ReadArgs("PORT/N", (int32 *)args, NULL);
    if (rda && args[0]) {
        port = *args[0];
    }
    IDOS->FreeArgs(rda);
    volatile uint32 *regs = find_regs();
    if (!regs) {
        report("ACCEL", -1, "(no celeritas-accel device)", 0);
    } else {
        test_copy(regs);
        test_reentry(regs);
    }
    if (port) {
        test_loopback(port);
    }
    IDOS->Printf("SECTEST %s\n", fails ? "FAILED" : "ALL PASSED");
    return fails ? RETURN_FAIL : RETURN_OK;
}
