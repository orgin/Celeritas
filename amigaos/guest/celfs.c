/*
 * celfs-handler: an AmigaDOS file system handler whose file system work is
 * done by the host (QEMU device celeritas-fs, PCI 1b36:00d0). The handler
 * answers DOS packets; the host reads (and later writes) the FFS partition
 * of the same disk image the emulated drive uses. Locks, open files and
 * access modes are kept here; the host only deals with block numbers.
 *
 * Two ways to use it:
 *  - as a Kickstart module (MODULE Kickstart/celfs.kmod in the Kicklayout):
 *    when the device is there, its resident becomes the DOS\7 file system
 *    in FileSystem.resource, so the partitions of the device's drive (the
 *    boot partition too) are served by the host. Partitions elsewhere get
 *    the FastFileSystem it replaced: the handler passes them on. Without
 *    the device nothing changes.
 *  - from disk: a DOSDriver with FileSystem = L:celfs-handler.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <exec/exec.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <dos/filehandler.h>
#include <dos/dostags.h>
#include <expansion/pci.h>
#include <exec/resident.h>
#include <resources/filesysres.h>
#include <interfaces/exec.h>
#include <interfaces/dos.h>
#include <interfaces/expansion.h>
#include "celeritas_fs.h"

#define VSTRING "celfs-handler 0.3 (30.11.2026) Celeritas"
static const char USED verstag[] = "$VER: " VSTRING;

struct ExecIFace *IExec;
struct DOSIFace *IDOS;
static volatile uint32 *regs;
static struct MsgPort *port;
static struct DosList *volnode;
static uint32 vol, dostype, rootkey, blocksize, blocks_total, blocks_used;
static BOOL writable;
static BPTR ffs_seglist;   /* the FastFileSystem we stand in for (module use) */
/* the handler's hand-made segment (module use; see libInit) */
static struct {
    uint32 size; /* the segment size, at offset -4 */
    struct PseudoSegList ps;
} __attribute__((aligned(8))) handler_seg;

/* ---- small helpers (no C library) ---- */

static uint32 slen(const char *s)
{
    uint32 n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static void scopy(char *d, const char *s, uint32 size)
{
    uint32 i = 0;
    for (; i + 1 < size && s[i]; i++) {
        d[i] = s[i];
    }
    d[i] = 0;
}

/* BSTR -> C string */
static void bstr(BSTR b, char *out, uint32 size)
{
    const uint8 *p = BADDR(b);
    uint32 n = p ? p[0] : 0;
    if (n >= size) {
        n = size - 1;
    }
    for (uint32 i = 0; i < n; i++) {
        out[i] = p[1 + i];
    }
    out[n] = 0;
}

/* ---- host calls ---- */

struct Req {
    uint32 w[CF_RQ_WORDS];
};

static int32 call(struct Req *rq, uint32 op)
{
    rq->w[CF_RQ_OP] = op;
    rq->w[CF_RQ_VOL] = vol;
    rq->w[CF_RQ_ERROR] = ERROR_ACTION_NOT_KNOWN;
    __asm__ volatile("sync" ::: "memory");
    regs[CF_REG_CALL / 4] = (uint32)rq;
    __asm__ volatile("sync" ::: "memory");
    return (int32)rq->w[CF_RQ_ERROR];
}

static void clear(struct Req *rq)
{
    for (int i = 0; i < CF_RQ_WORDS; i++) {
        rq->w[i] = 0;
    }
}

/* host entry information */
struct Info {
    uint32 w[11];
    char name[112];
    char comment[256];
};

static int32 h_locate(uint32 dir, const char *name, uint32 *key)
{
    struct Req rq;
    clear(&rq);
    rq.w[CF_RQ_A0] = dir;
    rq.w[CF_RQ_NAME] = (uint32)name;
    int32 e = call(&rq, CF_OP_LOCATE);
    *key = rq.w[CF_RQ_R0];
    return e;
}

static int32 h_examine(uint32 key, struct Info *in)
{
    struct Req rq;
    clear(&rq);
    rq.w[CF_RQ_A0] = key;
    rq.w[CF_RQ_BUF] = (uint32)in;
    return call(&rq, CF_OP_EXAMINE);
}

static int32 h_parent(uint32 key, uint32 *parent)
{
    struct Req rq;
    clear(&rq);
    rq.w[CF_RQ_A0] = key;
    int32 e = call(&rq, CF_OP_PARENT);
    *parent = rq.w[CF_RQ_R0];
    return e;
}

/* ---- locks and open files ---- */

struct OpenFile {
    struct MinNode node;
    uint32 key;
    int32 mode;   /* SHARED_LOCK / EXCLUSIVE_LOCK */
    int64 pos;
    int64 size;
};

static struct MinList files;
static uint32 nlocks;
static BPTR locklist; /* our locks, chained through fl_Link */

/* use count of key by locks and open files (mode: exclusive users count) */
static BOOL key_in_use(uint32 key, BOOL exclusive_only, BPTR skip_lock)
{
    /* locks are chained through fl_Link */
    for (BPTR b = locklist; b;) {
        struct Lock *l = BADDR(b);
        if (b != skip_lock && (uint32)l->fl_Key == key && (!exclusive_only || l->fl_Access == EXCLUSIVE_LOCK)) {
            return TRUE;
        }
        b = l->fl_Link;
    }
    for (struct MinNode *n = files.mlh_Head; n->mln_Succ; n = n->mln_Succ) {
        struct OpenFile *f = (struct OpenFile *)n;
        if (f->key == key && (!exclusive_only || f->mode == EXCLUSIVE_LOCK)) {
            return TRUE;
        }
    }
    return FALSE;
}

static BPTR new_lock(uint32 key, int32 mode, int32 *err)
{
    if (mode == EXCLUSIVE_LOCK ? key_in_use(key, FALSE, 0) : key_in_use(key, TRUE, 0)) {
        *err = ERROR_OBJECT_IN_USE;
        return 0;
    }
    struct Lock *l = IDOS->AllocDosObjectTags(DOS_LOCK, TAG_END);
    if (!l) {
        *err = ERROR_NO_FREE_STORE;
        return 0;
    }
    l->fl_Key = key;
    l->fl_Access = mode == EXCLUSIVE_LOCK ? EXCLUSIVE_LOCK : SHARED_LOCK;
    l->fl_Port = port;
    l->fl_Volume = MKBADDR(volnode);
    /* our own lock list, kept in the volume node's lock list field */
    l->fl_Link = locklist;
    locklist = MKBADDR(l);
    nlocks++;
    return MKBADDR(l);
}

static int32 free_lock(BPTR b)
{
    if (!b) {
        return 0;
    }
    BPTR *pp = &locklist;
    while (*pp && *pp != b) {
        pp = &((struct Lock *)BADDR(*pp))->fl_Link;
    }
    if (!*pp) {
        return ERROR_INVALID_LOCK;
    }
    struct Lock *l = BADDR(b);
    *pp = l->fl_Link;
    nlocks--;
    IDOS->FreeDosObject(DOS_LOCK, l);
    return 0;
}

/* the key a lock refers to (0 lock = root) */
static uint32 lock_key(BPTR b)
{
    return b ? (uint32)((struct Lock *)BADDR(b))->fl_Key : rootkey;
}

/* ---- ExamineData ---- */

static struct ExamineData *make_exd(const struct Info *in, uint32 key, APTR ctx)
{
    char link[512];
    link[0] = 0;
    int32 type = (int32)in->w[CF_IN_TYPE];
    if (type == ST_SOFTLINK) {
        struct Req rq;
        clear(&rq);
        rq.w[CF_RQ_A0] = key;
        rq.w[CF_RQ_BUF] = (uint32)link;
        rq.w[CF_RQ_LEN] = sizeof link;
        if (call(&rq, CF_OP_READLINK)) {
            link[0] = 0;
        }
    }
    uint32 nsize = slen(in->name) + 1, csize = slen(in->comment) + 1, lsize = slen(link) + 1;
    struct ExamineData *d = ctx
        ? IDOS->AllocDosObjectTags(DOS_EXAMINEDATA, ADO_ExamineData_NameSize, nsize,
                                   ADO_ExamineData_CommentSize, csize, ADO_ExamineData_LinkSize, lsize,
                                   ADO_ExamineDir_Context, ctx, TAG_END)
        : IDOS->AllocDosObjectTags(DOS_EXAMINEDATA, ADO_ExamineData_NameSize, nsize,
                                   ADO_ExamineData_CommentSize, csize, ADO_ExamineData_LinkSize, lsize,
                                   TAG_END);
    if (!d) {
        return NULL;
    }
    BOOL hardlink = in->w[CF_IN_REALKEY] != in->w[CF_IN_KEY];
    if (type == ST_SOFTLINK) {
        d->Type = FSO_TYPE_SOFTLINK | FSOF_LINK;
    } else if (type < 0) {
        d->Type = FSO_TYPE_FILE | (hardlink ? FSOF_LINK : 0);
    } else {
        d->Type = FSO_TYPE_DIRECTORY | (hardlink ? FSOF_LINK : 0);
    }
    d->FileSize = type < 0 ? ((int64)in->w[CF_IN_SIZEHI] << 32 | in->w[CF_IN_SIZELO]) : -1LL;
    d->Date.ds_Days = in->w[CF_IN_DAYS];
    d->Date.ds_Minute = in->w[CF_IN_MINS];
    d->Date.ds_Tick = in->w[CF_IN_TICKS];
    d->RefCount = 0;
    d->ObjectID = in->w[CF_IN_KEY];
    scopy(d->Name, in->name, d->NameSize);
    scopy(d->Comment, in->comment, d->CommentSize);
    if (d->Link) {
        scopy(d->Link, link, d->LinkSize);
    }
    d->Protection = in->w[CF_IN_PROTECT];
    d->OwnerUID = 0;
    d->OwnerGID = 0;
    return d;
}

static struct ExamineData *examine_key(uint32 key, int32 *err, APTR ctx)
{
    struct Info in;
    *err = h_examine(key, &in);
    if (*err) {
        return NULL;
    }
    if (key == rootkey) {
        /* the root shows the volume name */
        in.w[CF_IN_TYPE] = ST_ROOT;
    }
    struct ExamineData *d = make_exd(&in, key, ctx);
    if (!d) {
        *err = ERROR_NO_FREE_STORE;
    }
    return d;
}

/* refills the directory context's FreshNodeList */
static int32 examine_dir(struct PRIVATE_ExamineDirContext *ctx, int32 *err)
{
    struct ExamineData *n;
    while ((n = (struct ExamineData *)IExec->RemHead((struct List *)&ctx->StaleNodeList))) {
        IDOS->FreeDosObject(DOS_EXAMINEDATA, n);
    }
    /* FSPrivate[0]: 0 new scan, 1 scanning, 2 done; [1],[2]: host cursor */
    if (ctx->FSPrivate[0] == 2) {
        *err = ERROR_NO_MORE_ENTRIES;
        return FALSE;
    }
    uint32 dir = ctx->ReferenceLock ? (uint32)ctx->ReferenceLock->fl_Key : rootkey;
    if (ctx->FSPrivate[0] == 0) {
        ctx->FSPrivate[0] = 1;
        ctx->FSPrivate[1] = 0;
        ctx->FSPrivate[2] = 0;
    }
    for (int i = 0; i < 64; i++) {
        struct Req rq;
        struct Info in;
        clear(&rq);
        rq.w[CF_RQ_A0] = dir;
        rq.w[CF_RQ_A0 + 1] = ctx->FSPrivate[1];
        rq.w[CF_RQ_A0 + 2] = ctx->FSPrivate[2];
        rq.w[CF_RQ_BUF] = (uint32)&in;
        int32 e = call(&rq, CF_OP_DIRNEXT);
        if (e) {
            ctx->FSPrivate[0] = 2;
            *err = e == ERROR_NO_MORE_ENTRIES ? ERROR_NO_MORE_ENTRIES : e;
            return FALSE;
        }
        ctx->FSPrivate[1] = rq.w[CF_RQ_R0];
        ctx->FSPrivate[2] = rq.w[CF_RQ_R0 + 1];
        struct ExamineData *d = make_exd(&in, in.w[CF_IN_KEY], ctx);
        if (!d) {
            *err = ERROR_NO_FREE_STORE;
            return FALSE;
        }
        IExec->AddTail((struct List *)&ctx->FreshNodeList, (struct Node *)d);
    }
    return DOSTRUE;
}

/* ---- startup ---- */

static BOOL find_device(void)
{
    struct Library *ExpansionBase = IExec->OpenLibrary("expansion.library", 50);
    struct PCIIFace *IPCI =
        ExpansionBase ? (struct PCIIFace *)IExec->GetInterface(ExpansionBase, "pci", 1, NULL) : NULL;
    if (IPCI) {
        struct PCIDevice *dev =
            IPCI->FindDeviceTags(FDT_VendorID, CF_VENDOR_ID, FDT_DeviceID, CF_DEVICE_ID, TAG_DONE);
        if (dev) {
            /* shared: every mounted celfs partition talks to the same device */
            dev->WriteConfigWord(PCI_COMMAND, dev->ReadConfigWord(PCI_COMMAND) | PCI_COMMAND_MEMORY);
            struct PCIResourceRange *rr = dev->GetResourceRange(0);
            if (rr) {
                regs = (volatile uint32 *)rr->BaseAddress;
                dev->FreeResourceRange(rr);
            }
            IPCI->FreeDevice(dev);
        }
        IExec->DropInterface((struct Interface *)IPCI);
    }
    if (ExpansionBase) {
        IExec->CloseLibrary(ExpansionBase);
    }
    if (!regs) {
        IExec->DebugPrintF("[celfs] no Celeritas file system device (PCI %04lx:%04lx)\n", (uint32)CF_VENDOR_ID,
                           (uint32)CF_DEVICE_ID);
        return FALSE;
    }
    if (regs[CF_REG_MAGIC / 4] != CF_MAGIC || regs[CF_REG_VERSION / 4] != CF_VERSION) {
        IExec->DebugPrintF("[celfs] device at %p: magic %08lx version %ld\n", regs, regs[CF_REG_MAGIC / 4],
                           regs[CF_REG_VERSION / 4]);
        return FALSE;
    }
    return TRUE;
}

static int32 startup(struct DosPacket *pkt)
{
    struct FileSysStartupMsg *fssm = BADDR(pkt->dp_Arg2);
    struct DeviceNode *dn = BADDR(pkt->dp_Arg3);

    if (!fssm) {
        return ERROR_REQUIRED_ARG_MISSING;
    }
    if (!find_device()) {
        return ERROR_NO_DISK;
    }
    struct DosEnvec *de = BADDR(fssm->fssm_Environ);
    uint32 sector = de->de_SectorSize * 4;
    uint32 spb = de->de_SectorPerBlock ? de->de_SectorPerBlock : 1;
    uint64 cyl = (uint64)de->de_Surfaces * de->de_SectorPerTrack * sector;
    uint64 off = (uint64)de->de_LowCyl * cyl;
    uint64 bytes = (uint64)(de->de_HighCyl - de->de_LowCyl + 1) * cyl;
    blocksize = sector * spb;

    struct Req rq;
    clear(&rq);
    rq.w[CF_RQ_A0] = (uint32)(off >> 32);
    rq.w[CF_RQ_A0 + 1] = (uint32)off;
    rq.w[CF_RQ_A0 + 2] = (uint32)(bytes / blocksize);
    rq.w[CF_RQ_A0 + 3] = blocksize;
    rq.w[CF_RQ_A0 + 4] = de->de_Reserved;
    rq.w[CF_RQ_A0 + 5] = fssm->fssm_Unit << 8;
    char devname[64];
    bstr(fssm->fssm_Device, devname, sizeof devname);
    rq.w[CF_RQ_NAME] = (uint32)devname;
    int32 e = call(&rq, CF_OP_MOUNT);
    if (e) {
        if (e != ERROR_NO_DISK) {
            IExec->DebugPrintF("[celfs] mount failed: %ld\n", e);
        }
        return e;
    }
    vol = rq.w[CF_RQ_R0];
    dostype = rq.w[CF_RQ_R0 + 1];
    rootkey = rq.w[CF_RQ_R0 + 2];

    struct Info in;
    clear(&rq);
    rq.w[CF_RQ_BUF] = (uint32)&in;
    e = call(&rq, CF_OP_VOLINFO);
    if (e) {
        return e;
    }
    blocks_total = in.w[CF_IN_SIZELO];
    blocks_used = in.w[CF_IN_BLOCKS];
    writable = rq.w[CF_RQ_R0 + 1] != 0;

    volnode = IDOS->MakeDosEntry(in.name, DLT_VOLUME);
    if (!volnode) {
        return ERROR_NO_FREE_STORE;
    }
    volnode->dol_Port = port;
    volnode->dol_misc.dol_volume.dol_VolumeDate.ds_Days = in.w[CF_IN_DAYS];
    volnode->dol_misc.dol_volume.dol_VolumeDate.ds_Minute = in.w[CF_IN_MINS];
    volnode->dol_misc.dol_volume.dol_VolumeDate.ds_Tick = in.w[CF_IN_TICKS];
    volnode->dol_misc.dol_volume.dol_DOSType = dostype;
    IDOS->LockDosList(LDF_VOLUMES | LDF_WRITE);
    IDOS->AddDosEntry(volnode);
    IDOS->UnLockDosList(LDF_VOLUMES | LDF_WRITE);
    dn->dn_Port = port;
    IExec->DebugPrintF("[celfs] %s: volume %s, dostype %08lx, %lu blocks of %lu bytes (host)\n", VSTRING,
                       in.name, dostype, blocks_total, blocksize);
    return 0;
}

/* ---- packets ---- */

/* protection bits that deny (FFS stores rwed inverted) */
#define PROT_NO_WRITE (1 << 2)
#define PROT_NO_READ  (1 << 3)

static struct OpenFile *open_file(uint32 key, int32 mode, int32 *err);
static void close_file(struct OpenFile *f);

/* the guest's current date into a3..a5 */
static void stamp(struct Req *rq)
{
    struct DateStamp ds;
    IDOS->DateStamp(&ds);
    rq->w[CF_RQ_A0 + 3] = ds.ds_Days;
    rq->w[CF_RQ_A0 + 4] = ds.ds_Minute;
    rq->w[CF_RQ_A0 + 5] = ds.ds_Tick;
}

static uint32 volume_used(void)
{
    struct Req rq;
    struct Info in;
    clear(&rq);
    rq.w[CF_RQ_BUF] = (uint32)&in;
    if (call(&rq, CF_OP_VOLINFO) == 0) {
        blocks_used = in.w[CF_IN_BLOCKS];
    }
    return blocks_used;
}

static int64 file_size(uint32 key)
{
    struct Info in;
    if (h_examine(key, &in)) {
        return -1;
    }
    return (int64)in.w[CF_IN_SIZEHI] << 32 | in.w[CF_IN_SIZELO];
}

/* a host call with a name (path) relative to dir */
static int32 name_call(uint32 op, uint32 dir, const char *name, uint32 a1, uint32 *r0)
{
    struct Req rq;
    clear(&rq);
    rq.w[CF_RQ_A0] = dir;
    rq.w[CF_RQ_A0 + 1] = a1;
    rq.w[CF_RQ_NAME] = (uint32)name;
    stamp(&rq);
    int32 e = call(&rq, op);
    if (r0) {
        *r0 = rq.w[CF_RQ_R0];
    }
    return e;
}

static int32 key_call(uint32 op, uint32 key, uint32 a1, const char *name)
{
    struct Req rq;
    clear(&rq);
    rq.w[CF_RQ_A0] = key;
    rq.w[CF_RQ_A0 + 1] = a1;
    rq.w[CF_RQ_NAME] = (uint32)name;
    stamp(&rq);
    return call(&rq, op);
}

/* opens (and creates) a file for MODE_NEWFILE / MODE_READWRITE */
static struct OpenFile *open_write(uint32 dir, const char *name, BOOL truncate, int32 *err)
{
    uint32 key;
    int32 e = h_locate(dir, name, &key);
    if (e == ERROR_OBJECT_NOT_FOUND) {
        e = name_call(CF_OP_CREATE, dir, name, (uint32)ST_FILE, &key);
        if (e) {
            *err = e;
            return NULL;
        }
    } else if (e) {
        *err = e;
        return NULL;
    } else {
        struct Info in;
        e = h_examine(key, &in);
        if (!e && (int32)in.w[CF_IN_TYPE] >= 0) {
            e = ERROR_OBJECT_WRONG_TYPE;
        }
        if (!e && (in.w[CF_IN_PROTECT] & PROT_NO_WRITE)) {
            e = ERROR_WRITE_PROTECTED;
        }
        if (!e && truncate && key_in_use(in.w[CF_IN_REALKEY], FALSE, 0)) {
            e = ERROR_OBJECT_IN_USE;
        }
        if (e) {
            *err = e;
            return NULL;
        }
    }
    struct OpenFile *f = open_file(key, truncate ? EXCLUSIVE_LOCK : SHARED_LOCK, err);
    if (f && truncate && f->size) {
        struct Req rq;
        clear(&rq);
        rq.w[CF_RQ_A0] = f->key;
        stamp(&rq);
        *err = call(&rq, CF_OP_SETSIZE);
        if (*err) {
            close_file(f);
            return NULL;
        }
        f->size = 0;
    }
    return f;
}

static void fill_info(struct InfoData *id)
{
    id->id_Reserved1 = 0;
    id->id_Reserved2 = 0;
    id->id_DiskState = writable ? ID_DISKSTATE_VALIDATED : ID_DISKSTATE_WRITE_PROTECTED;
    id->id_NumBlocks = blocks_total;
    id->id_NumBlocksUsed = volume_used();
    id->id_BytesPerBlock = blocksize;
    id->id_DOSType = dostype;
    id->id_VolumeNode = MKBADDR(volnode);
    id->id_UseCount = nlocks || files.mlh_Head->mln_Succ ? DOSTRUE : 0;
}

static struct OpenFile *open_file(uint32 key, int32 mode, int32 *err)
{
    struct Info in;
    *err = h_examine(key, &in);
    if (*err) {
        return NULL;
    }
    if ((int32)in.w[CF_IN_TYPE] >= 0) {
        *err = ERROR_OBJECT_WRONG_TYPE;
        return NULL;
    }
    uint32 real = in.w[CF_IN_REALKEY];
    if (mode == EXCLUSIVE_LOCK ? key_in_use(real, FALSE, 0) : key_in_use(real, TRUE, 0)) {
        *err = ERROR_OBJECT_IN_USE;
        return NULL;
    }
    struct OpenFile *f = IExec->AllocVecTags(sizeof *f, AVT_ClearWithValue, 0, TAG_END);
    if (!f) {
        *err = ERROR_NO_FREE_STORE;
        return NULL;
    }
    f->key = real;
    f->mode = mode;
    f->pos = 0;
    f->size = (int64)in.w[CF_IN_SIZEHI] << 32 | in.w[CF_IN_SIZELO];
    IExec->AddTail((struct List *)&files, (struct Node *)f);
    return f;
}

static void close_file(struct OpenFile *f)
{
    IExec->Remove((struct Node *)f);
    IExec->FreeVec(f);
}

/* a soft link in 'path' (relative to dir): its target plus the rest of the path */
static int32 read_link(uint32 dir, const char *path, char *buf, int32 size)
{
    char part[512];
    uint32 n = slen(path), start = 0;
    const char *colon = 0;
    for (uint32 i = 0; i < n; i++) {
        if (path[i] == ':') {
            colon = path + i;
        }
    }
    if (colon) {
        /* the part before the colon is resolved by DOS into 'dir' */
        start = (uint32)(colon - path) + 1;
    }
    /* try each prefix until one is a soft link */
    for (uint32 end = start; end <= n; end++) {
        if (end < n && path[end] != '/') {
            continue;
        }
        uint32 len = end - start;
        if (len >= sizeof part) {
            return -1;
        }
        for (uint32 i = 0; i < len; i++) {
            part[i] = path[start + i];
        }
        part[len] = 0;
        uint32 key;
        if (h_locate(dir, part, &key)) {
            continue;
        }
        struct Info in;
        if (h_examine(key, &in) || (int32)in.w[CF_IN_TYPE] != ST_SOFTLINK) {
            continue;
        }
        struct Req rq;
        clear(&rq);
        rq.w[CF_RQ_A0] = key;
        rq.w[CF_RQ_BUF] = (uint32)buf;
        rq.w[CF_RQ_LEN] = size;
        if (call(&rq, CF_OP_READLINK)) {
            return -2;
        }
        int32 l = slen(buf);
        if (end < n) {
            /* append the rest after the link */
            const char *rest = path + end + 1;
            int32 rl = slen(rest);
            BOOL sep = l > 0 && buf[l - 1] != ':' && buf[l - 1] != '/';
            if (l + sep + rl + 1 > size) {
                return -2;
            }
            if (sep) {
                buf[l++] = '/';
            }
            scopy(buf + l, rest, size - l);
            l += rl;
        }
        return l;
    }
    return -1;
}

/* 64-bit packets: the result goes in dp_Res1 (int64) before the reply;
   ReplyPkt() writes its first value to the dp_Res0 slot, so it gets the
   value already there */
static void reply64(struct DosPacket64 *p64, int64 res1, int32 res2)
{
    p64->dp_Res1 = res1;
    p64->dp_Res2 = res2;
    IDOS->ReplyPkt((struct DosPacket *)p64, p64->dp_Res0, res2);
}

static void handle(struct DosPacket *pkt)
{
    int32 r1 = DOSFALSE, r2 = 0;
    char name[512];
    struct Info in;

    switch (pkt->dp_Type) {
    case ACTION_LOCATE_OBJECT: {
        uint32 key;
        bstr(pkt->dp_Arg2, name, sizeof name);
        r2 = h_locate(lock_key(pkt->dp_Arg1), name, &key);
        if (!r2) {
            r1 = new_lock(key, pkt->dp_Arg3, &r2);
        }
        break;
    }
    case ACTION_FREE_LOCK:
        r2 = free_lock(pkt->dp_Arg1);
        r1 = r2 ? DOSFALSE : DOSTRUE;
        break;
    case ACTION_COPY_LOCK: {
        struct Lock *l = BADDR(pkt->dp_Arg1);
        if (l && l->fl_Access == EXCLUSIVE_LOCK) {
            r2 = ERROR_OBJECT_IN_USE;
        } else {
            r1 = new_lock(lock_key(pkt->dp_Arg1), SHARED_LOCK, &r2);
        }
        break;
    }
    case ACTION_PARENT: {
        uint32 key = lock_key(pkt->dp_Arg1), par;
        if (key == rootkey) {
            r1 = 0; /* the root has no parent: ZERO without an error */
            r2 = 0;
            break;
        }
        r2 = h_parent(key, &par);
        if (!r2) {
            r1 = new_lock(par, SHARED_LOCK, &r2);
        }
        break;
    }
    case ACTION_SAME_LOCK:
        r1 = lock_key(pkt->dp_Arg1) == lock_key(pkt->dp_Arg2) ? DOSTRUE : DOSFALSE;
        break;
    case ACTION_EXAMINEDATA: {
        struct Lock *l = (struct Lock *)pkt->dp_Arg1;
        r1 = (int32)examine_key(l ? (uint32)l->fl_Key : rootkey, &r2, NULL);
        break;
    }
    case ACTION_EXAMINEDATA_OBJ: {
        struct Lock *l = (struct Lock *)pkt->dp_Arg1;
        uint32 key;
        r2 = h_locate(l ? (uint32)l->fl_Key : rootkey, (const char *)pkt->dp_Arg2, &key);
        if (!r2) {
            r1 = (int32)examine_key(key, &r2, NULL);
        }
        break;
    }
    case ACTION_EXAMINEDATA_FH: {
        struct OpenFile *f = (struct OpenFile *)pkt->dp_Arg1;
        r1 = (int32)examine_key(f->key, &r2, NULL);
        break;
    }
    case ACTION_EXAMINEDATA_DIR:
        r1 = examine_dir((struct PRIVATE_ExamineDirContext *)pkt->dp_Arg1, &r2);
        break;
    case ACTION_FINDINPUT: {
        uint32 key;
        struct FileHandle *fh = BADDR(pkt->dp_Arg1);
        bstr(pkt->dp_Arg3, name, sizeof name);
        r2 = h_locate(lock_key(pkt->dp_Arg2), name, &key);
        if (!r2 && h_examine(key, &in) == 0 && (in.w[CF_IN_PROTECT] & PROT_NO_READ) &&
            (int32)in.w[CF_IN_TYPE] < 0) {
            r2 = ERROR_READ_PROTECTED;
        }
        if (!r2) {
            struct OpenFile *f = open_file(key, SHARED_LOCK, &r2);
            if (f) {
                fh->fh_Arg1 = (BPTR)f;
                fh->fh_Interactive = 0;
                r1 = DOSTRUE;
            }
        }
        break;
    }
    case ACTION_FH_FROM_LOCK: {
        struct FileHandle *fh = BADDR(pkt->dp_Arg1);
        struct Lock *l = BADDR(pkt->dp_Arg2);
        struct OpenFile *f = open_file(lock_key(pkt->dp_Arg2), l ? l->fl_Access : SHARED_LOCK, &r2);
        if (f) {
            /* the lock is consumed by the open file */
            free_lock(pkt->dp_Arg2);
            fh->fh_Arg1 = (BPTR)f;
            fh->fh_Interactive = 0;
            r1 = DOSTRUE;
        }
        break;
    }
    case ACTION_READ: {
        struct OpenFile *f = (struct OpenFile *)pkt->dp_Arg1;
        struct Req rq;
        clear(&rq);
        rq.w[CF_RQ_A0] = f->key;
        rq.w[CF_RQ_A0 + 1] = (uint32)(f->pos >> 32);
        rq.w[CF_RQ_A0 + 2] = (uint32)f->pos;
        rq.w[CF_RQ_BUF] = (uint32)pkt->dp_Arg2;
        rq.w[CF_RQ_LEN] = pkt->dp_Arg3 > 0 ? pkt->dp_Arg3 : 0;
        r2 = call(&rq, CF_OP_READ);
        if (r2) {
            r1 = -1;
        } else {
            r1 = rq.w[CF_RQ_R0];
            f->pos += r1;
        }
        break;
    }
    case ACTION_END: {
        struct OpenFile *f = (struct OpenFile *)pkt->dp_Arg1;
        if (f) {
            close_file(f);
        }
        r1 = DOSTRUE;
        break;
    }
    case ACTION_CHANGE_FILE_POSITION64: {
        struct DosPacket64 *p64 = (struct DosPacket64 *)pkt;
        struct OpenFile *f = (struct OpenFile *)p64->dp_Arg1;
        int64 np = p64->dp_Arg2;
        switch (p64->dp_Arg3) {
        case OFFSET_CURRENT:
            np += f->pos;
            break;
        case OFFSET_END:
            f->size = file_size(f->key);
            np += f->size;
            break;
        }
        if (np > f->size) {
            f->size = file_size(f->key);
        }
        if (np < 0 || np > f->size) {
            reply64(p64, 0, ERROR_SEEK_ERROR);
        } else {
            f->pos = np;
            reply64(p64, -1LL, 0);
        }
        return;
    }
    case ACTION_GET_FILE_POSITION64:
    case ACTION_GET_FILE_SIZE64: {
        struct DosPacket64 *p64 = (struct DosPacket64 *)pkt;
        struct OpenFile *f = (struct OpenFile *)p64->dp_Arg1;
        reply64(p64, pkt->dp_Type == ACTION_GET_FILE_POSITION64 ? f->pos : file_size(f->key), 0);
        return;
    }
    case ACTION_COPY_LOCK_FH: {
        struct OpenFile *f = (struct OpenFile *)pkt->dp_Arg1;
        r1 = new_lock(f->key, SHARED_LOCK, &r2);
        break;
    }
    case ACTION_PARENT_FH: {
        struct OpenFile *f = (struct OpenFile *)pkt->dp_Arg1;
        uint32 par;
        r2 = h_parent(f->key, &par);
        if (!r2) {
            r1 = new_lock(par, SHARED_LOCK, &r2);
        }
        break;
    }
    case ACTION_SAME_FH: {
        struct OpenFile *a = (struct OpenFile *)pkt->dp_Arg1, *b = (struct OpenFile *)pkt->dp_Arg2;
        r1 = a && b && a->key == b->key ? DOSTRUE : DOSFALSE;
        break;
    }
    case ACTION_READ_SOFT_LINK: {
        struct Lock *l = BADDR(pkt->dp_Arg1);
        r1 = read_link(l ? (uint32)l->fl_Key : rootkey, (const char *)pkt->dp_Arg2, (char *)pkt->dp_Arg3,
                       pkt->dp_Arg4);
        r2 = r1 == -2 ? ERROR_LINE_TOO_LONG : r1 < 0 ? ERROR_OBJECT_NOT_FOUND : 0;
        break;
    }
    case ACTION_INFO:
        fill_info(BADDR(pkt->dp_Arg2));
        r1 = DOSTRUE;
        break;
    case ACTION_HANDLER_INFO: /* the old ACTION_DISK_INFO */
        fill_info(BADDR(pkt->dp_Arg1));
        r1 = DOSTRUE;
        break;
    case ACTION_IS_FILESYSTEM:
        r1 = DOSTRUE;
        break;
    case ACTION_CURRENT_VOLUME:
        r1 = MKBADDR(volnode);
        break;
    case ACTION_FLUSH:
    case ACTION_INHIBIT:
        r1 = DOSTRUE;
        break;
    case ACTION_INHIBIT_DOS_LONGPATH_HANDLING:
        r1 = DOSFALSE;
        break;
    case ACTION_FINDOUTPUT:
    case ACTION_FINDUPDATE: {
        struct FileHandle *fh = BADDR(pkt->dp_Arg1);
        if (!writable) {
            r2 = ERROR_DISK_WRITE_PROTECTED;
            break;
        }
        bstr(pkt->dp_Arg3, name, sizeof name);
        struct OpenFile *f = open_write(lock_key(pkt->dp_Arg2), name, pkt->dp_Type == ACTION_FINDOUTPUT, &r2);
        if (f) {
            fh->fh_Arg1 = (BPTR)f;
            fh->fh_Interactive = 0;
            r1 = DOSTRUE;
        }
        break;
    }
    case ACTION_WRITE: {
        struct OpenFile *f = (struct OpenFile *)pkt->dp_Arg1;
        if (!writable) {
            r1 = -1;
            r2 = ERROR_DISK_WRITE_PROTECTED;
            break;
        }
        struct Req rq;
        clear(&rq);
        rq.w[CF_RQ_A0] = f->key;
        rq.w[CF_RQ_A0 + 1] = (uint32)(f->pos >> 32);
        rq.w[CF_RQ_A0 + 2] = (uint32)f->pos;
        rq.w[CF_RQ_BUF] = (uint32)pkt->dp_Arg2;
        rq.w[CF_RQ_LEN] = pkt->dp_Arg3 > 0 ? pkt->dp_Arg3 : 0;
        stamp(&rq);
        r2 = call(&rq, CF_OP_WRITE);
        r1 = rq.w[CF_RQ_R0];
        f->pos += r1;
        if (f->pos > f->size) {
            f->size = f->pos;
        }
        if (r2 && r1 == 0) {
            r1 = -1;
        }
        break;
    }
    case ACTION_CHANGE_FILE_SIZE64: {
        struct DosPacket64 *p64 = (struct DosPacket64 *)pkt;
        struct OpenFile *f = (struct OpenFile *)p64->dp_Arg1;
        int64 ns = p64->dp_Arg2, cur = file_size(f->key);
        if (p64->dp_Arg3 == OFFSET_CURRENT) {
            ns += f->pos;
        } else if (p64->dp_Arg3 == OFFSET_END) {
            ns += cur;
        }
        if (!writable || ns < 0) {
            reply64(p64, 0, writable ? ERROR_SEEK_ERROR : ERROR_DISK_WRITE_PROTECTED);
            return;
        }
        struct Req rq;
        clear(&rq);
        rq.w[CF_RQ_A0] = f->key;
        rq.w[CF_RQ_A0 + 1] = (uint32)(ns >> 32);
        rq.w[CF_RQ_A0 + 2] = (uint32)ns;
        stamp(&rq);
        int32 e = call(&rq, CF_OP_SETSIZE);
        if (e) {
            reply64(p64, 0, e);
            return;
        }
        f->size = ns;
        if (f->pos > ns) {
            f->pos = ns;
        }
        reply64(p64, -1LL, 0);
        return;
    }
    case ACTION_DELETE_OBJECT: {
        uint32 key;
        bstr(pkt->dp_Arg2, name, sizeof name);
        uint32 dir = lock_key(pkt->dp_Arg1);
        if (!writable) {
            r2 = ERROR_DISK_WRITE_PROTECTED;
        } else if ((r2 = h_locate(dir, name, &key)) == 0) {
            if (key_in_use(key, FALSE, 0)) {
                r2 = ERROR_OBJECT_IN_USE;
            } else {
                r2 = name_call(CF_OP_DELETE, dir, name, 0, NULL);
            }
        }
        r1 = r2 ? DOSFALSE : DOSTRUE;
        break;
    }
    case ACTION_RENAME_OBJECT: {
        char name2[512];
        bstr(pkt->dp_Arg2, name, sizeof name);
        bstr(pkt->dp_Arg4, name2, sizeof name2);
        if (!writable) {
            r2 = ERROR_DISK_WRITE_PROTECTED;
        } else {
            struct Req rq;
            clear(&rq);
            rq.w[CF_RQ_A0] = lock_key(pkt->dp_Arg1);
            rq.w[CF_RQ_A0 + 1] = lock_key(pkt->dp_Arg3);
            rq.w[CF_RQ_NAME] = (uint32)name;
            rq.w[CF_RQ_NAME2] = (uint32)name2;
            stamp(&rq);
            r2 = call(&rq, CF_OP_RENAME);
        }
        r1 = r2 ? DOSFALSE : DOSTRUE;
        break;
    }
    case ACTION_CREATE_DIR: {
        uint32 key;
        bstr(pkt->dp_Arg2, name, sizeof name);
        if (!writable) {
            r2 = ERROR_DISK_WRITE_PROTECTED;
        } else if ((r2 = name_call(CF_OP_CREATE, lock_key(pkt->dp_Arg1), name, (uint32)ST_USERDIR, &key)) == 0) {
            r1 = new_lock(key, EXCLUSIVE_LOCK, &r2);
        }
        break;
    }
    case ACTION_SET_PROTECT:
    case ACTION_SET_COMMENT:
    case ACTION_SET_DATE: {
        uint32 key;
        bstr(pkt->dp_Arg3, name, sizeof name);
        if (!writable) {
            r2 = ERROR_DISK_WRITE_PROTECTED;
        } else if ((r2 = h_locate(lock_key(pkt->dp_Arg2), name, &key)) == 0) {
            if (pkt->dp_Type == ACTION_SET_PROTECT) {
                r2 = key_call(CF_OP_SETPROT, key, (uint32)pkt->dp_Arg4, NULL);
            } else if (pkt->dp_Type == ACTION_SET_COMMENT) {
                char c[256];
                bstr(pkt->dp_Arg4, c, sizeof c);
                r2 = key_call(CF_OP_SETCOMMENT, key, 0, c);
            } else {
                const struct DateStamp *ds = (const struct DateStamp *)pkt->dp_Arg4;
                struct Req rq;
                clear(&rq);
                rq.w[CF_RQ_A0] = key;
                rq.w[CF_RQ_A0 + 3] = ds->ds_Days;
                rq.w[CF_RQ_A0 + 4] = ds->ds_Minute;
                rq.w[CF_RQ_A0 + 5] = ds->ds_Tick;
                r2 = call(&rq, CF_OP_SETDATE);
            }
        }
        r1 = r2 ? DOSFALSE : DOSTRUE;
        break;
    }
    case ACTION_MAKE_LINK: {
        bstr(pkt->dp_Arg2, name, sizeof name);
        if (!writable) {
            r2 = ERROR_DISK_WRITE_PROTECTED;
        } else {
            struct Req rq;
            clear(&rq);
            rq.w[CF_RQ_A0] = lock_key(pkt->dp_Arg1);
            rq.w[CF_RQ_NAME] = (uint32)name;
            if (pkt->dp_Arg4) {
                rq.w[CF_RQ_A0 + 2] = 1;
                rq.w[CF_RQ_NAME2] = (uint32)pkt->dp_Arg3; /* C string */
            } else {
                struct Lock *t = BADDR(pkt->dp_Arg3);
                if (!t || t->fl_Port != port) {
                    r2 = ERROR_RENAME_ACROSS_DEVICES;
                    break;
                }
                rq.w[CF_RQ_A0 + 1] = (uint32)t->fl_Key;
            }
            stamp(&rq);
            r2 = call(&rq, CF_OP_MAKELINK);
        }
        r1 = r2 ? DOSFALSE : DOSTRUE;
        break;
    }
    case ACTION_RENAME_DISK:
        bstr(pkt->dp_Arg1, name, sizeof name);
        if (!writable) {
            r2 = ERROR_DISK_WRITE_PROTECTED;
        } else if ((r2 = key_call(CF_OP_RELABEL, 0, 0, name)) == 0) {
            /* the volume node's name follows */
            IDOS->LockDosList(LDF_VOLUMES | LDF_WRITE);
            IDOS->RemDosEntry(volnode);
            struct DosList *nv = IDOS->MakeDosEntry(name, DLT_VOLUME);
            if (nv) {
                nv->dol_Port = volnode->dol_Port;
                nv->dol_misc.dol_volume = volnode->dol_misc.dol_volume;
                IDOS->FreeDosEntry(volnode);
                volnode = nv;
            }
            IDOS->AddDosEntry(volnode);
            IDOS->UnLockDosList(LDF_VOLUMES | LDF_WRITE);
            for (BPTR b = locklist; b; b = ((struct Lock *)BADDR(b))->fl_Link) {
                ((struct Lock *)BADDR(b))->fl_Volume = MKBADDR(volnode);
            }
        }
        r1 = r2 ? DOSFALSE : DOSTRUE;
        break;
    case ACTION_CHANGE_MODE: {
        int32 newmode = pkt->dp_Arg3 == EXCLUSIVE_LOCK ? EXCLUSIVE_LOCK : SHARED_LOCK;
        if (pkt->dp_Arg1 == CHANGE_FH) {
            struct FileHandle *fh = BADDR(pkt->dp_Arg2);
            struct OpenFile *f = (struct OpenFile *)fh->fh_Arg1;
            /* exclusive: nobody else may use the object */
            f->mode = SHARED_LOCK;
            if (newmode == EXCLUSIVE_LOCK) {
                IExec->Remove((struct Node *)f);
                BOOL busy = key_in_use(f->key, FALSE, 0);
                IExec->AddTail((struct List *)&files, (struct Node *)f);
                if (busy) {
                    r2 = ERROR_OBJECT_IN_USE;
                    break;
                }
            }
            f->mode = newmode;
        } else {
            struct Lock *l = BADDR(pkt->dp_Arg2);
            if (newmode == EXCLUSIVE_LOCK && key_in_use((uint32)l->fl_Key, FALSE, pkt->dp_Arg2)) {
                r2 = ERROR_OBJECT_IN_USE;
                break;
            }
            l->fl_Access = newmode;
        }
        r1 = DOSTRUE;
        break;
    }
    case ACTION_SET_OWNER_INFO:
        /* FFS keeps no owners */
        r1 = DOSTRUE;
        break;
    default:
        /* deprecated packets too: DOS then emulates them */
        r2 = ERROR_ACTION_NOT_KNOWN;
        break;
    }
    (void)in;
    if (r2 == ERROR_ACTION_NOT_KNOWN && pkt->dp_Type != ACTION_EXAMINE_OBJECT &&
        pkt->dp_Type != ACTION_EXAMINE_NEXT && pkt->dp_Type != ACTION_SEEK && pkt->dp_Type != ACTION_EXAMINE_FH &&
        pkt->dp_Type != ACTION_EXAMINE_ALL && pkt->dp_Type != ACTION_EXAMINE_ALL_END &&
        pkt->dp_Type != ACTION_SET_FILE_SIZE && pkt->dp_Type != ACTION_FILESYSTEM_ATTR &&
        pkt->dp_Type != ACTION_CHANGE_SIGNAL) {
        IExec->DebugPrintF("[celfs] packet %ld not supported\n", pkt->dp_Type);
    }
    IDOS->ReplyPkt(pkt, r1, r2);
}

/*
 * The entry point is the first code of the module: DOS starts a handler
 * from a Kickstart module's seglist at the start of its code (as with the
 * FastFileSystem), not at the ELF entry address.
 */
int32 _start(STRPTR args, int32 len, struct ExecBase *sysbase) __attribute__((section(".text.startup")));
int32 _start(STRPTR args, int32 len, struct ExecBase *sysbase)
{
    IExec = (struct ExecIFace *)sysbase->MainInterface;
    struct Library *DOSBase = IExec->OpenLibrary("dos.library", 53);
    if (!DOSBase) {
        return RETURN_FAIL;
    }
    IDOS = (struct DOSIFace *)IExec->GetInterface(DOSBase, "main", 1, NULL);
    struct Process *me = (struct Process *)IExec->FindTask(NULL);
    port = &me->pr_MsgPort;
    IExec->NewMinList(&files);

    struct DosPacket *pkt = IDOS->WaitPkt(port);
    int32 e = startup(pkt);
    if (e && ffs_seglist) {
        /* not ours: the FastFileSystem takes this partition, startup
           packet and all */
        IExec->PutMsg(port, pkt->dp_Link);
        return IDOS->RunCommand(ffs_seglist, 65536, "", 0);
    }
    if (e) {
        IDOS->ReplyPkt(pkt, DOSFALSE, e);
        return RETURN_FAIL;
    }
    IDOS->ReplyPkt(pkt, DOSTRUE, 0);
    for (;;) {
        handle(IDOS->WaitPkt(port));
    }
    return RETURN_OK;
}

/* ---- Kickstart module: the DOS\7 file system when the device is there ---- */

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

/* never unloaded: the file system runs from this code */
static BPTR APICALL lm_Expunge(struct LibraryManagerInterface *Self) { return 0; }

static const APTR lib_manager_vectors[] = { (APTR)lm_Obtain, (APTR)lm_Release, NULL, NULL, (APTR)lm_Open,
                                            (APTR)lm_Close, (APTR)lm_Expunge, NULL, (APTR)-1 };
static const struct TagItem lib_managerTags[] = { { MIT_Name, (Tag) "__library" },
                                                  { MIT_VectorTable, (Tag)lib_manager_vectors },
                                                  { MIT_Version, 1 },
                                                  { TAG_DONE, 0 } };
static const CONST_APTR libInterfaces[] = { lib_managerTags, NULL };

/*
 * The handler's segment: a Kickstart module gets no seglist of its own, so
 * a hand-made one (dos/dosextens.h, PSIKEY_NFSYS: made by a file system
 * while DOS is not there yet, kept in the module's data) whose entry is
 * _start.
 */

static struct Library *libInit(struct Library *lib, BPTR seglist, struct ExecIFace *iexec)
{
    IExec = iexec;
    lib->lib_Node.ln_Type = NT_LIBRARY;
    lib->lib_Node.ln_Name = (STRPTR) "celfs.library";
    lib->lib_Flags = LIBF_SUMUSED | LIBF_CHANGED;
    lib->lib_Version = 0;
    lib->lib_Revision = 3;
    lib->lib_IdString = (STRPTR)VSTRING;
    if (!find_device()) {
        return NULL;
    }
    struct FileSysResource *fsr = IExec->OpenResource(FSRNAME);
    if (!fsr) {
        return NULL;
    }
    handler_seg.size = sizeof handler_seg.ps;
    handler_seg.ps.ps_Next = 0;
    handler_seg.ps.ps_Jump = PSJUMP_MAGIC;
    handler_seg.ps.ps_Entry = (APTR)_start;
    handler_seg.ps.ps_Ikey = PSIKEY_NFSYS;
    handler_seg.ps.ps_DosPrivate = 0;
    handler_seg.ps.ps_Reserved1 = 0;
    handler_seg.ps.ps_Reserved2 = 0;
    seglist = MKBADDR(&handler_seg.ps);
    struct FileSysEntry *ffs = NULL;
    IExec->Forbid();
    for (struct Node *n = fsr->fsr_FileSysEntries.lh_Head; n->ln_Succ; n = n->ln_Succ) {
        struct FileSysEntry *fse = (struct FileSysEntry *)n;
        if (fse->fse_DosType == 0x444f5307 && (fse->fse_PatchFlags & FSEF_SEGLIST) && fse->fse_SegList) {
            ffs = fse;
            ffs_seglist = fse->fse_SegList;
            fse->fse_SegList = seglist;
            break;
        }
    }
    IExec->Permit();
    if (!ffs) {
        IExec->DebugPrintF("[celfs] no DOS\\7 file system in FileSystem.resource: nothing changed\n");
        return NULL;
    }
    IExec->DebugPrintF("[celfs] %s: DOS\\7 partitions of the Celeritas drive are done by the host\n", VSTRING);
    return lib;
}

static const struct TagItem libCreateTags[] = { { CLT_DataSize, sizeof(struct Library) },
                                                { CLT_InitFunc, (Tag)libInit },
                                                { CLT_Interfaces, (Tag)libInterfaces },
                                                { TAG_DONE, 0 } };

/* after FileSystem.resource (80), well before the boot partitions are mounted */
static const struct Resident lib_res __attribute__((used)) = {
    RTC_MATCHWORD, (struct Resident *)&lib_res, (APTR)(&lib_res + 1),
    RTF_NATIVE | RTF_AUTOINIT | RTF_COLDSTART, 0, NT_LIBRARY, 70, (STRPTR) "celfs.library",
    (STRPTR)VSTRING, (APTR)libCreateTags };
