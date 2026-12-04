/*
 * xadtrace: records what an xadmaster.library client does while it reads
 * and unpacks one archive: every call it makes into the library (through
 * the interface), the progress hook calls, and the objects that result.
 * Used to make the host's archive reading produce the same objects.
 *
 *   xadtrace ARCHIVE OUTFILE [nounpack]
 *
 * The library interface is patched only while the archive is worked on,
 * and only calls from this task are recorded.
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
#include <stdarg.h>
#include <stddef.h>
#include "xadlayout.h"

struct Library *xadMasterBase;
struct XadMasterIFace *IXadMaster;

static struct Task *me;
static char *logbuf;
static uint32 loglen, logmax = 32 << 20;
static int depth; /* calls made by the library itself while a client call runs are nested */

static void out(const char *fmt, ...)
{
    if (loglen + 1024 > logmax) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    loglen += vsnprintf(logbuf + loglen, logmax - loglen, fmt, ap);
    va_end(ap);
}

static BOOL mine(void)
{
    return IExec->FindTask(NULL) == me;
}

static void hex(const void *p, uint32 n)
{
    const uint8 *b = p;
    for (uint32 i = 0; i < n; i++) {
        out("%02x", b[i]);
    }
}

static void str(const char *s)
{
    if (!s) {
        out("NULL");
        return;
    }
    out("\"");
    for (; *s; s++) {
        uint8 c = *s;
        if (c < 32 || c == '"' || c == '\\' || c >= 127) {
            out("\\x%02x", c);
        } else {
            out("%c", c);
        }
    }
    out("\"");
}

static const char *tagname(uint32 t)
{
    static const struct { uint32 n; const char *s; } names[] = {
        { 1, "INSIZE" }, { 2, "INFILENAME" }, { 3, "INFILEHANDLE" }, { 4, "INMEMORY" }, { 5, "INHOOK" },
        { 6, "INSPLITTED" }, { 10, "OUTSIZE" }, { 11, "OUTFILENAME" }, { 12, "OUTFILEHANDLE" },
        { 13, "OUTMEMORY" }, { 14, "OUTHOOK" }, { 20, "OBJNAMESIZE" }, { 21, "OBJCOMMENTSIZE" },
        { 22, "OBJPRIVINFOSIZE" }, { 23, "OBJBLOCKENTRIES" }, { 51, "PASSWORD" }, { 52, "ENTRYNUMBER" },
        { 53, "PROGRESSHOOK" }, { 70, "DATEUNIX" }, { 71, "DATEAMIGA" }, { 72, "DATEDATESTAMP" },
        { 73, "DATEXADDATE" }, { 74, "DATECLOCKDATA" }, { 75, "DATECURRENTTIME" }, { 76, "DATEMSDOS" },
        { 77, "DATEMAC" }, { 78, "DATECPM" }, { 79, "DATECPM2" }, { 300, "DATEISO9660" },
        { 80, "GETDATEUNIX" }, { 81, "GETDATEAMIGA" }, { 82, "GETDATEDATESTAMP" }, { 83, "GETDATEXADDATE" },
        { 84, "GETDATECLOCKDATA" }, { 86, "GETDATEMSDOS" }, { 87, "GETDATEMAC" }, { 90, "MAKEGMTDATE" },
        { 91, "MAKELOCALDATE" }, { 104, "USESKIPINFO" }, { 120, "GETCRC16" }, { 121, "GETCRC32" },
        { 130, "CRC16ID" }, { 131, "CRC32ID" }, { 160, "PROTAMIGA" }, { 161, "PROTUNIX" },
        { 162, "PROTMSDOS" }, { 163, "PROTFILEINFO" }, { 170, "GETPROTAMIGA" }, { 171, "GETPROTUNIX" },
        { 172, "GETPROTMSDOS" }, { 173, "GETPROTFILEINFO" }, { 181, "NOEMPTYERROR" }, { 190, "WASERROR" },
        { 200, "ARCHIVEINFO" }, { 201, "ERRORCODE" }, { 202, "EXTENSION" }, { 240, "SETINPOS" },
        { 241, "INSERTDIRSFIRST" }, { 260, "PATHSEPERATOR" }, { 261, "CHARACTERSET" }, { 262, "STRINGSIZE" },
        { 263, "CSTRING" }, { 264, "PSTRING" }, { 265, "XADSTRING" }, { 266, "ADDPATHSEPERATOR" },
        { 280, "NOLEADINGPATH" }, { 281, "NOTRAILINGPATH" }, { 282, "MASKCHARACTERS" }, { 283, "MASKINGCHAR" },
        { 284, "REQUIREDBUFFERSIZE" },
    };
    if (t >= TAG_USER) {
        for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
            if (names[i].n == t - TAG_USER) {
                return names[i].s;
            }
        }
    }
    return NULL;
}

static uint32 tagdata(const struct TagItem *tags, uint32 tag, uint32 def)
{
    return IUtility->GetTagData(tag, def, tags);
}

static void tags(const struct TagItem *tl)
{
    struct TagItem *state = (struct TagItem *)tl, *ti;
    out(" [");
    while ((ti = IUtility->NextTagItem(&state)) != NULL) {
        const char *n = tagname(ti->ti_Tag);
        if (n) {
            out(" %s=", n);
        } else {
            out(" %08lx=", (unsigned long)ti->ti_Tag);
        }
        uint32 t = ti->ti_Tag - TAG_USER;
        if (t == 263) {
            str((const char *)ti->ti_Data);
        } else if (t == 264 && ti->ti_Data) {
            const uint8 *p = (const uint8 *)ti->ti_Data;
            out("p\"");
            hex(p + 1, p[0]);
            out("\"");
        } else if (t == 73 && ti->ti_Data) {
            out("xd:");
            hex((const void *)ti->ti_Data, sizeof(struct xadDate));
        } else {
            out("%08lx", (unsigned long)ti->ti_Data);
        }
    }
    out(" ]");
}

/* objects: the privinfo size each file info was allocated with */
#define MAXOBJ 65536
static struct { APTR p; uint32 type, priv, name, comment; } objs[MAXOBJ];
static uint32 nobjs;

static uint32 objpriv(APTR p)
{
    for (uint32 i = nobjs; i-- > 0;) {
        if (objs[i].p == p) {
            return objs[i].priv;
        }
    }
    return 0;
}

static void dumpfi(const struct xadFileInfo *fi)
{
    out(" fi{num=%lu flags=%08lx name=", (unsigned long)fi->xfi_EntryNumber, (unsigned long)fi->xfi_Flags);
    str(fi->xfi_FileName);
    out(" comment=");
    str(fi->xfi_Comment);
    out(" info=");
    str(fi->xfi_EntryInfo);
    out(" prot=%08lx uid=%lu gid=%lu user=", (unsigned long)fi->xfi_Protection, (unsigned long)fi->xfi_OwnerUID,
        (unsigned long)fi->xfi_OwnerGID);
    str(fi->xfi_UserName);
    out(" group=");
    str(fi->xfi_GroupName);
    out(" size=%lu grcr=%lu crunch=%lu link=", (unsigned long)fi->xfi_Size, (unsigned long)fi->xfi_GroupCrSize,
        (unsigned long)fi->xfi_CrunchSize);
    str(fi->xfi_LinkName);
    out(" date=");
    hex(&fi->xfi_Date, sizeof fi->xfi_Date);
    out(" gen=%u datapos=%lu macfork=%s unix=%04x dos=%02x type=%u special=%s", XFI_GENERATION(fi),
        (unsigned long)XFI_DATAPOS(fi), XFI_MACFORK(fi) ? "yes" : "no", XFI_UNIXPROTECT(fi), XFI_DOSPROTECT(fi),
        XFI_FILETYPE(fi), XFI_SPECIAL(fi) ? "yes" : "no");
    out(" raw=");
    hex(&fi->xfi_Date, 28); /* the fields after the date, as they are in memory */
    uint32 pn = objpriv((APTR)fi);
    if (fi->xfi_PrivateInfo) {
        out(" priv(%lu)=", (unsigned long)pn);
        hex(fi->xfi_PrivateInfo, pn ? pn : 16);
    }
    out("}");
}

/* ---- the wrapped functions ---- */

typedef APTR APICALL (*AllocObjectAFn)(struct XadMasterIFace *, uint32, const struct TagItem *);
typedef void APICALL (*FreeObjectAFn)(struct XadMasterIFace *, APTR, const struct TagItem *);
typedef int32 APICALL (*AddFileEntryAFn)(struct XadMasterIFace *, struct xadFileInfo *, struct xadArchiveInfo *,
                                         const struct TagItem *);
typedef int32 APICALL (*HookAccessFn)(struct XadMasterIFace *, uint32, int32, APTR, struct xadArchiveInfo *);
typedef int32 APICALL (*HookTagAccessAFn)(struct XadMasterIFace *, uint32, int32, APTR, struct xadArchiveInfo *,
                                          const struct TagItem *);
typedef int32 APICALL (*ConvertDatesAFn)(struct XadMasterIFace *, const struct TagItem *);
typedef int32 APICALL (*ConvertProtectionAFn)(struct XadMasterIFace *, const struct TagItem *);
typedef STRPTR APICALL (*ConvertNameAFn)(struct XadMasterIFace *, uint32, const struct TagItem *);
typedef uint16 APICALL (*CalcCRC16Fn)(struct XadMasterIFace *, uint16, uint16, uint32, const uint8 *);
typedef uint32 APICALL (*CalcCRC32Fn)(struct XadMasterIFace *, uint32, uint32, uint32, const uint8 *);
typedef APTR APICALL (*AllocVecFn)(struct XadMasterIFace *, uint32, uint32);
typedef void APICALL (*CopyMemFn)(struct XadMasterIFace *, const void *, APTR, uint32);
typedef STRPTR APICALL (*GetDefaultNameAFn)(struct XadMasterIFace *, const struct TagItem *);
typedef int32 APICALL (*GetFilenameAFn)(struct XadMasterIFace *, uint32, STRPTR, const char *, const char *,
                                        const struct TagItem *);

static AllocObjectAFn oAllocObjectA;
static FreeObjectAFn oFreeObjectA;
static AddFileEntryAFn oAddFileEntryA;
static HookAccessFn oHookAccess;
static HookTagAccessAFn oHookTagAccessA;
static ConvertDatesAFn oConvertDatesA;
static ConvertProtectionAFn oConvertProtectionA;
static ConvertNameAFn oConvertNameA;
static CalcCRC16Fn oCalcCRC16;
static CalcCRC32Fn oCalcCRC32;
static AllocVecFn oAllocVec;
static CopyMemFn oCopyMem;
static GetDefaultNameAFn oGetDefaultNameA;
static GetFilenameAFn oGetFilenameA;

#define IN() BOOL rec = mine() && depth == 0; depth++
#define OUTX() depth--

static APTR APICALL wAllocObjectA(struct XadMasterIFace *Self, uint32 type, const struct TagItem *tl)
{
    IN();
    APTR r = oAllocObjectA(Self, type, tl);
    OUTX();
    if (mine() && r && nobjs < MAXOBJ) {
        objs[nobjs].p = r;
        objs[nobjs].type = type;
        objs[nobjs].priv = tagdata(tl, XAD_OBJPRIVINFOSIZE, 0);
        objs[nobjs].name = tagdata(tl, XAD_OBJNAMESIZE, 0);
        objs[nobjs].comment = tagdata(tl, XAD_OBJCOMMENTSIZE, 0);
        nobjs++;
    }
    if (rec) {
        out("AllocObject type=%lu", (unsigned long)type);
        tags(tl);
        out(" -> %s\n", r ? "ok" : "NULL");
    }
    return r;
}

static void APICALL wFreeObjectA(struct XadMasterIFace *Self, APTR p, const struct TagItem *tl)
{
    IN();
    if (rec) {
        uint32 t = 0;
        for (uint32 i = nobjs; i-- > 0;) {
            if (objs[i].p == p) {
                t = objs[i].type;
                break;
            }
        }
        out("FreeObject type=%lu\n", (unsigned long)t);
    }
    oFreeObjectA(Self, p, tl);
    OUTX();
}

static int32 APICALL wAddFileEntryA(struct XadMasterIFace *Self, struct xadFileInfo *fi, struct xadArchiveInfo *ai,
                                    const struct TagItem *tl)
{
    IN();
    if (rec) {
        out("AddFileEntry inpos=%lu", (unsigned long)ai->xai_InPos);
        dumpfi(fi);
        tags(tl);
    }
    int32 r = oAddFileEntryA(Self, fi, ai, tl);
    OUTX();
    if (rec) {
        out(" -> %ld num=%lu\n", (long)r, (unsigned long)fi->xfi_EntryNumber);
    }
    return r;
}

static const char *acname(uint32 c)
{
    switch (c) {
    case XADAC_READ: return "READ";
    case XADAC_WRITE: return "WRITE";
    case XADAC_COPY: return "COPY";
    case XADAC_INPUTSEEK: return "INPUTSEEK";
    case XADAC_OUTPUTSEEK: return "OUTPUTSEEK";
    }
    return "?";
}

static int32 APICALL wHookAccess(struct XadMasterIFace *Self, uint32 cmd, int32 data, APTR buf,
                                 struct xadArchiveInfo *ai)
{
    IN();
    uint32 inpos = ai->xai_InPos, outpos = ai->xai_OutPos;
    int32 r = oHookAccess(Self, cmd, data, buf, ai);
    OUTX();
    if (rec) {
        out("HookAccess %s %ld inpos=%lu outpos=%lu -> %ld\n", acname(cmd), (long)data, (unsigned long)inpos,
            (unsigned long)outpos, (long)r);
    }
    return r;
}

static int32 APICALL wHookTagAccessA(struct XadMasterIFace *Self, uint32 cmd, int32 data, APTR buf,
                                     struct xadArchiveInfo *ai, const struct TagItem *tl)
{
    IN();
    uint32 inpos = ai->xai_InPos, outpos = ai->xai_OutPos;
    int32 r = oHookTagAccessA(Self, cmd, data, buf, ai, tl);
    OUTX();
    if (rec) {
        out("HookTagAccess %s %ld inpos=%lu outpos=%lu", acname(cmd), (long)data, (unsigned long)inpos,
            (unsigned long)outpos);
        tags(tl);
        out(" -> %ld\n", (long)r);
    }
    return r;
}

static void getouts(const struct TagItem *tl)
{
    struct TagItem *state = (struct TagItem *)tl, *ti;
    while ((ti = IUtility->NextTagItem(&state)) != NULL) {
        uint32 t = ti->ti_Tag - TAG_USER;
        if (!ti->ti_Data || ti->ti_Tag < TAG_USER) {
            continue;
        }
        if (t == 83) {
            out(" xd=");
            hex((const void *)ti->ti_Data, sizeof(struct xadDate));
        } else if (t == 82) {
            out(" ds=");
            hex((const void *)ti->ti_Data, 12);
        } else if ((t >= 80 && t <= 89) || (t >= 170 && t <= 172) || t == 120 || t == 121) {
            out(" %s=%08lx", tagname(ti->ti_Tag), *(uint32 *)ti->ti_Data);
        }
    }
}

static int32 APICALL wConvertDatesA(struct XadMasterIFace *Self, const struct TagItem *tl)
{
    IN();
    int32 r = oConvertDatesA(Self, tl);
    OUTX();
    if (rec) {
        out("ConvertDates");
        tags(tl);
        out(" -> %ld", (long)r);
        getouts(tl);
        out("\n");
    }
    return r;
}

static int32 APICALL wConvertProtectionA(struct XadMasterIFace *Self, const struct TagItem *tl)
{
    IN();
    int32 r = oConvertProtectionA(Self, tl);
    OUTX();
    if (rec) {
        out("ConvertProtection");
        tags(tl);
        out(" -> %ld", (long)r);
        getouts(tl);
        out("\n");
    }
    return r;
}

static STRPTR APICALL wConvertNameA(struct XadMasterIFace *Self, uint32 cs, const struct TagItem *tl)
{
    IN();
    STRPTR r = oConvertNameA(Self, cs, tl);
    OUTX();
    if (rec) {
        out("ConvertName charset=%lu", (unsigned long)cs);
        tags(tl);
        out(" -> ");
        str(r);
        out("\n");
    }
    return r;
}

static uint16 APICALL wCalcCRC16(struct XadMasterIFace *Self, uint16 id, uint16 init, uint32 size, const uint8 *b)
{
    IN();
    uint16 r = oCalcCRC16(Self, id, init, size, b);
    OUTX();
    if (rec) {
        out("CalcCRC16 id=%04x init=%04x size=%lu -> %04x\n", id, init, (unsigned long)size, r);
    }
    return r;
}

static uint32 APICALL wCalcCRC32(struct XadMasterIFace *Self, uint32 id, uint32 init, uint32 size, const uint8 *b)
{
    IN();
    uint32 r = oCalcCRC32(Self, id, init, size, b);
    OUTX();
    if (rec) {
        out("CalcCRC32 id=%08lx init=%08lx size=%lu -> %08lx\n", (unsigned long)id, (unsigned long)init,
            (unsigned long)size, (unsigned long)r);
    }
    return r;
}

static APTR APICALL wAllocVec(struct XadMasterIFace *Self, uint32 size, uint32 flags)
{
    IN();
    APTR r = oAllocVec(Self, size, flags);
    OUTX();
    if (rec) {
        out("AllocVec size=%lu flags=%08lx -> %s\n", (unsigned long)size, (unsigned long)flags, r ? "ok" : "NULL");
    }
    return r;
}

static void APICALL wCopyMem(struct XadMasterIFace *Self, const void *s, APTR d, uint32 size)
{
    IN();
    oCopyMem(Self, s, d, size);
    OUTX();
    if (rec) {
        out("CopyMem size=%lu\n", (unsigned long)size);
    }
}

static STRPTR APICALL wGetDefaultNameA(struct XadMasterIFace *Self, const struct TagItem *tl)
{
    IN();
    STRPTR r = oGetDefaultNameA(Self, tl);
    OUTX();
    if (rec) {
        out("GetDefaultName");
        tags(tl);
        out(" -> ");
        str(r);
        out("\n");
    }
    return r;
}

static int32 APICALL wGetFilenameA(struct XadMasterIFace *Self, uint32 bs, STRPTR b, const char *path,
                                   const char *name, const struct TagItem *tl)
{
    IN();
    int32 r = oGetFilenameA(Self, bs, b, path, name, tl);
    OUTX();
    if (rec) {
        out("GetFilename bufsize=%lu path=", (unsigned long)bs);
        str(path);
        out(" name=");
        str(name);
        tags(tl);
        out(" -> %ld ", (long)r);
        str(r ? NULL : b);
        out("\n");
    }
    return r;
}

#define PATCH(f) o##f = (void *)IExec->SetMethod((struct Interface *)IXadMaster, offsetof(struct XadMasterIFace, xad##f), (APTR)w##f)
#define UNPATCH(f) IExec->SetMethod((struct Interface *)IXadMaster, offsetof(struct XadMasterIFace, xad##f), (APTR)o##f)

static void patch(BOOL on)
{
    IExec->Forbid();
    if (on) {
        PATCH(AllocObjectA);
        PATCH(FreeObjectA);
        PATCH(AddFileEntryA);
        PATCH(HookAccess);
        PATCH(HookTagAccessA);
        PATCH(ConvertDatesA);
        PATCH(ConvertProtectionA);
        PATCH(ConvertNameA);
        PATCH(CalcCRC16);
        PATCH(CalcCRC32);
        PATCH(AllocVec);
        PATCH(CopyMem);
        PATCH(GetDefaultNameA);
        PATCH(GetFilenameA);
    } else {
        UNPATCH(AllocObjectA);
        UNPATCH(FreeObjectA);
        UNPATCH(AddFileEntryA);
        UNPATCH(HookAccess);
        UNPATCH(HookTagAccessA);
        UNPATCH(ConvertDatesA);
        UNPATCH(ConvertProtectionA);
        UNPATCH(ConvertNameA);
        UNPATCH(CalcCRC16);
        UNPATCH(CalcCRC32);
        UNPATCH(AllocVec);
        UNPATCH(CopyMem);
        UNPATCH(GetDefaultNameA);
        UNPATCH(GetFilenameA);
    }
    IExec->CacheClearU();
    IExec->Permit();
}

static uint32 progress(struct Hook *h, APTR obj, struct xadProgressInfo *pi)
{
    out("Progress mode=%lu file=%lu cur=%lu status=%08lx err=%ld\n", (unsigned long)pi->xpi_Mode,
        pi->xpi_FileInfo ? (unsigned long)pi->xpi_FileInfo->xfi_EntryNumber : 0UL,
        (unsigned long)pi->xpi_CurrentSize, (unsigned long)pi->xpi_Status, (long)pi->xpi_Error);
    return XADPIF_OK;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        printf("usage: xadtrace ARCHIVE OUTFILE [nounpack]\n");
        return 20;
    }
    xadMasterBase = IExec->OpenLibrary("xadmaster.library", 12);
    IXadMaster = xadMasterBase ? (struct XadMasterIFace *)IExec->GetInterface(xadMasterBase, "main", 1, NULL) : NULL;
    logbuf = malloc(logmax);
    if (!IXadMaster || !logbuf) {
        printf("no xadmaster.library or memory\n");
        return 20;
    }
    me = IExec->FindTask(NULL);
    struct Hook ph = { .h_Entry = (HOOKFUNC)progress };
    struct xadArchiveInfo *ai = IXadMaster->xadAllocObjectA(XADOBJ_ARCHIVEINFO, NULL);
    patch(TRUE);
    out("== GetInfo %s\n", argv[1]);
    int32 err = IXadMaster->xadGetInfo(ai, XAD_INFILENAME, argv[1], XAD_PROGRESSHOOK, &ph, TAG_DONE);
    out("== GetInfo -> %ld\n", (long)err);
    if (!err) {
        out("== ai client=%s %u.%u id=%lu flags=%08lx inpos=%lu insize=%lu privclient=%s skip=%s\n",
            ai->xai_Client->xc_ArchiverName, ai->xai_Client->xc_ClientVersion, ai->xai_Client->xc_ClientRevision,
            (unsigned long)ai->xai_Client->xc_Identifier, (unsigned long)ai->xai_Flags,
            (unsigned long)ai->xai_InPos, (unsigned long)ai->xai_InSize, ai->xai_PrivateClient ? "yes" : "no",
            ai->xai_SkipInfo ? "yes" : "no");
        for (struct xadFileInfo *fi = ai->xai_FileInfo; fi; fi = fi->xfi_Next) {
            out("entry");
            dumpfi(fi);
            out("\n");
        }
        if (argc < 4 || strcmp(argv[3], "nounpack")) {
            for (struct xadFileInfo *fi = ai->xai_FileInfo; fi; fi = fi->xfi_Next) {
                if (fi->xfi_Flags & (XADFIF_DIRECTORY | XADFIF_LINK)) {
                    continue;
                }
                uint32 n = fi->xfi_Size ? fi->xfi_Size : 1;
                uint8 *buf = malloc(n);
                out("== UnArc %lu\n", (unsigned long)fi->xfi_EntryNumber);
                int32 e = buf ? IXadMaster->xadFileUnArc(ai, XAD_OUTMEMORY, buf, XAD_OUTSIZE, fi->xfi_Size,
                                                         XAD_ENTRYNUMBER, fi->xfi_EntryNumber, XAD_PROGRESSHOOK,
                                                         &ph, TAG_DONE)
                              : XADERR_NOMEMORY;
                depth++; /* not the client's call */
                uint32 crc = buf ? IXadMaster->xadCalcCRC32(XADCRC32_ID1, ~0, fi->xfi_Size, buf) : 0;
                depth--;
                out("== UnArc -> %ld outsize=%lu crc32=%08lx\n", (long)e, (unsigned long)ai->xai_OutSize,
                    (unsigned long)crc);
                free(buf);
            }
        }
        out("== FreeInfo\n");
        IXadMaster->xadFreeInfo(ai);
    }
    patch(FALSE);
    IXadMaster->xadFreeObjectA(ai, NULL);
    BPTR fh = IDOS->Open(argv[2], MODE_NEWFILE);
    if (fh) {
        IDOS->Write(fh, logbuf, loglen);
        IDOS->Close(fh);
    }
    printf("XADTRACE err=%ld log=%lu bytes\n", (long)err, (unsigned long)loglen);
    return 0;
}
