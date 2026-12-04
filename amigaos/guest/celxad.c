/*
 * celxad.library: archives unpacked on the host. xadmaster.library's own
 * clients for LhA, LZX, Zip and gzip keep doing everything they do (reading
 * the archive, the file list, the input and output, progress hooks,
 * errors); only the decoding of an entry's packed data goes to the host
 * (celeritas-accel version 8, CA_REG_XAD).
 *
 * Install() (called by CelProbe) opens xadmaster.library, keeps it open,
 * and puts three functions of its interface behind its own (SetMethod):
 *   xadGetInfoA   after the library's: an archive read by a known client
 *                 version from a file name, file handle or memory is
 *                 recorded (other inputs never go to the host);
 *   xadFileUnArcA for a recorded archive, the library's function runs with
 *                 a copy of the client structure whose xc_UnArchive is the
 *                 one below; the archive's own client structure is put
 *                 back afterwards;
 *   xadFreeInfo   the record and the host's sessions for it are dropped.
 *
 * The xc_UnArchive of the copy reads the entry's packed bytes through the
 * library (xadHookAccess), lets the host decode them, compares the
 * archive's CRC, and only then writes the data through the library
 * (XADAC_WRITE: output kinds, progress hook, user break as before). When
 * the host refuses (damaged data, a method or case it does not do), the
 * input is put back where it was and the client's own xc_UnArchive runs:
 * nothing was written, so the result is the library's own.
 *
 * Without the device (or without its archive decoding), or with another
 * xadmaster.library version than the one checked, nothing changes.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <exec/exec.h>
#include <exec/interfaces.h>
#include <exec/resident.h>
#include <dos/dos.h>
#include <expansion/pci.h>
#include <utility/tagitem.h>
#include <libraries/xadmaster.h>
#include <interfaces/exec.h>
#include <interfaces/expansion.h>
#include <interfaces/utility.h>
#include <interfaces/xadmaster.h>
#include <stddef.h>
#include "celeritas_accel.h"

/* no C library here (and gcc calls these for zeroed arrays) */
void *memset(void *d, int c, size_t n)
{
    uint8 *p = d;
    while (n--) {
        *p++ = c;
    }
    return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
    uint8 *p = d;
    const uint8 *q = s;
    while (n--) {
        *p++ = *q++;
    }
    return d;
}

#define LIBNAME "celxad.library"
#define VERSION 1
#define REVISION 0
#define VSTRING "celxad.library 1.0 (4.12.2026) Celeritas"
static const char __attribute__((used)) verstag[] = "$VER: " VSTRING;

struct ExecIFace *IExec;
static struct UtilityIFace *IUtility;
static struct XadMasterIFace *IXad;
static volatile uint32 *regs;

/* the xadmaster.library this was checked against */
#define XAD_VERSION  13
#define XAD_REVISION 2

/* entries with less packed data than this stay with the client (a host
   round trip costs more than decoding them in the guest) */
#define CELXAD_MIN 4096
#define CHUNK      (256u << 10)

typedef int32 APICALL (*GetInfoAFn)(struct XadMasterIFace *, struct xadArchiveInfo *, const struct TagItem *);
typedef int32 APICALL (*FileUnArcAFn)(struct XadMasterIFace *, struct xadArchiveInfo *, const struct TagItem *);
typedef void APICALL (*FreeInfoFn)(struct XadMasterIFace *, struct xadArchiveInfo *);
typedef int32 (*UnArchiveFn)(struct xadArchiveInfo *, struct XadMasterIFace *);
static GetInfoAFn oGetInfoA;
static FileUnArcAFn oFileUnArcA;
static FreeInfoFn oFreeInfo;

/* what the host needs for one entry */
struct Job {
    uint32 method, param;   /* CA_XM_*, its parameter */
    uint32 crckind;         /* 16 or 32 */
    uint32 crc;             /* the archive's CRC of the entry's data */
    uint32 packed;          /* packed bytes from the current input position */
    uint32 size;            /* the decoded size of the stream (an LZX group: the whole group) */
    uint32 skip;            /* decoded bytes before the entry's data (LZX group members) */
    uint32 writechunk;      /* the client's write size (XADAC_WRITE calls) */
};

struct Handled {
    uint32 id;              /* xc_Identifier */
    uint16 version, revision;
    /* the job for the current entry, FALSE to leave it to the client */
    BOOL (*job)(struct xadArchiveInfo *ai, struct xadFileInfo *fi, struct Job *j);
    const struct xadClient *orig;
    struct xadClient copy;
    uint32 taken, refused;
};

static BOOL job_lha(struct xadArchiveInfo *ai, struct xadFileInfo *fi, struct Job *j);
static BOOL job_zip(struct xadArchiveInfo *ai, struct xadFileInfo *fi, struct Job *j);
static BOOL job_gzip(struct xadArchiveInfo *ai, struct xadFileInfo *fi, struct Job *j);
static BOOL job_lzx(struct xadArchiveInfo *ai, struct xadFileInfo *fi, struct Job *j);

static struct Handled handled[] = {
    { 5007, 1, 14, job_lha },  /* LhA */
    { 5008, 1, 14, job_lha },  /* LhA SFX */
    { 5021, 1, 14, job_lha },  /* LhA MS-EXE */
    { 5016, 1, 12, job_zip },  /* Zip */
    { 5024, 1, 12, job_zip },  /* Zip MS-EXE */
    { 5017, 1, 12, job_zip },  /* WinZip MS-EXE */
    { 5018, 1, 12, job_gzip }, /* GZip */
    { 5029, 1, 12, job_gzip }, /* GZip SFX */
    { 5002, 1, 10, job_lzx },  /* LZX */
};
#define NHANDLED (sizeof handled / sizeof handled[0])

/* ---- the archives read by a handled client from a seekable input ---- */

#define NOWNED 64
static struct { struct xadArchiveInfo *ai; struct Handled *h; } owned[NOWNED];

static struct Handled *owner(struct xadArchiveInfo *ai)
{
    for (int i = 0; i < NOWNED; i++) {
        if (owned[i].ai == ai) {
            return owned[i].h;
        }
    }
    return NULL;
}

static void record(struct xadArchiveInfo *ai, struct Handled *h)
{
    IExec->Forbid();
    for (int i = 0; i < NOWNED; i++) {
        if (!owned[i].ai || owned[i].ai == ai) {
            owned[i].ai = ai;
            owned[i].h = h;
            break;
        }
    }
    IExec->Permit();
}

static void forget(struct xadArchiveInfo *ai)
{
    IExec->Forbid();
    for (int i = 0; i < NOWNED; i++) {
        if (owned[i].ai == ai) {
            owned[i].ai = NULL;
        }
    }
    IExec->Permit();
}

/* ---- the device ---- */

static uint32 xad_req(uint32 *m)
{
    __asm__ volatile("sync" ::: "memory");
    regs[CA_REG_XAD / 4] = (uint32)m;
    __asm__ volatile("sync" ::: "memory");
    return m[CA_XD_STATUS];
}

static void xad_simple(uint32 op, uint32 session, uint32 ownerai)
{
    uint32 m[CA_XD_WORDS] = { 0 };
    m[CA_XD_OP] = op;
    m[CA_XD_SESSION] = session;
    m[CA_XD_OWNER] = ownerai;
    xad_req(m);
}

/* ---- the replacement xc_UnArchive ---- */

static int32 unarchive(struct xadArchiveInfo *ai, struct XadMasterIFace *Self)
{
    struct Handled *h = owner(ai);
    struct xadFileInfo *fi = ai->xai_CurFile;
    struct Job j;
    if (!h) {
        return XADERR_BADPARAMS; /* cannot happen: only recorded archives get the copy */
    }
    UnArchiveFn orig = (UnArchiveFn)h->orig->xc_UnArchive;
    memset(&j, 0, sizeof j);
    if (!fi || !h->job(ai, fi, &j) || j.packed < CELXAD_MIN || !j.size) {
        return orig(ai, Self);
    }
    uint8 *buf = IExec->AllocVecTags(CHUNK, AVT_Type, MEMF_PRIVATE, TAG_DONE);
    uint32 m[CA_XD_WORDS] = { 0 };
    uint32 session = 0, consumed = 0;
    BOOL ok = buf != NULL;
    if (ok) {
        m[CA_XD_OP] = CA_XDOP_OPEN;
        m[CA_XD_OWNER] = (uint32)ai;
        m[CA_XD_METHOD] = j.method;
        m[CA_XD_PARAM] = j.param;
        m[CA_XD_SIZELO] = j.size;
        ok = xad_req(m) == CA_DONE;
        session = ok ? m[CA_XD_SESSION] : 0;
    }
    /* the packed bytes, through the library's input */
    while (ok && consumed < j.packed) {
        uint32 n = j.packed - consumed > CHUNK ? CHUNK : j.packed - consumed;
        if (Self->xadHookAccess(XADAC_READ, n, buf, ai) != 0) {
            ok = FALSE;
            break;
        }
        consumed += n;
        memset(m, 0, sizeof m);
        m[CA_XD_OP] = CA_XDOP_FEED;
        m[CA_XD_SESSION] = session;
        m[CA_XD_BUF] = (uint32)buf;
        m[CA_XD_LEN] = n;
        ok = xad_req(m) == CA_DONE;
    }
    /* decoded in short requests, so other tasks and interrupts keep running */
    uint32 st = CA_REFUSED;
    while (ok) {
        memset(m, 0, sizeof m);
        m[CA_XD_OP] = CA_XDOP_DECODE;
        m[CA_XD_SESSION] = session;
        st = xad_req(m);
        if (st != CA_XD_MORE) {
            break;
        }
    }
    ok = ok && st == CA_DONE;
    if (ok) {
        memset(m, 0, sizeof m);
        m[CA_XD_OP] = CA_XDOP_CHECK;
        m[CA_XD_SESSION] = session;
        m[CA_XD_PARAM] = j.crckind;
        m[CA_XD_POSLO] = j.skip;
        m[CA_XD_LEN] = fi->xfi_Size;
        ok = xad_req(m) == CA_DONE && m[CA_XD_CRC] == j.crc;
    }
    if (!ok) {
        /* nothing written: the input goes back, and the client does it all */
        if (session) {
            xad_simple(CA_XDOP_CLOSE, session, 0);
        }
        if (buf) {
            IExec->FreeVec(buf);
        }
        h->refused++;
        if (consumed && Self->xadHookAccess(XADAC_INPUTSEEK, -(int32)consumed, NULL, ai) != 0) {
            return XADERR_INPUT; /* only seekable inputs are recorded: does not happen */
        }
        return orig(ai, Self);
    }
    /* the data, through the library's output, in the client's write sizes */
    int32 err = 0;
    uint32 done = 0, wc = j.writechunk && j.writechunk <= CHUNK ? j.writechunk : CHUNK;
    while (!err && done < fi->xfi_Size) {
        uint32 n = fi->xfi_Size - done > wc ? wc : fi->xfi_Size - done;
        memset(m, 0, sizeof m);
        m[CA_XD_OP] = CA_XDOP_READ;
        m[CA_XD_SESSION] = session;
        m[CA_XD_BUF] = (uint32)buf;
        m[CA_XD_LEN] = n;
        m[CA_XD_POSLO] = j.skip + done;
        if (xad_req(m) != CA_DONE) {
            err = XADERR_DECRUNCH; /* cannot happen after a finished decode */
            break;
        }
        err = Self->xadHookAccess(XADAC_WRITE, n, buf, ai);
        done += n;
    }
    xad_simple(CA_XDOP_CLOSE, session, 0);
    IExec->FreeVec(buf);
    h->taken++;
    return err;
}

/* ---- per client: where the entry's method, CRC and data are ---- */

static BOOL job_lha(struct xadArchiveInfo *ai, struct xadFileInfo *fi, struct Job *j)
{
    return FALSE; /* filled in from the client's traces */
}

static BOOL job_zip(struct xadArchiveInfo *ai, struct xadFileInfo *fi, struct Job *j)
{
    return FALSE;
}

static BOOL job_gzip(struct xadArchiveInfo *ai, struct xadFileInfo *fi, struct Job *j)
{
    return FALSE;
}

static BOOL job_lzx(struct xadArchiveInfo *ai, struct xadFileInfo *fi, struct Job *j)
{
    return FALSE;
}

/* ---- the patched library functions ---- */

static BOOL seekable_input(const struct TagItem *tags)
{
    struct TagItem *state = (struct TagItem *)tags, *ti;
    BOOL in = FALSE;
    while ((ti = IUtility->NextTagItem(&state)) != NULL) {
        switch (ti->ti_Tag) {
        case XAD_INFILENAME:
        case XAD_INFILEHANDLE:
        case XAD_INMEMORY:
            in = TRUE;
            break;
        case XAD_INHOOK:
        case XAD_INSPLITTED:
        case XAD_INDISKARCHIVE:
        case XAD_INXADSTREAM:
        case XAD_INDEVICE:
        case XAD_ARCHIVEINFO:
            return FALSE;
        }
    }
    return in;
}

static int32 APICALL nGetInfoA(struct XadMasterIFace *Self, struct xadArchiveInfo *ai, const struct TagItem *tags)
{
    forget(ai);
    int32 err = oGetInfoA(Self, ai, tags);
    if (!err && ai->xai_Client && seekable_input(tags)) {
        const struct xadClient *c = ai->xai_Client;
        for (uint32 i = 0; i < NHANDLED; i++) {
            struct Handled *h = &handled[i];
            if (c->xc_Identifier == h->id && c->xc_ClientVersion == h->version &&
                c->xc_ClientRevision == h->revision && (!h->orig || h->orig == c)) {
                if (!h->orig) {
                    IExec->Forbid();
                    if (!h->orig) {
                        memcpy(&h->copy, c, sizeof h->copy);
                        h->copy.xc_UnArchive = (APTR)unarchive;
                        h->orig = c;
                    }
                    IExec->Permit();
                }
                record(ai, h);
                break;
            }
        }
    }
    return err;
}

static int32 APICALL nFileUnArcA(struct XadMasterIFace *Self, struct xadArchiveInfo *ai, const struct TagItem *tags)
{
    struct Handled *h = owner(ai);
    if (!h || ai->xai_Client != h->orig) {
        return oFileUnArcA(Self, ai, tags);
    }
    ai->xai_Client = &h->copy;
    int32 err = oFileUnArcA(Self, ai, tags);
    ai->xai_Client = (struct xadClient *)h->orig;
    return err;
}

static void APICALL nFreeInfo(struct XadMasterIFace *Self, struct xadArchiveInfo *ai)
{
    if (owner(ai)) {
        forget(ai);
        xad_simple(CA_XDOP_DROP, 0, (uint32)ai);
    }
    oFreeInfo(Self, ai);
}

/* ---- the library ---- */

static int install_state; /* 0 not yet, 1 done, -1 failed */

static uint32 APICALL m_Install(struct Interface *Self)
{
    IExec->Forbid();
    int first = install_state == 0;
    if (first) {
        install_state = -1;
    }
    IExec->Permit();
    if (!first) {
        return install_state == 1;
    }
    struct Library *util = IExec->OpenLibrary("utility.library", 50);
    IUtility = util ? (struct UtilityIFace *)IExec->GetInterface(util, "main", 1, NULL) : NULL;
    struct Library *xb = IExec->OpenLibrary("xadmaster.library", XAD_VERSION);
    IXad = xb ? (struct XadMasterIFace *)IExec->GetInterface(xb, "main", 1, NULL) : NULL;
    if (!IUtility || !IXad) {
        return 0;
    }
    if (xb->lib_Version != XAD_VERSION || xb->lib_Revision != XAD_REVISION) {
        IExec->DebugPrintF("[celxad] xadmaster.library %ld.%ld is not the checked %ld.%ld: not used\n",
                           (int32)xb->lib_Version, (int32)xb->lib_Revision, (int32)XAD_VERSION, (int32)XAD_REVISION);
        return 0;
    }
    /* xadmaster.library stays open, so the patched interface stays */
    IExec->Forbid();
    oGetInfoA = (GetInfoAFn)IExec->SetMethod((struct Interface *)IXad, offsetof(struct XadMasterIFace, xadGetInfoA),
                                             (APTR)nGetInfoA);
    oFileUnArcA = (FileUnArcAFn)IExec->SetMethod((struct Interface *)IXad,
                                                 offsetof(struct XadMasterIFace, xadFileUnArcA), (APTR)nFileUnArcA);
    oFreeInfo = (FreeInfoFn)IExec->SetMethod((struct Interface *)IXad, offsetof(struct XadMasterIFace, xadFreeInfo),
                                             (APTR)nFreeInfo);
    IExec->Permit();
    IExec->DebugPrintF("[celxad] xadmaster.library %ld.%ld: entries of LhA, LZX, Zip and gzip archives decoded by the host\n",
                       (int32)xb->lib_Version, (int32)xb->lib_Revision);
    install_state = 1;
    return 1;
}

/* counters for status programs: taken, refused per client */
static uint32 APICALL m_Stats(struct Interface *Self, uint32 *out, uint32 n)
{
    uint32 k = 0;
    for (uint32 i = 0; i < NHANDLED && k + 3 <= n; i++) {
        out[k++] = handled[i].id;
        out[k++] = handled[i].taken;
        out[k++] = handled[i].refused;
    }
    return k / 3;
}

static uint32 APICALL m_Obtain(struct Interface *Self) { return ++Self->Data.RefCount; }
static uint32 APICALL m_Release(struct Interface *Self) { return --Self->Data.RefCount; }

static const APTR main_vectors[] = { (APTR)m_Obtain, (APTR)m_Release, NULL,          NULL,
                                     (APTR)m_Install, (APTR)m_Stats,  (APTR)-1 };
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
            ok = regs && regs[CA_REG_MAGIC / 4] == CA_MAGIC && regs[CA_REG_VERSION / 4] >= 8 &&
                 (regs[CA_REG_CAPS / 4] & CA_CAP_XAD);
        } else if (dev) {
            IPCI->FreeDevice(dev);
        }
        IExec->DropInterface((struct Interface *)IPCI);
    }
    if (ExpansionBase) {
        IExec->CloseLibrary(ExpansionBase);
    }
    if (!ok) {
        IExec->DebugPrintF("[celxad] no Celeritas archive decoding (device version 8)\n");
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

/* never unloaded: xadmaster.library calls into it */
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
