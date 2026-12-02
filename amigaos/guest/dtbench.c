/*
 * dtbench: loads a picture through datatypes as a viewer does (new object,
 * pixels read out as ARGB), times it, and can save the pixels.
 *
 *   dtbench FILE [COUNT] [DUMP]
 *
 * COUNT loads (default 5); prints "DTBENCH name WxH ms-per-load MPixel/s".
 * DUMP: the first load's pixels go to that file: "DTB1", width, height
 * (big-endian 32-bit) and width*height ARGB words, for comparisons.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/datatypes.h>
#include <proto/intuition.h>
#include <datatypes/pictureclass.h>
#include "eclock.h"

static uint8 *load(const char *path, uint32 *w, uint32 *h, BOOL want)
{
    Object *o = IDataTypes->NewDTObject((APTR)path, DTA_GroupID, GID_PICTURE, PDTA_DestMode, PMODE_V43,
                                        PDTA_Remap, FALSE, TAG_DONE);
    if (!o) {
        return NULL;
    }
    struct BitMapHeader *bmh = NULL;
    IDataTypes->GetDTAttrs(o, PDTA_BitMapHeader, &bmh, TAG_DONE);
    uint8 *buf = NULL;
    if (bmh) {
        *w = bmh->bmh_Width;
        *h = bmh->bmh_Height;
        buf = IExec->AllocVecTags(*w * *h * 4 + 4, AVT_Type, MEMF_PRIVATE, AVT_ClearWithValue, 0, TAG_DONE);
        if (buf) {
            struct pdtBlitPixelArray m = { PDTM_READPIXELARRAY, buf, PBPAFMT_ARGB, *w * 4, 0, 0, *w, *h };
            IIntuition->IDoMethodA(o, (Msg)&m);
        }
    }
    IDataTypes->DisposeDTObject(o);
    if (!want && buf) {
        IExec->FreeVec(buf);
        buf = (uint8 *)1;
    }
    return buf;
}

/* the floor: picture.datatype alone storing and handing out w x h pixels */
static void floor_run(uint32 w, uint32 h, int count, uint32 fmt)
{
    uint32 bpp = fmt == PBPAFMT_RGB ? 3 : 4;
    uint8 *src = IExec->AllocVecTags(w * h * bpp, AVT_Type, MEMF_PRIVATE, AVT_ClearWithValue, 0x55, TAG_DONE);
    uint8 *dst = IExec->AllocVecTags(w * h * 4, AVT_Type, MEMF_PRIVATE, TAG_DONE);
    double t0 = eclock_now();
    for (int i = 0; i < count; i++) {
        Object *o = IDataTypes->NewDTObject(NULL, DTA_SourceType, DTST_RAM, DTA_GroupID, GID_PICTURE,
                                            PDTA_DestMode, PMODE_V43, PDTA_Remap, FALSE, TAG_DONE);
        if (!o) {
            printf("DTBENCH floor: no object (%ld)\n", IDOS->IoErr());
            break;
        }
        struct BitMapHeader *bmh = NULL;
        IDataTypes->GetDTAttrs(o, PDTA_BitMapHeader, &bmh, TAG_DONE);
        bmh->bmh_Width = w;
        bmh->bmh_Height = h;
        bmh->bmh_Depth = bpp == 3 ? 24 : 32;
        IDataTypes->SetDTAttrs(o, NULL, NULL, DTA_NominalHoriz, w, DTA_NominalVert, h, PDTA_SourceMode, PMODE_V43,
                               TAG_DONE);
        struct pdtBlitPixelArray wm = { PDTM_WRITEPIXELARRAY, src, fmt, w * bpp, 0, 0, w, h };
        IIntuition->IDoMethodA(o, (Msg)&wm);
        struct pdtBlitPixelArray rm = { PDTM_READPIXELARRAY, dst, PBPAFMT_ARGB, w * 4, 0, 0, w, h };
        IIntuition->IDoMethodA(o, (Msg)&rm);
        IDataTypes->DisposeDTObject(o);
    }
    double t = (eclock_now() - t0) / count;
    printf("DTBENCH floor %s %lux%lu %.2f ms\n", fmt == PBPAFMT_RGB ? "RGB" : "ARGB", w, h, t * 1000);
    IExec->FreeVec(src);
    IExec->FreeVec(dst);
}

int main(int argc, char **argv)
{
    if (argc > 3 && !strcmp(argv[1], "FLOOR")) {
        floor_run(atoi(argv[2]), atoi(argv[3]), 5, PBPAFMT_RGB);
        floor_run(atoi(argv[2]), atoi(argv[3]), 5, PBPAFMT_ARGB);
        eclock_close();
        return 0;
    }
    if (argc < 2) {
        printf("usage: dtbench FILE [COUNT] [DUMP]\n");
        return 10;
    }
    int count = argc > 2 ? atoi(argv[2]) : 5;
    uint32 w = 0, h = 0;
    /* the first load also brings the datatype into memory: not timed */
    uint8 *px = load(argv[1], &w, &h, argc > 3);
    if (!px) {
        printf("DTBENCH %s: cannot load (error %ld)\n", argv[1], IDOS->IoErr());
        return 10;
    }
    if (argc > 3) {
        BPTR f = IDOS->Open(argv[3], MODE_NEWFILE);
        if (f) {
            uint32 hd[3] = { 0x44544231, w, h };
            IDOS->Write(f, hd, sizeof hd);
            IDOS->Write(f, px, w * h * 4);
            IDOS->Close(f);
        }
        IExec->FreeVec(px);
    }
    double t0 = eclock_now();
    for (int i = 0; i < count; i++) {
        load(argv[1], &w, &h, FALSE);
    }
    double t = (eclock_now() - t0) / (count ? count : 1);
    printf("DTBENCH %s %lux%lu %.2f ms %.1f MPixel/s\n", IDOS->FilePart(argv[1]), w, h, t * 1000,
           w * h / t / 1e6);
    eclock_close();
    return 0;
}
