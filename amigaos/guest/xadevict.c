/*
 * xadevict: celxad.library keeps a record per archive that a handled
 * client reads, until xadFreeInfo. Programs that crash or never free leave
 * theirs behind; with the table full, host decoding used to stop for every
 * archive opened later. Now the least recently used record gives way.
 *
 *   xadevict ARCHIVE    (an LhA or Zip archive whose largest entry the
 *                        host decodes)
 *
 * Opens the archive 80 times without freeing, then unpacks the largest
 * entry from the first (evicted: its own client) and the last (the host)
 * copy: both must give the same data, and the host must have done one.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/xadmaster.h>
#include <stdio.h>
#include <string.h>

struct Library *xadMasterBase;
struct XadMasterIFace *IXadMaster;

#define N 80

static uint32 host_taken(void)
{
    struct Library *cx = IExec->OpenLibrary("celxad.library", 1);
    struct Interface *ICx = cx ? IExec->GetInterface(cx, "main", 1, NULL) : NULL;
    uint32 sum = 0;
    if (ICx) {
        uint32 st[3 * 16];
        typedef uint32 APICALL (*StatsFn)(struct Interface *, uint32 *, uint32);
        StatsFn stats = ((StatsFn *)((uint8 *)ICx + sizeof(struct Interface)))[1];
        uint32 n = stats(ICx, st, 3 * 16);
        for (uint32 i = 0; i < n; i++) {
            if (st[3 * i] != 0x4c495354) {
                sum += st[3 * i + 1];
            }
        }
        IExec->DropInterface(ICx);
    }
    IExec->CloseLibrary(cx);
    return sum;
}

/* the largest entry's data (AllocVec) and size */
static uint8 *unpack(struct xadArchiveInfo *ai, uint32 *size)
{
    struct xadFileInfo *best = NULL;
    for (struct xadFileInfo *fi = ai->xai_FileInfo; fi; fi = fi->xfi_Next) {
        if (!(fi->xfi_Flags & XADFIF_DIRECTORY) && (!best || fi->xfi_Size > best->xfi_Size)) {
            best = fi;
        }
    }
    if (!best || !best->xfi_Size) {
        return NULL;
    }
    uint8 *buf = IExec->AllocVecTags(best->xfi_Size, TAG_DONE);
    if (buf && IXadMaster->xadFileUnArc(ai, XAD_OUTMEMORY, buf, XAD_OUTSIZE, best->xfi_Size, XAD_ENTRYNUMBER,
                                        best->xfi_EntryNumber, TAG_DONE)) {
        IExec->FreeVec(buf);
        return NULL;
    }
    *size = best->xfi_Size;
    return buf;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: xadevict ARCHIVE\n");
        return 20;
    }
    xadMasterBase = IExec->OpenLibrary("xadmaster.library", 12);
    IXadMaster = xadMasterBase ? (struct XadMasterIFace *)IExec->GetInterface(xadMasterBase, "main", 1, NULL) : NULL;
    if (!IXadMaster) {
        printf("XADEVICT FAIL no xadmaster.library\n");
        return 20;
    }
    struct xadArchiveInfo *ai[N] = { 0 };
    int rc = RETURN_OK;
    for (int i = 0; i < N; i++) {
        ai[i] = IXadMaster->xadAllocObjectA(XADOBJ_ARCHIVEINFO, NULL);
        if (!ai[i] || IXadMaster->xadGetInfo(ai[i], XAD_INFILENAME, argv[1], TAG_DONE)) {
            printf("XADEVICT FAIL xadGetInfo %d\n", i);
            rc = RETURN_FAIL;
            break;
        }
    }
    if (rc == RETURN_OK) {
        uint32 t0 = host_taken(), s1 = 0, s2 = 0;
        uint8 *first = unpack(ai[0], &s1);
        uint32 t1 = host_taken();
        uint8 *last = unpack(ai[N - 1], &s2);
        uint32 t2 = host_taken();
        BOOL same = first && last && s1 == s2 && !memcmp(first, last, s1);
        printf("XADEVICT %s same data %d (%lu bytes); host decoded first %lu, last %lu\n",
               same && t2 > t1 ? "ok" : "FAIL", same, (unsigned long)s1, (unsigned long)(t1 - t0),
               (unsigned long)(t2 - t1));
        if (!same || t2 == t1) {
            rc = RETURN_FAIL;
        }
        IExec->FreeVec(first);
        IExec->FreeVec(last);
    }
    for (int i = 0; i < N; i++) {
        if (ai[i]) {
            IXadMaster->xadFreeInfo(ai[i]);
            IXadMaster->xadFreeObjectA(ai[i], NULL);
        }
    }
    IExec->DropInterface((struct Interface *)IXadMaster);
    IExec->CloseLibrary(xadMasterBase);
    return rc;
}
