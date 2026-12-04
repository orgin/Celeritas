/*
 * xadcmp: everything a program can see of xadmaster.library's work on
 * archives, as text lines for comparing two systems (the library alone,
 * and with Celeritas's host decoding). Per archive:
 *
 *   - xadGetInfo through a file name, a file handle and memory: error,
 *     client, flags, every field of every entry, the progress calls;
 *   - every file entry unpacked to memory (from each input kind), to a file
 *     name, a file handle and an out hook: error, output size, CRC-32 of
 *     the data, the progress calls (mode and size) and out hook calls;
 *   - the largest entry with a progress hook that stops at its 2nd call,
 *     and into a memory buffer one byte too small.
 *
 *   xadcmp OUTDIR ARCHIVE...
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>
#include <proto/xadmaster.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xadlayout.h"

struct Library *xadMasterBase;
struct XadMasterIFace *IXadMaster;

static uint32 crctab[256];

static uint32 crc32(uint32 c, const uint8 *p, uint32 n)
{
    while (n--) {
        c = crctab[(c ^ *p++) & 0xff] ^ (c >> 8);
    }
    return c;
}

static void str(const char *s)
{
    if (!s) {
        printf("NULL");
        return;
    }
    if (!IExec->TypeOfMem((APTR)s)) { /* e.g. Zip 1.12 gives a BZip2 entry xfi_EntryInfo 0x20 */
        printf("BADPTR:%08lx", (unsigned long)s);
        return;
    }
    putchar('"');
    for (; *s; s++) {
        uint8 c = *s;
        if (c < 32 || c == '"' || c == '\\' || c >= 127) {
            printf("\\x%02x", c);
        } else {
            putchar(c);
        }
    }
    putchar('"');
}

/* ---- progress hook: records calls; can stop at the n-th progress call ---- */

static char plog[4096];
static uint32 plen, pcalls, pstop;

static uint32 progress(struct Hook *h, APTR obj, struct xadProgressInfo *pi)
{
    pcalls++;
    if (plen < sizeof plog - 64) {
        plen += snprintf(plog + plen, sizeof plog - plen, " %lu:%lu", (unsigned long)pi->xpi_Mode,
                         (unsigned long)pi->xpi_CurrentSize);
    }
    if (pstop && pi->xpi_Mode == XADPMODE_PROGRESS && --pstop == 0) {
        return 0; /* user break */
    }
    return XADPIF_OK;
}

static struct Hook ph = { .h_Entry = (HOOKFUNC)progress };

static void preset(uint32 stop)
{
    plen = pcalls = 0;
    plog[0] = 0;
    pstop = stop;
}

/* ---- out hook: collects the data, records the calls ---- */

/* XADCMP_SERIAL: every line also goes to the debug output, and each library
   call is marked there first, so a hang shows where it stopped */
#ifdef XADCMP_SERIAL
#include <stdarg.h>
static int outf(const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fputs(line, stdout);
    IExec->DebugPrintF("[xadcmp] %s", line);
    return n;
}
#define printf outf
#define MARK(...) IExec->DebugPrintF("[xadcmp] > " __VA_ARGS__)
#else
#define MARK(...) ((void)0)
#endif

static uint32 hcrc, hbytes, hcalls;
static char hlog[2048];
static uint32 hlen;

static uint32 outhook(struct Hook *h, struct xadArchiveInfo *ai, struct xadHookParam *hp)
{
    hcalls++;
    if (hlen < sizeof hlog - 64) {
        hlen += snprintf(hlog + hlen, sizeof hlog - hlen, " %lu:%lu", (unsigned long)hp->xhp_Command,
                         (unsigned long)hp->xhp_BufferSize);
    }
    switch (hp->xhp_Command) {
    case XADHC_WRITE:
        hcrc = crc32(hcrc, hp->xhp_BufferPtr, hp->xhp_BufferSize);
        hbytes += hp->xhp_BufferSize;
        hp->xhp_DataPos += hp->xhp_BufferSize;
        return 0;
    case XADHC_INIT:
    case XADHC_FREE:
    case XADHC_ABORT:
    case XADHC_FULLSIZE:
        return 0;
    }
    return XADERR_NOTSUPPORTED;
}

static struct Hook oh = { .h_Entry = (HOOKFUNC)outhook };

static void dumpfi(const struct xadFileInfo *fi)
{
    printf("num=%lu flags=%08lx name=", (unsigned long)fi->xfi_EntryNumber, (unsigned long)fi->xfi_Flags);
    str(fi->xfi_FileName);
    printf(" comment=");
    str(fi->xfi_Comment);
    printf(" info=");
    str(fi->xfi_EntryInfo);
    printf(" prot=%08lx uid=%lu gid=%lu user=", (unsigned long)fi->xfi_Protection, (unsigned long)fi->xfi_OwnerUID,
           (unsigned long)fi->xfi_OwnerGID);
    str(fi->xfi_UserName);
    printf(" group=");
    str(fi->xfi_GroupName);
    printf(" size=%lu grcr=%lu crunch=%lu link=", (unsigned long)fi->xfi_Size, (unsigned long)fi->xfi_GroupCrSize,
           (unsigned long)fi->xfi_CrunchSize);
    str(fi->xfi_LinkName);
    const struct xadDate *d = &fi->xfi_Date;
    printf(" date=%ld-%u-%u/%u %u:%u:%u.%lu gen=%u datapos=%lu unix=%04x dos=%02x type=%u fork=%d special=%d",
           (long)d->xd_Year, d->xd_Month, d->xd_Day, d->xd_WeekDay, d->xd_Hour, d->xd_Minute, d->xd_Second,
           (unsigned long)d->xd_Micros, XFI_GENERATION(fi), (unsigned long)XFI_DATAPOS(fi), XFI_UNIXPROTECT(fi),
           XFI_DOSPROTECT(fi), XFI_FILETYPE(fi), XFI_MACFORK(fi) != NULL, XFI_SPECIAL(fi) != NULL);
    for (struct xadSpecial *s = XFI_SPECIAL(fi); s; s = s->xfis_Next) {
        printf(" sp%lu", (unsigned long)s->xfis_Type);
    }
}

static uint8 *loadfile(const char *name, uint32 *len)
{
    BPTR fh = IDOS->Open(name, MODE_OLDFILE);
    if (!fh) {
        return NULL;
    }
    int64 n = IDOS->GetFileSize(fh);
    uint8 *b = n > 0 ? malloc((size_t)n) : NULL;
    if (b && IDOS->Read(fh, b, (int32)n) != (int32)n) {
        free(b);
        b = NULL;
    }
    IDOS->Close(fh);
    *len = (uint32)n;
    return b;
}

static uint32 filecrc(const char *name, uint32 *len)
{
    uint8 *b = loadfile(name, len);
    uint32 c = b ? crc32(~0u, b, *len) ^ ~0u : 0;
    if (!b) {
        *len = 0;
    }
    free(b);
    return c;
}

enum { IN_NAME, IN_FH, IN_MEM };
static const char *inname[] = { "name", "fh", "mem" };

static int32 getinfo(struct xadArchiveInfo *ai, int kind, const char *arc, BPTR *fh, uint8 *mem, uint32 memlen)
{
    switch (kind) {
    case IN_NAME:
        return IXadMaster->xadGetInfo(ai, XAD_INFILENAME, arc, XAD_PROGRESSHOOK, &ph, TAG_DONE);
    case IN_FH:
        *fh = IDOS->Open(arc, MODE_OLDFILE);
        return *fh ? IXadMaster->xadGetInfo(ai, XAD_INFILEHANDLE, *fh, XAD_PROGRESSHOOK, &ph, TAG_DONE)
                   : XADERR_OPENFILE;
    default:
        return mem ? IXadMaster->xadGetInfo(ai, XAD_INMEMORY, mem, XAD_INSIZE, memlen, XAD_PROGRESSHOOK, &ph,
                                            TAG_DONE)
                   : XADERR_NOMEMORY;
    }
}

static void archive(const char *outdir, const char *arc)
{
    uint32 memlen = 0;
    uint8 *mem = loadfile(arc, &memlen);
    char outname[512];
    snprintf(outname, sizeof outname, "%s/xadcmp.out", outdir);
    printf("== %s\n", IDOS->FilePart(arc));
    for (int kind = IN_NAME; kind <= IN_MEM; kind++) {
        struct xadArchiveInfo *ai = IXadMaster->xadAllocObjectA(XADOBJ_ARCHIVEINFO, NULL);
        BPTR fh = 0;
        preset(0);
        MARK("getinfo %s %s\n", inname[kind], arc);
        int32 err = getinfo(ai, kind, arc, &fh, mem, memlen);
        printf("getinfo in=%s err=%ld progress=%s\n", inname[kind], (long)err, plog);
        if (!err) {
            printf("client=%s %u.%u id=%lu flags=%08lx\n", ai->xai_Client->xc_ArchiverName,
                   ai->xai_Client->xc_ClientVersion, ai->xai_Client->xc_ClientRevision,
                   (unsigned long)ai->xai_Client->xc_Identifier, (unsigned long)ai->xai_Flags);
            struct xadFileInfo *big = NULL;
            for (struct xadFileInfo *fi = ai->xai_FileInfo; fi; fi = fi->xfi_Next) {
                if (kind == IN_NAME) {
                    printf("entry ");
                    dumpfi(fi);
                    printf("\n");
                }
                if (fi->xfi_Flags & (XADFIF_DIRECTORY | XADFIF_LINK)) {
                    continue;
                }
                if (!big || fi->xfi_Size > big->xfi_Size) {
                    big = fi;
                }
                uint32 n = fi->xfi_Size, num = fi->xfi_EntryNumber;
                uint8 *buf = malloc(n ? n : 1);
                int32 e;
                if (buf) {
                    memset(buf, 0, n ? n : 1); /* failed entries: only written bytes may differ */
                    preset(0);
                    MARK("unarc %lu\n", (unsigned long)num);
                    e = IXadMaster->xadFileUnArc(ai, XAD_OUTMEMORY, buf, XAD_OUTSIZE, n, XAD_ENTRYNUMBER, num,
                                                 XAD_PROGRESSHOOK, &ph, TAG_DONE);
                    printf("unarc %lu in=%s out=mem err=%ld size=%lu crc=%08lx progress=%s\n", (unsigned long)num,
                           inname[kind], (long)e, (unsigned long)ai->xai_OutSize,
                           (unsigned long)(crc32(~0u, buf, n) ^ ~0u), plog);
                    free(buf);
                } else { /* a size the archive cannot have (unknown, damaged trailer) */
                    printf("unarc %lu in=%s out=mem no memory for %lu bytes\n", (unsigned long)num, inname[kind],
                           (unsigned long)n);
                }
                if (kind != IN_NAME) {
                    continue;
                }
                uint32 len;
                preset(0);
                IDOS->Delete(outname);
                MARK("unarc %lu\n", (unsigned long)num);
                e = IXadMaster->xadFileUnArc(ai, XAD_OUTFILENAME, outname, XAD_OVERWRITE, TRUE, XAD_ENTRYNUMBER,
                                             num, XAD_PROGRESSHOOK, &ph, TAG_DONE);
                uint32 c = filecrc(outname, &len);
                printf("unarc %lu out=file err=%ld size=%lu crc=%08lx progress=%s\n", (unsigned long)num, (long)e,
                       (unsigned long)len, (unsigned long)c, plog);
                BPTR ofh = IDOS->Open(outname, MODE_NEWFILE);
                preset(0);
                MARK("unarc %lu\n", (unsigned long)num);
                e = IXadMaster->xadFileUnArc(ai, XAD_OUTFILEHANDLE, ofh, XAD_ENTRYNUMBER, num, XAD_PROGRESSHOOK, &ph,
                                             TAG_DONE);
                IDOS->Close(ofh);
                c = filecrc(outname, &len);
                printf("unarc %lu out=fh err=%ld size=%lu crc=%08lx progress=%s\n", (unsigned long)num, (long)e,
                       (unsigned long)len, (unsigned long)c, plog);
                hcrc = ~0u;
                hbytes = hcalls = hlen = 0;
                hlog[0] = 0;
                preset(0);
                MARK("unarc %lu\n", (unsigned long)num);
                e = IXadMaster->xadFileUnArc(ai, XAD_OUTHOOK, &oh, XAD_ENTRYNUMBER, num, XAD_PROGRESSHOOK, &ph,
                                             TAG_DONE);
                printf("unarc %lu out=hook err=%ld size=%lu crc=%08lx calls=%s progress=%s\n", (unsigned long)num,
                       (long)e, (unsigned long)hbytes, (unsigned long)(hcrc ^ ~0u), hlog, plog);
            }
            if (big && kind == IN_NAME) {
                uint32 n = big->xfi_Size, num = big->xfi_EntryNumber;
                uint8 *buf = malloc(n ? n : 1);
                if (!buf) {
                    printf("break %lu no memory for %lu bytes\n", (unsigned long)num, (unsigned long)n);
                    goto nobig;
                }
                memset(buf, 0, n ? n : 1);
                preset(2);
                MARK("unarc %lu\n", (unsigned long)num);
                int32 e = IXadMaster->xadFileUnArc(ai, XAD_OUTMEMORY, buf, XAD_OUTSIZE, n, XAD_ENTRYNUMBER, num,
                                                   XAD_PROGRESSHOOK, &ph, TAG_DONE);
                printf("break %lu err=%ld outsize=%lu crc=%08lx progress=%s\n", (unsigned long)num, (long)e,
                       (unsigned long)ai->xai_OutSize, (unsigned long)(crc32(~0u, buf, n) ^ ~0u), plog);
                if (n > 1) {
                    memset(buf, 0, n);
                    preset(0);
                    MARK("unarc %lu\n", (unsigned long)num);
                    e = IXadMaster->xadFileUnArc(ai, XAD_OUTMEMORY, buf, XAD_OUTSIZE, n - 1, XAD_ENTRYNUMBER, num,
                                                 XAD_PROGRESSHOOK, &ph, TAG_DONE);
                    printf("short %lu err=%ld outsize=%lu crc=%08lx progress=%s\n", (unsigned long)num, (long)e,
                           (unsigned long)ai->xai_OutSize, (unsigned long)(crc32(~0u, buf, n) ^ ~0u), plog);
                }
                free(buf);
            }
        nobig:
            MARK("freeinfo\n");
            IXadMaster->xadFreeInfo(ai);
        }
        if (fh) {
            IDOS->Close(fh);
        }
        IXadMaster->xadFreeObjectA(ai, NULL);
    }
    IDOS->Delete(outname);
    free(mem);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0); /* a hang still shows how far it got */
    if (argc < 3) {
        printf("usage: xadcmp OUTDIR ARCHIVE...\n");
        return 20;
    }
    for (uint32 i = 0; i < 256; i++) {
        uint32 c = i;
        for (int k = 0; k < 8; k++) {
            c = (c & 1) ? (c >> 1) ^ 0xEDB88320 : c >> 1;
        }
        crctab[i] = c;
    }
    xadMasterBase = IExec->OpenLibrary("xadmaster.library", 12);
    IXadMaster = xadMasterBase ? (struct XadMasterIFace *)IExec->GetInterface(xadMasterBase, "main", 1, NULL) : NULL;
    if (!IXadMaster) {
        printf("no xadmaster.library\n");
        return 20;
    }
    printf("xadmaster %u.%u\n", xadMasterBase->lib_Version, xadMasterBase->lib_Revision);
    for (int i = 2; i < argc; i++) {
        archive(argv[1], argv[i]);
    }
    /* celxad.library's counters (when it is there): proof of the host's part */
    struct Library *cx = IExec->OpenLibrary("celxad.library", 1);
    struct Interface *ICx = cx ? IExec->GetInterface(cx, "main", 1, NULL) : NULL;
    if (ICx) {
        uint32 st[3 * 16];
        typedef uint32 APICALL (*StatsFn)(struct Interface *, uint32 *, uint32);
        StatsFn stats = ((StatsFn *)((uint8 *)ICx + sizeof(struct Interface)))[1]; /* Install, Stats after the four struct Interface slots */
        uint32 n = stats(ICx, st, 3 * 16);
        for (uint32 i = 0; i < n; i++) {
            if (st[3 * i] == 0x4c495354) {
                printf("celxad LZX listing: native %lu, 68k %lu\n", (unsigned long)st[3 * i + 1],
                       (unsigned long)st[3 * i + 2]);
            } else if (st[3 * i + 1] || st[3 * i + 2]) {
                printf("celxad client %lu: host %lu, refused %lu\n", (unsigned long)st[3 * i],
                        (unsigned long)st[3 * i + 1], (unsigned long)st[3 * i + 2]);
            }
        }
        IExec->DropInterface(ICx);
    } else {
        printf("celxad not loaded\n");
    }
    if (cx) {
        IExec->CloseLibrary(cx);
    }
    IExec->DropInterface((struct Interface *)IXadMaster);
    IExec->CloseLibrary(xadMasterBase);
    return 0;
}
