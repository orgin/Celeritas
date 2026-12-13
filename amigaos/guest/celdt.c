/*
 * celdt.library: host datatypes. JPEG and PNG pictures loaded through
 * AmigaOS 4's jpeg.datatype and png.datatype are decoded by the host
 * (celeritas-accel version 6, CA_REG_IMAGE), with exactly the pixels and
 * attributes the datatypes themselves produce.
 *
 * Install() (called by CelProbe) opens the two datatypes from
 * SYS:Classes/DataTypes, keeps them open, and puts a dispatcher in front of
 * each class's own. A new object (OM_NEW) from a file or from memory is
 * read (through a copy of the lock datatypes.library passes) and handed to
 * the host; when the host takes the picture, the object
 * is made by the class's superclass (picture.datatype) and filled the way
 * the datatype fills it. When the host refuses (a kind of picture it does
 * not decode exactly as the datatype, damaged data, any other source), the
 * datatype's own dispatcher does everything as before. Every other method
 * goes to the datatype's dispatcher; the classes have no instance data.
 *
 * 1.1: z.library's one-shot Uncompress() and Uncompress2() (icon.library
 * inflates every PNG icon with them) go to the host too (device version 7,
 * CA_REG_ZLIB), from CELDT_ZMIN bytes of input: inflating is exact, and a
 * stream the host does not finish with Z_OK (damaged, too little room)
 * goes to z.library's own function, which then gives its own result.
 *
 * Without the device (or without its image decoding) the library does not
 * start and nothing changes.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <exec/exec.h>
#include <exec/interfaces.h>
#include <exec/resident.h>
#include <exec/exectags.h>
#include <dos/dos.h>
#include <expansion/pci.h>
#include <intuition/classes.h>
#include <intuition/classusr.h>
#include <datatypes/datatypes.h>
#include <datatypes/datatypesclass.h>
#include <datatypes/pictureclass.h>
#include <utility/tagitem.h>
#include <interfaces/exec.h>
#include <interfaces/expansion.h>
#include <interfaces/dos.h>
#include <interfaces/intuition.h>
#include <interfaces/utility.h>
#include <interfaces/datatypes.h>
#include <interfaces/dtclass.h>
#include <interfaces/z.h>
#include <stddef.h>
#include "celeritas_accel.h"

#define LIBNAME "celdt.library"
#define VERSION 1
#define REVISION 3
#define VSTRING "celdt.library 1.3 (13.12.2026) Celeritas"
static const char __attribute__((used)) verstag[] = "$VER: " VSTRING;

struct ExecIFace *IExec;
static struct DOSIFace *IDOS;
static struct IntuitionIFace *IIntuition;
static struct UtilityIFace *IUtility;
static struct DataTypesIFace *IDataTypes;
static volatile uint32 *regs;

typedef uint32 (*DispatchFn)(struct IClass *, Object *, Msg);
struct Patched {
    const char *name;
    struct IClass *cl;
    DispatchFn orig;
    uint32 taken, refused;
};
static struct Patched patched[] = { { "jpeg.datatype" }, { "png.datatype" } };
#define NPATCHED (sizeof patched / sizeof patched[0])

static BOOL host_image(uint32 op, const uint8 *src, uint32 len, uint8 *dst, uint32 dstlen, uint8 *pal,
                       uint32 *m)
{
    for (int i = 0; i < CA_IM_WORDS; i++) {
        m[i] = 0;
    }
    m[CA_IM_OP] = op;
    m[CA_IM_STATUS] = CA_REFUSED;
    m[CA_IM_SRC] = (uint32)src;
    m[CA_IM_SRCLEN] = len;
    m[CA_IM_DST] = (uint32)dst;
    m[CA_IM_DSTLEN] = dstlen;
    m[CA_IM_PAL] = (uint32)pal;
    __asm__ volatile("sync" ::: "memory");
    regs[CA_REG_IMAGE / 4] = (uint32)m;
    __asm__ volatile("sync" ::: "memory");
    return m[CA_IM_STATUS] == CA_DONE;
}

/* the whole source of a new object: from memory (as it is) or from the
   file (read through a duplicate of its lock) */
static uint8 *source(struct TagItem *tags, uint32 *len, BOOL *copied, STRPTR *name)
{
    uint32 type = IUtility->GetTagData(DTA_SourceType, DTST_FILE, tags);
    *copied = FALSE;
    *name = NULL;
    if (type == DTST_MEMORY) {
        uint8 *a = (uint8 *)IUtility->GetTagData(DTA_SourceAddress, 0, tags);
        *len = IUtility->GetTagData(DTA_SourceSize, 0, tags);
        return a && *len >= 8 && *len <= CA_IM_MAXSRC ? a : NULL;
    }
    if (type != DTST_FILE) {
        return NULL;
    }
    *name = (STRPTR)IUtility->GetTagData(DTA_Name, 0, tags);
    /* datatypes.library passes a lock on the file: read through a copy of it */
    BPTR lock = (BPTR)IUtility->GetTagData(DTA_Handle, 0, tags);
    BPTR fh = 0;
    if (lock) {
        BPTR dup = IDOS->DupLock(lock);
        fh = dup ? IDOS->OpenFromLock(dup) : 0;
        if (dup && !fh) {
            IDOS->UnLock(dup);
        }
    } else if (*name) {
        fh = IDOS->Open(*name, MODE_OLDFILE);
    }
    if (!fh) {
        return NULL;
    }
    int64 size = IDOS->GetFileSize(fh);
    uint8 *buf = NULL;
    if (size >= 8 && size <= CA_IM_MAXSRC &&
        (buf = IExec->AllocVecTags((uint32)size, AVT_Type, MEMF_PRIVATE, TAG_DONE)) != NULL &&
        IDOS->Read(fh, buf, (uint32)size) != (int32)size) {
        IExec->FreeVec(buf);
        buf = NULL;
    }
    IDOS->Close(fh);
    *len = (uint32)size;
    *copied = buf != NULL;
    return buf;
}

static const uint32 pbpafmt[] = { [CA_IK_RGB] = PBPAFMT_RGB, [CA_IK_ARGB] = PBPAFMT_ARGB,
                                  [CA_IK_LUT8] = PBPAFMT_LUT8, [CA_IK_GREY8] = PBPAFMT_GREY8 };

/* OM_NEW done with the host's pixels: TRUE and *res, or FALSE (the
   datatype's own dispatcher makes the object) */
static BOOL new_object(struct IClass *cl, Object *o, struct opSet *ops, uint32 *res)
{
    uint32 len;
    BOOL copied;
    STRPTR name;
    uint8 *src = source(ops->ops_AttrList, &len, &copied, &name);
    if (!src) {
        return FALSE;
    }
    uint32 m[CA_IM_WORDS] __attribute__((aligned(64)));
    uint8 pal[768];
    uint8 *px = NULL;
    BOOL ok = host_image(CA_IMOP_PROBE, src, len, NULL, 0, pal, m);
#ifdef CELDT_DEBUG
    IExec->DebugPrintF("[celdt] source %lu bytes (%s), probe %s %lux%lu kind %lu\n", len, copied ? "file" : "memory",
                       ok ? "ok" : "refused", m[CA_IM_W], m[CA_IM_H], m[CA_IM_KIND]);
#endif
    uint32 w = m[CA_IM_W], h = m[CA_IM_H], kind = m[CA_IM_KIND];
    uint32 bpp = kind == CA_IK_RGB ? 3 : kind == CA_IK_ARGB ? 4 : 1;
    if (ok && kind < sizeof pbpafmt / sizeof pbpafmt[0]) {
        px = IExec->AllocVecTags(w * h * bpp, AVT_Type, MEMF_PRIVATE, TAG_DONE);
        ok = px && host_image(CA_IMOP_DECODE, src, len, px, w * h * bpp, pal, m);
    } else {
        ok = FALSE;
    }
    if (copied) {
        IExec->FreeVec(src);
    }
    Object *obj = ok ? (Object *)IIntuition->IDoSuperMethodA(cl, o, (Msg)ops) : NULL;
    if (!obj) {
        IExec->FreeVec(px);
        return FALSE;
    }
    struct BitMapHeader *bmh = NULL;
    IDataTypes->GetDTAttrs(obj, PDTA_BitMapHeader, &bmh, TAG_DONE);
    if (bmh) {
        bmh->bmh_Left = 0;
        bmh->bmh_Top = 0;
        bmh->bmh_Width = w;
        bmh->bmh_Height = h;
        bmh->bmh_Depth = m[CA_IM_DEPTH];
        bmh->bmh_Masking = m[CA_IM_MASKING];
        bmh->bmh_Transparent = m[CA_IM_TRANS];
        bmh->bmh_PageWidth = w;
        bmh->bmh_PageHeight = h;
    }
    IDataTypes->SetDTAttrs(obj, NULL, NULL, DTA_ObjName, name, DTA_NominalHoriz, w, DTA_NominalVert, h,
                           PDTA_SourceMode, PMODE_V43, kind == CA_IK_ARGB ? PDTA_AlphaChannel : TAG_IGNORE, TRUE,
                           TAG_DONE);
    if (!IIntuition->IDoMethod(obj, PDTM_WRITEPIXELARRAY, px, pbpafmt[kind], w * bpp, 0, 0, w, h)) {
        /* no room for the pixels (a big picture): no object with empty
           pixels; the datatype's own code tries (and fails as it would) */
        IIntuition->IDoMethod(obj, OM_DISPOSE);
        IExec->FreeVec(px);
        return FALSE;
    }
    /* the palette after the pixels: writing LUT8 pixels sets 256 colours */
    if (kind == CA_IK_LUT8) {
        uint32 n = m[CA_IM_NCOLORS];
        struct ColorRegister *cr = NULL;
        uint32 *cregs = NULL;
        IDataTypes->SetDTAttrs(obj, NULL, NULL, PDTA_NumColors, n, TAG_DONE);
        IDataTypes->GetDTAttrs(obj, PDTA_ColorRegisters, &cr, PDTA_CRegs, &cregs, TAG_DONE);
        for (uint32 i = 0; cr && cregs && i < n; i++) {
            cr[i].red = pal[3 * i];
            cr[i].green = pal[3 * i + 1];
            cr[i].blue = pal[3 * i + 2];
            cregs[3 * i] = pal[3 * i] * 0x01010101u;
            cregs[3 * i + 1] = pal[3 * i + 1] * 0x01010101u;
            cregs[3 * i + 2] = pal[3 * i + 2] * 0x01010101u;
        }
    }
    IExec->FreeVec(px);
    *res = (uint32)obj;
    return TRUE;
}

static uint32 dispatch(struct IClass *cl, Object *o, Msg msg)
{
    struct Patched *p = NULL;
    for (uint32 i = 0; i < NPATCHED; i++) {
        if (patched[i].cl == cl) {
            p = &patched[i];
        }
    }
    if (!p) {
        return 0; /* cannot happen: only our classes come here */
    }
    if (msg->MethodID == OM_NEW) {
        uint32 res;
#ifdef CELDT_DEBUG
        struct TagItem *t, *tl = ((struct opSet *)msg)->ops_AttrList;
        IExec->DebugPrintF("[celdt] OM_NEW %s:", p->name);
        while ((t = IUtility->NextTagItem(&tl))) {
            IExec->DebugPrintF(" %08lx=%08lx", t->ti_Tag, t->ti_Data);
        }
        IExec->DebugPrintF("\n");
#endif
        if (new_object(cl, o, (struct opSet *)msg, &res)) {
            p->taken++;
            return res;
        }
        p->refused++;
    }
    return p->orig(cl, o, msg);
}

static BOOL install_one(struct Patched *p)
{
    char path[64];
    IUtility->Strlcpy(path, "SYS:Classes/DataTypes/", sizeof path);
    IUtility->Strlcat(path, p->name, sizeof path);
    struct Library *lib = IExec->OpenLibrary(path, 0);
    struct DTClassIFace *I = lib ? (struct DTClassIFace *)IExec->GetInterface(lib, "main", 1, NULL) : NULL;
    struct IClass *cl = I ? I->ObtainEngine() : NULL;
    if (I) {
        IExec->DropInterface((struct Interface *)I);
    }
    /* only a native dispatcher; the library stays open, so the class stays */
    if (!cl || !IExec->IsNative((CONST_APTR)cl->cl_Dispatcher.h_Entry)) {
        if (lib) {
            IExec->CloseLibrary(lib);
        }
        IExec->DebugPrintF("[celdt] %s: not taken over\n", p->name);
        return FALSE;
    }
    IExec->Forbid();
    p->orig = (DispatchFn)cl->cl_Dispatcher.h_Entry;
    p->cl = cl;
    cl->cl_Dispatcher.h_Entry = (HOOKFUNC)dispatch;
    IExec->Permit();
    IExec->DebugPrintF("[celdt] %s %ld.%ld: pictures decoded by the host\n", p->name, (int32)lib->lib_Version,
                       (int32)lib->lib_Revision);
    return TRUE;
}

/* ---- z.library ---- */

/* below this much input the guest's own inflate is about as fast */
#define CELDT_ZMIN 256

typedef int32 APICALL (*UncompressFn)(struct ZIFace *, APTR, uint32 *, CONST_APTR, uint32);
typedef int32 APICALL (*Uncompress2Fn)(struct ZIFace *, APTR, uint32 *, CONST_APTR, uint32 *);
static UncompressFn oUncompress;
static Uncompress2Fn oUncompress2;

/* TRUE: done by the host (Z_OK), *dl and *sl set */
static BOOL host_inflate(APTR dst, uint32 *dl, CONST_APTR src, uint32 *sl)
{
    uint32 m[CA_Z_WORDS] __attribute__((aligned(32)));
    if (*sl < CELDT_ZMIN || *sl > CA_Z_MAXLEN || *dl == 0 || *dl > CA_Z_MAXLEN) {
        return FALSE;
    }
    m[CA_Z_STATUS] = CA_REFUSED;
    m[CA_Z_DST] = (uint32)dst;
    m[CA_Z_DSTLEN] = *dl;
    m[CA_Z_SRC] = (uint32)src;
    m[CA_Z_SRCLEN] = *sl;
    __asm__ volatile("sync" ::: "memory");
    regs[CA_REG_ZLIB / 4] = (uint32)m;
    __asm__ volatile("sync" ::: "memory");
    if (m[CA_Z_STATUS] != CA_DONE) {
        return FALSE;
    }
    *dl = m[CA_Z_DSTLEN];
    *sl = m[CA_Z_SRCLEN];
    return TRUE;
}

static int32 APICALL nUncompress(struct ZIFace *Self, APTR dst, uint32 *dl, CONST_APTR src, uint32 sl)
{
    uint32 d = *dl, s = sl;
    if (host_inflate(dst, &d, src, &s)) {
        *dl = d;
        return 0; /* Z_OK */
    }
    return oUncompress(Self, dst, dl, src, sl);
}

static int32 APICALL nUncompress2(struct ZIFace *Self, APTR dst, uint32 *dl, CONST_APTR src, uint32 *sl)
{
    uint32 d = *dl, s = *sl;
    if (host_inflate(dst, &d, src, &s)) {
        *dl = d;
        *sl = s;
        return 0; /* Z_OK */
    }
    return oUncompress2(Self, dst, dl, src, sl);
}

/* z.library 53 or newer, kept open; TRUE when its functions were taken over */
static BOOL install_zlib(void)
{
    if (regs[CA_REG_VERSION / 4] < 7 || !(regs[CA_REG_CAPS / 4] & CA_CAP_ZLIB)) {
        return FALSE;
    }
    struct Library *zb = IExec->OpenLibrary("z.library", 53);
    struct ZIFace *IZ = zb ? (struct ZIFace *)IExec->GetInterface(zb, "main", 1, NULL) : NULL;
    if (!IZ) {
        if (zb) {
            IExec->CloseLibrary(zb);
        }
        return FALSE;
    }
    IExec->Forbid();
    oUncompress = (UncompressFn)IExec->SetMethod((struct Interface *)IZ, offsetof(struct ZIFace, Uncompress),
                                                 (APTR)nUncompress);
    oUncompress2 = (Uncompress2Fn)IExec->SetMethod((struct Interface *)IZ, offsetof(struct ZIFace, Uncompress2),
                                                   (APTR)nUncompress2);
    IExec->Permit();
    /* the interface and the library stay: the functions now point here */
    IExec->DebugPrintF("[celdt] z.library %ld.%ld: Uncompress from %lu bytes by the host\n", (int32)zb->lib_Version,
                       (int32)zb->lib_Revision, (uint32)CELDT_ZMIN);
    return TRUE;
}

/* ---- the library ---- */

static int install_state; /* 0 not yet, 1 done, -1 failed */
/* held while installing: a second caller waits for the answer (it was
   told "failed" while the first was still at work) */
static struct SignalSemaphore install_sem;
static uint32 install_n; /* the libraries helped (Install's answer) */

/* opens what the dispatcher needs and takes over the classes, once */
static void do_install(void);

static uint32 APICALL m_Install(struct Interface *Self)
{
    IExec->ObtainSemaphore(&install_sem);
    if (install_state == 0) {
        install_state = -1; /* until done */
        do_install();
    }
    uint32 r = install_state == 1 ? install_n : 0;
    IExec->ReleaseSemaphore(&install_sem);
    return r;
}

static void do_install(void)
{
    struct Library *dos = IExec->OpenLibrary("dos.library", 50);
    struct Library *intui = IExec->OpenLibrary("intuition.library", 50);
    struct Library *util = IExec->OpenLibrary("utility.library", 50);
    struct Library *dt = IExec->OpenLibrary("datatypes.library", 50);
    IDOS = dos ? (struct DOSIFace *)IExec->GetInterface(dos, "main", 1, NULL) : NULL;
    IIntuition = intui ? (struct IntuitionIFace *)IExec->GetInterface(intui, "main", 1, NULL) : NULL;
    IUtility = util ? (struct UtilityIFace *)IExec->GetInterface(util, "main", 1, NULL) : NULL;
    IDataTypes = dt ? (struct DataTypesIFace *)IExec->GetInterface(dt, "main", 1, NULL) : NULL;
    if (!IDOS || !IIntuition || !IUtility || !IDataTypes) {
        return; /* the libraries stay open: they are never released */
    }
    int n = 0;
    for (uint32 i = 0; i < NPATCHED; i++) {
        n += install_one(&patched[i]);
    }
    n += install_zlib();
    install_n = n;
    install_state = n ? 1 : -1;
}

static uint32 APICALL m_Obtain(struct Interface *Self) { return ++Self->Data.RefCount; }
static uint32 APICALL m_Release(struct Interface *Self) { return --Self->Data.RefCount; }

static const APTR main_vectors[] = { (APTR)m_Obtain, (APTR)m_Release, NULL, NULL, (APTR)m_Install, (APTR)-1 };
static const struct TagItem mainTags[] = { { MIT_Name, (Tag) "main" },
                                           { MIT_VectorTable, (Tag)main_vectors },
                                           { MIT_Version, 1 },
                                           { TAG_DONE, 0 } };

static BOOL startDevice(void)
{
    struct Library *ExpansionBase = IExec->OpenLibrary("expansion.library", 50);
    struct PCIIFace *IPCI =
        ExpansionBase ? (struct PCIIFace *)IExec->GetInterface(ExpansionBase, "pci", 1, NULL) : NULL;
    BOOL ok = FALSE;
    if (IPCI) {
        struct PCIDevice *dev =
            IPCI->FindDeviceTags(FDT_VendorID, CA_VENDOR_ID, FDT_DeviceID, CA_DEVICE_ID, TAG_DONE);
        if (dev && dev->Lock(PCI_LOCK_SHARED)) {
            dev->WriteConfigWord(PCI_COMMAND, dev->ReadConfigWord(PCI_COMMAND) | PCI_COMMAND_MEMORY);
            uint32 phys = dev->ReadConfigLong(PCI_BASE_ADDRESS_0) & PCI_BASE_ADDRESS_MEM_MASK;
            struct PCIResourceRange *rr = dev->GetResourceRange(0);
            if (rr) {
                if (rr->Physical == phys) {
                    regs = (volatile uint32 *)rr->BaseAddress;
                }
                dev->FreeResourceRange(rr);
            }
            ok = regs && regs[CA_REG_MAGIC / 4] == CA_MAGIC && regs[CA_REG_VERSION / 4] >= 6 &&
                 (regs[CA_REG_CAPS / 4] & CA_CAP_IMAGE);
            /* the device stays locked (shared) while the system runs */
        } else if (dev) {
            IPCI->FreeDevice(dev);
        }
        IExec->DropInterface((struct Interface *)IPCI);
    }
    if (ExpansionBase) {
        IExec->CloseLibrary(ExpansionBase);
    }
    if (!ok) {
        IExec->DebugPrintF("[celdt] no Celeritas picture decoding (device version 6 with images)\n");
    }
    return ok;
}

static uint32 APICALL lm_Obtain(struct LibraryManagerInterface *Self) { return ++Self->Data.RefCount; }
static uint32 APICALL lm_Release(struct LibraryManagerInterface *Self) { return --Self->Data.RefCount; }

static struct Library *APICALL lm_Open(struct LibraryManagerInterface *Self, uint32 version)
{
    struct Library *lib = Self->Data.LibBase;
    lib->lib_OpenCnt++;
    return lib;
}

static BPTR APICALL lm_Close(struct LibraryManagerInterface *Self)
{
    Self->Data.LibBase->lib_OpenCnt--;
    return 0;
}

/* never unloaded: the datatype classes call into it */
static BPTR APICALL lm_Expunge(struct LibraryManagerInterface *Self) { return 0; }

static const APTR lib_manager_vectors[] = { (APTR)lm_Obtain, (APTR)lm_Release, NULL, NULL, (APTR)lm_Open,
                                            (APTR)lm_Close, (APTR)lm_Expunge, NULL, (APTR)-1 };
static const struct TagItem lib_managerTags[] = { { MIT_Name, (Tag) "__library" },
                                                  { MIT_VectorTable, (Tag)lib_manager_vectors },
                                                  { MIT_Version, 1 },
                                                  { TAG_DONE, 0 } };
static const CONST_APTR libInterfaces[] = { lib_managerTags, mainTags, NULL };

static struct Library *libInit(struct Library *lib, BPTR seglist, struct ExecIFace *iexec)
{
    IExec = iexec;
    IExec->InitSemaphore(&install_sem);
    lib->lib_Node.ln_Type = NT_LIBRARY;
    lib->lib_Node.ln_Name = (STRPTR)LIBNAME;
    lib->lib_Flags = LIBF_SUMUSED | LIBF_CHANGED;
    lib->lib_Version = VERSION;
    lib->lib_Revision = REVISION;
    lib->lib_IdString = (STRPTR)VSTRING;
    return startDevice() ? lib : NULL;
}

static const struct TagItem libCreateTags[] = { { CLT_DataSize, sizeof(struct Library) },
                                                { CLT_InitFunc, (Tag)libInit },
                                                { CLT_Interfaces, (Tag)libInterfaces },
                                                { TAG_DONE, 0 } };

static const struct Resident lib_res __attribute__((used)) = {
    RTC_MATCHWORD, (struct Resident *)&lib_res, (APTR)(&lib_res + 1), RTF_NATIVE | RTF_AUTOINIT, VERSION,
    NT_LIBRARY,    0, (STRPTR)LIBNAME, (STRPTR)VSTRING, (APTR)libCreateTags };

int32 _start(void) { return RETURN_FAIL; }
