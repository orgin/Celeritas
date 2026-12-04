/*
 * xadtime: times xadmaster.library on one archive.
 *
 *   xadtime ARCHIVE info [COUNT]     xadGetInfo + xadFreeInfo, COUNT times
 *   xadtime ARCHIVE mem              every file entry unpacked to memory
 *   xadtime ARCHIVE dir DEST         every file entry unpacked below DEST
 *
 * Prints one line: XADTIME client=NAME VER.REV entries=N files=F bytes=B
 * info=SECONDS unpack=SECONDS err=CODE (first error, entry number).
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/xadmaster.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "eclock.h"

struct Library *xadMasterBase;
struct XadMasterIFace *IXadMaster;

int main(int argc, char **argv)
{
    if (argc < 3) {
        printf("usage: xadtime ARCHIVE info [COUNT] | mem | dir DEST\n");
        return 20;
    }
    xadMasterBase = IExec->OpenLibrary("xadmaster.library", 12);
    IXadMaster = xadMasterBase ? (struct XadMasterIFace *)IExec->GetInterface(xadMasterBase, "main", 1, NULL) : NULL;
    if (!IXadMaster) {
        printf("no xadmaster.library\n");
        return 20;
    }
    const char *arc = argv[1], *mode = argv[2];
    int count = (!strcmp(mode, "info") && argc > 3) ? atoi(argv[3]) : 1;
    struct xadArchiveInfo *ai = IXadMaster->xadAllocObjectA(XADOBJ_ARCHIVEINFO, NULL);
    if (!ai) {
        return 20;
    }
    double t0 = eclock_now();
    int32 err = 0;
    for (int i = 0; i < count; i++) {
        err = IXadMaster->xadGetInfo(ai, XAD_INFILENAME, arc, TAG_DONE);
        if (err || i == count - 1) {
            break;
        }
        IXadMaster->xadFreeInfo(ai);
    }
    double t1 = eclock_now();
    if (err) {
        printf("XADTIME getinfo err=%ld (%s)\n", (long)err, IXadMaster->xadGetErrorText(err));
        return 10;
    }
    uint32 entries = 0, files = 0, firsterr = 0, errentry = 0;
    uint64 bytes = 0;
    uint8 *buf = NULL;
    uint32 bufsize = 0;
    char path[1024];
    for (struct xadFileInfo *fi = ai->xai_FileInfo; fi; fi = fi->xfi_Next) {
        entries++;
        if (fi->xfi_Flags & (XADFIF_DIRECTORY | XADFIF_LINK)) {
            continue;
        }
        files++;
        bytes += fi->xfi_Size;
    }
    double t2 = eclock_now();
    if (strcmp(mode, "info")) {
        for (struct xadFileInfo *fi = ai->xai_FileInfo; fi; fi = fi->xfi_Next) {
            if (fi->xfi_Flags & (XADFIF_DIRECTORY | XADFIF_LINK)) {
                continue;
            }
            int32 e;
            if (!strcmp(mode, "mem")) {
                uint32 need = fi->xfi_Size ? (uint32)fi->xfi_Size : 1;
                if (need > bufsize) {
                    free(buf);
                    buf = malloc(need);
                    bufsize = buf ? need : 0;
                }
                e = buf ? IXadMaster->xadFileUnArc(ai, XAD_OUTMEMORY, buf, XAD_OUTSIZE, (uint32)fi->xfi_Size,
                                                   XAD_ENTRYNUMBER, fi->xfi_EntryNumber, TAG_DONE)
                        : XADERR_NOMEMORY;
            } else {
                strncpy(path, argc > 3 ? argv[3] : "RAM:", sizeof path - 1);
                path[sizeof path - 1] = 0;
                IDOS->AddPart(path, fi->xfi_FileName, sizeof path);
                e = IXadMaster->xadFileUnArc(ai, XAD_OUTFILENAME, path, XAD_MAKEDIRECTORY, TRUE, XAD_OVERWRITE,
                                             TRUE, XAD_ENTRYNUMBER, fi->xfi_EntryNumber, TAG_DONE);
            }
            if (e && !firsterr) {
                firsterr = e;
                errentry = fi->xfi_EntryNumber;
            }
        }
    }
    double t3 = eclock_now();
    printf("XADTIME client=%s %d.%d entries=%lu files=%lu bytes=%llu info=%.3f unpack=%.3f err=%lu@%lu\n",
           ai->xai_Client->xc_ArchiverName, ai->xai_Client->xc_ClientVersion, ai->xai_Client->xc_ClientRevision,
           (unsigned long)entries, (unsigned long)files, (unsigned long long)bytes, (t1 - t0) / count, t3 - t2,
           (unsigned long)firsterr, (unsigned long)errentry);
    IXadMaster->xadFreeInfo(ai);
    IXadMaster->xadFreeObjectA(ai, NULL);
    free(buf);
    eclock_close();
    IExec->DropInterface((struct Interface *)IXadMaster);
    IExec->CloseLibrary(xadMasterBase);
    return firsterr ? 5 : 0;
}
