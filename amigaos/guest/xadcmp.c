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
           (unsigned long)d->xd_Micros, fi->xfi_Generation, (unsigned long)fi->xfi_DataPos, fi->xfi_UnixProtect,
           fi->xfi_DosProtect, fi->xfi_FileType, fi->xfi_MacFork != NULL, fi->xfi_Special != NULL);
    for (struct xadSpecial *s = fi->xfi_Special; s; s = s->xfis_Next) {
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
                preset(0);
                int32 e = IXadMaster->xadFileUnArc(ai, XAD_OUTMEMORY, buf, XAD_OUTSIZE, n, XAD_ENTRYNUMBER, num,
                                                   XAD_PROGRESSHOOK, &ph, TAG_DONE);
                printf("unarc %lu in=%s out=mem err=%ld size=%lu crc=%08lx progress=%s\n", (unsigned long)num,
                       inname[kind], (long)e, (unsigned long)ai->xai_OutSize,
                       (unsigned long)(crc32(~0u, buf, n) ^ ~0u), plog);
                free(buf);
                if (kind != IN_NAME) {
                    continue;
                }
                uint32 len;
                preset(0);
                IDOS->Delete(outname);
                e = IXadMaster->xadFileUnArc(ai, XAD_OUTFILENAME, outname, XAD_OVERWRITE, TRUE, XAD_ENTRYNUMBER,
                                             num, XAD_PROGRESSHOOK, &ph, TAG_DONE);
                uint32 c = filecrc(outname, &len);
                printf("unarc %lu out=file err=%ld size=%lu crc=%08lx progress=%s\n", (unsigned long)num, (long)e,
                       (unsigned long)len, (unsigned long)c, plog);
                BPTR ofh = IDOS->Open(outname, MODE_NEWFILE);
                preset(0);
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
                e = IXadMaster->xadFileUnArc(ai, XAD_OUTHOOK, &oh, XAD_ENTRYNUMBER, num, XAD_PROGRESSHOOK, &ph,
                                             TAG_DONE);
                printf("unarc %lu out=hook err=%ld size=%lu crc=%08lx calls=%s progress=%s\n", (unsigned long)num,
                       (long)e, (unsigned long)hbytes, (unsigned long)(hcrc ^ ~0u), hlog, plog);
            }
            if (big && kind == IN_NAME) {
                uint32 n = big->xfi_Size, num = big->xfi_EntryNumber;
                uint8 *buf = malloc(n ? n : 1);
                memset(buf, 0, n ? n : 1);
                preset(2);
                int32 e = IXadMaster->xadFileUnArc(ai, XAD_OUTMEMORY, buf, XAD_OUTSIZE, n, XAD_ENTRYNUMBER, num,
                                                   XAD_PROGRESSHOOK, &ph, TAG_DONE);
                printf("break %lu err=%ld outsize=%lu crc=%08lx progress=%s\n", (unsigned long)num, (long)e,
                       (unsigned long)ai->xai_OutSize, (unsigned long)(crc32(~0u, buf, n) ^ ~0u), plog);
                if (n > 1) {
                    memset(buf, 0, n);
                    preset(0);
                    e = IXadMaster->xadFileUnArc(ai, XAD_OUTMEMORY, buf, XAD_OUTSIZE, n - 1, XAD_ENTRYNUMBER, num,
                                                 XAD_PROGRESSHOOK, &ph, TAG_DONE);
                    printf("short %lu err=%ld outsize=%lu crc=%08lx progress=%s\n", (unsigned long)num, (long)e,
                           (unsigned long)ai->xai_OutSize, (unsigned long)(crc32(~0u, buf, n) ^ ~0u), plog);
                }
                free(buf);
            }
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
    IExec->DropInterface((struct Interface *)IXadMaster);
    IExec->CloseLibrary(xadMasterBase);
    return 0;
}
