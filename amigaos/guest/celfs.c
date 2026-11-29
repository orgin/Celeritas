/*
 * celfs-handler: an AmigaDOS file system handler whose file system work is
 * done by the host (QEMU device celeritas-fs, PCI 1b36:00d0). The handler
 * answers DOS packets; the host reads (and later writes) the FFS partition
 * of the same disk image the emulated drive uses. Locks, open files and
 * access modes are kept here; the host only deals with block numbers.
 *
 * Mount it like a file system (DOSDriver): Handler = L:celfs-handler,
 * Device/Unit/geometry of the partition, GlobVec = -1. Without the device
 * the handler fails its startup and the partition is left alone.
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
#include <interfaces/exec.h>
#include <interfaces/dos.h>
#include <interfaces/expansion.h>
#include "celeritas_fs.h"

#define VSTRING "celfs-handler 0.1 (29.11.2026) Celeritas"
static const char USED verstag[] = "$VER: " VSTRING;

struct ExecIFace *IExec;
struct DOSIFace *IDOS;
static volatile uint32 *regs;
static struct MsgPort *port;
static struct DosList *volnode;
static uint32 vol, dostype, rootkey, blocksize, blocks_total, blocks_used;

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
    IExec->DebugPrintF("[celfs] startup: fssm %p devnode %p\n", fssm, dn);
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
    rq.w[CF_RQ_A0 + 5] = CF_MOUNT_READONLY;
    int32 e = call(&rq, CF_OP_MOUNT);
    if (e) {
        IExec->DebugPrintF("[celfs] mount failed: %ld\n", e);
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

static void fill_info(struct InfoData *id)
{
    id->id_Reserved1 = 0;
    id->id_Reserved2 = 0;
    id->id_DiskState = ID_DISKSTATE_WRITE_PROTECTED;
    id->id_NumBlocks = blocks_total;
    id->id_NumBlocksUsed = blocks_used;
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
        dir = rootkey;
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
            np += f->size;
            break;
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
        reply64(p64, pkt->dp_Type == ACTION_GET_FILE_POSITION64 ? f->pos : f->size, 0);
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
    case ACTION_FINDUPDATE:
    case ACTION_WRITE:
    case ACTION_DELETE_OBJECT:
    case ACTION_RENAME_OBJECT:
    case ACTION_CREATE_DIR:
    case ACTION_SET_PROTECT:
    case ACTION_SET_COMMENT:
    case ACTION_SET_DATE:
    case ACTION_CHANGE_FILE_SIZE64:
    case ACTION_MAKE_LINK:
    case ACTION_RENAME_DISK:
        r2 = ERROR_DISK_WRITE_PROTECTED;
        break;
    default:
        /* deprecated packets too: DOS then emulates them */
        r2 = ERROR_ACTION_NOT_KNOWN;
        break;
    }
    (void)in;
    IDOS->ReplyPkt(pkt, r1, r2);
}

int32 _start(STRPTR args, int32 len, struct ExecBase *sysbase)
{
    IExec = (struct ExecIFace *)sysbase->MainInterface;
    IExec->DebugPrintF("[celfs] %s starting\n", VSTRING);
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
