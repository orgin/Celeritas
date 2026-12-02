/*
 * dtattrs: prints what a picture datatype object carries besides its pixels:
 * its class (name, instance size, superclass), the BitMapHeader, mode,
 * colours, alpha, names and sizes, for comparing two implementations.
 *
 *   dtattrs FILE [MEM]      MEM: load the file from memory (DTST_MEMORY)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/datatypes.h>
#include <proto/intuition.h>
#include <datatypes/pictureclass.h>
#include <intuition/classes.h>

static void str(const char *what, Object *o, uint32 tag)
{
    STRPTR s = NULL;
    if (IDataTypes->GetDTAttrs(o, tag, &s, TAG_DONE) == 1) {
        printf("%-18s %s\n", what, s ? (const char *)s : "(null)");
    } else {
        printf("%-18s -\n", what);
    }
}

static void num(const char *what, Object *o, uint32 tag)
{
    uint32 v = 0xdeadbeef;
    if (IDataTypes->GetDTAttrs(o, tag, &v, TAG_DONE) == 1) {
        printf("%-18s %lu (0x%lx)\n", what, v, v);
    } else {
        printf("%-18s -\n", what);
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: dtattrs FILE [MEM]\n");
        return 10;
    }
    Object *o;
    uint8 *mem = NULL;
    if (argc > 2) {
        BPTR f = IDOS->Open(argv[1], MODE_OLDFILE);
        int64 len = f ? IDOS->GetFileSize(f) : 0;
        mem = len > 0 ? IExec->AllocVecTags(len, AVT_Type, MEMF_SHARED, TAG_DONE) : NULL;
        if (mem) {
            IDOS->Read(f, mem, len);
        }
        if (f) {
            IDOS->Close(f);
        }
        o = IDataTypes->NewDTObject(NULL, DTA_SourceType, DTST_MEMORY, DTA_SourceAddress, mem, DTA_SourceSize,
                                    (uint32)len, DTA_GroupID, GID_PICTURE, PDTA_DestMode, PMODE_V43, PDTA_Remap,
                                    FALSE, TAG_DONE);
    } else {
        o = IDataTypes->NewDTObject((APTR)argv[1], DTA_GroupID, GID_PICTURE, PDTA_DestMode, PMODE_V43, PDTA_Remap,
                                    FALSE, TAG_DONE);
    }
    if (!o) {
        printf("cannot load: error %ld\n", IDOS->IoErr());
        IExec->FreeVec(mem);
        return 10;
    }
    struct IClass *cl = OCLASS(o);
    printf("%-18s %s inst %lu super %s\n", "class", cl->cl_ID ? (const char *)cl->cl_ID : "(private)",
           (uint32)cl->cl_InstSize,
           cl->cl_Super && cl->cl_Super->cl_ID ? (const char *)cl->cl_Super->cl_ID : "-");
    struct BitMapHeader *b = NULL;
    IDataTypes->GetDTAttrs(o, PDTA_BitMapHeader, &b, TAG_DONE);
    if (b) {
        printf("%-18s w %u h %u left %d top %d depth %u masking %u compression %u pad %u transparent %u "
               "aspect %u:%u page %dx%d\n",
               "bmh", b->bmh_Width, b->bmh_Height, b->bmh_Left, b->bmh_Top, b->bmh_Depth, b->bmh_Masking,
               b->bmh_Compression, b->bmh_Pad, b->bmh_Transparent, b->bmh_XAspect, b->bmh_YAspect,
               b->bmh_PageWidth, b->bmh_PageHeight);
    }
    num("ModeID", o, PDTA_ModeID);
    num("NumColors", o, PDTA_NumColors);
    num("NumAlloc", o, PDTA_NumAlloc);
    num("SourceMode", o, PDTA_SourceMode);
    num("DestMode", o, PDTA_DestMode);
    num("Remap", o, PDTA_Remap);
    num("AlphaChannel", o, PDTA_AlphaChannel);
    num("MaskPlane", o, PDTA_MaskPlane);
    num("NumPictures", o, PDTA_GetNumPictures);
    num("SourceType", o, DTA_SourceType);
    num("NominalHoriz", o, DTA_NominalHoriz);
    num("NominalVert", o, DTA_NominalVert);
    num("TotalHoriz", o, DTA_TotalHoriz);
    num("TotalVert", o, DTA_TotalVert);
    num("ErrorNumber", o, DTA_ErrorNumber);
    str("ObjName", o, DTA_ObjName);
    str("ObjAuthor", o, DTA_ObjAuthor);
    str("ObjAnnotation", o, DTA_ObjAnnotation);
    str("ObjCopyright", o, DTA_ObjCopyright);
    str("ObjVersion", o, DTA_ObjVersion);
    str("Name", o, DTA_Name);
    struct DataType *dt = NULL;
    if (IDataTypes->GetDTAttrs(o, DTA_DataType, &dt, TAG_DONE) == 1 && dt) {
        printf("%-18s %s (%s)\n", "DataType", dt->dtn_Header->dth_Name, dt->dtn_Header->dth_BaseName);
    }
    uint32 ncol = 0;
    struct ColorRegister *cr = NULL;
    IDataTypes->GetDTAttrs(o, PDTA_NumColors, &ncol, PDTA_ColorRegisters, &cr, TAG_DONE);
    if (cr && ncol) {
        uint32 sum = 0;
        for (uint32 i = 0; i < ncol && i < 256; i++) {
            sum = sum * 31 + (cr[i].red << 16 | cr[i].green << 8 | cr[i].blue);
        }
        printf("%-18s %lu, first %02x%02x%02x, sum %08lx\n", "ColorRegisters", ncol, cr[0].red, cr[0].green,
               cr[0].blue, sum);
    }
    IDataTypes->DisposeDTObject(o);
    IExec->FreeVec(mem);
    return 0;
}
