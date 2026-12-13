/*
 * celeritasprobe: prints every Celeritas feature and whether this system
 * has it and uses it; with BENCHMARK it also times the work those features
 * speed up (memory, system calls, 2D drawing, files, encryption, network).
 *
 *   celeritasprobe [BENCHMARK] [DIR=<drawer>]
 *
 * DIR: where the file benchmark writes its temporary drawer (default SYS:,
 * the system disk). Return code 0 on a Celeritas system, 5 (WARN) when no
 * Celeritas device is there. Runs on any AmigaOS 4.1 system; nothing it
 * needs (AmiSSL, a network stack, Workbench) is required to start.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/expansion.h>
#include <proto/intuition.h>
#include <proto/graphics.h>
#include <proto/bsdsocket.h>
#include <expansion/pci.h>
#include <interfaces/expansion.h>
#include <exec/debug.h>
#include <exec/execbase.h>
#include <dos/filehandler.h>
#include <graphics/gfxbase.h>
#include <graphics/displayinfo.h>
#include <stddef.h>
#include <intuition/intuition.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <openssl/evp.h>
#include <proto/amissl.h>
#include <proto/amisslmaster.h>
#include <libraries/amisslmaster.h>
#include <amissl/tags.h>
#include "celeritas_accel.h"
#include "celeritas_fs.h"
#include "celeritas_net.h"
#include "eclock.h"

#define VSTRING "celeritasprobe 1.5 (13.12.2026)"
static const char USED verstag[] = "$VER: " VSTRING;

/* opened only when present (AmiSSL stubs and bsdsocket use these) */
struct Library *AmiSSLBase, *AmiSSLExtBase, *AmiSSLMasterBase;
struct AmiSSLIFace *IAmiSSL;
struct AmiSSLMasterIFace *IAmiSSLMaster;
struct Library *SocketBase;
struct SocketIFace *ISocket;

static volatile uint32 *ca_regs;
static uint32 ca_version, ca_caps;
static uint32 info[CA_I_WORDS];
static BOOL have_info;

static void row(const char *what, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void row(const char *what, const char *fmt, ...)
{
    char v[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(v, sizeof v, fmt, ap);
    va_end(ap);
    printf("  %-28s %s\n", what, v);
}

static const char *onoff(BOOL b)
{
    return b ? "on" : "off";
}

/* ---- PCI ---- */

struct PCIIFace *IPCI;

static BOOL pci_has(uint16 vendor, uint16 device)
{
    if (!IPCI) {
        return FALSE;
    }
    struct PCIDevice *d = IPCI->FindDeviceTags(FDT_VendorID, vendor, FDT_DeviceID, device, TAG_DONE);
    if (d) {
        IPCI->FreeDevice(d);
    }
    return d != NULL;
}

static void accel_open(void)
{
    if (!IPCI) {
        return;
    }
    struct PCIDevice *d = IPCI->FindDeviceTags(FDT_VendorID, CA_VENDOR_ID, FDT_DeviceID, CA_DEVICE_ID, TAG_DONE);
    if (!d) {
        return;
    }
    d->WriteConfigWord(PCI_COMMAND, d->ReadConfigWord(PCI_COMMAND) | PCI_COMMAND_MEMORY);
    struct PCIResourceRange *rr = d->GetResourceRange(0);
    if (rr) {
        volatile uint32 *r = (volatile uint32 *)rr->BaseAddress;
        if (r && r[CA_REG_MAGIC / 4] == CA_MAGIC) {
            ca_regs = r;
            ca_version = r[CA_REG_VERSION / 4];
            ca_caps = ca_version >= 2 ? r[CA_REG_CAPS / 4] : CA_CAP_COPY;
        }
        d->FreeResourceRange(rr);
    }
    IPCI->FreeDevice(d);
}

static BOOL accel_info(void)
{
    static uint32 blk[CA_I_WORDS + 8] __attribute__((aligned(128)));
    if (!ca_regs || ca_version < 5) {
        return FALSE;
    }
    blk[CA_I_STATUS] = CA_REFUSED;
    blk[CA_I_HOSTFEAT] = CA_I_LEN(CA_I_WORDS); /* the device writes no more */
    __asm__ volatile("sync" ::: "memory");
    ca_regs[CA_REG_INFO / 4] = (uint32)blk;
    __asm__ volatile("sync" ::: "memory");
    if (blk[CA_I_STATUS] != CA_DONE) {
        return FALSE;
    }
    memcpy(info, blk, sizeof info);
    info[CA_I_NAME + CA_I_NAMELEN / 4 - 1] &= 0xffffff00; /* the name ends here at the latest */
    if (ca_version < 6) {
        info[CA_I_IMAGES] = 0;
    }
    if (ca_version < 7) {
        info[CA_I_ZLIB] = 0;
    }
    if (ca_version < 8) {
        info[CA_I_XAD] = 0;
    }
    return TRUE;
}

/* ---- libraries and modules in memory ---- */

/* a library or device in memory (not loaded by asking): version, IdString */
static BOOL in_memory(struct List *list, const char *name, uint16 *ver, uint16 *rev, char *id, size_t idlen)
{
    BOOL found = FALSE;
    IExec->Forbid();
    struct Library *l = (struct Library *)IExec->FindName(list, name);
    if (l) {
        found = TRUE;
        *ver = l->lib_Version;
        *rev = l->lib_Revision;
        if (id) {
            const char *is = l->lib_IdString ? (const char *)l->lib_IdString : "";
            /* written so that no second version tag ends up in this program */
            if (is[0] == '$' && !strncmp(is + 1, "VER: ", 5)) {
                is += 6;
            }
            snprintf(id, idlen, "%s", is);
            id[strcspn(id, "\r\n")] = 0;
        }
    }
    IExec->Permit();
    return found;
}

static struct ExecBase *sysbase(void)
{
    return (struct ExecBase *)IExec->Data.LibBase;
}

static BOOL lib_loaded(const char *name, uint16 *ver, uint16 *rev, char *id, size_t idlen)
{
    return in_memory(&sysbase()->LibList, name, ver, rev, id, idlen);
}

/* the module (Kickstart module or program) that holds an address */
static BOOL addr_in_module(const void *addr, const char *part)
{
    struct DebugIFace *IDebug = (struct DebugIFace *)IExec->GetInterface((struct Library *)sysbase(), "debug", 1, NULL);
    BOOL yes = FALSE;
    if (IDebug) {
        struct DebugSymbol *ds = IDebug->ObtainDebugSymbol((APTR)addr, NULL);
        if (ds) {
            yes = ds->Name && strstr(ds->Name, part) != NULL;
            IDebug->ReleaseDebugSymbol(ds);
        }
        IExec->DropInterface((struct Interface *)IDebug);
    }
    return yes;
}

/* ---- the status report ---- */

static const char *fn_names[] = { "AES_encrypt", "gcm_gmult_4bit", "gcm_ghash_4bit", "CRYPTO_gcm128_encrypt",
                                  "CRYPTO_gcm128_decrypt" };

static void status_host(void)
{
    printf("Celeritas accelerator device\n");
    if (!ca_regs) {
        row("Device (PCI 1b36:00cf)", "not present");
        return;
    }
    have_info = accel_info();
    row("Device (PCI 1b36:00cf)", "present, version %lu%s%s", ca_version, have_info ? ", " : "",
        have_info ? (const char *)&info[CA_I_NAME] : "");
    row("Host memory copies", "%s%s", onoff(ca_caps & CA_CAP_COPY), "");
    row("Host memory fills", "%s", onoff(ca_version >= 4 && (ca_caps & CA_CAP_FILL)));
    row("Host 2D drawing", "%s", onoff(ca_version >= 2 && (ca_caps & CA_CAP_2D)));
    row("Host crypto", "%s", onoff(ca_version >= 3 && (ca_caps & CA_CAP_CRYPTO)));
    row("Host picture decoding", "%s", onoff(ca_version >= 6 && (ca_caps & CA_CAP_IMAGE)));
    row("Host zlib (Uncompress)", "%s", onoff(ca_version >= 7 && (ca_caps & CA_CAP_ZLIB)));
    row("Host archive decoding", "%s", onoff(ca_version >= 8 && (ca_caps & CA_CAP_XAD)));
    if (have_info) {
        row("Used since boot", "%lu copies, %lu fills, %lu 2D ops, %lu crypto, %lu pictures, %lu zlib, %lu archive streams",
            info[CA_I_COPIES], info[CA_I_FILLS], info[CA_I_BLITS], info[CA_I_CRYPTOS], info[CA_I_IMAGES],
            info[CA_I_ZLIB], info[CA_I_XAD]);
    }

    printf("\nCPU emulation (host side)\n");
    if (!have_info) {
        row("Status", "unknown: the device is version %lu, version 5 reports it", ca_version);
        return;
    }
    uint32 hf = info[CA_I_HOSTFEAT];
    row("Idle detection", "%s", onoff(hf & CA_HF_IDLE));
    row("Fast system calls", "%s", onoff(hf & CA_HF_FAST_SC));
    row("Fast Disable/Enable", "%s", onoff(hf & CA_HF_MSRSC));
    if (hf & CA_HF_TLB_CLASSES) {
        row("TLB class flushes", "on (table %lu to %lu entries)", 1ul << info[CA_I_TLBMIN], 1ul << info[CA_I_TLBMAX]);
    } else {
        row("TLB class flushes", "off");
    }
    row("Lockless virtio notify", "%s", onoff(hf & CA_HF_FASTNOTIFY));
    if (!(hf & CA_HF_FUNCS)) {
        row("Routine recognition", "off");
    } else {
        char list[200] = "";
        for (int i = 0; i < (int)(sizeof fn_names / sizeof fn_names[0]); i++) {
            if (info[CA_I_FUNCS] & (1u << i)) {
                snprintf(list + strlen(list), sizeof list - strlen(list), "%s%s", *list ? ", " : "", fn_names[i]);
            }
        }
        row("Routine recognition", "on");
        row("  Recognised so far", "%s", *list ? list : "none yet (each routine is recognised when it first runs)");
    }
}

static void status_fs(void)
{
    uint16 v, r;
    char id[80];
    printf("\nFile system (celfs)\n");
    BOOL dev = pci_has(CF_VENDOR_ID, CF_DEVICE_ID);
    row("Device (PCI 1b36:00d0)", "%s", dev ? "present" : "not present");
    BOOL lib = lib_loaded("celfs.library", &v, &r, id, sizeof id);
    row("celfs.kmod (Kickstart)", "%s", lib ? id : dev ? "not loaded (not in the Kickstart?)" : "not loaded");
    if (have_info && dev) {
        row("Background commits", "%s", onoff(info[CA_I_HOSTFEAT] & CA_HF_FS_ASYNC));
    }
    /* which mounted devices celfs serves: their vector port's code is celfs's */
    char vols[400] = "";
    struct DosList *dl = IDOS->LockDosList(LDF_DEVICES | LDF_READ);
    while ((dl = IDOS->NextDosEntry(dl, LDF_DEVICES))) {
        struct DeviceNode *dn = (struct DeviceNode *)dl;
        if (!dn->dn_Port) {
            continue;
        }
        struct FileSystemVectorPort *vp = IDOS->GetFileSystemVectorPort(dn->dn_Port, FS_VECTORPORT_VERSION);
        if (vp && vp->FSV.FSLock && addr_in_module((const void *)vp->FSV.FSLock, "celfs")) {
            const UBYTE *nm = BADDR(dn->dn_Name);
            snprintf(vols + strlen(vols), sizeof vols - strlen(vols), "%s%.*s:", *vols ? " " : "", nm ? nm[0] : 0,
                     nm ? (const char *)nm + 1 : "");
        }
    }
    IDOS->UnLockDosList(LDF_DEVICES | LDF_READ);
    row("Partitions done by the host", "%s", *vols ? vols : "none");
}

static void status_net(void)
{
    uint16 v, r;
    char id[80];
    printf("\nNetwork\n");
    BOOL dev = pci_has(CN_VENDOR_ID, CN_DEVICE_ID);
    row("Device (PCI 1b36:00ce)", "%s", dev ? "present" : "not present");
    if (lib_loaded("bsdsocket.library", &v, &r, id, sizeof id)) {
        BOOL cel = strstr(id, "Celeritas") != NULL;
        row("bsdsocket.library", "%s (%s)", id, cel ? "Celeritas: sockets on the host" : "not Celeritas");
    } else {
        row("bsdsocket.library", "not loaded (no network stack started)");
    }
}

static void status_guest(void)
{
    uint16 v, r;
    char id[80];
    printf("\nGuest libraries\n");
    row("celaccel.library", "%s", lib_loaded("celaccel.library", &v, &r, id, sizeof id) ? id : "not loaded");
    row("celdt.library", "%s", lib_loaded("celdt.library", &v, &r, id, sizeof id) ? id : "not loaded");
    row("celxad.library", "%s", lib_loaded("celxad.library", &v, &r, id, sizeof id) ? id : "not loaded");
    if (lib_loaded("amisslmaster.library", &v, &r, NULL, 0)) {
        uint16 v2 = 0, r2 = 0;
        BOOL ssl = lib_loaded("amissl.library", &v2, &r2, NULL, 0);
        if (ssl) {
            row("AmiSSL", "amisslmaster %u.%u, amissl %u.%u loaded", v, r, v2, r2);
        } else {
            row("AmiSSL", "amisslmaster %u.%u loaded", v, r);
        }
    } else {
        row("AmiSSL", "not loaded");
    }
}

/* how often WaitTOF() returns, over half a second: a text for the report */
static const char *vsync_rate(void)
{
    static char text[80];
    double t0, t;
    uint32 n = 0;
    IGraphics->WaitTOF();
    t0 = eclock_now();
    do {
        IGraphics->WaitTOF();
        n++;
    } while ((t = eclock_now() - t0) < 0.5 && n < 2000);
    if (n / t > 1000) {
        snprintf(text, sizeof text, "returns at once (no vertical blank from the driver)");
    } else {
        snprintf(text, sizeof text, "%.1f per second (measured)", n / t);
    }
    return text;
}

static void status_gfx(void)
{
    uint16 v, r;
    char id[80];
    printf("\nGraphics (Vividus)\n");
    row("virtio-gpu (PCI 1af4:1050)", "%s", pci_has(0x1af4, 0x1050) ? "present" : "not present");
    row("vividus.library", "%s", lib_loaded("vividus.library", &v, &r, id, sizeof id) ? id : "not loaded");
    row("vividus.chip", "%s", lib_loaded("vividus.chip", &v, &r, id, sizeof id) ? id : "not loaded");
    struct Screen *s = IIntuition->LockPubScreen(NULL);
    if (s) {
        uint32 depth = IGraphics->GetBitMapAttr(s->RastPort.BitMap, BMA_BYTESPERPIXEL) * 8;
        if (depth < 8) {
            depth = IGraphics->GetBitMapAttr(s->RastPort.BitMap, BMA_DEPTH);
        }
        row("Default public screen", "%ldx%ld, %lu-bit", (long)s->Width, (long)s->Height, depth);
        /* the screen mode's own refresh, when the mode gives its timing */
        struct MonitorInfo mi;
        uint32 mode = IGraphics->GetVPModeID(&s->ViewPort);
        double nominal = 0;
        if (mode != INVALID_ID &&
            IGraphics->GetDisplayInfoData(NULL, &mi, sizeof mi, DTAG_MNTR, mode) >= offsetof(struct MonitorInfo, MinRow) &&
            mi.TotalRows && mi.TotalColorClocks) {
            nominal = 1e9 / (mi.TotalColorClocks * 280.0 * mi.TotalRows);
        }
        IIntuition->UnlockPubScreen(NULL, s);
        if (nominal >= 20 && nominal <= 1000) {
            row("Screen mode refresh", "%.1f Hz", nominal);
        } else {
            row("Screen mode refresh", "not given by the mode");
        }
    }
    /* what programs get: how often WaitTOF() returns (the display's
       vertical blank as the graphics driver delivers it; WaitBOVP()
       returns at once on RTG screens, so it tells nothing) */
    row("Screen updates (WaitTOF)", "%s", vsync_rate());
}

/* ---- benchmarks ---- */

#define BENCH_SECONDS 0.5

static void bench_row(const char *what, double value, const char *unit)
{
    if (value < 0) {
        printf("  %-40s %s\n", what, unit);
    } else if (value >= 100) {
        printf("  %-40s %10.0f %s\n", what, value, unit);
    } else {
        printf("  %-40s %10.2f %s\n", what, value, unit);
    }
    fflush(stdout);
}

/* runs body in rounds until BENCH_SECONDS have passed: rounds per second */
#define TIMED(per_round_body)                                                                                         \
    ({                                                                                                                \
        double t0 = eclock_now(), t;                                                                                  \
        uint32 rounds = 0;                                                                                            \
        do {                                                                                                          \
            per_round_body;                                                                                           \
            rounds++;                                                                                                 \
        } while ((t = eclock_now() - t0) < BENCH_SECONDS);                                                            \
        rounds / t;                                                                                                   \
    })

static uint32 crc_table[256];

static void bench_memory(void)
{
    printf("\nMemory and CPU\n");
    const uint32 n = 1024 * 1024;
    uint8 *a = IExec->AllocVecTags(n, AVT_Type, MEMF_PRIVATE, TAG_DONE);
    uint8 *b = IExec->AllocVecTags(n, AVT_Type, MEMF_PRIVATE, TAG_DONE);
    if (!a || !b) {
        bench_row("(no memory)", -1, "skipped");
    } else {
        memset(a, 1, n);
        memset(b, 2, n);
        bench_row("CopyMem, 1 MB blocks", TIMED(IExec->CopyMem(a, b, n)), "MB/s");
        bench_row("memcpy, 1 MB blocks", TIMED(memcpy(b, a, n)), "MB/s");
        bench_row("memset, 1 MB blocks", TIMED(memset(a, rounds, n)), "MB/s");
        bench_row("CopyMem, 256-byte blocks",
                  TIMED(for (int i = 0; i < 4096; i++) IExec->CopyMem(a + 256 * i, b + 256 * i, 256)), "MB/s");
        for (uint32 i = 0; i < 256; i++) {
            uint32 c = i;
            for (int k = 0; k < 8; k++) {
                c = c & 1 ? 0xedb88320 ^ (c >> 1) : c >> 1;
            }
            crc_table[i] = c;
        }
        volatile uint32 sink = 0;
        bench_row("CRC-32 (plain CPU work)", TIMED({
                      uint32 c = ~0u;
                      for (uint32 i = 0; i < n; i++) {
                          c = crc_table[(c ^ a[i]) & 0xff] ^ (c >> 8);
                      }
                      sink = c;
                  }),
                  "MB/s");
        (void)sink;
    }
    IExec->FreeVec(a);
    IExec->FreeVec(b);
    bench_row("AllocVec+FreeVec, 64 KB cleared", TIMED({
                  void *p = IExec->AllocVecTags(65536, AVT_Type, MEMF_PRIVATE, AVT_ClearWithValue, 0, TAG_DONE);
                  IExec->FreeVec(p);
              }) / 1000.0,
              "thousand/s");
    bench_row("Forbid+Permit", TIMED(for (int i = 0; i < 1000; i++) {
                  IExec->Forbid();
                  IExec->Permit();
              }) / 1000.0,
              "million/s");
    bench_row("Disable+Enable", TIMED(for (int i = 0; i < 1000; i++) {
                  IExec->Disable();
                  IExec->Enable();
              }) / 1000.0,
              "million/s");
}

static void bench_2d(void)
{
    printf("\n2D drawing (a window on the default public screen)\n");
    struct Window *w = IIntuition->OpenWindowTags(NULL, WA_Title, (Tag) "celeritasprobe", WA_InnerWidth, 400,
                                                  WA_InnerHeight, 300, WA_Left, 20, WA_Top, 40, WA_DragBar, TRUE,
                                                  WA_DepthGadget, TRUE, WA_Activate, FALSE, WA_RMBTrap, TRUE,
                                                  TAG_DONE);
    if (!w) {
        bench_row("(no window)", -1, "skipped: no public screen");
        return;
    }
    struct RastPort *rp = w->RPort;
    int x0 = w->BorderLeft, y0 = w->BorderTop;
    IGraphics->SetDrMd(rp, JAM2);
    double v = TIMED(for (int i = 0; i < 100; i++) {
        IGraphics->SetAPen(rp, 1 + (i & 3));
        IGraphics->RectFill(rp, x0 + (i & 63), y0 + (i & 31), x0 + (i & 63) + 199, y0 + (i & 31) + 199);
    });
    IGraphics->WaitBlit();
    bench_row("RectFill 200x200", v * 100, "per second");
    v = TIMED(for (int i = 0; i < 100; i++) {
        IGraphics->ClipBlit(rp, x0, y0, rp, x0 + 150 + (i & 31), y0 + 50 + (i & 15), 200, 200, 0xc0);
    });
    IGraphics->WaitBlit();
    bench_row("Blit 200x200 in the window", v * 100, "per second");
    static const char text[] = "The quick brown fox jumps over the lazy dog 0123";
    v = TIMED(for (int i = 0; i < 100; i++) {
        IGraphics->Move(rp, x0 + 4, y0 + 20 + (i & 127) * 2);
        IGraphics->Text(rp, text, sizeof text - 1);
    });
    IGraphics->WaitBlit();
    bench_row("Text, 48 characters", v * 100, "per second");
    v = TIMED(for (int i = 0; i < 100; i++) {
        IGraphics->ScrollRaster(rp, 0, 1, x0, y0, x0 + 399, y0 + 299);
    });
    IGraphics->WaitBlit();
    bench_row("ScrollRaster 400x300", v * 100, "per second");
    v = TIMED(for (int i = 0; i < 100; i++) {
        IGraphics->Move(rp, x0, y0 + (i % 300));
        IGraphics->Draw(rp, x0 + 399, y0 + 299 - (i % 300));
    });
    IGraphics->WaitBlit();
    bench_row("Line, 400 pixels", v * 100, "per second");
    IIntuition->CloseWindow(w);
}

static void bench_files(const char *dir)
{
    char base[256], path[300];
    printf("\nFiles (a temporary drawer in %s)\n", dir);
    strlcpy(base, dir, sizeof base);
    IDOS->AddPart(base, "celeritasprobe.tmp", sizeof base);
    BPTR l = IDOS->CreateDir(base);
    if (!l) {
        bench_row("(cannot create the drawer)", -1, "skipped");
        return;
    }
    IDOS->UnLock(l);
    static uint8 small[1024];
    const int nfiles = 300;
    double t0 = eclock_now();
    for (int i = 0; i < nfiles; i++) {
        snprintf(path, sizeof path, "%s/file%03d", base, i);
        BPTR f = IDOS->Open(path, MODE_NEWFILE);
        if (f) {
            IDOS->Write(f, small, sizeof small);
            IDOS->Close(f);
        }
    }
    double t = eclock_now() - t0;
    bench_row("Create 1 KB files", nfiles / t, "files/s");
    uint32 entries = 0;
    double v = TIMED({
        APTR ctx = IDOS->ObtainDirContextTags(EX_StringNameInput, base, EX_DataFields, EXF_ALL, TAG_DONE);
        if (ctx) {
            while (IDOS->ExamineDir(ctx)) {
                entries++;
            }
            IDOS->ReleaseDirContext(ctx);
        }
    });
    bench_row("List the drawer (300 entries)", v * nfiles, "entries/s");
    const uint32 big = 16 * 1024 * 1024, chunk = 65536;
    uint8 *buf = IExec->AllocVecTags(chunk, AVT_Type, MEMF_PRIVATE, AVT_ClearWithValue, 0x5a, TAG_DONE);
    snprintf(path, sizeof path, "%s/big", base);
    if (buf) {
        BPTR f = IDOS->Open(path, MODE_NEWFILE);
        if (f) {
            t0 = eclock_now();
            for (uint32 done = 0; done < big; done += chunk) {
                IDOS->Write(f, buf, chunk);
            }
            IDOS->Close(f);
            t = eclock_now() - t0;
            bench_row("Write a 16 MB file", 16 / t, "MB/s");
            f = IDOS->Open(path, MODE_OLDFILE);
            if (f) {
                t0 = eclock_now();
                while (IDOS->Read(f, buf, chunk) > 0) {
                }
                IDOS->Close(f);
                t = eclock_now() - t0;
                bench_row("Read it back", 16 / t, "MB/s");
            }
            IDOS->Delete(path);
        }
        IExec->FreeVec(buf);
    }
    t0 = eclock_now();
    for (int i = 0; i < nfiles; i++) {
        snprintf(path, sizeof path, "%s/file%03d", base, i);
        IDOS->Delete(path);
    }
    t = eclock_now() - t0;
    bench_row("Delete the 1 KB files", nfiles / t, "files/s");
    IDOS->Delete(base);
}

static BOOL amissl_open(void)
{
    static int amissl_errno;
    AmiSSLMasterBase = IExec->OpenLibrary("amisslmaster.library", AMISSLMASTER_MIN_VERSION);
    if (!AmiSSLMasterBase) {
        return FALSE;
    }
    IAmiSSLMaster = (struct AmiSSLMasterIFace *)IExec->GetInterface(AmiSSLMasterBase, "main", 1, NULL);
    if (!IAmiSSLMaster) {
        return FALSE;
    }
    if (IAmiSSLMaster->OpenAmiSSLTags(AMISSL_V3xx, AmiSSL_UsesOpenSSLStructs, FALSE, AmiSSL_GetIAmiSSL, &IAmiSSL,
                                      AmiSSL_ErrNoPtr, &amissl_errno, TAG_DONE) != 0) {
        IAmiSSL = NULL;
        return FALSE;
    }
    return IAmiSSL != NULL;
}

static void amissl_close(void)
{
    if (IAmiSSL) {
        IAmiSSLMaster->CloseAmiSSL();
        IAmiSSL = NULL;
    }
    if (IAmiSSLMaster) {
        IExec->DropInterface((struct Interface *)IAmiSSLMaster);
        IAmiSSLMaster = NULL;
    }
    if (AmiSSLMasterBase) {
        IExec->CloseLibrary(AmiSSLMasterBase);
        AmiSSLMasterBase = NULL;
    }
}

static void bench_crypto(void)
{
    printf("\nEncryption (AmiSSL, as HTTPS and SFTP use it)\n");
    if (!amissl_open()) {
        bench_row("(AmiSSL 5.1 or newer not available)", -1, "skipped");
        amissl_close();
        return;
    }
    const int n = 1024 * 1024;
    unsigned char key[32], iv[16], tag[16];
    for (int i = 0; i < 32; i++) {
        key[i] = i * 7 + 1;
    }
    memset(iv, 3, sizeof iv);
    unsigned char *in = IExec->AllocVecTags(n, AVT_Type, MEMF_PRIVATE, AVT_ClearWithValue, 0x11, TAG_DONE);
    unsigned char *out = IExec->AllocVecTags(n + 64, AVT_Type, MEMF_PRIVATE, TAG_DONE);
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    if (in && out && c) {
        int len;
        double v = TIMED({
            EVP_EncryptInit_ex(c, EVP_aes_256_gcm(), NULL, key, iv);
            EVP_EncryptUpdate(c, out, &len, in, n);
            EVP_EncryptFinal_ex(c, out + len, &len);
            EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16, tag);
        });
        bench_row("AES-256-GCM, 1 MB messages", v, "MB/s");
        v = TIMED({
            EVP_EncryptInit_ex(c, EVP_aes_128_ctr(), NULL, key, iv);
            EVP_EncryptUpdate(c, out, &len, in, n);
        });
        bench_row("AES-128-CTR, 1 MB messages", v, "MB/s");
        v = TIMED(for (int i = 0; i < 64; i++) {
            EVP_EncryptInit_ex(c, EVP_aes_256_gcm(), NULL, key, iv);
            EVP_EncryptUpdate(c, out, &len, in, 16384);
            EVP_EncryptFinal_ex(c, out + len, &len);
        });
        bench_row("AES-256-GCM, 16 KB records (TLS)", v, "MB/s");
    }
    if (c) {
        EVP_CIPHER_CTX_free(c);
    }
    IExec->FreeVec(in);
    IExec->FreeVec(out);
    amissl_close();
}

static void bench_net(void)
{
    printf("\nNetwork (TCP over 127.0.0.1)\n");
    SocketBase = IExec->OpenLibrary("bsdsocket.library", 4);
    ISocket = SocketBase ? (struct SocketIFace *)IExec->GetInterface(SocketBase, "main", 1, NULL) : NULL;
    if (!ISocket) {
        bench_row("(no network stack running)", -1, "skipped");
        if (SocketBase) {
            IExec->CloseLibrary(SocketBase);
        }
        return;
    }
    int ls = ISocket->socket(AF_INET, SOCK_STREAM, 0), cs = -1, as = -1;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_len = sizeof sa;
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    socklen_t sl = sizeof sa;
    uint8 *buf = IExec->AllocVecTags(65536, AVT_Type, MEMF_PRIVATE, AVT_ClearWithValue, 0x33, TAG_DONE);
    if (ls >= 0 && buf && ISocket->bind(ls, (struct sockaddr *)&sa, sizeof sa) == 0 &&
        ISocket->getsockname(ls, (struct sockaddr *)&sa, &sl) == 0 && ISocket->listen(ls, 1) == 0 &&
        (cs = ISocket->socket(AF_INET, SOCK_STREAM, 0)) >= 0 &&
        ISocket->connect(cs, (struct sockaddr *)&sa, sizeof sa) == 0 &&
        (as = ISocket->accept(ls, NULL, NULL)) >= 0) {
        int one = 1;
        ISocket->setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        ISocket->setsockopt(as, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        /* one task, so each chunk goes out and is read back before the next */
        const int chunk = 8192;
        double v = TIMED(for (int i = 0; i < 32; i++) {
            int sent = ISocket->send(cs, buf, chunk, 0);
            for (int got = 0; sent > 0 && got < sent;) {
                int r = ISocket->recv(as, buf, sent - got, 0);
                if (r <= 0) {
                    break;
                }
                got += r;
            }
        });
        bench_row("Send and receive 8 KB chunks", v * 32 * chunk / 1048576.0, "MB/s");
        v = TIMED(for (int i = 0; i < 32; i++) {
            ISocket->send(cs, buf, 1, 0);
            ISocket->recv(as, buf, 1, 0);
        });
        bench_row("1-byte round trips", v * 32 / 1000.0, "thousand/s");
    } else {
        bench_row("(loopback connection failed)", -1, "skipped");
    }
    if (as >= 0) {
        ISocket->CloseSocket(as);
    }
    if (cs >= 0) {
        ISocket->CloseSocket(cs);
    }
    if (ls >= 0) {
        ISocket->CloseSocket(ls);
    }
    IExec->FreeVec(buf);
    IExec->DropInterface((struct Interface *)ISocket);
    IExec->CloseLibrary(SocketBase);
    ISocket = NULL;
    SocketBase = NULL;
}

int main(void)
{
    int32 args[2] = { 0, 0 };
    struct RDArgs *rda = IDOS->ReadArgs("BENCHMARK/S,DIR/K", args, NULL);
    if (!rda) {
        IDOS->PrintFault(IDOS->IoErr(), "celeritasprobe");
        return 10;
    }
    const char *dir = args[1] ? (const char *)args[1] : "SYS:";
    printf("%s\n\n", VSTRING);

    struct Library *ExpansionBase = IExec->OpenLibrary("expansion.library", 50);
    IPCI = ExpansionBase ? (struct PCIIFace *)IExec->GetInterface(ExpansionBase, "pci", 1, NULL) : NULL;
    accel_open();
    BOOL celeritas = ca_regs || pci_has(CF_VENDOR_ID, CF_DEVICE_ID) || pci_has(CN_VENDOR_ID, CN_DEVICE_ID);

    status_host();
    status_fs();
    status_net();
    status_guest();
    status_gfx();
    if (!celeritas) {
        printf("\nNo Celeritas device found: this system does not run on Celeritas.\n");
    }

    if (args[0]) {
        printf("\nBenchmarks (each about %.1f s)\n", BENCH_SECONDS);
        bench_memory();
        bench_2d();
        bench_files(dir);
        bench_crypto();
        bench_net();
        if (have_info && accel_info()) {
            printf("\n");
            row("Device use since boot", "%lu copies, %lu fills, %lu 2D ops, %lu crypto, %lu pictures, %lu zlib, %lu archive streams",
                info[CA_I_COPIES], info[CA_I_FILLS], info[CA_I_BLITS], info[CA_I_CRYPTOS], info[CA_I_IMAGES],
                info[CA_I_ZLIB], info[CA_I_XAD]);
            if (info[CA_I_HOSTFEAT] & CA_HF_FUNCS) {
                char list[200] = "";
                for (int i = 0; i < (int)(sizeof fn_names / sizeof fn_names[0]); i++) {
                    if (info[CA_I_FUNCS] & (1u << i)) {
                        snprintf(list + strlen(list), sizeof list - strlen(list), "%s%s", *list ? ", " : "",
                                 fn_names[i]);
                    }
                }
                row("Routines recognised", "%s", *list ? list : "none");
            }
        }
    }

    if (IPCI) {
        IExec->DropInterface((struct Interface *)IPCI);
    }
    if (ExpansionBase) {
        IExec->CloseLibrary(ExpansionBase);
    }
    eclock_close();
    IDOS->FreeArgs(rda);
    return celeritas ? 0 : 5;
}
