/*
 * h2dbench: host 2D (celeritas-accel version 2) against the guest CPU.
 * Registers an 8 MB block of its own as a region, then prints ns per
 * operation: an empty request (NOP), and fills, copies and 1-bit template
 * blits of several sizes, by the host and by plain CPU loops like a board
 * driver's. Also checks a few results against the CPU's. "H2DBENCH" lines go
 * to the console and the debug output.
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

static volatile uint32 *regs;
static uint8 *mem;
#define MEM (8 * 1024 * 1024)
#define BPR (1920 * 4)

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

static uint32 req[CA_B_WORDS] __attribute__((aligned(128)));

static int run(void)
{
    req[CA_B_STATUS] = CA_REFUSED;
    __asm__ volatile("sync" ::: "memory");
    regs[CA_REG_BLIT / 4] = (uint32)req;
    __asm__ volatile("sync" ::: "memory");
    return req[CA_B_STATUS] == CA_DONE;
}

static int region(uint32 base, uint32 size)
{
    volatile uint32 rg[CA_RG_WORDS];
    rg[CA_RG_BASE] = base;
    rg[CA_RG_SIZE] = size;
    rg[CA_RG_STATUS] = CA_REFUSED;
    __asm__ volatile("sync" ::: "memory");
    regs[CA_REG_REGION / 4] = (uint32)rg;
    __asm__ volatile("sync" ::: "memory");
    return rg[CA_RG_STATUS] == CA_DONE;
}

static void cpu_fill(uint8 *p, uint32 w, uint32 h, uint32 c)
{
    for (uint32 y = 0; y < h; y++, p += BPR) {
        uint32 *q = (uint32 *)p;
        for (uint32 x = 0; x < w; x++) {
            q[x] = c;
        }
    }
}

static void cpu_copy(uint8 *d, const uint8 *s, uint32 w, uint32 h)
{
    for (uint32 y = 0; y < h; y++, d += BPR, s += BPR) {
        IExec->CopyMem((APTR)s, d, w * 4);
    }
}

static uint8 glyphs[16 * 256];

static void cpu_template(uint8 *row, uint32 w, uint32 h, uint32 fg)
{
    const uint8 *src = glyphs;
    for (uint32 r = 0; r < h; r++, row += BPR, src += 256) {
        uint32 *p = (uint32 *)row;
        for (uint32 c = 0; c < w; c++) {
            if ((src[c >> 3] >> (7 - (c & 7))) & 1) {
                p[c] = fg;
            }
        }
    }
}

static void set_fill(uint8 *p, uint32 w, uint32 h, uint32 c)
{
    memset(req, 0, sizeof req);
    req[CA_B_OP] = CA_OP_FILL | 4 << 8;
    req[CA_B_DST] = (uint32)p, req[CA_B_DBPR] = BPR, req[CA_B_W] = w, req[CA_B_H] = h, req[CA_B_SRC] = c;
}

static void set_copy(uint8 *d, const uint8 *s, uint32 w, uint32 h)
{
    memset(req, 0, sizeof req);
    req[CA_B_OP] = CA_OP_COPY | 4 << 8;
    req[CA_B_DST] = (uint32)d, req[CA_B_DBPR] = BPR, req[CA_B_W] = w, req[CA_B_H] = h;
    req[CA_B_SRC] = (uint32)s, req[CA_B_SBPR] = BPR, req[CA_B_A] = 0xC;
}

static void set_template(uint8 *d, uint32 w, uint32 h, uint32 fg)
{
    memset(req, 0, sizeof req);
    req[CA_B_OP] = CA_OP_TEMPLATE | 4 << 8;
    req[CA_B_DST] = (uint32)d, req[CA_B_DBPR] = BPR, req[CA_B_W] = w, req[CA_B_H] = h;
    req[CA_B_SRC] = (uint32)glyphs, req[CA_B_SBPR] = 256, req[CA_B_A] = fg, req[CA_B_D] = 0; /* JAM1 */
}

/* ns per call of what, at least 30 ms */
#define TIME(ns, what)                                                                                                \
    do {                                                                                                               \
        uint32 n_ = 0;                                                                                                 \
        double t0_ = eclock_now(), t1_;                                                                                \
        do {                                                                                                           \
            for (int k_ = 0; k_ < 10; k_++) {                                                                          \
                what;                                                                                                  \
            }                                                                                                          \
            n_ += 10;                                                                                                  \
            t1_ = eclock_now();                                                                                        \
        } while (n_ < 50 || t1_ - t0_ < 0.03);                                                                         \
        ns = (t1_ - t0_) * 1e9 / n_;                                                                                   \
    } while (0)

int main(void)
{
    struct Library *ExpansionBase = IExec->OpenLibrary("expansion.library", 50);
    struct PCIIFace *IPCI = ExpansionBase ? (struct PCIIFace *)IExec->GetInterface(ExpansionBase, "pci", 1, NULL) : NULL;
    struct PCIDevice *dev =
        IPCI ? IPCI->FindDeviceTags(FDT_VendorID, CA_VENDOR_ID, FDT_DeviceID, CA_DEVICE_ID, TAG_DONE) : NULL;
    if (!dev || !dev->Lock(PCI_LOCK_SHARED)) {
        out("H2DBENCH no celeritas-accel device\n");
        return 20;
    }
    dev->WriteConfigWord(PCI_COMMAND, dev->ReadConfigWord(PCI_COMMAND) | PCI_COMMAND_MEMORY);
    struct PCIResourceRange *rr = dev->GetResourceRange(0);
    if (rr) {
        regs = (volatile uint32 *)rr->BaseAddress;
        dev->FreeResourceRange(rr);
    }
    if (!regs || regs[CA_REG_MAGIC / 4] != CA_MAGIC || regs[CA_REG_VERSION / 4] < 2 ||
        !(regs[CA_REG_CAPS / 4] & CA_CAP_2D)) {
        out("H2DBENCH device without host 2D (version %lu)\n", regs ? regs[CA_REG_VERSION / 4] : 0);
        dev->Unlock();
        return 20;
    }
    mem = IExec->AllocVecTags(MEM, AVT_Type, MEMF_SHARED, AVT_Contiguous, TRUE, AVT_Lock, TRUE, AVT_Alignment, 4096,
                              TAG_DONE);
    if (!mem || !region((uint32)mem, MEM)) {
        out("H2DBENCH region refused\n");
        dev->Unlock();
        return 20;
    }
    for (uint32 i = 0; i < sizeof glyphs; i++) {
        glyphs[i] = (uint8)(i * 37 + 11);
    }
    for (uint32 i = 0; i < MEM / 4; i++) {
        ((uint32 *)mem)[i] = i * 2654435761u;
    }
    double ns, cpu;
    memset(req, 0, sizeof req);
    req[CA_B_OP] = CA_OP_NOP;
    TIME(ns, run());
    out("H2DBENCH nop request %.0f ns\n", ns);

    /* correctness spot checks against the CPU */
    uint32 bad = 0;
    uint8 *a = mem + 100 * BPR + 40, *b = mem + 600 * BPR + 40;
    cpu_fill(a, 77, 13, 0x11223344);
    set_fill(b, 77, 13, 0x11223344);
    bad += !run();
    for (uint32 y = 0; y < 13; y++) {
        bad += memcmp(a + y * BPR, b + y * BPR, 77 * 4) != 0;
    }
    cpu_fill(a, 200, 16, 0);
    cpu_template(a, 200, 16, 0x55667788);
    cpu_fill(b, 200, 16, 0);
    set_template(b, 200, 16, 0x55667788);
    bad += !run();
    for (uint32 y = 0; y < 16; y++) {
        bad += memcmp(a + y * BPR, b + y * BPR, 200 * 4) != 0;
    }
    out("H2DBENCH checks: %s (%lu bad)\n", bad ? "FAILED" : "ok", bad);

    static const uint32 sz[][2] = {{8, 8}, {16, 16}, {64, 16}, {100, 20}, {256, 64}, {640, 400}, {1920, 1000}};
    for (unsigned i = 0; i < sizeof sz / sizeof sz[0]; i++) {
        uint32 w = sz[i][0], h = sz[i][1];
        uint8 *d = mem + 8 * BPR + 64, *s = mem + 4 + (h + 20) * BPR + 32 * 4;
        if (s + h * BPR > mem + MEM) {
            s = mem + 32;
            d = mem + 32 + 64; /* overlapping (a scroll) for the screen-sized one */
        }
        set_fill(d, w, h, 0x12345678);
        TIME(ns, run());
        TIME(cpu, cpu_fill(d, w, h, 0x12345678));
        out("H2DBENCH fill     %4lux%-4lu host %9.0f ns  cpu %9.0f ns  x%.1f\n", w, h, ns, cpu, cpu / ns);
        set_copy(d, s, w, h);
        TIME(ns, run());
        TIME(cpu, cpu_copy(d, s, w, h));
        out("H2DBENCH copy     %4lux%-4lu host %9.0f ns  cpu %9.0f ns  x%.1f\n", w, h, ns, cpu, cpu / ns);
        if (w <= 1024 && h <= 16) {
            set_template(d, w, h, 0x55667788);
            TIME(ns, run());
            TIME(cpu, cpu_template(d, w, h, 0x55667788));
            out("H2DBENCH template %4lux%-4lu host %9.0f ns  cpu %9.0f ns  x%.1f\n", w, h, ns, cpu, cpu / ns);
        }
    }
    region((uint32)mem, 0);
    IExec->FreeVec(mem);
    dev->Unlock();
    return 0;
}
