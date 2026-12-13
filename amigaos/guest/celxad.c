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
 * The 68k LZX 1.7 client's listing (xc_GetInfo) and xc_Free are replaced
 * by native copies, so no 68k code runs for LZX archives unless the host
 * refuses a group (see below).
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
#include <exec/emulation.h>
#include <dos/dos.h>
#include <expansion/pci.h>
#include <utility/tagitem.h>
#include <libraries/xadmaster.h>
#include <interfaces/exec.h>
#include <interfaces/expansion.h>
#include <interfaces/utility.h>
#include <interfaces/xadmaster.h>
#include <stddef.h>
#include "xadlayout.h"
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
#define REVISION 2
#define VSTRING "celxad.library 1.2 (13.12.2026) Celeritas"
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
#define CELXAD_STATS_LZXLIST 0x4c495354 /* 'LIST': a Stats row that is not a client */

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
    uint32 packed;          /* packed bytes */
    uint32 size;            /* the decoded size of the stream (an LZX group: the whole group) */
    uint32 skip;            /* decoded bytes before the entry's data (LZX group members) */
    uint32 writechunk;      /* the client's write size; 0: the host's decoder runs (LZX) */
    BOOL group;             /* the packed data starts at grouppos (the client seeks there itself),
                               and its decoded data serves the group's other members */
    uint32 grouppos;
    BOOL anysize;           /* also below CELXAD_MIN (every member of an LZX group goes one way) */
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
    { 5002, 1, 7, job_lzx },   /* LZX: the 68k client in LIBS:xad/ (it comes before the built-in 1.10) */
};
#define NHANDLED (sizeof handled / sizeof handled[0])

/* ---- the archives read by a handled client from a seekable input ---- */

struct Owned {
    struct xadArchiveInfo *ai;
    struct Handled *h;
    BOOL clientonly;        /* after a refusal in an LZX group: the client keeps state between members */
    uint32 session;         /* a decoded LZX group kept for its other members */
    uint32 sessionpos;      /* its packed data position */
    uint32 busy;            /* unarchive calls running on it */
    uint32 stamp;           /* last use, for eviction */
};
static uint32 owned_clock;

static void xad_simple(uint32 op, uint32 session, uint32 ownerai);

#define NOWNED 64
static struct Owned owned[NOWNED];

static struct Owned *owner(struct xadArchiveInfo *ai)
{
    for (int i = 0; i < NOWNED; i++) {
        if (owned[i].ai == ai) {
            return &owned[i];
        }
    }
    return NULL;
}

/*
 * A full table (programs that crashed or never call xadFreeInfo leave
 * their archives in it) gives up the least recently used archive that is
 * not being unpacked: its host sessions are dropped, and its client does
 * the work from then on (owner() no longer finds it)
 */
static void record(struct xadArchiveInfo *ai, struct Handled *h)
{
    struct xadArchiveInfo *evicted = NULL;
    IExec->Forbid();
    int slot = -1;
    for (int i = 0; i < NOWNED && slot < 0; i++) {
        /* a forgotten record still in use keeps its busy count */
        if ((!owned[i].ai && !owned[i].busy) || owned[i].ai == ai) {
            slot = i;
        }
    }
    for (int i = 0; i < NOWNED && slot < 0; i++) {
        if (!owned[i].busy) {
            slot = i;
        }
    }
    for (int i = slot + 1; slot >= 0 && i < NOWNED; i++) {
        if (owned[slot].ai && owned[slot].ai != ai && !owned[i].busy &&
            (int32)(owned[i].stamp - owned[slot].stamp) < 0) {
            slot = i;
        }
    }
    if (slot >= 0) {
        if (owned[slot].ai != ai) {
            evicted = owned[slot].ai;
        }
        memset(&owned[slot], 0, sizeof owned[slot]);
        owned[slot].ai = ai;
        owned[slot].h = h;
        owned[slot].stamp = ++owned_clock;
    }
    IExec->Permit();
    if (evicted) {
        xad_simple(CA_XDOP_DROP, 0, (uint32)evicted);
    }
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

/* the client's own xc_UnArchive, called as xadmaster.library calls it: native,
   or a 68k client (LIBS:xad/) emulated with A0 = archive info, A6 = library base */
static int32 call_orig(const struct xadClient *c, struct xadArchiveInfo *ai, struct XadMasterIFace *Self)
{
    APTR f = c->xc_UnArchive;
    if (IExec->IsNative(f)) {
        return ((UnArchiveFn)f)(ai, Self);
    }
    return (int32)IExec->EmulateTags(f, ET_RegisterA0, ai, ET_RegisterA6, Self->Data.LibBase, ET_SaveRegs, TRUE,
                                     TAG_DONE);
}

/* a session with the packed bytes from the current input position, decoded:
   its id, or 0 (refused) */
static uint32 host_decode(struct xadArchiveInfo *ai, struct XadMasterIFace *Self, struct Job *j, uint8 *buf)
{
    uint32 m[CA_XD_WORDS] = { 0 };
    m[CA_XD_OP] = CA_XDOP_OPEN;
    m[CA_XD_OWNER] = (uint32)ai;
    m[CA_XD_METHOD] = j->method;
    m[CA_XD_PARAM] = j->param;
    m[CA_XD_SIZELO] = j->size;
    if (xad_req(m) != CA_DONE) {
        return 0;
    }
    uint32 session = m[CA_XD_SESSION], consumed = 0;
    BOOL ok = TRUE;
    while (ok && consumed < j->packed) {
        uint32 n = j->packed - consumed > CHUNK ? CHUNK : j->packed - consumed;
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
    if (!ok || st != CA_DONE) {
        xad_simple(CA_XDOP_CLOSE, session, 0);
        return 0;
    }
    return session;
}

/* ---- the replacement xc_UnArchive ---- */

static int32 unarchive_owned(struct xadArchiveInfo *ai, struct XadMasterIFace *Self, struct Owned *o);

/* the record stays while it is used (record() does not evict a busy one) */
static int32 unarchive(struct xadArchiveInfo *ai, struct XadMasterIFace *Self)
{
    IExec->Forbid();
    struct Owned *o = owner(ai);
    if (o) {
        o->busy++;
        o->stamp = ++owned_clock;
    }
    IExec->Permit();
    if (!o) {
        return XADERR_BADPARAMS; /* cannot happen: only recorded archives get the copy */
    }
    int32 err = unarchive_owned(ai, Self, o);
    IExec->Forbid();
    o->busy--;
    IExec->Permit();
    return err;
}

static int32 unarchive_owned(struct xadArchiveInfo *ai, struct XadMasterIFace *Self, struct Owned *o)
{
    struct xadFileInfo *fi = ai->xai_CurFile;
    struct Job j;
    struct Handled *h = o->h;
    memset(&j, 0, sizeof j);
    if (o->clientonly || !fi || !fi->xfi_Size || !h->job(ai, fi, &j) || !j.size ||
        (!j.anysize && j.packed < CELXAD_MIN)) {
        return call_orig(h->orig, ai, Self);
    }
    uint32 inpos = ai->xai_InPos; /* where the client would start */
    uint8 *buf = IExec->AllocVecTags(CHUNK, AVT_Type, MEMF_PRIVATE, TAG_DONE);
    uint32 session = 0;
    BOOL ok = buf != NULL;
    if (ok && j.group && o->session && o->sessionpos == j.grouppos) {
        session = o->session; /* the group is decoded already */
    } else if (ok) {
        if (o->session) {
            xad_simple(CA_XDOP_CLOSE, o->session, 0);
            o->session = 0;
        }
        if (j.group && j.grouppos != ai->xai_InPos &&
            Self->xadHookAccess(XADAC_INPUTSEEK, (int32)(j.grouppos - ai->xai_InPos), NULL, ai) != 0) {
            ok = FALSE;
        }
        session = ok ? host_decode(ai, Self, &j, buf) : 0;
    }
    ok = ok && session;
    uint32 m[CA_XD_WORDS] = { 0 };
    if (ok) {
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
            if (session == o->session) {
                o->session = 0;
            }
        }
        if (buf) {
            IExec->FreeVec(buf);
        }
        h->refused++;
        if (j.group) {
            o->clientonly = TRUE; /* from now on the client, which keeps its own state in a group */
        }
        if (ai->xai_InPos != inpos &&
            Self->xadHookAccess(XADAC_INPUTSEEK, (int32)(inpos - ai->xai_InPos), NULL, ai) != 0) {
            return XADERR_INPUT; /* only seekable inputs are recorded: does not happen */
        }
        return call_orig(h->orig, ai, Self);
    }
    /* the data, through the library's output, in the client's write sizes */
    int32 err = 0;
    uint32 done = 0;
    while (!err && done < fi->xfi_Size) {
        uint32 n = fi->xfi_Size - done;
        if (j.writechunk) {
            n = n > j.writechunk ? j.writechunk : n;
        } else {
            memset(m, 0, sizeof m);
            m[CA_XD_OP] = CA_XDOP_NEXT;
            m[CA_XD_SESSION] = session;
            m[CA_XD_POSLO] = j.skip + done;
            if (xad_req(m) != CA_DONE) {
                err = XADERR_DECRUNCH; /* cannot happen after a finished decode */
                break;
            }
            n = n > m[CA_XD_LEN] ? m[CA_XD_LEN] : n;
        }
        n = n > CHUNK ? CHUNK : n;
        memset(m, 0, sizeof m);
        m[CA_XD_OP] = CA_XDOP_READ;
        m[CA_XD_SESSION] = session;
        m[CA_XD_BUF] = (uint32)buf;
        m[CA_XD_LEN] = n;
        m[CA_XD_POSLO] = j.skip + done;
        if (xad_req(m) != CA_DONE) {
            err = XADERR_DECRUNCH;
            break;
        }
        err = Self->xadHookAccess(XADAC_WRITE, n, buf, ai);
        done += n;
    }
    if (j.group) {
        o->session = session; /* the group's other members */
        o->sessionpos = j.grouppos;
    } else {
        xad_simple(CA_XDOP_CLOSE, session, 0);
    }
    IExec->FreeVec(buf);
    h->taken++;
    return err;
}

/* ---- per client: where the entry's method, CRC and data are (from the
   clients' traces: their private data and their library calls) ---- */

static uint32 be32(const uint8 *p)
{
    return (uint32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

/* LhA 1.14: private data = method ID (4), CRC-16 (2, big-endian), method
   text (6); packed data at xfi_DataPos (xadmaster seeks there); the client
   writes 10240 bytes at a time */
static BOOL job_lha(struct xadArchiveInfo *ai, struct xadFileInfo *fi, struct Job *j)
{
    const uint8 *p = fi->xfi_PrivateInfo;
    if (!p || (fi->xfi_Flags & (XADFIF_CRYPTED | XADFIF_PARTIALFILE)) || !(fi->xfi_Flags & XADFIF_SEEKDATAPOS)) {
        return FALSE;
    }
    switch (be32(p)) {
    case 0x2D6C6834: j->param = 12; break; /* -lh4- */
    case 0x2D6C6835: j->param = 13; break; /* -lh5- */
    case 0x2D6C6836: j->param = 15; break; /* -lh6- */
    case 0x2D6C6837: j->param = 16; break; /* -lh7- */
    default: return FALSE;
    }
    j->method = CA_XM_LHA;
    j->crckind = 16;
    j->crc = p[4] << 8 | p[5];
    j->packed = fi->xfi_CrunchSize;
    j->size = fi->xfi_Size;
    j->writechunk = 10240;
    return TRUE;
}

/* Zip 1.12: private data = method (2, little-endian), flags (2), the CRC-32
   inverted (4), DOS time (4), local header offset (4); packed data at
   xfi_DataPos; 32768-byte writes */
static BOOL job_zip(struct xadArchiveInfo *ai, struct xadFileInfo *fi, struct Job *j)
{
    const uint8 *p = fi->xfi_PrivateInfo;
    if (!p || (fi->xfi_Flags & (XADFIF_CRYPTED | XADFIF_PARTIALFILE)) || !(fi->xfi_Flags & XADFIF_SEEKDATAPOS) ||
        (p[0] | p[1] << 8) != 8 || (p[2] & 1)) {
        return FALSE;
    }
    j->method = CA_XM_DEFLATE;
    j->crckind = 32;
    j->crc = be32(p + 4); /* the archive's CRC-32 as it is, like CHECK's */
    j->packed = fi->xfi_CrunchSize;
    j->size = fi->xfi_Size;
    j->writechunk = 32768;
    return TRUE;
}

/* GZip 1.12: private data = method (1) .. CRC-32 (4 at 4, big-endian); the
   deflate data at xfi_DataPos, xfi_CrunchSize bytes up to the trailer;
   32768-byte writes. Headers it reads wrongly (a crunch size past the file)
   and multi-member files stay with it. */
static BOOL job_gzip(struct xadArchiveInfo *ai, struct xadFileInfo *fi, struct Job *j)
{
    const uint8 *p = fi->xfi_PrivateInfo;
    if (!p || p[0] != 8 || !(fi->xfi_Flags & XADFIF_SEEKDATAPOS) || fi->xfi_CrunchSize >= ai->xai_InSize ||
        XFI_DATAPOS(fi) + fi->xfi_CrunchSize + 8 != ai->xai_InSize) {
        return FALSE;
    }
    j->method = CA_XM_DEFLATE;
    j->crckind = 32;
    j->crc = be32(p + 4);
    j->packed = fi->xfi_CrunchSize;
    j->size = fi->xfi_Size;
    j->writechunk = 32768;
    return TRUE;
}

/* LZX 1.7 (68k): private data = the CRC-32 inverted (4), pack mode (4), the
   group's packed data position (4), the entry's offset in the decoded group
   (4); xfi_GroupCrSize packed bytes. The client seeks to the group itself,
   keeps the decoded group for the next members and writes where its
   decoder runs end. */
static BOOL job_lzx(struct xadArchiveInfo *ai, struct xadFileInfo *fi, struct Job *j)
{
    const uint8 *p = fi->xfi_PrivateInfo;
    if (!p || be32(p + 4) != 2 || (fi->xfi_Flags & (XADFIF_CRYPTED | XADFIF_PARTIALFILE))) {
        return FALSE;
    }
    uint32 gpos = be32(p + 8), total = 0;
    for (struct xadFileInfo *f = ai->xai_FileInfo; f; f = f->xfi_Next) {
        const uint8 *q = f->xfi_PrivateInfo;
        if (q && be32(q + 4) == 2 && be32(q + 8) == gpos && be32(q + 12) + f->xfi_Size > total) {
            total = be32(q + 12) + f->xfi_Size;
        }
    }
    if (be32(p + 12) + fi->xfi_Size > total || gpos + fi->xfi_GroupCrSize > ai->xai_InSize) {
        return FALSE;
    }
    j->method = CA_XM_LZX;
    j->crckind = 32;
    j->crc = be32(p); /* the archive's CRC-32 as it is */
    j->packed = fi->xfi_GroupCrSize;
    j->size = total;
    j->skip = be32(p + 12);
    j->writechunk = 0;
    j->group = TRUE;
    j->grouppos = gpos;
    j->anysize = TRUE;
    return TRUE;
}

/* ---- the LZX 1.7 client's listing and free, natively ----
 *
 * The 68k LZX 1.7 client (LIBS:xad/LZX, 02.10.2000) is ahead of the
 * library's built-in LZX client, so every LZX archive is listed by 68k code.
 * Its xc_GetInfo and xc_Free are replaced by these PPC copies (the library
 * calls native client functions directly). Install checks the 68k code byte
 * for byte first (it has no relocations); with any other code nothing
 * changes. The copies do exactly what the 68k code does, call for call:
 * the same reads and seeks, objects of the same sizes, the same CRC check,
 * protection and date conversion, private bytes, group fields, errors and
 * the same list. The one case they leave to the 68k code is an entry with
 * an empty name (the 68k code reads the byte before the name buffer
 * there): the list made so far is freed, the input goes back to where it
 * was, and the 68k function runs. */

#define LZX_ID 5002
#define LZX_GETINFO_LEN 0x40e    /* 68k xc_GetInfo .. its rts */
#define LZX_GETINFO_CRC 0x5671c010
#define LZX_FREE_LEN 0x1a
#define LZX_FREE_CRC 0x3bf7b67c

static struct xadClient *lzx_client;
static APTR lzx_getinfo68k, lzx_free68k;
static uint32 lzx_listed, lzx_listed68k;

static uint32 le32(const uint8 *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32)p[3] << 24;
}

static int32 lzx_call68k(APTR f, struct xadArchiveInfo *ai, struct XadMasterIFace *Self)
{
    return (int32)IExec->EmulateTags(f, ET_RegisterA0, ai, ET_RegisterA6, Self->Data.LibBase, ET_SaveRegs, TRUE,
                                     TAG_DONE);
}

static int32 lzx_getinfo(struct xadArchiveInfo *ai, struct XadMasterIFace *Self)
{
    uint8 hdr[31];
    struct xadFileInfo *last = NULL, *group = NULL, *fi;
    uint32 number = 1, groupoffset = 0;
    xadSize start = ai->xai_InPos;
    int32 err = Self->xadHookAccess(XADAC_INPUTSEEK, 10, NULL, ai);
    while (!err && ai->xai_InPos < ai->xai_InSize) {
        if ((err = Self->xadHookAccess(XADAC_READ, 31, hdr, ai)) != 0) {
            break;
        }
        uint32 cl = hdr[14], nl = hdr[30];
        if (nl == 0) {
            /* the 68k code's own case: undo, and let it run */
            for (struct xadFileInfo *f = ai->xai_FileInfo, *n; f; f = n) {
                n = f->xfi_Next;
                Self->xadFreeObjectA(f, NULL);
            }
            ai->xai_FileInfo = NULL;
            if (ai->xai_InPos != start &&
                Self->xadHookAccess(XADAC_INPUTSEEK, (xadSignSize)start - (xadSignSize)ai->xai_InPos, NULL, ai)) {
                return XADERR_INPUT;
            }
            lzx_listed68k++;
            return lzx_call68k(lzx_getinfo68k, ai, Self);
        }
        uint32 hcrc = le32(hdr + 26);
        hdr[26] = hdr[27] = hdr[28] = hdr[29] = 0;
        struct TagItem at[] = { { XAD_OBJNAMESIZE, nl + 1 },
                                { cl ? XAD_OBJCOMMENTSIZE : TAG_IGNORE, cl + 1 },
                                { XAD_OBJPRIVINFOSIZE, 16 },
                                { TAG_DONE, 0 } };
        fi = Self->xadAllocObjectA(XADOBJ_FILEINFO, at);
        if (!fi) {
            err = XADERR_NOMEMORY;
            break;
        }
        /* as in the 68k code, an entry whose name or comment cannot be read is not freed */
        if ((err = Self->xadHookAccess(XADAC_READ, nl, fi->xfi_FileName, ai)) != 0) {
            break;
        }
        if (cl && (err = Self->xadHookAccess(XADAC_READ, cl, fi->xfi_Comment, ai)) != 0) {
            break;
        }
        uint32 packed = le32(hdr + 6);
        if (packed && (err = Self->xadHookAccess(XADAC_INPUTSEEK, packed, NULL, ai)) != 0) {
            Self->xadFreeObjectA(fi, NULL);
            break;
        }
        uint32 crc = Self->xadCalcCRC32(XADCRC32_ID1, ~0u, 31, hdr);
        crc = Self->xadCalcCRC32(XADCRC32_ID1, crc, nl, (uint8 *)fi->xfi_FileName);
        if (cl) {
            crc = Self->xadCalcCRC32(XADCRC32_ID1, crc, cl, (uint8 *)fi->xfi_Comment);
        }
        if (~crc != hcrc) {
            err = XADERR_CHECKSUM;
            Self->xadFreeObjectA(fi, NULL);
            break;
        }
        if (!group) {
            group = fi;
            groupoffset = 0;
        }
        fi->xfi_Size = le32(hdr + 2);
        fi->xfi_EntryNumber = number++;
        if (!packed && !fi->xfi_Size && fi->xfi_FileName[nl - 1] == '/') {
            fi->xfi_FileName[nl - 1] = 0;
            fi->xfi_Flags |= XADFIF_DIRECTORY;
        }
        uint32 a = hdr[0], prot = 0;
        if (!(a & 1)) {
            prot = 8;
        }
        if (!(a & 2)) {
            prot |= 4;
        }
        if (!(a & 4)) {
            prot |= 1;
        }
        if (!(a & 8)) {
            prot |= 2;
        }
        prot |= a & 0x50;
        if (a & 0x80) {
            prot |= 0x20;
        }
        if (a & 0x20) {
            prot |= 0x80;
        }
        fi->xfi_Protection = prot;
        uint32 d = be32(hdr + 18); /* the date is the one big-endian field */
        struct xadDate xd;
        memset(&xd, 0, sizeof xd); /* the 68k code leaves the week day as it finds it; the library sets it */
        xd.xd_Second = d & 63;
        xd.xd_Minute = (d >> 6) & 63;
        xd.xd_Hour = (d >> 12) & 31;
        xd.xd_Year = ((d >> 17) & 63) + 1970;
        xd.xd_Month = ((d >> 23) & 15) + 1;
        xd.xd_Day = d >> 27;
        struct TagItem dt[] = { { XAD_DATEXADDATE, (Tag)&xd }, { XAD_GETDATEXADDATE, (Tag)&fi->xfi_Date }, { TAG_DONE, 0 } };
        Self->xadConvertDatesA(dt);
        uint32 *priv = (uint32 *)fi->xfi_PrivateInfo;
        priv[0] = le32(hdr + 22);
        priv[3] = groupoffset;
        groupoffset += fi->xfi_Size;
        if (hdr[12] & 1) {
            fi->xfi_Flags |= XADFIF_GROUPED;
            if (packed) {
                fi->xfi_Flags |= XADFIF_ENDOFGROUP;
                fi->xfi_GroupCrSize = packed;
            }
        } else {
            fi->xfi_CrunchSize = packed;
        }
        if (packed) {
            priv[2] = ai->xai_InPos - packed;
            priv[1] = hdr[11];
            for (struct xadFileInfo *g = group; g; g = g->xfi_Next) {
                uint32 *q = (uint32 *)g->xfi_PrivateInfo;
                g->xfi_GroupCrSize = packed;
                q[2] = ai->xai_InPos - packed;
                q[1] = hdr[11];
            }
            group = NULL;
        }
        if (!last) {
            ai->xai_FileInfo = fi;
        } else {
            last->xfi_Next = fi;
        }
        last = fi;
    }
    lzx_listed++;
    if (err && ai->xai_FileInfo) {
        ai->xai_Flags |= XADAIF_FILECORRUPT;
        ai->xai_LastError = err;
        err = 0;
    }
    return err;
}

static int32 lzx_free(struct xadArchiveInfo *ai, struct XadMasterIFace *Self)
{
    if (ai->xai_PrivateClient) {
        Self->xadFreeObjectA(ai->xai_PrivateClient, NULL);
        ai->xai_PrivateClient = NULL;
    }
    return 0;
}

/* the 68k client's functions replaced, when they are the checked code */
static void lzx_install(void)
{
    for (struct xadClient *c = IXad->xadGetClientInfo(); c; c = c->xc_Next) {
        if (c->xc_Identifier != LZX_ID || c->xc_ClientVersion != 1 || c->xc_ClientRevision != 7) {
            continue;
        }
        APTR g = c->xc_GetInfo, f = c->xc_Free;
        if (!g || !f || IExec->IsNative(g) || IExec->IsNative(f) ||
            IXad->xadCalcCRC32(XADCRC32_ID1, ~0u, LZX_GETINFO_LEN, g) != LZX_GETINFO_CRC ||
            IXad->xadCalcCRC32(XADCRC32_ID1, ~0u, LZX_FREE_LEN, f) != LZX_FREE_CRC) {
            IExec->DebugPrintF("[celxad] LZX 1.7 client: not the checked code, its listing stays\n");
            return;
        }
        lzx_getinfo68k = g;
        lzx_free68k = f;
        lzx_client = c;
        IExec->Forbid();
        c->xc_GetInfo = (APTR)lzx_getinfo;
        c->xc_Free = (APTR)lzx_free;
        IExec->Permit();
        return;
    }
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
    if (owner(ai)) {
        forget(ai);
        xad_simple(CA_XDOP_DROP, 0, (uint32)ai);
    }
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
    struct Owned *o = owner(ai);
    struct Handled *h = o ? o->h : NULL;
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
/* held while installing: a second caller waits for the answer (it was
   told "failed" while the first was still at work) */
static struct SignalSemaphore install_sem;

static void do_install(void);

static uint32 APICALL m_Install(struct Interface *Self)
{
    IExec->ObtainSemaphore(&install_sem);
    if (install_state == 0) {
        install_state = -1; /* until done */
        do_install();
    }
    uint32 r = install_state == 1;
    IExec->ReleaseSemaphore(&install_sem);
    return r;
}

static void do_install(void)
{
    struct Library *util = IExec->OpenLibrary("utility.library", 50);
    IUtility = util ? (struct UtilityIFace *)IExec->GetInterface(util, "main", 1, NULL) : NULL;
    struct Library *xb = IExec->OpenLibrary("xadmaster.library", XAD_VERSION);
    IXad = xb ? (struct XadMasterIFace *)IExec->GetInterface(xb, "main", 1, NULL) : NULL;
    if (!IUtility || !IXad) {
        return;
    }
    if (xb->lib_Version != XAD_VERSION || xb->lib_Revision != XAD_REVISION) {
        IExec->DebugPrintF("[celxad] xadmaster.library %ld.%ld is not the checked %ld.%ld: not used\n",
                           (int32)xb->lib_Version, (int32)xb->lib_Revision, (int32)XAD_VERSION, (int32)XAD_REVISION);
        return;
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
    lzx_install();
    IExec->DebugPrintF("[celxad] xadmaster.library %ld.%ld: entries of LhA, LZX, Zip and gzip archives decoded by the host%s\n",
                       (int32)xb->lib_Version, (int32)xb->lib_Revision, lzx_client ? ", LZX 1.7 listed natively" : "");
    install_state = 1;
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
    if (lzx_client && k + 3 <= n) {
        out[k++] = CELXAD_STATS_LZXLIST; /* LZX 1.7 listings: native, left to the 68k code */
        out[k++] = lzx_listed;
        out[k++] = lzx_listed68k;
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
