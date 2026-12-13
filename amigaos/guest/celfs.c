/*
 * celfs-handler: an AmigaDOS file system whose file system work is done by
 * the host (QEMU device celeritas-fs, PCI 1b36:00d0): the host reads and
 * writes the FFS partition of the same disk image the emulated drive uses.
 * Locks, open files and access modes are kept here; the host only deals
 * with block numbers.
 *
 * dos.library calls it through a file system vector port (dos/filehandler.h,
 * DOS 53.95+): Lock(), Open(), Read(), ExamineDir() and the rest run in the
 * caller's own task, each a single call to the host, with no DOS packet and
 * no task switch. DOS packets sent directly to the port (old programs) are
 * still answered by the handler process. With the global environment
 * variable "celfs-packets" set when the handler starts, it uses packets only.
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
#include <interfaces/utility.h>
#include <dos/notify.h>
#include <interfaces/expansion.h>
#include <stdarg.h>
#include <stddef.h>
#include "celeritas_fs.h"

#ifndef ACTION_DIE
#define ACTION_DIE 5 /* dos/obsolete.h; ACTION_SHUTDOWN replaces it */
#endif

#define VSTRING "celfs-handler 0.17 (13.12.2026) Celeritas"
static const char USED verstag[] = "$VER: " VSTRING;

struct ExecIFace *IExec;
struct DOSIFace *IDOS;
/* the devices, one per drive done by the host (0.13: any number) */
#define CF_MAXDEV 16
static volatile uint32 *devs[CF_MAXDEV];
static int ndevs;
static BPTR ffs_seglist;      /* the FastFileSystem we stand in for (module use) */
/* the handler's hand-made segment (module use; see libInit) */
static struct {
    uint32 size; /* the segment size, at offset -4 */
    struct PseudoSegList ps;
} __attribute__((aligned(8))) handler_seg;

/*
 * One mounted volume. Each handler process has its own (the Kickstart
 * module's handlers share one data segment); vector-port calls find it
 * through FSV.FSPrivate. Everything in it is used under 'sem'.
 */
struct Vol {
    volatile uint32 *regs; /* the device of this volume's drive */
    struct MsgPort *port; /* the vector port's message port, or pr_MsgPort */
    struct FileSystemVectorPort *vp;
    struct SignalSemaphore *sem;
    struct DosList *volnode;
    uint32 vol, dostype, rootkey, blocksize, blocks_total, blocks_used;
    BOOL writable;
    BOOL ndos;      /* the partition holds no (known) file system: Format it */
    uint32 inhibit; /* Inhibit() count: no disk access while > 0 */
    struct MinList files;
    struct Info *batch; /* directory entries from CF_OP_DIRBATCH */
    struct MinList nreqs; /* notification requests (struct NReq) */
    uint32 nnreqs;
    uint32 notify_busy; /* notify() walks the list: requests ended meanwhile
                           (a hook may call EndNotify) are freed after it */
    BOOL fastcall; /* a change through a fast path (dos.library bypassed) */
    /* notification hooks a fast-path change fires: called by fast_end()
       after v->sem is released (a hook that waits for another process
       using this volume would deadlock otherwise) */
    uint32 nhooks;
    struct {
        struct Hook *hook;
        int32 action;
        char name[112];
    } hookq[8];
    BOOL dead;     /* shut down (ACTION_SHUTDOWN): the process ends */
    uint32 inh_id[4]; /* the volume's identity when it was inhibited */
    struct DeviceNode *devnode;
    BOOL nobatch;       /* the host has no CF_OP_DIRBATCH */
    uint32 nlocks;
    BPTR locklist; /* our locks, chained through fl_Link */
};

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

static int32 call_dev(volatile uint32 *regs, uint32 vol, struct Req *rq, uint32 op)
{
    rq->w[CF_RQ_OP] = op;
    rq->w[CF_RQ_VOL] = vol;
    rq->w[CF_RQ_ERROR] = ERROR_ACTION_NOT_KNOWN;
    __asm__ volatile("sync" ::: "memory");
    regs[CF_REG_CALL / 4] = (uint32)rq;
    __asm__ volatile("sync" ::: "memory");
    return (int32)rq->w[CF_RQ_ERROR];
}

static int32 call(struct Vol *v, struct Req *rq, uint32 op)
{
    if (v->dead) {
        /* dismounted: its host slot may belong to another partition now
           (a caller that found the port before the dismount) */
        return ERROR_DEVICE_NOT_MOUNTED;
    }
    return call_dev(v->regs, v->vol, rq, op);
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
_Static_assert(sizeof(struct Info) == CF_IN_BYTES, "struct Info is the host's CFInfo");

static int32 h_locate(struct Vol *v, uint32 dir, const char *name, uint32 *key)
{
    struct Req rq;
    clear(&rq);
    rq.w[CF_RQ_A0] = dir;
    rq.w[CF_RQ_NAME] = (uint32)name;
    int32 e = call(v, &rq, CF_OP_LOCATE);
    *key = rq.w[CF_RQ_R0];
    return e;
}

/* the key of the entry itself: a hard link at the end is not followed */
static int32 h_locate_entry(struct Vol *v, uint32 dir, const char *name, uint32 *key)
{
    struct Req rq;
    clear(&rq);
    rq.w[CF_RQ_A0] = dir;
    rq.w[CF_RQ_A0 + 1] = 1;
    rq.w[CF_RQ_NAME] = (uint32)name;
    int32 e = call(v, &rq, CF_OP_LOCATE);
    *key = rq.w[CF_RQ_R0];
    return e;
}

static int32 h_examine(struct Vol *v, uint32 key, struct Info *in)
{
    struct Req rq;
    clear(&rq);
    rq.w[CF_RQ_A0] = key;
    rq.w[CF_RQ_BUF] = (uint32)in;
    return call(v, &rq, CF_OP_EXAMINE);
}

static int32 h_parent(struct Vol *v, uint32 key, uint32 *parent)
{
    struct Req rq;
    clear(&rq);
    rq.w[CF_RQ_A0] = key;
    int32 e = call(v, &rq, CF_OP_PARENT);
    *parent = rq.w[CF_RQ_R0];
    return e;
}

/* as h_locate, for Lock, Open and Examine: a soft link at the end gives
   ERROR_IS_SOFT_LINK, so that dos.library follows it (as with FFS) */
static int32 h_locate_obj(struct Vol *v, uint32 dir, const char *name, uint32 *key)
{
    int32 e = h_locate(v, dir, name, key);
    if (!e) {
        struct Info in;
        if (h_examine(v, *key, &in) == 0 && (int32)in.w[CF_IN_TYPE] == ST_SOFTLINK) {
            e = ERROR_IS_SOFT_LINK;
        }
    }
    return e;
}

/* ---- locks and open files ---- */

struct OpenFile {
    struct MinNode node;
    uint32 key;
    int32 mode; /* SHARED_LOCK / EXCLUSIVE_LOCK */
    BOOL noread; /* read-protected: Read() fails (Open() does not, as with FFS) */
    int64 pos;
    int64 size;
    BOOL changed; /* created, truncated or written: notify at close */
    BOOL created; /* made by this Open(): the notification at close is an ADD */
};

/* is key used by a lock or an open file (exclusive_only: by an exclusive one) */
static BOOL key_in_use(struct Vol *v, uint32 key, BOOL exclusive_only, BPTR skip_lock)
{
    for (BPTR b = v->locklist; b;) {
        struct Lock *l = BADDR(b);
        if (b != skip_lock && (uint32)l->fl_Key == key && (!exclusive_only || l->fl_Access == EXCLUSIVE_LOCK)) {
            return TRUE;
        }
        b = l->fl_Link;
    }
    for (struct MinNode *n = v->files.mlh_Head; n->mln_Succ; n = n->mln_Succ) {
        struct OpenFile *f = (struct OpenFile *)n;
        if (f->key == key && (!exclusive_only || f->mode == EXCLUSIVE_LOCK)) {
            return TRUE;
        }
    }
    return FALSE;
}

static struct Lock *new_lock(struct Vol *v, uint32 key, int32 mode, int32 *err)
{
    /* the root is never locked exclusively (as FFS) */
    if (mode == EXCLUSIVE_LOCK && key == v->rootkey) {
        *err = ERROR_OBJECT_IN_USE;
        return NULL;
    }
    if (mode == EXCLUSIVE_LOCK ? key_in_use(v, key, FALSE, 0) : key_in_use(v, key, TRUE, 0)) {
        *err = ERROR_OBJECT_IN_USE;
        return NULL;
    }
    struct Lock *l = IDOS->AllocDosObjectTags(DOS_LOCK, TAG_END);
    if (!l) {
        *err = ERROR_NO_FREE_STORE;
        return NULL;
    }
    l->fl_Key = key;
    l->fl_Access = mode == EXCLUSIVE_LOCK ? EXCLUSIVE_LOCK : SHARED_LOCK;
    l->fl_Port = v->port;
    l->fl_Volume = MKBADDR(v->volnode);
    l->fl_Link = v->locklist;
    v->locklist = MKBADDR(l);
    v->nlocks++;
    return l;
}

/* a lock on a directory is always shared (DOS 53+) */
/* exclusive locks: on files and directories alike, refused while anything
   else uses the object (as FFS 53 does) */
static struct Lock *new_lock_obj(struct Vol *v, uint32 key, int32 mode, int32 *err)
{
    return new_lock(v, key, mode, err);
}

static int32 free_lock(struct Vol *v, struct Lock *lk)
{
    if (!lk) {
        return 0;
    }
    BPTR b = MKBADDR(lk);
    BPTR *pp = &v->locklist;
    while (*pp && *pp != b) {
        pp = &((struct Lock *)BADDR(*pp))->fl_Link;
    }
    if (!*pp) {
        return ERROR_INVALID_LOCK;
    }
    *pp = lk->fl_Link;
    v->nlocks--;
    IDOS->FreeDosObject(DOS_LOCK, lk);
    return 0;
}

/* the key a lock refers to (no lock = root) */
static uint32 lkey(struct Vol *v, const struct Lock *l)
{
    return l ? (uint32)l->fl_Key : v->rootkey;
}

/* ---- ExamineData ---- */

/* the link target of a soft link (empty when it can't be read) */
static void link_of_key(struct Vol *v, uint32 key, char *link, uint32 size)
{
    struct Req rq;
    clear(&rq);
    rq.w[CF_RQ_A0] = key;
    rq.w[CF_RQ_BUF] = (uint32)link;
    rq.w[CF_RQ_LEN] = size;
    if (call(v, &rq, CF_OP_READLINK)) {
        link[0] = 0;
    }
}

/* ExamineData's Link for an entry (as FFS): a soft link's text, a hard
   link's target object name, else empty */
static void link_of_entry(struct Vol *v, const struct Info *in, char *link, uint32 size)
{
    link[0] = 0;
    if ((int32)in->w[CF_IN_TYPE] == ST_SOFTLINK) {
        link_of_key(v, in->w[CF_IN_KEY], link, size);
    } else if (in->w[CF_IN_REALKEY] != in->w[CF_IN_KEY]) {
        struct Info t;
        if (!h_examine(v, in->w[CF_IN_REALKEY], &t)) {
            scopy(link, t.name, size);
        }
    }
}

/* the fields of an ExamineData from the host's answer; the string buffers
   are already there and sized */
static void fill_exd(struct ExamineData *d, const struct Info *in, const char *link)
{
    int32 type = (int32)in->w[CF_IN_TYPE];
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
}

/*
 * ExamineData that ExamineObject() hands out are freed by the caller with
 * FreeDosObject(). Allocating one costs about 50 us in the guest, so ours
 * (made with room for any name and comment, marked through FSPrivate) go
 * back into a cache instead (fast_FreeDosObject) and are used again.
 */
#define EXD_CACHE_SIZE 256 /* name, comment and link room of a cached one */
#define EXD_CACHE_MAX  64
static const char exd_mark[] = "celfs";
static struct ExamineData *exd_cache[EXD_CACHE_MAX];
static uint32 exd_cached;
static uint32 st_exd_hit, st_exd_back;
static BOOL exd_cache_on; /* the FreeDosObject() hook is in */

static struct ExamineData *cached_exd(void)
{
    struct ExamineData *d = NULL;
    IExec->Forbid();
    if (exd_cached) {
        d = exd_cache[--exd_cached];
        st_exd_hit++;
    }
    IExec->Permit();
    if (!d) {
        d = IDOS->AllocDosObjectTags(DOS_EXAMINEDATA, ADO_ExamineData_NameSize, EXD_CACHE_SIZE,
                                     ADO_ExamineData_CommentSize, EXD_CACHE_SIZE, ADO_ExamineData_LinkSize,
                                     EXD_CACHE_SIZE, TAG_END);
        if (!d) {
            return NULL;
        }
        d->FSPrivate = (APTR)exd_mark;
    }
    d->EXDinfo = 0;
    d->EXDinfo2 = 0;
    return d;
}

/* TRUE: taken back into the cache */
static BOOL uncache_exd(struct ExamineData *d)
{
    if (!d || d->FSPrivate != (APTR)exd_mark) {
        return FALSE;
    }
    BOOL kept = FALSE;
    IExec->Forbid();
    if (exd_cached < EXD_CACHE_MAX) {
        st_exd_back++;
        exd_cache[exd_cached++] = d;
        kept = TRUE;
    }
    IExec->Permit();
    return kept;
}

static struct ExamineData *make_exd(struct Vol *v, const struct Info *in, uint32 key, APTR ctx)
{
    char link[512];
    link_of_entry(v, in, link, sizeof link);
    uint32 nsize = slen(in->name) + 1, csize = slen(in->comment) + 1, lsize = slen(link) + 1;
    struct ExamineData *d;
    if (!ctx && exd_cache_on && nsize <= EXD_CACHE_SIZE && csize <= EXD_CACHE_SIZE && lsize <= EXD_CACHE_SIZE) {
        d = cached_exd();
    } else if (ctx) {
        d = IDOS->AllocDosObjectTags(DOS_EXAMINEDATA, ADO_ExamineData_NameSize, nsize,
                                     ADO_ExamineData_CommentSize, csize, ADO_ExamineData_LinkSize, lsize,
                                     ADO_ExamineDir_Context, ctx, TAG_END);
    } else {
        d = IDOS->AllocDosObjectTags(DOS_EXAMINEDATA, ADO_ExamineData_NameSize, nsize,
                                     ADO_ExamineData_CommentSize, csize, ADO_ExamineData_LinkSize, lsize,
                                     TAG_END);
    }
    if (!d) {
        return NULL;
    }
    fill_exd(d, in, link);
    return d;
}

static struct ExamineData *examine_key(struct Vol *v, uint32 key, int32 *err, APTR ctx)
{
    struct Info in;
    *err = h_examine(v, key, &in);
    if (*err) {
        return NULL;
    }
    if (key == v->rootkey) {
        /* the root shows the volume name */
        in.w[CF_IN_TYPE] = ST_ROOT;
    }
    struct ExamineData *d = make_exd(v, &in, key, ctx);
    if (!d) {
        *err = ERROR_NO_FREE_STORE;
    }
    return d;
}

/* refills the directory context's FreshNodeList */
static int32 examine_dir(struct Vol *v, struct PRIVATE_ExamineDirContext *ctx, int32 *err)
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
    uint32 dir = lkey(v, ctx->ReferenceLock);
    if (ctx->FSPrivate[0] == 0) {
        ctx->FSPrivate[0] = 1;
        ctx->FSPrivate[1] = 0;
        ctx->FSPrivate[2] = 0;
        ctx->FSPrivate[3] = 0;
    }
    /* a scan's first batch is small: MatchFirst() and the like often need
       only the first entry */
    uint32 want = ctx->FSPrivate[3] ? 64 : 8;
    ctx->FSPrivate[3] = 1;
    if (v->batch && !v->nobatch) {
        struct Req rq;
        clear(&rq);
        rq.w[CF_RQ_A0] = dir;
        rq.w[CF_RQ_A0 + 1] = ctx->FSPrivate[1];
        rq.w[CF_RQ_A0 + 2] = ctx->FSPrivate[2];
        rq.w[CF_RQ_BUF] = (uint32)v->batch;
        rq.w[CF_RQ_LEN] = want;
        int32 e = call(v, &rq, CF_OP_DIRBATCH);
        if (e != ERROR_ACTION_NOT_KNOWN) {
            if (e) {
                ctx->FSPrivate[0] = 2;
                *err = e;
                return FALSE;
            }
            ctx->FSPrivate[1] = rq.w[CF_RQ_R0];
            ctx->FSPrivate[2] = rq.w[CF_RQ_R0 + 1];
            if (rq.w[CF_RQ_R0 + 2] < want) {
                ctx->FSPrivate[0] = 2; /* that was all: no call just to hear it */
            }
            for (uint32 i = 0; i < rq.w[CF_RQ_R0 + 2]; i++) {
                struct ExamineData *d = make_exd(v, &v->batch[i], v->batch[i].w[CF_IN_KEY], ctx);
                if (!d) {
                    *err = ERROR_NO_FREE_STORE;
                    return FALSE;
                }
                IExec->AddTail((struct List *)&ctx->FreshNodeList, (struct Node *)d);
            }
            return DOSTRUE;
        }
        v->nobatch = TRUE; /* an older host: one entry per call */
    }
    for (uint32 i = 0; i < want; i++) {
        struct Req rq;
        struct Info in;
        clear(&rq);
        rq.w[CF_RQ_A0] = dir;
        rq.w[CF_RQ_A0 + 1] = ctx->FSPrivate[1];
        rq.w[CF_RQ_A0 + 2] = ctx->FSPrivate[2];
        rq.w[CF_RQ_BUF] = (uint32)&in;
        int32 e = call(v, &rq, CF_OP_DIRNEXT);
        if (e) {
            ctx->FSPrivate[0] = 2;
            *err = e;
            return FALSE;
        }
        ctx->FSPrivate[1] = rq.w[CF_RQ_R0];
        ctx->FSPrivate[2] = rq.w[CF_RQ_R0 + 1];
        struct ExamineData *d = make_exd(v, &in, in.w[CF_IN_KEY], ctx);
        if (!d) {
            *err = ERROR_NO_FREE_STORE;
            return FALSE;
        }
        IExec->AddTail((struct List *)&ctx->FreshNodeList, (struct Node *)d);
    }
    return DOSTRUE;
}

/* ---- file operations (shared by packets and vectors; under v->sem) ---- */

/* protection bits that deny (FFS stores rwed inverted) */
#define PROT_NO_WRITE (1 << 2)
#define PROT_NO_READ  (1 << 3)

/* the guest's current date into a3..a5 */
static void stamp(struct Req *rq)
{
    struct DateStamp ds;
    IDOS->DateStamp(&ds);
    rq->w[CF_RQ_A0 + 3] = ds.ds_Days;
    rq->w[CF_RQ_A0 + 4] = ds.ds_Minute;
    rq->w[CF_RQ_A0 + 5] = ds.ds_Tick;
}

static uint32 volume_used(struct Vol *v)
{
    struct Req rq;
    struct Info in;
    clear(&rq);
    rq.w[CF_RQ_BUF] = (uint32)&in;
    if (call(v, &rq, CF_OP_VOLINFO) == 0) {
        v->blocks_used = in.w[CF_IN_BLOCKS];
    }
    return v->blocks_used;
}

static int64 file_size(struct Vol *v, uint32 key)
{
    struct Info in;
    if (h_examine(v, key, &in)) {
        return -1;
    }
    return (int64)in.w[CF_IN_SIZEHI] << 32 | in.w[CF_IN_SIZELO];
}

/* a host call with a name (path) relative to dir */
static int32 name_call(struct Vol *v, uint32 op, uint32 dir, const char *name, uint32 a1, uint32 *r0)
{
    struct Req rq;
    clear(&rq);
    rq.w[CF_RQ_A0] = dir;
    rq.w[CF_RQ_A0 + 1] = a1;
    rq.w[CF_RQ_NAME] = (uint32)name;
    stamp(&rq);
    int32 e = call(v, &rq, op);
    if (r0) {
        *r0 = rq.w[CF_RQ_R0];
    }
    return e;
}

static int32 key_call(struct Vol *v, uint32 op, uint32 key, uint32 a1, const char *name)
{
    struct Req rq;
    clear(&rq);
    rq.w[CF_RQ_A0] = key;
    rq.w[CF_RQ_A0 + 1] = a1;
    rq.w[CF_RQ_NAME] = (uint32)name;
    stamp(&rq);
    return call(v, &rq, op);
}

/* ---- notification ----
 * celfs does notification itself (FSAddNotify), so that changes made
 * through its fast paths, which bypass dos.library, are seen. The rules
 * are dos.library's own (recorded with notifytest): a change of object
 * NAME in directory DIR notifies the requests on that object and the
 * requests on DIR; a file's contents notify once, when it is closed after
 * being created, truncated or written.
 */
struct NReq {
    struct MinNode node;
    struct NotifyRequest *nr;
    uint32 parent;   /* directory key; 0 while the directory does not exist */
    uint32 objkey;   /* the object's key when it is a directory, else 0 */
    BOOL root;       /* the request is on the volume's root */
    BOOL missed;     /* a change came while WAIT_REPLY held the message back */
    BOOL dosonly;    /* NRF_DOS_NOTIFY_ONLY: dos.library's own request, notified
                        here only for changes that bypass it (fast_StartNotify) */
    uint32 outstanding; /* dosonly: messages sent and not yet replied */
    BOOL gone;       /* ended during a notify() walk: freed after it */
    char name[112];  /* the object's name in parent */
    char path[256];  /* the path below the root, for resolving again */
};

static struct UtilityIFace *IUtility;

/* request n ends (the caller holds v->sem): freed now, or after the walk
   that is in progress (a notification hook that calls EndNotify) */
static void nreq_end(struct Vol *v, struct NReq *n)
{
    v->nnreqs--;
    if (v->notify_busy) {
        n->gone = TRUE;
        n->nr = NULL; /* matches nothing any more */
        return;
    }
    IExec->Remove((struct Node *)n);
    IExec->FreeVec(n);
}

static int nameeq(const char *a, const char *b)
{
    for (;; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'a' && x <= 'z') {
            x -= 32;
        }
        if (y >= 'a' && y <= 'z') {
            y -= 32;
        }
        if ((uint8)x >= 0xe0 && (uint8)x <= 0xfe && (uint8)x != 0xf7) {
            x -= 32;
        }
        if ((uint8)y >= 0xe0 && (uint8)y <= 0xfe && (uint8)y != 0xf7) {
            y -= 32;
        }
        if (x != y) {
            return 0;
        }
        if (!x) {
            return 1;
        }
    }
}

/* finds the request's directory and object again (they may have appeared) */
static void nreq_resolve(struct Vol *v, struct NReq *n)
{
    n->parent = n->objkey = 0;
    if (n->root) {
        n->objkey = v->rootkey;
        return;
    }
    uint32 len = slen(n->path), cut = len;
    while (cut > 0 && n->path[cut - 1] != '/') {
        cut--;
    }
    scopy(n->name, n->path + cut, sizeof n->name);
    if (cut == 0) {
        n->parent = v->rootkey;
    } else {
        char pp[256];
        scopy(pp, n->path, cut); /* without the '/' */
        uint32 k;
        struct Info in;
        if (h_locate(v, v->rootkey, pp, &k) || h_examine(v, k, &in) || (int32)in.w[CF_IN_TYPE] <= 0 ||
            (int32)in.w[CF_IN_TYPE] == ST_SOFTLINK) {
            return;
        }
        n->parent = k;
    }
    uint32 k;
    struct Info in;
    if (!h_locate(v, n->parent, n->name, &k) && !h_examine(v, k, &in) && (int32)in.w[CF_IN_TYPE] > 0 &&
        (int32)in.w[CF_IN_TYPE] != ST_SOFTLINK) {
        n->objkey = k;
    }
}

/* 'name': the entry that was added, changed or removed (a hook gets it in
   nhm_Name, as from dos.library) */
static void nreq_fire(struct Vol *v, struct NReq *n, int32 action, const char *name)
{
    struct NotifyRequest *nr = n->nr;
    if (nr->nr_Flags & NRF_SEND_MESSAGE) {
        if ((nr->nr_Flags & NRF_WAIT_REPLY) && (n->dosonly ? n->outstanding : nr->nr_MsgCount)) {
            n->missed = TRUE; /* sent when the outstanding one comes back */
            return;
        }
        /* AllocVec memory: should dos.library's EndNotify free a message
           of its own (NRF_DOS_NOTIFY_ONLY) request still queued at the
           client instead of replying it, FreeVec from any task is right;
           a reply comes back here and is freed in notify_replied */
        struct NotifyMessage *m =
            IExec->AllocVecTags(sizeof *m, AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_END);
        if (!m) {
            return;
        }
        m->nm_ExecMessage.mn_Node.ln_Type = NT_MESSAGE;
        m->nm_ExecMessage.mn_ReplyPort = v->port;
        m->nm_ExecMessage.mn_Length = sizeof *m;
        m->nm_Class = NOTIFY_CLASS;
        m->nm_Code = NOTIFY_CODE;
        m->nm_NReq = nr;
        if (n->dosonly) {
            n->outstanding++; /* nr_MsgCount is dos.library's for this one */
        } else {
            nr->nr_MsgCount++;
        }
        IExec->PutMsg(nr->nr_stuff.nr_Msg.nr_Port, &m->nm_ExecMessage);
    } else if (nr->nr_Flags & NRF_SEND_SIGNAL) {
        IExec->Signal(nr->nr_stuff.nr_Signal.nr_Task, 1UL << nr->nr_stuff.nr_Signal.nr_SignalNum);
    } else if (nr->nr_Flags & NRF_CALL_HOOK) {
        if (!IUtility) {
            struct Library *ub = IExec->OpenLibrary("utility.library", 50);
            if (ub) {
                IUtility = (struct UtilityIFace *)IExec->GetInterface(ub, "main", 1, NULL);
            }
        }
        if (IUtility && nr->nr_stuff.nr_CallHook.nr_Hook) {
            if (v->fastcall && v->nhooks < sizeof v->hookq / sizeof v->hookq[0]) {
                v->hookq[v->nhooks].hook = nr->nr_stuff.nr_CallHook.nr_Hook;
                v->hookq[v->nhooks].action = action;
                scopy(v->hookq[v->nhooks].name, name ? name : "", sizeof v->hookq[0].name);
                v->nhooks++;
                return;
            }
            struct NotifyHookMsg hm = {sizeof hm, action, name};
            /* the 'reserved' argument is 0 from file systems */
            IUtility->CallHookPkt(nr->nr_stuff.nr_CallHook.nr_Hook, NULL, &hm);
        }
    }
}

/* object 'name' in directory 'dir' was added, changed or removed (the
   caller holds v->sem); name may be a path below dir */
static void notify(struct Vol *v, uint32 dir, const char *name, int32 action)
{
    if (!v->nnreqs || !name) {
        return;
    }
    const char *last = name;
    for (const char *q = name; *q; q++) {
        if (*q == '/' || *q == ':') {
            last = q + 1;
        }
    }
    if (last != name) {
        /* a path: the directory it ends in */
        char pp[256];
        uint32 cut = (uint32)(last - name);
        if (cut >= sizeof pp) {
            return;
        }
        scopy(pp, name, cut); /* without the last separator */
        uint32 k;
        if (name[cut - 1] == ':') {
            dir = v->rootkey;
        } else if (h_locate(v, dir, pp, &k)) {
            return;
        } else {
            dir = k;
        }
    }
    v->notify_busy++;
    for (struct MinNode *nd = v->nreqs.mlh_Head; nd->mln_Succ; nd = nd->mln_Succ) {
        struct NReq *n = (struct NReq *)nd;
        if (n->gone || (n->dosonly && !v->fastcall)) {
            continue; /* ended; or dos.library notifies it itself */
        }
        if (!n->parent && !n->root) {
            nreq_resolve(v, n);
        }
        BOOL self = !n->root && n->parent == dir && nameeq(n->name, last);
        if (self || (n->objkey && n->objkey == dir)) {
            /* the object itself, or an entry of the directory it is */
            nreq_fire(v, n, action, last);
            if (self && !n->gone) {
                nreq_resolve(v, n);
            }
        }
    }
    if (--v->notify_busy == 0) {
        for (struct MinNode *nd = v->nreqs.mlh_Head, *nx; (nx = nd->mln_Succ); nd = nx) {
            if (((struct NReq *)nd)->gone) {
                IExec->Remove((struct Node *)nd);
                IExec->FreeVec(nd);
            }
        }
    }
}

/* the change of an object known by key (a file closed after writing) */
static void notify_key(struct Vol *v, uint32 key, int32 action)
{
    uint32 par;
    struct Info in;
    if (!v->nnreqs || key == v->rootkey || h_parent(v, key, &par) || h_examine(v, key, &in)) {
        return;
    }
    notify(v, par, in.name, action);
}

/* a request on 'full' (a path; anything up to a colon is the volume) */
static struct NReq *nreq_add(struct Vol *v, struct NotifyRequest *nr, const char *full)
{
    struct NReq *n = IExec->AllocVecTags(sizeof *n, AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_END);
    if (!n) {
        return NULL;
    }
    n->nr = nr;
    const char *rest = full;
    for (const char *q = full; *q; q++) {
        if (*q == ':') {
            rest = q + 1;
        }
    }
    scopy(n->path, rest, sizeof n->path);
    uint32 l = slen(n->path);
    while (l && n->path[l - 1] == '/') {
        n->path[--l] = 0;
    }
    n->root = l == 0;
    nreq_resolve(v, n);
    IExec->AddTail((struct List *)&v->nreqs, (struct Node *)n);
    v->nnreqs++;
    return n;
}

static int32 do_add_notify(struct Vol *v, struct NotifyRequest *nr)
{
    if (nr->nr_Flags & NRF_DOS_NOTIFY_ONLY) {
        return ERROR_ACTION_NOT_KNOWN;
    }
    const char *full = nr->nr_FullName ? (const char *)nr->nr_FullName : (const char *)nr->nr_Name;
    struct NReq *n = nreq_add(v, nr, full);
    if (!n) {
        return ERROR_NO_FREE_STORE;
    }
    nr->nr_FSPrivate = n;
    nr->nr_MsgCount = 0;
    if (nr->nr_Flags & NRF_NOTIFY_INITIAL) {
        nreq_fire(v, n, NHM_ACTION_INITIAL, n->name);
    }
    return 0;
}

static int32 do_remove_notify(struct Vol *v, struct NotifyRequest *nr)
{
    for (struct MinNode *nd = v->nreqs.mlh_Head; nd->mln_Succ; nd = nd->mln_Succ) {
        struct NReq *n = (struct NReq *)nd;
        if (n->nr == nr && !n->dosonly) {
            nreq_end(v, n);
            nr->nr_FSPrivate = NULL;
            return 0;
        }
    }
    return 0;
}

/* a notification message came back (in the handler process) */
static void notify_replied(struct Vol *v, struct NotifyMessage *m)
{
    IExec->ObtainSemaphore(v->sem);
    for (struct MinNode *nd = v->nreqs.mlh_Head; nd->mln_Succ; nd = nd->mln_Succ) {
        struct NReq *n = (struct NReq *)nd;
        if (n->gone || n->nr != m->nm_NReq) {
            continue;
        }
        uint32 *count = n->dosonly ? &n->outstanding : &n->nr->nr_MsgCount;
        if (*count) {
            (*count)--;
            if (n->missed && !*count) {
                /* the change that came meanwhile: one message for it */
                n->missed = FALSE;
                nreq_fire(v, n, NHM_ACTION_CHANGE, n->name);
            }
            break;
        }
    }
    IExec->ReleaseSemaphore(v->sem);
    IExec->FreeVec(m);
}

static struct OpenFile *open_file(struct Vol *v, uint32 key, int32 mode, int32 *err)
{
    struct Info in;
    *err = h_examine(v, key, &in);
    if (*err) {
        return NULL;
    }
    int32 type = (int32)in.w[CF_IN_TYPE];
    if (type == ST_SOFTLINK) {
        *err = ERROR_IS_SOFT_LINK;
        return NULL;
    }
    if (type >= 0) {
        *err = ERROR_OBJECT_WRONG_TYPE;
        return NULL;
    }
    uint32 real = in.w[CF_IN_REALKEY];
    if (mode == EXCLUSIVE_LOCK ? key_in_use(v, real, FALSE, 0) : key_in_use(v, real, TRUE, 0)) {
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
    f->noread = (in.w[CF_IN_PROTECT] & PROT_NO_READ) != 0;
    f->pos = 0;
    f->size = (int64)in.w[CF_IN_SIZEHI] << 32 | in.w[CF_IN_SIZELO];
    IExec->AddTail((struct List *)&v->files, (struct Node *)f);
    return f;
}

static void close_file(struct Vol *v, struct OpenFile *f)
{
    IExec->Remove((struct Node *)f);
    if (f->changed) {
        notify_key(v, f->key, f->created ? NHM_ACTION_ADD : NHM_ACTION_CHANGE);
    }
    IExec->FreeVec(f);
}

/* opens an existing file for reading (MODE_OLDFILE) */
static struct OpenFile *open_read(struct Vol *v, uint32 dir, const char *name, int32 *err)
{
    uint32 key;
    struct Info in;
    *err = h_locate_obj(v, dir, name, &key);
    if (*err) {
        return NULL;
    }
    (void)in;
    return open_file(v, key, SHARED_LOCK, err);
}

/* opens (and creates) a file for MODE_NEWFILE / MODE_READWRITE */
static struct OpenFile *open_write(struct Vol *v, uint32 dir, const char *name, BOOL truncate, int32 *err)
{
    uint32 key;
    if (!v->writable) {
        *err = ERROR_DISK_WRITE_PROTECTED;
        return NULL;
    }
    int32 e = h_locate(v, dir, name, &key);
    BOOL created = FALSE;
    if (e == ERROR_OBJECT_NOT_FOUND) {
        e = name_call(v, CF_OP_CREATE, dir, name, (uint32)ST_FILE, &key);
        if (e) {
            *err = e;
            return NULL;
        }
        created = TRUE;
    } else if (e) {
        *err = e;
        return NULL;
    } else {
        struct Info in;
        e = h_examine(v, key, &in);
        if (!e && (int32)in.w[CF_IN_TYPE] == ST_SOFTLINK) {
            e = ERROR_IS_SOFT_LINK;
        }
        if (!e && (int32)in.w[CF_IN_TYPE] >= 0) {
            e = ERROR_OBJECT_WRONG_TYPE;
        }
        if (!e && (in.w[CF_IN_PROTECT] & PROT_NO_WRITE)) {
            e = ERROR_WRITE_PROTECTED;
        }
        if (!e && truncate && key_in_use(v, in.w[CF_IN_REALKEY], FALSE, 0)) {
            e = ERROR_OBJECT_IN_USE;
        }
        if (e) {
            *err = e;
            return NULL;
        }
    }
    struct OpenFile *f = open_file(v, key, truncate ? EXCLUSIVE_LOCK : SHARED_LOCK, err);
    if (f && (created || truncate)) {
        f->changed = TRUE;
        f->created = created;
    }
    if (f && truncate && f->size) {
        struct Req rq;
        clear(&rq);
        rq.w[CF_RQ_A0] = f->key;
        stamp(&rq);
        *err = call(v, &rq, CF_OP_SETSIZE);
        if (*err) {
            close_file(v, f);
            return NULL;
        }
        f->size = 0;
    }
    return f;
}

/* opens the file of a lock, which the open file then takes over (it is
   freed on success and stays valid on failure) */
static struct OpenFile *open_from_lock(struct Vol *v, struct Lock *l, int32 *err)
{
    uint32 key = lkey(v, l);
    int32 mode = l ? l->fl_Access : SHARED_LOCK;
    /* the lock itself must not count as a user of the object */
    BPTR b = MKBADDR(l), *pp = &v->locklist;
    while (l && *pp && *pp != b) {
        pp = &((struct Lock *)BADDR(*pp))->fl_Link;
    }
    BOOL listed = l && *pp;
    if (listed) {
        *pp = l->fl_Link;
    }
    struct OpenFile *f = open_file(v, key, mode, err);
    if (listed) {
        l->fl_Link = v->locklist;
        v->locklist = b;
    }
    if (f && l) {
        free_lock(v, l);
    }
    return f;
}

static void fh_set(struct FileHandle *fh, struct OpenFile *f)
{
    fh->fh_Arg1 = (BPTR)f; /* as given in packets */
    fh->fh_Arg2 = f;       /* for vector calls */
    fh->fh_Interactive = 0;
}

/* the OpenFile of a file handle (vector calls) */
static struct OpenFile *fh_file(struct FileHandle *fh)
{
    return fh->fh_Arg2 ? fh->fh_Arg2 : (struct OpenFile *)fh->fh_Arg1;
}

/* reads and writes go to the host in pieces of at most this much: one
   host call holds QEMU's global lock, so it must not take long */
#define IO_PIECE (1UL << 20)

static int32 do_read(struct Vol *v, struct OpenFile *f, APTR buf, int32 len, int32 *err)
{
    if (f->noread) {
        *err = ERROR_READ_PROTECTED;
        return -1;
    }
    int32 total = 0;
    *err = 0;
    do {
        uint32 piece = (uint32)(len - total) > IO_PIECE ? IO_PIECE : (uint32)(len - total);
        struct Req rq;
        clear(&rq);
        rq.w[CF_RQ_A0] = f->key;
        rq.w[CF_RQ_A0 + 1] = (uint32)(f->pos >> 32);
        rq.w[CF_RQ_A0 + 2] = (uint32)f->pos;
        rq.w[CF_RQ_BUF] = (uint32)((uint8 *)buf + total);
        rq.w[CF_RQ_LEN] = len > 0 ? piece : 0;
        *err = call(v, &rq, CF_OP_READ);
        if (*err) {
            break;
        }
        int32 n = (int32)rq.w[CF_RQ_R0];
        f->pos += n;
        total += n;
        if (n < (int32)piece) {
            break; /* the end of the file */
        }
    } while (total < len);
    return *err && total == 0 ? -1 : total;
}

static int32 do_write(struct Vol *v, struct OpenFile *f, CONST_APTR buf, int32 len, int32 *err)
{
    if (!v->writable) {
        *err = ERROR_DISK_WRITE_PROTECTED;
        return -1;
    }
    int32 total = 0;
    *err = 0;
    do {
        uint32 piece = (uint32)(len - total) > IO_PIECE ? IO_PIECE : (uint32)(len - total);
        struct Req rq;
        clear(&rq);
        rq.w[CF_RQ_A0] = f->key;
        rq.w[CF_RQ_A0 + 1] = (uint32)(f->pos >> 32);
        rq.w[CF_RQ_A0 + 2] = (uint32)f->pos;
        rq.w[CF_RQ_BUF] = (uint32)((const uint8 *)buf + total);
        rq.w[CF_RQ_LEN] = len > 0 ? piece : 0;
        stamp(&rq);
        *err = call(v, &rq, CF_OP_WRITE);
        int32 n = (int32)rq.w[CF_RQ_R0];
        if (n > 0) {
            f->changed = TRUE;
            f->pos += n;
            total += n;
            if (f->pos > f->size) {
                f->size = f->pos;
            }
        }
        if (*err || n < (int32)piece) {
            break;
        }
    } while (total < len);
    return *err && total == 0 ? -1 : total;
}

/* 0 or an error; the position is unchanged on failure */
static int32 do_seek(struct Vol *v, struct OpenFile *f, int32 mode, int64 np)
{
    switch (mode) {
    case OFFSET_CURRENT:
        np += f->pos;
        break;
    case OFFSET_END:
        f->size = file_size(v, f->key);
        np += f->size;
        break;
    }
    if (np > f->size) {
        f->size = file_size(v, f->key);
    }
    if (np < 0 || np > f->size) {
        return ERROR_SEEK_ERROR;
    }
    f->pos = np;
    return 0;
}

static int32 do_setsize(struct Vol *v, struct OpenFile *f, int32 mode, int64 ns)
{
    if (mode == OFFSET_CURRENT) {
        ns += f->pos;
    } else if (mode == OFFSET_END) {
        ns += file_size(v, f->key);
    }
    if (!v->writable) {
        return ERROR_DISK_WRITE_PROTECTED;
    }
    if (ns < 0) {
        return ERROR_SEEK_ERROR;
    }
    /* growing (zeros are written): in steps, each a short host call; from
       the file's real size (another handle may have changed it), so that
       no step ever shrinks it */
    int64 step = file_size(v, f->key);
    if (step < 0 || step > ns) {
        step = ns; /* unknown, or shrinking: one call */
    }
    int32 e = 0;
    do {
        step = ns - step > (int64)(16L << 20) ? step + (16L << 20) : ns;
        struct Req rq;
        clear(&rq);
        rq.w[CF_RQ_A0] = f->key;
        rq.w[CF_RQ_A0 + 1] = (uint32)(step >> 32);
        rq.w[CF_RQ_A0 + 2] = (uint32)step;
        stamp(&rq);
        e = call(v, &rq, CF_OP_SETSIZE);
    } while (!e && step < ns);
    if (e) {
        return e;
    }
    f->changed = TRUE;
    f->size = ns;
    if (f->pos > ns) {
        f->pos = ns;
    }
    return 0;
}

static struct Lock *do_parent(struct Vol *v, uint32 key, int32 *err)
{
    uint32 par;
    if (key == v->rootkey) {
        return NULL; /* the root has no parent: no lock, no error */
    }
    *err = h_parent(v, key, &par);
    return *err ? NULL : new_lock(v, par, SHARED_LOCK, err);
}

static int32 do_delete(struct Vol *v, uint32 dir, const char *name)
{
    uint32 key;
    int32 e;
    if (!v->writable) {
        return ERROR_DISK_WRITE_PROTECTED;
    }
    if ((e = h_locate_entry(v, dir, name, &key)) != 0) {
        return e;
    }
    if (key_in_use(v, key, FALSE, 0)) {
        return ERROR_OBJECT_IN_USE;
    }
    e = name_call(v, CF_OP_DELETE, dir, name, 0, NULL);
    if (!e) {
        notify(v, dir, name, NHM_ACTION_DELETE);
    }
    return e;
}

static int32 do_rename(struct Vol *v, uint32 d1, const char *n1, uint32 d2, const char *n2)
{
    if (!v->writable) {
        return ERROR_DISK_WRITE_PROTECTED;
    }
    struct Req rq;
    clear(&rq);
    rq.w[CF_RQ_A0] = d1;
    rq.w[CF_RQ_A0 + 1] = d2;
    rq.w[CF_RQ_NAME] = (uint32)n1;
    rq.w[CF_RQ_NAME2] = (uint32)n2;
    stamp(&rq);
    int32 e = call(v, &rq, CF_OP_RENAME);
    if (!e) {
        notify(v, d1, n1, NHM_ACTION_DELETE);
        notify(v, d2, n2, NHM_ACTION_ADD);
    }
    return e;
}

static struct Lock *do_mkdir(struct Vol *v, uint32 dir, const char *name, int32 *err)
{
    uint32 key;
    if (!v->writable) {
        *err = ERROR_DISK_WRITE_PROTECTED;
        return NULL;
    }
    *err = name_call(v, CF_OP_CREATE, dir, name, (uint32)ST_USERDIR, &key);
    if (!*err) {
        notify(v, dir, name, NHM_ACTION_ADD);
    }
    return *err ? NULL : new_lock(v, key, SHARED_LOCK, err);
}

enum { ATTR_PROTECT, ATTR_COMMENT, ATTR_DATE };

static int32 do_attr(struct Vol *v, uint32 dir, const char *name, int what, uint32 prot, const char *comment,
                     const struct DateStamp *ds)
{
    uint32 key;
    int32 e;
    if (!v->writable) {
        return ERROR_DISK_WRITE_PROTECTED;
    }
    if ((e = h_locate_entry(v, dir, name, &key)) != 0) {
        return e;
    }
    if (what == ATTR_PROTECT) {
        e = key_call(v, CF_OP_SETPROT, key, prot, NULL);
    } else if (what == ATTR_COMMENT) {
        e = key_call(v, CF_OP_SETCOMMENT, key, 0, comment);
    } else {
        struct Req rq;
        clear(&rq);
        rq.w[CF_RQ_A0] = key;
        rq.w[CF_RQ_A0 + 3] = ds->ds_Days;
        rq.w[CF_RQ_A0 + 4] = ds->ds_Minute;
        rq.w[CF_RQ_A0 + 5] = ds->ds_Tick;
        e = call(v, &rq, CF_OP_SETDATE);
    }
    if (!e) {
        notify(v, dir, name, NHM_ACTION_CHANGE);
    }
    return e;
}

/* hard link to target, or (target NULL) a soft link with the text soft */
static int32 do_link(struct Vol *v, uint32 dir, const char *name, const struct Lock *target, const char *soft)
{
    if (!v->writable) {
        return ERROR_DISK_WRITE_PROTECTED;
    }
    struct Req rq;
    clear(&rq);
    rq.w[CF_RQ_A0] = dir;
    rq.w[CF_RQ_NAME] = (uint32)name;
    if (soft) {
        rq.w[CF_RQ_A0 + 2] = 1;
        rq.w[CF_RQ_NAME2] = (uint32)soft;
    } else {
        if (!target || target->fl_Port != v->port) {
            return ERROR_RENAME_ACROSS_DEVICES;
        }
        rq.w[CF_RQ_A0 + 1] = (uint32)target->fl_Key;
    }
    stamp(&rq);
    int32 e = call(v, &rq, CF_OP_MAKELINK);
    if (!e) {
        notify(v, dir, name, NHM_ACTION_ADD);
    }
    return e;
}

static int32 do_relabel(struct Vol *v, const char *name)
{
    int32 e;
    if (!v->writable) {
        return ERROR_DISK_WRITE_PROTECTED;
    }
    if ((e = key_call(v, CF_OP_RELABEL, 0, 0, name)) != 0) {
        return e;
    }
    /* the volume node's name follows */
    IDOS->LockDosList(LDF_VOLUMES | LDF_WRITE);
    IDOS->RemDosEntry(v->volnode);
    struct DosList *nv = IDOS->MakeDosEntry(name, DLT_VOLUME);
    if (nv) {
        nv->dol_Port = v->volnode->dol_Port;
        nv->dol_misc.dol_volume = v->volnode->dol_misc.dol_volume;
        IDOS->FreeDosEntry(v->volnode);
        v->volnode = nv;
    }
    IDOS->AddDosEntry(v->volnode);
    IDOS->UnLockDosList(LDF_VOLUMES | LDF_WRITE);
    for (BPTR b = v->locklist; b; b = ((struct Lock *)BADDR(b))->fl_Link) {
        ((struct Lock *)BADDR(b))->fl_Volume = MKBADDR(v->volnode);
    }
    return 0;
}

static int32 file_mode(struct Vol *v, struct OpenFile *f, int32 mode)
{
    int32 newmode = mode == EXCLUSIVE_LOCK ? EXCLUSIVE_LOCK : SHARED_LOCK;
    /* exclusive: nobody else may use the object */
    if (newmode == EXCLUSIVE_LOCK) {
        IExec->Remove((struct Node *)f);
        BOOL busy = key_in_use(v, f->key, FALSE, 0);
        IExec->AddTail((struct List *)&v->files, (struct Node *)f);
        if (busy) {
            return ERROR_OBJECT_IN_USE;
        }
    }
    f->mode = newmode;
    return 0;
}

static int32 lock_mode(struct Vol *v, struct Lock *l, int32 mode)
{
    int32 newmode = mode == EXCLUSIVE_LOCK ? EXCLUSIVE_LOCK : SHARED_LOCK;
    if (newmode == EXCLUSIVE_LOCK) {
        /* the root is never locked exclusively (as in new_lock) */
        if ((uint32)l->fl_Key == v->rootkey) {
            return ERROR_OBJECT_IN_USE;
        }
        if (key_in_use(v, (uint32)l->fl_Key, FALSE, MKBADDR(l))) {
            return ERROR_OBJECT_IN_USE;
        }
    }
    l->fl_Access = newmode;
    return 0;
}

static void fill_info(struct Vol *v, struct InfoData *id)
{
    id->id_Reserved1 = 0;
    id->id_Reserved2 = 0;
    id->id_BytesPerBlock = v->blocksize;
    id->id_UseCount = v->nlocks || v->files.mlh_Head->mln_Succ ? DOSTRUE : 0;
    if (v->ndos || v->inhibit) {
        id->id_DiskState = ID_DISKSTATE_VALIDATING;
        id->id_NumBlocks = v->blocks_total;
        id->id_NumBlocksUsed = 0;
        id->id_DOSType = v->inhibit ? ID_BUSY_DISK : ID_NOT_REALLY_DOS;
        id->id_VolumeNode = 0;
        return;
    }
    id->id_DiskState = v->writable ? ID_DISKSTATE_VALIDATED : ID_DISKSTATE_WRITE_PROTECTED;
    id->id_NumBlocks = v->blocks_total;
    id->id_NumBlocksUsed = volume_used(v);
    id->id_DOSType = v->dostype;
    id->id_VolumeNode = MKBADDR(v->volnode);
}

/* the volume node for the mounted file system (from the host's VOLINFO) */
static int32 vol_attach(struct Vol *v)
{
    struct Req rq;
    struct Info in;
    clear(&rq);
    rq.w[CF_RQ_BUF] = (uint32)&in;
    int32 e = call(v, &rq, CF_OP_VOLINFO);
    if (e) {
        return e;
    }
    v->blocks_total = in.w[CF_IN_SIZELO];
    v->blocks_used = in.w[CF_IN_BLOCKS];
    v->writable = rq.w[CF_RQ_R0 + 1] != 0;
    struct DosList *nv = IDOS->MakeDosEntry(in.name, DLT_VOLUME);
    if (!nv) {
        return ERROR_NO_FREE_STORE;
    }
    nv->dol_Port = v->port;
    nv->dol_misc.dol_volume.dol_VolumeDate.ds_Days = in.w[CF_IN_DAYS];
    nv->dol_misc.dol_volume.dol_VolumeDate.ds_Minute = in.w[CF_IN_MINS];
    nv->dol_misc.dol_volume.dol_VolumeDate.ds_Tick = in.w[CF_IN_TICKS];
    nv->dol_misc.dol_volume.dol_DOSType = v->dostype;
    IDOS->LockDosList(LDF_VOLUMES | LDF_WRITE);
    IDOS->AddDosEntry(nv);
    IDOS->UnLockDosList(LDF_VOLUMES | LDF_WRITE);
    v->volnode = nv;
    for (BPTR b = v->locklist; b; b = ((struct Lock *)BADDR(b))->fl_Link) {
        ((struct Lock *)BADDR(b))->fl_Volume = MKBADDR(nv);
    }
    IDOS->NonBlockingModifyDosEntry(0, NBM_DISKINSERTED, 0, 0);
    return 0;
}

/* takes the volume node out (the disk is gone: inhibited, or reformatted).
   Locks still pointing at it keep it allocated */
static void vol_detach(struct Vol *v)
{
    if (!v->volnode) {
        return;
    }
    IDOS->LockDosList(LDF_VOLUMES | LDF_WRITE);
    IDOS->RemDosEntry(v->volnode);
    IDOS->UnLockDosList(LDF_VOLUMES | LDF_WRITE);
    if (!v->nlocks && !v->files.mlh_Head->mln_Succ) {
        IDOS->FreeDosEntry(v->volnode);
    }
    v->volnode = NULL;
    IDOS->NonBlockingModifyDosEntry(0, NBM_DISKREMOVED, 0, 0);
}

/* after a remount or a format: r is the host's answer */
static int32 vol_mounted(struct Vol *v, int32 e, struct Req *rq)
{
    if (e == ERROR_NOT_A_DOS_DISK) {
        v->ndos = TRUE;
        return 0;
    }
    if (e) {
        return e;
    }
    v->ndos = FALSE;
    v->dostype = rq->w[CF_RQ_R0 + 1];
    v->rootkey = rq->w[CF_RQ_R0 + 2];
    return vol_attach(v);
}

static int32 do_flush(struct Vol *v)
{
    struct Req rq;
    clear(&rq);
    return call(v, &rq, CF_OP_FLUSH);
}

/* Inhibit(TRUE) counts up: writes go out, the volume goes away; at the
   last Inhibit(FALSE) the host reads the partition again (tools may have
   written it directly meanwhile) */
/*
 * After a Format, or when the remounted partition holds another file
 * system, the keys in old locks and open files would name unrelated
 * blocks: they are made invalid (the host refuses them), so later calls
 * on them fail instead of changing something else.
 */
#define STALE_KEY 0xffffffffUL

static void stale_all(struct Vol *v)
{
    for (BPTR b = v->locklist; b; b = ((struct Lock *)BADDR(b))->fl_Link) {
        ((struct Lock *)BADDR(b))->fl_Key = STALE_KEY;
    }
    for (struct MinNode *n = v->files.mlh_Head; n->mln_Succ; n = n->mln_Succ) {
        ((struct OpenFile *)n)->key = STALE_KEY;
    }
}

/* the volume's identity: its root and creation date (0 when unknown) */
static void vol_identity(struct Vol *v, uint32 *id)
{
    struct Req rq;
    struct Info in;
    clear(&rq);
    rq.w[CF_RQ_BUF] = (uint32)&in;
    id[0] = id[1] = id[2] = id[3] = 0;
    if (!v->ndos && call(v, &rq, CF_OP_VOLINFO) == 0) {
        id[0] = v->rootkey;
        id[1] = in.w[CF_IN_DAYS];
        id[2] = in.w[CF_IN_MINS];
        id[3] = in.w[CF_IN_TICKS];
    }
}

static int32 do_inhibit(struct Vol *v, BOOL on)
{
    if (on) {
        if (v->inhibit++ == 0) {
            /* the identity first: the host drops the volume now */
            vol_identity(v, v->inh_id);
            /* the host writes nothing more until the remount: tools may
               write the partition directly now */
            struct Req rq;
            clear(&rq);
            rq.w[CF_RQ_A0] = CF_FLUSH_DETACH;
            int32 e = call(v, &rq, CF_OP_FLUSH);
            if (e) {
                IExec->DebugPrintF("[celfs] Inhibit: the last writes failed (error %ld), they are lost\n", e);
            }
            vol_detach(v);
        }
        return 0;
    }
    if (!v->inhibit || --v->inhibit) {
        return 0;
    }
    uint32 *before = v->inh_id, after[4];
    struct Req rq;
    clear(&rq);
    vol_detach(v);
    int32 e = vol_mounted(v, call(v, &rq, CF_OP_REMOUNT), &rq);
    vol_identity(v, after);
    if (e || before[0] != after[0] || before[1] != after[1] || before[2] != after[2] || before[3] != after[3]) {
        stale_all(v);
    }
    return e;
}

/*
 * ACTION_SHUTDOWN (DismountDevice) and the old ACTION_DIE: the queued
 * writes go out, the locks still held (assigns) and the notification
 * requests go to dos.library's lock handler (ACTION_COLLECT), the host
 * frees the partition's slot (so it can be mounted again), the volume
 * node goes and the process ends. Refused while files are open (they are
 * not collected) or a notification message is out (its reply comes here).
 */
static struct Vol *fast_vols[CF_MAX_VOLUMES]; /* the volumes with fast paths (fast_add, below) */
static void unmount_slot(struct Vol *v);

/*
 * One ACTION_COLLECT to the lock handler, answered at a port of its own:
 * DoPkt would wait at this process's port, where (in packet mode) client
 * packets arrive too
 */
static BOOL collect(struct MsgPort *lh, int32 id, APTR obj)
{
    struct MsgPort *rp = IExec->AllocSysObjectTags(ASOT_PORT, TAG_END);
    struct DosPacket *dp = rp ? IDOS->AllocDosObjectTags(DOS_STDPKT, TAG_END) : NULL;
    BOOL ok = FALSE;
    if (dp) {
        dp->dp_Type = ACTION_COLLECT;
        dp->dp_Arg1 = id;
        dp->dp_Arg2 = (int32)obj;
        IDOS->SendPkt(dp, lh, rp);
        IExec->WaitPort(rp);
        IExec->GetMsg(rp);
        ok = dp->dp_Res1 != DOSFALSE;
        IDOS->FreeDosObject(DOS_STDPKT, dp);
    }
    if (rp) {
        IExec->FreeSysObject(ASOT_PORT, rp);
    }
    return ok;
}

static int32 do_shutdown(struct Vol *v)
{
    if (v->files.mlh_Head->mln_Succ || v->notify_busy) {
        IExec->DebugPrintF("[celfs] dismount refused: %s\n",
                           v->notify_busy ? "inside a notification" : "files open");
        return ERROR_OBJECT_IN_USE;
    }
    for (struct MinNode *nd = v->nreqs.mlh_Head; nd->mln_Succ; nd = nd->mln_Succ) {
        struct NReq *n = (struct NReq *)nd;
        if (n->dosonly ? n->outstanding != 0 : n->nr->nr_MsgCount != 0) {
            IExec->DebugPrintF("[celfs] dismount refused: notification messages not replied yet\n");
            return ERROR_OBJECT_IN_USE;
        }
    }
    if (!v->inhibit && !v->ndos) {
        int32 e = do_flush(v);
        if (e) {
            return e;
        }
    }
    if (v->locklist || v->nreqs.mlh_Head->mln_Succ) {
        IExec->Forbid();
        struct MsgPort *lh = IExec->FindPort("dos_lock_handler_port");
        IExec->Permit();
        if (!lh) {
            return ERROR_OBJECT_IN_USE;
        }
        /* notification requests: the handler's own go to the lock
           handler; dos.library's (NRF_DOS_NOTIFY_ONLY) are only shadowed
           here and stay with it */
        for (struct MinNode *nd = v->nreqs.mlh_Head, *nx; (nx = nd->mln_Succ); nd = nx) {
            struct NReq *n = (struct NReq *)nd;
            if (!n->dosonly) {
                struct NotifyRequest *nr = n->nr;
                APTR priv = nr->nr_FSPrivate;
                nr->nr_FSPrivate = NULL;
                if (!collect(lh, ID_COLLECT_NOTIFICATION, nr)) {
                    /* refused (the SDK says it does not happen): those
                       collected so far are the lock handler's, the rest
                       stay with the volume, which stays mounted */
                    nr->nr_FSPrivate = priv;
                    IExec->DebugPrintF("[celfs] dismount: the lock handler refused a notification request\n");
                    return ERROR_OBJECT_IN_USE;
                }
            }
            nreq_end(v, n);
        }
        while (v->locklist) {
            struct Lock *l = BADDR(v->locklist);
            BPTR next = l->fl_Link;
            /* the lock handler takes the lock (its port and volume) and
               answers UnLock for it later */
            if (!collect(lh, ID_COLLECT_LOCK, l)) {
                IExec->DebugPrintF("[celfs] dismount: the lock handler refused a lock\n");
                return ERROR_OBJECT_IN_USE; /* as above */
            }
            v->locklist = next;
            v->nlocks--;
        }
    }
    IExec->Forbid();
    for (int i = 0; i < CF_MAX_VOLUMES; i++) {
        if (fast_vols[i] == v) {
            fast_vols[i] = NULL;
        }
    }
    IExec->Permit();
    unmount_slot(v);
    vol_detach(v);
    v->ndos = TRUE; /* callers that found it before: no disk any more */
    v->dead = TRUE; /* and no host calls (call) */
    v->vol = CF_MAX_VOLUMES;
    IDOS->LockDosList(LDF_DEVICES | LDF_WRITE);
    if (v->vp) {
        v->vp->FSV.Version = 0; /* dos.library calls no vector any more */
    }
    if (v->devnode && v->devnode->dn_Port == v->port) {
        v->devnode->dn_Port = NULL; /* the next access starts a new handler */
    }
    IDOS->UnLockDosList(LDF_DEVICES | LDF_WRITE);
    return 0;
}

static int32 do_format(struct Vol *v, const char *name, uint32 dostype)
{
    if (!v->inhibit && !v->ndos && (v->nlocks || v->files.mlh_Head->mln_Succ)) {
        return ERROR_OBJECT_IN_USE;
    }
    /* the variant from the low byte (Format builds the type from the
       mount entry's DosType, which for celfs need not be DOS\x) */
    if ((dostype & 0xff) > 7) {
        return ERROR_NOT_A_DOS_DISK;
    }
    dostype = 0x444f5300 | (dostype & 0xff);
    struct Req rq;
    clear(&rq);
    rq.w[CF_RQ_A0 + 1] = dostype;
    rq.w[CF_RQ_NAME] = (uint32)name;
    stamp(&rq);
    vol_detach(v);
    int32 e = call(v, &rq, CF_OP_FORMAT);
    stale_all(v);
    if (v->inhibit) {
        /* the volume appears when the inhibit ends (remount) */
        v->ndos = e == 0 ? FALSE : TRUE;
        return e;
    }
    int32 me = vol_mounted(v, e, &rq);
    return e ? e : me;
}

/* a hard link's target as FFS gives it to ReadSoftLink(): a path relative
   to the link's directory ("/" for each level up) */
static int32 hard_link_path(struct Vol *v, uint32 link, uint32 real, char *buf, int32 size)
{
    uint32 anc[64], na = 0, k = real, ldir;
    while (na < 64) {
        uint32 p;
        if (h_parent(v, k, &p) || !p) {
            break;
        }
        anc[na++] = p;
        if (p == v->rootkey) {
            break;
        }
        k = p;
    }
    if (h_parent(v, link, &ldir)) {
        return -1;
    }
    int32 l = 0;
    uint32 i;
    for (;;) {
        for (i = 0; i < na && anc[i] != ldir; i++) {
        }
        if (i < na) {
            break;
        }
        if (ldir == v->rootkey || h_parent(v, ldir, &ldir) || !ldir || l + 2 > size) {
            return -1;
        }
        buf[l++] = '/';
    }
    /* down from the common directory: anc[i-1] .. anc[0], then the target */
    for (int32 j = (int32)i - 1; j >= -1; j--) {
        struct Info in;
        if (h_examine(v, j >= 0 ? anc[j] : real, &in)) {
            return -1;
        }
        int32 n = slen(in.name);
        if (l + n + 2 > size) {
            return -2;
        }
        scopy(buf + l, in.name, size - l);
        l += n;
        if (j >= 0) {
            buf[l++] = '/';
        }
    }
    buf[l] = 0;
    return l;
}

/* a soft link in 'path' (relative to dir): its target plus the rest of the
   path (packets give a path; vector calls a single name). A hard link at
   the end gives its target's path (as FFS); *err for a result below 0 */
static int32 read_link(struct Vol *v, uint32 dir, const char *path, char *buf, int32 size, int32 *err)
{
    *err = ERROR_OBJECT_NOT_FOUND;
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
        if (end == n ? h_locate_entry(v, dir, part, &key) : h_locate(v, dir, part, &key)) {
            continue;
        }
        struct Info in;
        if (h_examine(v, key, &in)) {
            continue;
        }
        if (end == n && (int32)in.w[CF_IN_TYPE] != ST_SOFTLINK) {
            if (in.w[CF_IN_REALKEY] != in.w[CF_IN_KEY]) {
                int32 r = hard_link_path(v, key, in.w[CF_IN_REALKEY], buf, size);
                *err = r == -2 ? ERROR_LINE_TOO_LONG : ERROR_OBJECT_NOT_FOUND;
                return r;
            }
            /* there, but not a link */
            *err = ERROR_OBJECT_WRONG_TYPE;
            return -1;
        }
        if ((int32)in.w[CF_IN_TYPE] != ST_SOFTLINK) {
            continue;
        }
        struct Req rq;
        clear(&rq);
        rq.w[CF_RQ_A0] = key;
        rq.w[CF_RQ_BUF] = (uint32)buf;
        rq.w[CF_RQ_LEN] = size;
        if (call(v, &rq, CF_OP_READLINK)) {
            *err = ERROR_LINE_TOO_LONG;
            return -2;
        }
        int32 l = slen(buf);
        if (end < n) {
            /* append the rest after the link */
            const char *rest = path + end + 1;
            int32 rl = slen(rest);
            BOOL sep = l > 0 && buf[l - 1] != ':' && buf[l - 1] != '/';
            if (l + sep + rl + 1 > size) {
                *err = ERROR_LINE_TOO_LONG;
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

/* ---- vector port: dos.library calls these in the caller's task ---- */

#define V_ENTER                              \
    struct Vol *v = vp->FSV.FSPrivate;       \
    IExec->ObtainSemaphore(v->sem)
#define V_LEAVE IExec->ReleaseSemaphore(v->sem)
/* while inhibited or without a file system: no disk access */
#define V_READY(ret)                             \
    do {                                         \
        if (v->ndos || v->inhibit) {             \
            *res2 = ERROR_NOT_A_DOS_DISK;        \
            V_LEAVE;                             \
            return ret;                          \
        }                                        \
    } while (0)
#define BOOLRES(e) ((e) ? DOSFALSE : DOSTRUE)

static struct Lock *fs_lock(struct FSVP *vp, int32 *res2, struct Lock *rel, CONST_STRPTR name, int32 mode)
{
    V_ENTER;
    V_READY(NULL);
    uint32 key;
    struct Lock *l = NULL;
    *res2 = h_locate_obj(v, lkey(v, rel), name, &key);
    if (!*res2) {
        l = new_lock_obj(v, key, mode, res2);
    }
    V_LEAVE;
    return l;
}

static int32 fs_unlock(struct FSVP *vp, int32 *res2, struct Lock *lock)
{
    V_ENTER;
    *res2 = free_lock(v, lock);
    V_LEAVE;
    return BOOLRES(*res2);
}

static struct Lock *fs_duplock(struct FSVP *vp, int32 *res2, struct Lock *lock)
{
    V_ENTER;
    V_READY(NULL);
    struct Lock *l = NULL;
    if (lock && lock->fl_Access == EXCLUSIVE_LOCK) {
        *res2 = ERROR_OBJECT_IN_USE;
    } else {
        l = new_lock(v, lkey(v, lock), SHARED_LOCK, res2);
    }
    V_LEAVE;
    return l;
}

static struct Lock *fs_createdir(struct FSVP *vp, int32 *res2, struct Lock *rel, CONST_STRPTR name)
{
    V_ENTER;
    V_READY(NULL);
    struct Lock *l = do_mkdir(v, lkey(v, rel), name, res2);
    V_LEAVE;
    return l;
}

static struct Lock *fs_parentdir(struct FSVP *vp, int32 *res2, struct Lock *lock)
{
    if (!lock) {
        *res2 = ERROR_REQUIRED_ARG_MISSING;
        return NULL;
    }
    V_ENTER;
    V_READY(NULL);
    struct Lock *l = do_parent(v, lkey(v, lock), res2);
    V_LEAVE;
    return l;
}

static struct Lock *fs_duplockfromfh(struct FSVP *vp, int32 *res2, struct FileHandle *fh)
{
    V_ENTER;
    V_READY(NULL);
    struct Lock *l = new_lock(v, fh_file(fh)->key, SHARED_LOCK, res2);
    V_LEAVE;
    return l;
}

static int32 fs_openfromlock(struct FSVP *vp, int32 *res2, struct FileHandle *fh, struct Lock *lock)
{
    V_ENTER;
    V_READY(DOSFALSE);
    struct OpenFile *f = open_from_lock(v, lock, res2);
    if (f) {
        fh_set(fh, f);
    }
    V_LEAVE;
    return f ? DOSTRUE : DOSFALSE;
}

static struct Lock *fs_parentoffh(struct FSVP *vp, int32 *res2, struct FileHandle *fh)
{
    V_ENTER;
    V_READY(NULL);
    struct Lock *l = do_parent(v, fh_file(fh)->key, res2);
    V_LEAVE;
    return l;
}

static int32 fs_open(struct FSVP *vp, int32 *res2, struct FileHandle *fh, struct Lock *rel, CONST_STRPTR name,
                     int32 mode)
{
    V_ENTER;
    V_READY(DOSFALSE);
    struct OpenFile *f = mode == MODE_OLDFILE ? open_read(v, lkey(v, rel), name, res2)
                                              : open_write(v, lkey(v, rel), name, mode == MODE_NEWFILE, res2);
    if (f) {
        fh_set(fh, f);
    }
    V_LEAVE;
    return f ? DOSTRUE : DOSFALSE;
}

static int32 fs_close(struct FSVP *vp, int32 *res2, struct FileHandle *fh)
{
    V_ENTER;
    struct OpenFile *f = fh_file(fh);
    if (f) {
        close_file(v, f);
    }
    V_LEAVE;
    return DOSTRUE;
}

static int32 fs_delete(struct FSVP *vp, int32 *res2, struct Lock *rel, CONST_STRPTR name)
{
    V_ENTER;
    V_READY(DOSFALSE);
    *res2 = do_delete(v, lkey(v, rel), name);
    V_LEAVE;
    return BOOLRES(*res2);
}

static int32 fs_read(struct FSVP *vp, int32 *res2, struct FileHandle *fh, STRPTR buf, int32 n)
{
    V_ENTER;
    V_READY(-1);
    int32 r = do_read(v, fh_file(fh), buf, n, res2);
    V_LEAVE;
    return r;
}

static int32 fs_write(struct FSVP *vp, int32 *res2, struct FileHandle *fh, STRPTR buf, int32 n)
{
    V_ENTER;
    V_READY(-1);
    int32 r = do_write(v, fh_file(fh), buf, n, res2);
    V_LEAVE;
    return r;
}

static int32 fs_flush(struct FSVP *vp, int32 *res2)
{
    V_ENTER;
    *res2 = do_flush(v);
    V_LEAVE;
    return BOOLRES(*res2);
}

static int32 fs_seek(struct FSVP *vp, int32 *res2, struct FileHandle *fh, int32 mode, int64 pos)
{
    V_ENTER;
    V_READY(DOSFALSE);
    *res2 = do_seek(v, fh_file(fh), mode, pos);
    V_LEAVE;
    return BOOLRES(*res2);
}

static int32 fs_setsize(struct FSVP *vp, int32 *res2, struct FileHandle *fh, int32 mode, int64 size)
{
    V_ENTER;
    V_READY(DOSFALSE);
    *res2 = do_setsize(v, fh_file(fh), mode, size);
    V_LEAVE;
    return BOOLRES(*res2);
}

static int64 fs_getpos(struct FSVP *vp, int32 *res2, struct FileHandle *fh)
{
    V_ENTER;
    V_READY(-1);
    int64 p = fh_file(fh)->pos;
    V_LEAVE;
    return p;
}

static int64 fs_getsize(struct FSVP *vp, int32 *res2, struct FileHandle *fh)
{
    V_ENTER;
    V_READY(-1);
    int64 s = file_size(v, fh_file(fh)->key);
    V_LEAVE;
    if (s < 0) {
        *res2 = ERROR_OBJECT_NOT_FOUND;
    }
    return s;
}

static int32 fs_lockmode(struct FSVP *vp, int32 *res2, struct Lock *lock, int32 mode)
{
    V_ENTER;
    V_READY(DOSFALSE);
    *res2 = lock ? lock_mode(v, lock, mode) : ERROR_REQUIRED_ARG_MISSING;
    V_LEAVE;
    return BOOLRES(*res2);
}

static int32 fs_filemode(struct FSVP *vp, int32 *res2, struct FileHandle *fh, int32 mode)
{
    V_ENTER;
    V_READY(DOSFALSE);
    *res2 = file_mode(v, fh_file(fh), mode);
    V_LEAVE;
    return BOOLRES(*res2);
}

static int32 fs_setdate(struct FSVP *vp, int32 *res2, struct Lock *rel, CONST_STRPTR name,
                        const struct DateStamp *ds)
{
    V_ENTER;
    V_READY(DOSFALSE);
    *res2 = do_attr(v, lkey(v, rel), name, ATTR_DATE, 0, NULL, ds);
    V_LEAVE;
    return BOOLRES(*res2);
}

static int32 fs_setprot(struct FSVP *vp, int32 *res2, struct Lock *rel, CONST_STRPTR name, uint32 mask)
{
    V_ENTER;
    V_READY(DOSFALSE);
    *res2 = do_attr(v, lkey(v, rel), name, ATTR_PROTECT, mask, NULL, NULL);
    V_LEAVE;
    return BOOLRES(*res2);
}

static int32 fs_setcomment(struct FSVP *vp, int32 *res2, struct Lock *rel, CONST_STRPTR name,
                           CONST_STRPTR comment)
{
    V_ENTER;
    V_READY(DOSFALSE);
    *res2 = do_attr(v, lkey(v, rel), name, ATTR_COMMENT, 0, comment, NULL);
    V_LEAVE;
    return BOOLRES(*res2);
}

/* FFS keeps no owners */
static int32 fs_setowner(struct FSVP *vp, int32 *res2, struct Lock *rel, CONST_STRPTR name, uint32 id)
{
    return DOSTRUE;
}

static int32 fs_rename(struct FSVP *vp, int32 *res2, struct Lock *rel1, CONST_STRPTR n1, struct Lock *rel2,
                       CONST_STRPTR n2)
{
    V_ENTER;
    V_READY(DOSFALSE);
    *res2 = do_rename(v, lkey(v, rel1), n1, lkey(v, rel2), n2);
    V_LEAVE;
    return BOOLRES(*res2);
}

static int32 fs_softlink(struct FSVP *vp, int32 *res2, struct Lock *rel, CONST_STRPTR name, CONST_STRPTR dest)
{
    V_ENTER;
    V_READY(DOSFALSE);
    *res2 = do_link(v, lkey(v, rel), name, NULL, dest);
    V_LEAVE;
    return BOOLRES(*res2);
}

static int32 fs_hardlink(struct FSVP *vp, int32 *res2, struct Lock *rel, CONST_STRPTR name, struct Lock *dest)
{
    V_ENTER;
    V_READY(DOSFALSE);
    *res2 = dest ? do_link(v, lkey(v, rel), name, dest, NULL) : ERROR_REQUIRED_ARG_MISSING;
    V_LEAVE;
    return BOOLRES(*res2);
}

static int32 fs_readlink(struct FSVP *vp, int32 *res2, struct Lock *rel, CONST_STRPTR name, STRPTR buf,
                         int32 size)
{
    V_ENTER;
    V_READY(-1);
    int32 e, r = read_link(v, lkey(v, rel), name, buf, size, &e);
    if (r < 0) {
        *res2 = e;
    }
    V_LEAVE;
    return r;
}

static int32 fs_samelock(struct FSVP *vp, int32 *res2, struct Lock *l1, struct Lock *l2)
{
    V_ENTER;
    int32 r = lkey(v, l1) == lkey(v, l2) ? DOSTRUE : DOSFALSE;
    V_LEAVE;
    return r;
}

static int32 fs_samefile(struct FSVP *vp, int32 *res2, struct FileHandle *a, struct FileHandle *b)
{
    struct OpenFile *fa = a ? fh_file(a) : NULL, *fb = b ? fh_file(b) : NULL;
    return fa && fb && fa->key == fb->key ? DOSTRUE : DOSFALSE;
}

static int32 fs_info(struct FSVP *vp, int32 *res2, struct InfoData *info)
{
    V_ENTER;
    fill_info(v, info);
    V_LEAVE;
    return DOSTRUE;
}

static struct ExamineData *fs_examineobj(struct FSVP *vp, int32 *res2, struct Lock *rel, CONST_STRPTR name)
{
    V_ENTER;
    V_READY(NULL);
    uint32 key;
    struct ExamineData *d = NULL;
    /* "any single filesystem object (including links)": a link at the end
       is examined itself, not followed (ExamineObject() with
       EX_RawStringNameInput comes here) */
    *res2 = name ? h_locate_entry(v, lkey(v, rel), name, &key) : ERROR_REQUIRED_ARG_MISSING;
    if (!*res2) {
        d = examine_key(v, key, res2, NULL);
    }
    V_LEAVE;
    return d;
}

static struct ExamineData *fs_examinelock(struct FSVP *vp, int32 *res2, struct Lock *lock)
{
    V_ENTER;
    V_READY(NULL);
    struct ExamineData *d = examine_key(v, lkey(v, lock), res2, NULL);
    V_LEAVE;
    return d;
}

static struct ExamineData *fs_examinefile(struct FSVP *vp, int32 *res2, struct FileHandle *fh)
{
    V_ENTER;
    V_READY(NULL);
    struct ExamineData *d = examine_key(v, fh_file(fh)->key, res2, NULL);
    V_LEAVE;
    return d;
}

static int32 fs_examinedir(struct FSVP *vp, int32 *res2, struct PRIVATE_ExamineDirContext *ctx)
{
    V_ENTER;
    V_READY(DOSFALSE);
    int32 r = examine_dir(v, ctx, res2);
    V_LEAVE;
    return r;
}

static int32 fs_inhibit(struct FSVP *vp, int32 *res2, int32 state)
{
    V_ENTER;
    *res2 = do_inhibit(v, state != DOSFALSE);
    V_LEAVE;
    return BOOLRES(*res2);
}

static int32 fs_format(struct FSVP *vp, int32 *res2, CONST_STRPTR name, uint32 dostype, uint32 spare)
{
    V_ENTER;
    *res2 = do_format(v, name, dostype);
    V_LEAVE;
    return BOOLRES(*res2);
}

static int32 fs_relabel(struct FSVP *vp, int32 *res2, CONST_STRPTR name)
{
    V_ENTER;
    V_READY(DOSFALSE);
    *res2 = do_relabel(v, name);
    V_LEAVE;
    return BOOLRES(*res2);
}

/* left to dos.library's own notification and record locking */
static int32 fs_notify(struct FSVP *vp, int32 *res2, struct NotifyRequest *nr)
{
    V_ENTER;
    *res2 = do_add_notify(v, nr);
    V_LEAVE;
    return BOOLRES(*res2);
}

static int32 fs_unnotify(struct FSVP *vp, int32 *res2, struct NotifyRequest *nr)
{
    V_ENTER;
    *res2 = do_remove_notify(v, nr);
    V_LEAVE;
    return BOOLRES(*res2);
}

static int32 fs_lockrecord(struct FSVP *vp, int32 *res2, struct FileHandle *fh, int64 off, int64 len, uint32 mode,
                           uint32 timeout)
{
    *res2 = ERROR_ACTION_NOT_KNOWN;
    return DOSFALSE;
}

static int32 fs_unlockrecord(struct FSVP *vp, int32 *res2, struct FileHandle *fh, int64 off, int64 len)
{
    *res2 = ERROR_ACTION_NOT_KNOWN;
    return DOSFALSE;
}

/* NULL entries: DOS sends the packet instead (answered by the process) */
static const struct FileSystemVectors vectors = {
    .StructSize = sizeof(struct FileSystemVectors),
    .Version = FS_VECTORPORT_VERSION,
    .FSLock = fs_lock,
    .FSUnLock = fs_unlock,
    .FSDupLock = fs_duplock,
    .FSCreateDir = fs_createdir,
    .FSParentDir = fs_parentdir,
    .FSDupLockFromFH = fs_duplockfromfh,
    .FSOpenFromLock = fs_openfromlock,
    .FSParentOfFH = fs_parentoffh,
    .FSOpen = fs_open,
    .FSClose = fs_close,
    .FSDelete = fs_delete,
    .FSRead = fs_read,
    .FSWrite = fs_write,
    .FSFlush = fs_flush,
    .FSChangeFilePosition = fs_seek,
    .FSChangeFileSize = fs_setsize,
    .FSGetFilePosition = fs_getpos,
    .FSGetFileSize = fs_getsize,
    .FSChangeLockMode = fs_lockmode,
    .FSChangeFileMode = fs_filemode,
    .FSSetDate = fs_setdate,
    .FSSetProtection = fs_setprot,
    .FSSetComment = fs_setcomment,
    .FSSetGroup = fs_setowner,
    .FSSetUser = fs_setowner,
    .FSRename = fs_rename,
    .FSCreateSoftLink = fs_softlink,
    .FSCreateHardLink = fs_hardlink,
    .FSReadSoftLink = fs_readlink,
    .FSSameLock = fs_samelock,
    .FSSameFile = fs_samefile,
    .FSVolumeInfoData = fs_info,
    .FSDeviceInfoData = fs_info,
    .FSExamineObj = fs_examineobj,
    .FSExamineLock = fs_examinelock,
    .FSExamineFile = fs_examinefile,
    .FSExamineDir = fs_examinedir,
    .FSInhibit = fs_inhibit,
    .FSFormat = fs_format,
    .FSRelabel = fs_relabel,
    .FSAddNotify = fs_notify,
    .FSRemoveNotify = fs_unnotify,
    .FSLockRecord = fs_lockrecord,
    .FSUnLockRecord = fs_unlockrecord,
    .End_Marker = -1,
};


/*
 * One of the optional "celfs-..." variables is set. At boot the system disk
 * is mounted before ENV: exists, and GetVar() would then ask for the volume
 * in a requester: ENV: is only read when the DOS list already has it (a
 * non-blocking look; the process mounting us may hold the list), and with
 * requesters off. Without ENV: the defaults apply.
 */
static BOOL env_set(const char *name)
{
    struct DosList *dl = IDOS->AttemptLockDosList(LDF_ALL | LDF_READ);
    BOOL have = FALSE;
    if (dl == NULL || dl == (struct DosList *)1) {
        return FALSE;
    }
    have = IDOS->FindDosEntry(dl, "ENV", LDF_ALL) != NULL;
    IDOS->UnLockDosList(LDF_ALL | LDF_READ);
    if (!have) {
        return FALSE;
    }
    struct Task *me = IExec->FindTask(NULL);
    APTR oldwin = NULL;
    if (me->tc_Node.ln_Type == NT_PROCESS) {
        oldwin = ((struct Process *)me)->pr_WindowPtr;
        ((struct Process *)me)->pr_WindowPtr = (APTR)-1;
    }
    char b[8];
    LONG r = IDOS->GetVar(name, b, sizeof b, GVF_GLOBAL_ONLY);
    if (me->tc_Node.ln_Type == NT_PROCESS) {
        ((struct Process *)me)->pr_WindowPtr = oldwin;
    }
    return r >= 0;
}

/* ---- startup ---- */

/* every Celeritas file system device (one per drive); FALSE when none */
static BOOL find_device(void)
{
    if (ndevs) {
        return TRUE;
    }
    struct Library *ExpansionBase = IExec->OpenLibrary("expansion.library", 50);
    struct PCIIFace *IPCI =
        ExpansionBase ? (struct PCIIFace *)IExec->GetInterface(ExpansionBase, "pci", 1, NULL) : NULL;
    int n = 0;
    for (uint32 i = 0; IPCI && n < CF_MAXDEV; i++) {
        struct PCIDevice *dev =
            IPCI->FindDeviceTags(FDT_VendorID, CF_VENDOR_ID, FDT_DeviceID, CF_DEVICE_ID, FDT_Index, i, TAG_DONE);
        if (!dev) {
            break;
        }
        /* shared: every celfs volume of this drive talks to this device */
        dev->WriteConfigWord(PCI_COMMAND, dev->ReadConfigWord(PCI_COMMAND) | PCI_COMMAND_MEMORY);
        struct PCIResourceRange *rr = dev->GetResourceRange(0);
        volatile uint32 *r = NULL;
        if (rr) {
            r = (volatile uint32 *)rr->BaseAddress;
            dev->FreeResourceRange(rr);
        }
        IPCI->FreeDevice(dev);
        /* an older host lacks what this handler relies on (deleting a hard
           link itself, not its target): DOS\7 stays with FFS then */
        if (r && r[CF_REG_MAGIC / 4] == CF_MAGIC && r[CF_REG_VERSION / 4] == CF_VERSION &&
            (r[CF_REG_CAPS / 4] & CF_CAPS) == CF_CAPS) {
            devs[n++] = r;
        } else if (r) {
            IExec->DebugPrintF("[celfs] device at %p: magic %08lx version %ld capabilities %08lx (needs %08lx): "
                               "an older Celeritas, not used\n", r, r[CF_REG_MAGIC / 4], r[CF_REG_VERSION / 4],
                               r[CF_REG_CAPS / 4], (uint32)CF_CAPS);
        }
    }
    if (IPCI) {
        IExec->DropInterface((struct Interface *)IPCI);
    }
    if (ExpansionBase) {
        IExec->CloseLibrary(ExpansionBase);
    }
    if (!n) {
        IExec->DebugPrintF("[celfs] no Celeritas file system device (PCI %04lx:%04lx)\n", (uint32)CF_VENDOR_ID,
                           (uint32)CF_DEVICE_ID);
        return FALSE;
    }
    IExec->Forbid();
    if (!ndevs) {
        ndevs = n;
    }
    IExec->Permit();
    return TRUE;
}

/* the host's slot back (startup failed after the host mounted it) */
static void unmount_slot(struct Vol *v)
{
    struct Req rq;
    clear(&rq);
    call(v, &rq, CF_OP_UNMOUNT);
}

static int32 startup(struct Vol *v, struct DosPacket *pkt)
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
    v->blocksize = sector * spb;

    struct Req rq;
    clear(&rq);
    rq.w[CF_RQ_A0] = (uint32)(off >> 32);
    rq.w[CF_RQ_A0 + 1] = (uint32)off;
    rq.w[CF_RQ_A0 + 2] = (uint32)(bytes / v->blocksize);
    rq.w[CF_RQ_A0 + 3] = v->blocksize;
    rq.w[CF_RQ_A0 + 4] = de->de_Reserved;
    rq.w[CF_RQ_A0 + 5] = fssm->fssm_Unit << 8;
    char devname[64];
    bstr(fssm->fssm_Device, devname, sizeof devname);
    rq.w[CF_RQ_NAME] = (uint32)devname;
    /* the device whose drive this partition is on (the others answer
       ERROR_NO_DISK: not their drive) */
    int32 e = ERROR_NO_DISK;
    for (int i = 0; i < ndevs && e == ERROR_NO_DISK; i++) {
        e = call_dev(devs[i], 0, &rq, CF_OP_MOUNT);
        v->regs = devs[i];
    }
    if (e && e != ERROR_NOT_A_DOS_DISK) {
        if (e != ERROR_NO_DISK) {
            IExec->DebugPrintF("[celfs] mount failed: %ld\n", e);
        }
        return e;
    }
    v->vol = rq.w[CF_RQ_R0];
    v->ndos = e == ERROR_NOT_A_DOS_DISK;
    v->dostype = rq.w[CF_RQ_R0 + 1];
    v->rootkey = rq.w[CF_RQ_R0 + 2];
    v->blocks_total = (uint32)(bytes / v->blocksize);

    v->sem = IExec->AllocSysObjectTags(ASOT_SEMAPHORE, TAG_END);
    if (!v->sem) {
        unmount_slot(v);
        return ERROR_NO_FREE_STORE;
    }
    /* the vector port: dos.library then calls us directly */
    char nodename[64];
    bstr(dn->dn_Name, nodename, sizeof nodename);
    if (!env_set("celfs-packets")) {
        v->vp = IDOS->AllocDosObjectTags(DOS_FSVECTORPORT, ADO_Vectors, &vectors, ADO_Name, nodename, TAG_END);
    }
    if (v->vp) {
        v->vp->FSV.FSPrivate = v;
        v->port = &v->vp->MP;
    }
    if (!v->ndos && (e = vol_attach(v)) != 0) {
        unmount_slot(v);
        return e;
    }
    dn->dn_Port = v->port;
    v->devnode = dn;
    pkt->dp_Arg4 = (int32)v->port;
    IExec->DebugPrintF("[celfs] %s: %s%s, dostype %08lx, %lu blocks of %lu bytes (host, %s)\n", VSTRING,
                       v->ndos ? "no file system on " : "volume ", nodename, v->dostype, v->blocks_total, v->blocksize,
                       v->vp ? "vector port" : "packets");
    return 0;
}

/* ---- packets (programs that send them directly, and with celfs-packets) ---- */

/* 64-bit packets: the result goes in dp_Res1 (int64) before the reply;
   ReplyPkt() writes its first value to the dp_Res0 slot, so it gets the
   value already there */
static void reply64(struct DosPacket64 *p64, int64 res1, int32 res2)
{
    p64->dp_Res1 = res1;
    p64->dp_Res2 = res2;
    IDOS->ReplyPkt((struct DosPacket *)p64, p64->dp_Res0, res2);
}

static void handle(struct Vol *v, struct DosPacket *pkt)
{
    int32 r1 = DOSFALSE, r2 = 0;
    char name[512];

    if (v->ndos || v->inhibit) {
        /* no disk access: only what works without a file system */
        switch (pkt->dp_Type) {
        case ACTION_INHIBIT:
        case ACTION_FORMAT:
        case ACTION_FLUSH:
        case ACTION_INFO:
        case ACTION_HANDLER_INFO:
        case ACTION_IS_FILESYSTEM:
        case ACTION_FREE_LOCK:
        case ACTION_END:
        case ACTION_SAME_LOCK:
        case ACTION_SHUTDOWN:
        case ACTION_DIE:
            break;
        case ACTION_CHANGE_FILE_POSITION64:
        case ACTION_GET_FILE_POSITION64:
        case ACTION_GET_FILE_SIZE64:
        case ACTION_CHANGE_FILE_SIZE64:
            reply64((struct DosPacket64 *)pkt, -1LL, ERROR_NOT_A_DOS_DISK);
            return;
        default:
            IDOS->ReplyPkt(pkt, DOSFALSE, ERROR_NOT_A_DOS_DISK);
            return;
        }
    }

    switch (pkt->dp_Type) {
    case ACTION_LOCATE_OBJECT: {
        uint32 key;
        bstr(pkt->dp_Arg2, name, sizeof name);
        r2 = h_locate_obj(v, lkey(v, BADDR(pkt->dp_Arg1)), name, &key);
        if (!r2) {
            r1 = MKBADDR(new_lock_obj(v, key, pkt->dp_Arg3, &r2));
        }
        break;
    }
    case ACTION_FREE_LOCK:
        r2 = free_lock(v, BADDR(pkt->dp_Arg1));
        r1 = BOOLRES(r2);
        break;
    case ACTION_COPY_LOCK: {
        struct Lock *l = BADDR(pkt->dp_Arg1);
        if (l && l->fl_Access == EXCLUSIVE_LOCK) {
            r2 = ERROR_OBJECT_IN_USE;
        } else {
            r1 = MKBADDR(new_lock(v, lkey(v, l), SHARED_LOCK, &r2));
        }
        break;
    }
    case ACTION_PARENT:
        r1 = MKBADDR(do_parent(v, lkey(v, BADDR(pkt->dp_Arg1)), &r2));
        break;
    case ACTION_SAME_LOCK:
        r1 = lkey(v, BADDR(pkt->dp_Arg1)) == lkey(v, BADDR(pkt->dp_Arg2)) ? DOSTRUE : DOSFALSE;
        break;
    case ACTION_EXAMINEDATA:
        r1 = (int32)examine_key(v, lkey(v, (struct Lock *)pkt->dp_Arg1), &r2, NULL);
        break;
    case ACTION_EXAMINEDATA_OBJ: {
        uint32 key;
        r2 = pkt->dp_Arg2 ? h_locate_entry(v, lkey(v, (struct Lock *)pkt->dp_Arg1), (const char *)pkt->dp_Arg2, &key)
                          : ERROR_REQUIRED_ARG_MISSING;
        if (!r2) {
            r1 = (int32)examine_key(v, key, &r2, NULL);
        }
        break;
    }
    case ACTION_EXAMINEDATA_FH:
        r1 = (int32)examine_key(v, ((struct OpenFile *)pkt->dp_Arg1)->key, &r2, NULL);
        break;
    case ACTION_ADD_NOTIFY:
        r2 = do_add_notify(v, (struct NotifyRequest *)pkt->dp_Arg1);
        r1 = BOOLRES(r2);
        break;
    case ACTION_REMOVE_NOTIFY:
        r2 = do_remove_notify(v, (struct NotifyRequest *)pkt->dp_Arg1);
        r1 = BOOLRES(r2);
        break;
    case ACTION_EXAMINEDATA_DIR:
        r1 = examine_dir(v, (struct PRIVATE_ExamineDirContext *)pkt->dp_Arg1, &r2);
        break;
    case ACTION_FINDINPUT:
    case ACTION_FINDOUTPUT:
    case ACTION_FINDUPDATE: {
        struct FileHandle *fh = BADDR(pkt->dp_Arg1);
        uint32 dir = lkey(v, BADDR(pkt->dp_Arg2));
        bstr(pkt->dp_Arg3, name, sizeof name);
        struct OpenFile *f = pkt->dp_Type == ACTION_FINDINPUT
                                 ? open_read(v, dir, name, &r2)
                                 : open_write(v, dir, name, pkt->dp_Type == ACTION_FINDOUTPUT, &r2);
        if (f) {
            fh_set(fh, f);
            r1 = DOSTRUE;
        }
        break;
    }
    case ACTION_FH_FROM_LOCK: {
        struct OpenFile *f = open_from_lock(v, BADDR(pkt->dp_Arg2), &r2);
        if (f) {
            fh_set(BADDR(pkt->dp_Arg1), f);
            r1 = DOSTRUE;
        }
        break;
    }
    case ACTION_READ:
        r1 = do_read(v, (struct OpenFile *)pkt->dp_Arg1, (APTR)pkt->dp_Arg2, pkt->dp_Arg3, &r2);
        break;
    case ACTION_WRITE:
        r1 = do_write(v, (struct OpenFile *)pkt->dp_Arg1, (APTR)pkt->dp_Arg2, pkt->dp_Arg3, &r2);
        break;
    case ACTION_END: {
        struct OpenFile *f = (struct OpenFile *)pkt->dp_Arg1;
        if (f) {
            close_file(v, f);
        }
        r1 = DOSTRUE;
        break;
    }
    case ACTION_CHANGE_FILE_POSITION64: {
        struct DosPacket64 *p64 = (struct DosPacket64 *)pkt;
        int32 e = do_seek(v, (struct OpenFile *)p64->dp_Arg1, p64->dp_Arg3, p64->dp_Arg2);
        reply64(p64, e ? 0 : -1LL, e);
        return;
    }
    case ACTION_GET_FILE_POSITION64:
    case ACTION_GET_FILE_SIZE64: {
        struct DosPacket64 *p64 = (struct DosPacket64 *)pkt;
        struct OpenFile *f = (struct OpenFile *)p64->dp_Arg1;
        reply64(p64, pkt->dp_Type == ACTION_GET_FILE_POSITION64 ? f->pos : file_size(v, f->key), 0);
        return;
    }
    case ACTION_CHANGE_FILE_SIZE64: {
        struct DosPacket64 *p64 = (struct DosPacket64 *)pkt;
        int32 e = do_setsize(v, (struct OpenFile *)p64->dp_Arg1, p64->dp_Arg3, p64->dp_Arg2);
        reply64(p64, e ? 0 : -1LL, e);
        return;
    }
    case ACTION_COPY_LOCK_FH:
        r1 = MKBADDR(new_lock(v, ((struct OpenFile *)pkt->dp_Arg1)->key, SHARED_LOCK, &r2));
        break;
    case ACTION_PARENT_FH:
        r1 = MKBADDR(do_parent(v, ((struct OpenFile *)pkt->dp_Arg1)->key, &r2));
        break;
    case ACTION_SAME_FH: {
        struct OpenFile *a = (struct OpenFile *)pkt->dp_Arg1, *b = (struct OpenFile *)pkt->dp_Arg2;
        r1 = a && b && a->key == b->key ? DOSTRUE : DOSFALSE;
        break;
    }
    case ACTION_READ_SOFT_LINK:
        r1 = read_link(v, lkey(v, BADDR(pkt->dp_Arg1)), (const char *)pkt->dp_Arg2, (char *)pkt->dp_Arg3,
                       pkt->dp_Arg4, &r2);
        if (r1 >= 0) {
            r2 = 0;
        }
        break;
    case ACTION_INFO:
        fill_info(v, BADDR(pkt->dp_Arg2));
        r1 = DOSTRUE;
        break;
    case ACTION_HANDLER_INFO: /* the old ACTION_DISK_INFO */
        fill_info(v, BADDR(pkt->dp_Arg1));
        r1 = DOSTRUE;
        break;
    case ACTION_IS_FILESYSTEM:
        r1 = DOSTRUE;
        break;
    case ACTION_CURRENT_VOLUME:
        r1 = MKBADDR(v->volnode);
        break;
    case ACTION_FLUSH:
        r2 = do_flush(v);
        r1 = BOOLRES(r2);
        break;
    case ACTION_INHIBIT:
        r2 = do_inhibit(v, pkt->dp_Arg1 != DOSFALSE);
        r1 = BOOLRES(r2);
        break;
    case ACTION_SHUTDOWN:
    case ACTION_DIE:
        r2 = do_shutdown(v);
        r1 = BOOLRES(r2);
        break;
    case ACTION_FORMAT:
        bstr(pkt->dp_Arg1, name, sizeof name);
        r2 = do_format(v, name, (uint32)pkt->dp_Arg2);
        r1 = BOOLRES(r2);
        break;
    case ACTION_INHIBIT_DOS_LONGPATH_HANDLING:
        r1 = DOSFALSE;
        break;
    case ACTION_DELETE_OBJECT:
        bstr(pkt->dp_Arg2, name, sizeof name);
        r2 = do_delete(v, lkey(v, BADDR(pkt->dp_Arg1)), name);
        r1 = BOOLRES(r2);
        break;
    case ACTION_RENAME_OBJECT: {
        char name2[512];
        bstr(pkt->dp_Arg2, name, sizeof name);
        bstr(pkt->dp_Arg4, name2, sizeof name2);
        r2 = do_rename(v, lkey(v, BADDR(pkt->dp_Arg1)), name, lkey(v, BADDR(pkt->dp_Arg3)), name2);
        r1 = BOOLRES(r2);
        break;
    }
    case ACTION_CREATE_DIR:
        bstr(pkt->dp_Arg2, name, sizeof name);
        r1 = MKBADDR(do_mkdir(v, lkey(v, BADDR(pkt->dp_Arg1)), name, &r2));
        break;
    case ACTION_SET_PROTECT:
    case ACTION_SET_COMMENT:
    case ACTION_SET_DATE: {
        uint32 dir = lkey(v, BADDR(pkt->dp_Arg2));
        bstr(pkt->dp_Arg3, name, sizeof name);
        if (pkt->dp_Type == ACTION_SET_PROTECT) {
            r2 = do_attr(v, dir, name, ATTR_PROTECT, (uint32)pkt->dp_Arg4, NULL, NULL);
        } else if (pkt->dp_Type == ACTION_SET_COMMENT) {
            char c[256];
            bstr(pkt->dp_Arg4, c, sizeof c);
            r2 = do_attr(v, dir, name, ATTR_COMMENT, 0, c, NULL);
        } else {
            r2 = do_attr(v, dir, name, ATTR_DATE, 0, NULL, (const struct DateStamp *)pkt->dp_Arg4);
        }
        r1 = BOOLRES(r2);
        break;
    }
    case ACTION_MAKE_LINK:
        bstr(pkt->dp_Arg2, name, sizeof name);
        r2 = pkt->dp_Arg4 ? do_link(v, lkey(v, BADDR(pkt->dp_Arg1)), name, NULL, (const char *)pkt->dp_Arg3)
                          : do_link(v, lkey(v, BADDR(pkt->dp_Arg1)), name, BADDR(pkt->dp_Arg3), NULL);
        r1 = BOOLRES(r2);
        break;
    case ACTION_RENAME_DISK:
        bstr(pkt->dp_Arg1, name, sizeof name);
        r2 = do_relabel(v, name);
        r1 = BOOLRES(r2);
        break;
    case ACTION_CHANGE_MODE:
        if (pkt->dp_Arg1 == CHANGE_FH) {
            struct FileHandle *fh = BADDR(pkt->dp_Arg2);
            r2 = file_mode(v, (struct OpenFile *)fh->fh_Arg1, pkt->dp_Arg3);
        } else {
            r2 = lock_mode(v, BADDR(pkt->dp_Arg2), pkt->dp_Arg3);
        }
        r1 = BOOLRES(r2);
        break;
    case ACTION_SET_OWNER_INFO:
        /* FFS keeps no owners */
        r1 = DOSTRUE;
        break;
    default:
        /* deprecated packets too: DOS then emulates them */
        r2 = ERROR_ACTION_NOT_KNOWN;
        break;
    }
    if (r2 == ERROR_ACTION_NOT_KNOWN && pkt->dp_Type != ACTION_EXAMINE_OBJECT &&
        pkt->dp_Type != ACTION_EXAMINE_NEXT && pkt->dp_Type != ACTION_SEEK && pkt->dp_Type != ACTION_EXAMINE_FH &&
        pkt->dp_Type != ACTION_EXAMINE_ALL && pkt->dp_Type != ACTION_EXAMINE_ALL_END &&
        pkt->dp_Type != ACTION_SET_FILE_SIZE && pkt->dp_Type != ACTION_FILESYSTEM_ATTR &&
        pkt->dp_Type != ACTION_CHANGE_SIGNAL) {
        IExec->DebugPrintF("[celfs] packet %ld not supported\n", pkt->dp_Type);
    }
    IDOS->ReplyPkt(pkt, r1, r2);
}


/* ---- dos.library fast paths ----
 *
 * For names that lead to a celfs volume, Lock(), Open(MODE_OLDFILE) and
 * ExamineObject() by name are answered here: the name's prefix is looked
 * looked up in the DOS list (every time, so assigns made meanwhile count),
 * and the host walks the whole rest of the path in one call. Everything else goes
 * to dos.library's own function, unchanged: other file systems, multi-
 * directory, late and non-binding assigns, PROGDIR:, "*", soft links on the
 * way, inhibited volumes. Open() only gets the lock here: the file handle
 * is made by dos.library's own OpenFromLock(). The calls that change the
 * disk (0.10) bypass dos.library's own notification: celfs notifies
 * itself, also for requests made with NRF_DOS_NOTIFY_ONLY (0.14,
 * fast_StartNotify). ExamineObject() with EX_RawStringNameInput goes to
 * dos.library, which asks FSExamineObj() for the link itself. With the global
 * variable celfs-nofast set when the first volume starts: not installed.
 */

/* fast_vols: defined before do_shutdown */
static BPTR (*orig_Lock)(struct DOSIFace *, CONST_STRPTR, LONG);
static BPTR (*orig_Open)(struct DOSIFace *, CONST_STRPTR, LONG);
static struct ExamineData *(*orig_ExamineObject)(struct DOSIFace *, const struct TagItem *);
static struct ExamineData *(*orig_ExamineObjectTags)(struct DOSIFace *, ...);
static BOOL fast_installed;
static BOOL fast_modify; /* the calls that change the disk are taken too */

static struct Vol *fast_vol_of_port(struct MsgPort *port)
{
    for (int i = 0; i < CF_MAX_VOLUMES; i++) {
        if (fast_vols[i] && fast_vols[i]->port == port) {
            return fast_vols[i];
        }
    }
    return NULL;
}

static int ieq(const char *a, const char *b, uint32 n)
{
    for (uint32 i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (x >= 'a' && x <= 'z') {
            x -= 32;
        }
        if (y >= 'a' && y <= 'z') {
            y -= 32;
        }
        if (x != y) {
            return 0;
        }
    }
    return 1;
}

/*
 * The celfs volume and directory key a name starts from, and the rest of
 * the name (a path relative to that directory); NULL: not ours, or not
 * simple, so dos.library does it.
 */
static struct Vol *fast_resolve(CONST_STRPTR name, uint32 *dir, const char **rest)
{
    if (!name) {
        return NULL;
    }
    struct Process *me = (struct Process *)IExec->FindTask(NULL);
    if (me->pr_Task.tc_Node.ln_Type != NT_PROCESS) {
        return NULL;
    }
    uint32 colon = 0, n = 0;
    BOOL has_colon = FALSE;
    for (; name[n]; n++) {
        if (name[n] == ':') {
            if (has_colon) {
                return NULL; /* two colons: not a plain name */
            }
            has_colon = TRUE;
            colon = n;
        }
    }
    if (n == 0 || n > 400 || (n == 1 && name[0] == '*')) {
        return NULL;
    }
    struct Vol *v = NULL;
    if (!has_colon || colon == 0) {
        /* relative to the current directory (":x": its volume's root) */
        BPTR cd = me->pr_CurrentDir;
        if (!cd) {
            return NULL;
        }
        struct Lock *l = BADDR(cd);
        v = fast_vol_of_port(l->fl_Port);
        if (!v) {
            return NULL;
        }
        *dir = has_colon ? v->rootkey : (uint32)l->fl_Key;
        *rest = has_colon ? name + 1 : name;
    } else {
        if (colon == 7 && ieq(name, "PROGDIR", 7)) {
            return NULL;
        }
        /* the DOS list entry of that name: a device or volume of ours, or
           a single-directory assign to a directory of ours */
        struct DosList *dl = IDOS->LockDosList(LDF_ALL | LDF_READ);
        while ((dl = IDOS->NextDosEntry(dl, LDF_ALL))) {
            const uint8 *bn = BADDR(dl->dol_Name);
            if (!bn || bn[0] != colon || !ieq((const char *)bn + 1, name, colon)) {
                continue;
            }
            if ((dl->dol_Type == DLT_DEVICE || dl->dol_Type == DLT_VOLUME) && dl->dol_Port) {
                v = fast_vol_of_port(dl->dol_Port);
                *dir = v ? v->rootkey : 0;
            } else if (dl->dol_Type == DLT_LOCK && dl->dol_misc.dol_assign.dol_Lock &&
                       !dl->dol_misc.dol_assign.dol_MultiAssignList) {
                struct Lock *l = BADDR(dl->dol_misc.dol_assign.dol_Lock);
                v = fast_vol_of_port(l->fl_Port);
                *dir = v ? (uint32)l->fl_Key : 0;
            }
            break; /* the first entry of that name decides, as in FindDosEntry() */
        }
        IDOS->UnLockDosList(LDF_ALL | LDF_READ);
        *rest = name + colon + 1;
    }
    /* the host walks the rest as FFS would ("/" parents, "x/" trailing) */
    return v;
}

/* the key the name leads to; 1: not for us after all (soft link on the
   way or at the end, inhibited volume); else 0 or an error */
static int32 fast_locate(struct Vol *v, uint32 dir, const char *rest, uint32 *key, struct Info *in)
{
    if (v->ndos || v->inhibit) {
        return 1;
    }
    int32 e = h_locate(v, dir, rest, key);
    if (e == ERROR_IS_SOFT_LINK) {
        return 1;
    }
    if (!e) {
        e = h_examine(v, *key, in);
        if (!e && (int32)in->w[CF_IN_TYPE] == ST_SOFTLINK) {
            return 1;
        }
    }
    return e;
}

static BPTR APICALL fast_Lock(struct DOSIFace *Self, CONST_STRPTR name, LONG mode)
{
    uint32 dir, key;
    const char *rest;
    struct Info in;
    struct Vol *v = fast_resolve(name, &dir, &rest);
    if (!v) {
        return orig_Lock(Self, name, mode);
    }
    IExec->ObtainSemaphore(v->sem);
    int32 e = fast_locate(v, dir, rest, &key, &in);
    struct Lock *l = NULL;
    if (e == 0) {
        l = new_lock(v, key, mode, &e);
    }
    IExec->ReleaseSemaphore(v->sem);
    if (e == 1) {
        return orig_Lock(Self, name, mode);
    }
    IDOS->SetIoErr(e);
    return MKBADDR(l);
}

static BPTR fast_open_write(struct DOSIFace *Self, CONST_STRPTR name, LONG mode, BOOL *done);

static BPTR APICALL fast_Open(struct DOSIFace *Self, CONST_STRPTR name, LONG mode)
{
    /* MODE_READWRITE stays with dos.library: its own notification tells
       an Open(MODE_READWRITE) apart (an ADD at close, as with FFS), which
       a handle from OpenFromLock() is not */
    if (fast_modify && mode == MODE_NEWFILE) {
        BOOL done;
        BPTR fh = fast_open_write(Self, name, mode, &done);
        if (done) {
            return fh;
        }
        return orig_Open(Self, name, mode);
    }
    uint32 dir, key;
    const char *rest;
    struct Info in;
    struct Vol *v = mode == MODE_OLDFILE ? fast_resolve(name, &dir, &rest) : NULL;
    if (!v) {
        return orig_Open(Self, name, mode);
    }
    IExec->ObtainSemaphore(v->sem);
    int32 e = fast_locate(v, dir, rest, &key, &in);
    struct Lock *l = NULL;
    if (e == 0) {
        if ((int32)in.w[CF_IN_TYPE] >= 0) {
            e = ERROR_OBJECT_WRONG_TYPE;
        } else {
            l = new_lock(v, key, SHARED_LOCK, &e);
        }
    }
    IExec->ReleaseSemaphore(v->sem);
    if (e == 1) {
        return orig_Open(Self, name, mode);
    }
    if (e) {
        IDOS->SetIoErr(e);
        return 0;
    }
    /* the file handle as dos.library makes it; the lock goes into it */
    BPTR fh = IDOS->OpenFromLock(MKBADDR(l));
    if (!fh) {
        int32 oe = IDOS->IoErr();
        IDOS->UnLock(MKBADDR(l));
        IDOS->SetIoErr(oe);
    }
    return fh;
}

static struct ExamineData *APICALL fast_ExamineObject(struct DOSIFace *Self, const struct TagItem *tags)
{
    /* only "examine this name" (plus EX_DataFields) */
    CONST_STRPTR name = NULL;
    for (const struct TagItem *t = tags; t;) {
        if (t->ti_Tag == TAG_DONE) {
            break;
        }
        if (t->ti_Tag == TAG_MORE) {
            t = (const struct TagItem *)t->ti_Data;
            continue;
        }
        if (t->ti_Tag == EX_StringNameInput) {
            name = (CONST_STRPTR)t->ti_Data;
        } else if (t->ti_Tag != EX_DataFields && t->ti_Tag != TAG_IGNORE) {
            return orig_ExamineObject(Self, tags);
        }
        t++;
    }
    uint32 dir, key;
    const char *rest;
    struct Info in;
    struct Vol *v = fast_resolve(name, &dir, &rest);
    if (!v) {
        return orig_ExamineObject(Self, tags);
    }
    IExec->ObtainSemaphore(v->sem);
    int32 e = fast_locate(v, dir, rest, &key, &in);
    struct ExamineData *d = NULL;
    if (e == 0) {
        if (key == v->rootkey) {
            in.w[CF_IN_TYPE] = ST_ROOT;
        }
        d = make_exd(v, &in, key, NULL);
        if (!d) {
            e = ERROR_NO_FREE_STORE;
        }
    }
    IExec->ReleaseSemaphore(v->sem);
    if (e == 1) {
        return orig_ExamineObject(Self, tags);
    }
    IDOS->SetIoErr(e);
    return d;
}

static struct ExamineData *APICALL VARARGS68K fast_ExamineObjectTags(struct DOSIFace *Self, ...)
{
    va_list ap;
    va_startlinear(ap, Self);
    struct ExamineData *d = fast_ExamineObject(Self, (const struct TagItem *)__builtin_getlinearva(ap));
    va_end(ap);
    return d;
}

static void (*orig_FreeDosObject)(struct DOSIFace *, uint32, APTR);
static BOOL exd_stats_on; /* global variable celfs-stats: cache counts to the debug output */

static void APICALL fast_FreeDosObject(struct DOSIFace *Self, uint32 type, APTR obj)
{
    if (type == DOS_EXAMINEDATA && uncache_exd(obj)) {
        if (exd_stats_on && (st_exd_back & 1023) == 0) {
            IExec->DebugPrintF("[celfs] ExamineData cache: %lu reused, %lu returned\n", st_exd_hit, st_exd_back);
        }
        return;
    }
    orig_FreeDosObject(Self, type, obj);
}

/*
 * MatchFirst/MatchNext/MatchEnd for patterns on celfs volumes. In dos.library
 * one MatchFirst costs 1-2.5 ms in the guest (a directory context and about
 * 17 mapped pages per path level) and List starts one per directory. Here a
 * level costs a lock and one host call per batch of entries.
 *
 * Taken: anchors from AllocDosObject, patterns "[VOL:]a/b/c/LAST" whose
 * fixed part leads through celfs directories (no soft links) and whose
 * last part may be a pattern. Everything else (wildcards in the middle,
 * "//", PROGDIR:, a bare "VOL:", missing objects and other errors, hard
 * link following) goes to dos.library, which gives its own results.
 * The behaviour follows dos.library's as recorded with matchtrace: one
 * AChain per path level (V40 layout, an_Info filled), DirChanged on
 * entering, a directory returned again with DIDDIR when done, soft links
 * followed on DODIR.
 */
#define ML_BATCH 16

static void cpy(void *d, const void *src, uint32 n)
{
    uint32 *a = d;
    const uint32 *b = src;
    for (n /= 4; n--;) {
        *a++ = *b++;
    }
}

static void zero(void *p, uint32 n)
{
    uint8 *b = p;
    while (n--) {
        *b++ = 0;
    }
}

struct MLevel {
    struct AChain ac;              /* an_Child, an_Parent, an_Lock */
    struct FileInfoBlock an_Info;  /* the V40 layout, for old programs */
    uint8 an_Flags, pad[3];
    struct MLevel *nextfree;
    struct Vol *v;                 /* directory listed: celfs volume and key */
    uint32 dirkey;
    APTR ctx;                      /* or a dos.library context (another FS) */
    BOOL ownlock;                  /* an_Lock made by new_lock() */
    BOOL lists;                    /* lists a directory (else one object) */
    BOOL wild;                     /* entries filtered by the pattern */
    BOOL child;                    /* entered with DODIR */
    BOOL done;                     /* no more entries */
    BOOL entered;                  /* the current entry was entered */
    uint32 cur[2], n, idx;
    uint32 pathlen;                /* path length of this level's directory part */
    struct Info ent;               /* the current entry */
    char link[256];
    struct Info batch[ML_BATCH];
};

struct MState {
    struct AnchorPath *ap;
    struct MLevel *top;
    struct ExamineData *exd;
    char *pat;                     /* parsed last component */
    uint32 bsize;
    char path[1024];
};

#define MS_MAX 32
static struct MState *ms_tab[MS_MAX];
static struct MLevel *ml_free;
static uint32 ml_nfree;
static int32 (*orig_MatchFirst)(struct DOSIFace *, CONST_STRPTR, struct AnchorPath *);
static int32 (*orig_MatchNext)(struct DOSIFace *, struct AnchorPath *);
static void (*orig_MatchEnd)(struct DOSIFace *, struct AnchorPath *);

static struct MState *ms_of(struct AnchorPath *ap)
{
    struct MState *m = NULL;
    IExec->Forbid();
    for (int i = 0; i < MS_MAX; i++) {
        if (ms_tab[i] && ms_tab[i]->ap == ap) {
            m = ms_tab[i];
            break;
        }
    }
    IExec->Permit();
    return m;
}

static struct MLevel *ml_new(void)
{
    struct MLevel *l = NULL;
    IExec->Forbid();
    if (ml_free) {
        l = ml_free;
        ml_free = l->nextfree;
        ml_nfree--;
    }
    IExec->Permit();
    if (!l) {
        l = IExec->AllocVecTags(sizeof *l, AVT_Type, MEMF_SHARED, TAG_END);
        if (!l) {
            return NULL;
        }
    }
    l->ac.an_Child = l->ac.an_Parent = NULL;
    l->ac.an_Lock = 0;
    zero(&l->an_Info, sizeof l->an_Info);
    l->an_Flags = 0;
    l->v = NULL;
    l->ctx = NULL;
    l->ownlock = l->lists = l->wild = l->child = l->done = l->entered = FALSE;
    l->cur[0] = l->cur[1] = l->n = l->idx = 0;
    l->link[0] = 0;
    return l;
}

static void ml_free_level(struct MLevel *l)
{
    if (l->ctx) {
        IDOS->ReleaseDirContext(l->ctx);
    }
    if (l->ac.an_Lock) {
        if (l->ownlock) {
            IExec->ObtainSemaphore(l->v->sem);
            free_lock(l->v, BADDR(l->ac.an_Lock));
            IExec->ReleaseSemaphore(l->v->sem);
        } else {
            IDOS->UnLock(l->ac.an_Lock);
        }
    }
    IExec->Forbid();
    if (ml_nfree < 32) {
        l->nextfree = ml_free;
        ml_free = l;
        ml_nfree++;
        l = NULL;
    }
    IExec->Permit();
    IExec->FreeVec(l);
}

static void ms_end(struct MState *m)
{
    struct AnchorPath *ap = m->ap;
    struct MLevel *l = m->top;
    while (l) {
        struct MLevel *p = (struct MLevel *)l->ac.an_Parent;
        ml_free_level(l);
        l = p;
    }
    IExec->Forbid();
    for (int i = 0; i < MS_MAX; i++) {
        if (ms_tab[i] == m) {
            ms_tab[i] = NULL;
        }
    }
    IExec->Permit();
    if (ap->ap_ExData == m->exd) {
        ap->ap_ExData = NULL;
    }
    if (m->exd) {
        IDOS->FreeDosObject(DOS_EXAMINEDATA, m->exd);
    }
    IExec->FreeVec(m->pat);
    IExec->FreeVec(m);
    ap->ap_Base = ap->ap_Current = NULL;
}

/* a level's lock on celfs directory 'key' (the caller holds v->sem) */
static BOOL ml_lock(struct MLevel *l, struct Vol *v, uint32 key)
{
    int32 e;
    struct Lock *lk = new_lock(v, key, SHARED_LOCK, &e);
    if (!lk) {
        return FALSE;
    }
    l->ac.an_Lock = MKBADDR(lk);
    l->ownlock = TRUE;
    l->v = v;
    l->dirkey = key;
    return TRUE;
}

static int32 st_of(const struct Info *in)
{
    int32 type = (int32)in->w[CF_IN_TYPE];
    BOOL hard = in->w[CF_IN_REALKEY] != in->w[CF_IN_KEY];
    if (type < 0) {
        return hard ? ST_LINKFILE : ST_FILE;
    }
    if (type == ST_SOFTLINK) {
        return ST_SOFTLINK;
    }
    return hard ? ST_LINKDIR : ST_USERDIR;
}

static void fill_fib(struct FileInfoBlock *f, const struct Info *in, uint32 bsize)
{
    f->fib_DiskKey = in->w[CF_IN_KEY];
    f->fib_DirEntryType = st_of(in);
    f->fib_Obsolete = f->fib_DirEntryType;
    scopy(f->fib_FileName, in->name, sizeof f->fib_FileName);
    f->fib_Protection = in->w[CF_IN_PROTECT];
    uint64 size = (int32)in->w[CF_IN_TYPE] < 0 ? ((uint64)in->w[CF_IN_SIZEHI] << 32 | in->w[CF_IN_SIZELO]) : 0;
    f->fib_Size = size > 0xffffffffULL ? 0xffffffffUL : (uint32)size;
    uint64 blocks = (size + bsize - 1) / bsize;
    f->fib_NumBlocks = blocks ? (uint32)blocks : 1;
    f->fib_Date.ds_Days = in->w[CF_IN_DAYS];
    f->fib_Date.ds_Minute = in->w[CF_IN_MINS];
    f->fib_Date.ds_Tick = in->w[CF_IN_TICKS];
    scopy(f->fib_Comment, in->comment, sizeof f->fib_Comment);
    f->fib_OwnerUID = f->fib_OwnerGID = 0;
}

/* the ExamineData of another file system as our struct Info */
static void info_of_exd(struct Info *in, const struct ExamineData *d, char *link, uint32 lsize)
{
    zero(in, sizeof *in);
    uint32 t = d->Type & FSO_TYPE_MASK;
    in->w[CF_IN_KEY] = in->w[CF_IN_REALKEY] = (uint32)d->ObjectID;
    if (d->Type & FSOF_LINK) {
        in->w[CF_IN_REALKEY] = in->w[CF_IN_KEY] + 1;
    }
    if (t == FSO_TYPE_SOFTLINK) {
        in->w[CF_IN_TYPE] = ST_SOFTLINK;
        in->w[CF_IN_REALKEY] = in->w[CF_IN_KEY];
    } else if (t == FSO_TYPE_DIRECTORY) {
        in->w[CF_IN_TYPE] = ST_USERDIR;
    } else {
        in->w[CF_IN_TYPE] = (uint32)ST_FILE;
        in->w[CF_IN_SIZEHI] = (uint32)((uint64)d->FileSize >> 32);
        in->w[CF_IN_SIZELO] = (uint32)d->FileSize;
    }
    in->w[CF_IN_PROTECT] = d->Protection;
    in->w[CF_IN_DAYS] = d->Date.ds_Days;
    in->w[CF_IN_MINS] = d->Date.ds_Minute;
    in->w[CF_IN_TICKS] = d->Date.ds_Tick;
    scopy(in->name, d->Name, sizeof in->name);
    scopy(in->comment, d->Comment, sizeof in->comment);
    scopy(link, d->Link ? (const char *)d->Link : "", lsize);
}

/* the level's next entry into l->ent; FALSE at the end (or on an error) */
static BOOL ml_next(struct MState *m, struct MLevel *l)
{
    for (;;) {
        if (l->idx >= l->n) {
            if (l->done) {
                return FALSE;
            }
            l->idx = l->n = 0;
            if (l->ctx) {
                struct ExamineData *d = IDOS->ExamineDir(l->ctx);
                if (!d) {
                    l->done = TRUE;
                    return FALSE;
                }
                info_of_exd(&l->batch[0], d, l->link, sizeof l->link);
                l->n = 1;
            } else {
                struct Vol *v = l->v;
                struct Req rq;
                clear(&rq);
                rq.w[CF_RQ_A0] = l->dirkey;
                rq.w[CF_RQ_A0 + 1] = l->cur[0];
                rq.w[CF_RQ_A0 + 2] = l->cur[1];
                rq.w[CF_RQ_BUF] = (uint32)l->batch;
                rq.w[CF_RQ_LEN] = ML_BATCH;
                IExec->ObtainSemaphore(v->sem);
                int32 e = (v->ndos || v->inhibit) ? ERROR_NOT_A_DOS_DISK : call(v, &rq, CF_OP_DIRBATCH);
                IExec->ReleaseSemaphore(v->sem);
                if (e) {
                    l->done = TRUE;
                    return FALSE;
                }
                l->cur[0] = rq.w[CF_RQ_R0];
                l->cur[1] = rq.w[CF_RQ_R0 + 1];
                l->n = rq.w[CF_RQ_R0 + 2];
                if (l->n < ML_BATCH) {
                    l->done = TRUE;
                }
                if (!l->n) {
                    return FALSE;
                }
            }
        }
        struct Info *in = &l->batch[l->idx++];
        if (l->wild && !IDOS->MatchPatternNoCase(m->pat, in->name)) {
            continue;
        }
        cpy(&l->ent, in, sizeof l->ent);
        l->entered = FALSE;
        if (!l->ctx) {
            l->link[0] = 0;
            if ((int32)in->w[CF_IN_TYPE] == ST_SOFTLINK || in->w[CF_IN_REALKEY] != in->w[CF_IN_KEY]) {
                IExec->ObtainSemaphore(l->v->sem);
                link_of_entry(l->v, in, l->link, sizeof l->link);
                IExec->ReleaseSemaphore(l->v->sem);
            }
        }
        return TRUE;
    }
}

/* the anchor shows level l's current entry; 0 or ERROR_BUFFER_OVERFLOW */
static int32 ms_show(struct MState *m, struct MLevel *l)
{
    struct AnchorPath *ap = m->ap;
    ap->ap_Current = &l->ac;
    fill_fib(&ap->ap_Info, &l->ent, m->bsize);
    fill_fib(&l->an_Info, &l->ent, m->bsize);
    if (m->exd) {
        fill_exd(m->exd, &l->ent, l->link);
        ap->ap_ExData = m->exd;
    }
    uint32 n = l->pathlen + slen(l->ent.name);
    if (n + 1 >= sizeof m->path) {
        return ERROR_BUFFER_OVERFLOW;
    }
    scopy(m->path + l->pathlen, l->ent.name, sizeof m->path - l->pathlen);
    if (ap->ap_Strlen) {
        if (n >= ap->ap_Strlen) {
            return ERROR_BUFFER_OVERFLOW;
        }
        scopy(ap->ap_Buffer, m->path, ap->ap_Strlen);
    }
    return 0;
}

/* a child level listing the directory of l's current entry; NULL when it
   cannot be entered */
static struct MLevel *ms_enter(struct MState *m, struct MLevel *l)
{
    struct MLevel *c = ml_new();
    if (!c) {
        return NULL;
    }
    c->lists = TRUE;
    c->child = TRUE;
    uint32 plen = l->pathlen + slen(l->ent.name);
    if (plen + 2 >= sizeof m->path) {
        ml_free_level(c);
        return NULL;
    }
    scopy(m->path + l->pathlen, l->ent.name, sizeof m->path - l->pathlen);
    m->path[plen] = '/';
    m->path[plen + 1] = 0;
    c->pathlen = plen + 1;
    if (st_of(&l->ent) == ST_SOFTLINK || l->ctx) {
        /* through dos.library: it resolves the link (perhaps elsewhere) */
        BPTR old = IDOS->SetCurrentDir(l->ac.an_Lock);
        BPTR lk = IDOS->Lock(l->ent.name, SHARED_LOCK);
        IDOS->SetCurrentDir(old);
        if (!lk) {
            ml_free_level(c);
            return NULL;
        }
        c->ac.an_Lock = lk;
        struct Lock *fl = BADDR(lk);
        struct Vol *v = fast_vol_of_port(fl->fl_Port);
        if (v) {
            c->v = v;
            c->dirkey = fl->fl_Key;
        } else {
            c->ctx = IDOS->ObtainDirContextTags(EX_LockInput, lk, TAG_END);
            if (!c->ctx) {
                ml_free_level(c);
                return NULL;
            }
        }
    } else {
        IExec->ObtainSemaphore(l->v->sem);
        BOOL ok = ml_lock(c, l->v, l->ent.w[CF_IN_KEY]);
        IExec->ReleaseSemaphore(l->v->sem);
        if (!ok) {
            ml_free_level(c);
            return NULL;
        }
    }
    c->ac.an_Parent = &l->ac;
    l->ac.an_Child = &c->ac;
    return c;
}

static int32 ms_next(struct MState *m)
{
    struct AnchorPath *ap = m->ap;
    struct MLevel *l = m->top;
    ap->ap_Flags &= ~APF_DirChanged;
    uint32 sig = IExec->SetSignal(0, 0) & ap->ap_BreakBits;
    if (sig) {
        IExec->SetSignal(0, sig);
        ap->ap_FoundBreak = sig;
        return ERROR_BREAK;
    }
    if (!l) {
        return ERROR_NO_MORE_ENTRIES;
    }
    if (ap->ap_Flags & APF_DODIR) {
        int32 st = st_of(&l->ent);
        if (!l->entered && (st == ST_USERDIR || st == ST_SOFTLINK)) {
            l->entered = TRUE;
            struct MLevel *c = ms_enter(m, l);
            if (c) {
                ap->ap_Flags |= APF_DirChanged;
                if (ml_next(m, c)) {
                    ap->ap_Flags &= ~APF_DODIR;
                    m->top = c;
                    return ms_show(m, c);
                }
                /* empty: the directory again, done */
                l->ac.an_Child = NULL;
                ml_free_level(c);
                ap->ap_Flags = (ap->ap_Flags & ~APF_DODIR) | APF_DIDDIR;
                return ms_show(m, l);
            }
        }
        ap->ap_Flags &= ~APF_DODIR;
    }
    for (;;) {
        if (l->lists && ml_next(m, l)) {
            return ms_show(m, l);
        }
        if (!l->child) {
            /* the top level is done: the scan is over */
            l->done = TRUE;
            l->idx = l->n;
            return ERROR_NO_MORE_ENTRIES;
        }
        struct MLevel *p = (struct MLevel *)l->ac.an_Parent;
        p->ac.an_Child = NULL;
        ml_free_level(l);
        m->top = l = p;
        l->entered = TRUE;
        ap->ap_Flags |= APF_DIDDIR;
        return ms_show(m, l);
    }
}

/* 1: not ours (dos.library does it), else the result */
static int32 ms_first(CONST_STRPTR pat, struct AnchorPath *ap)
{
    if (!pat || ap->ap_StructSize != sizeof(struct AnchorPath) || (ap->ap_Flags & APF_FollowHLinks)) {
        return 1;
    }
    uint32 len = slen(pat);
    if (len == 0 || len > 400) {
        return 1;
    }
    char buf[408];
    scopy(buf, pat, sizeof buf);
    /* a trailing '/' is dropped ("SYS:mt/" is "SYS:mt") */
    if (len > 1 && buf[len - 1] == '/' && buf[len - 2] != '/' && buf[len - 2] != ':') {
        buf[--len] = 0;
    }
    uint32 colon = 0;
    BOOL has_colon = FALSE;
    for (uint32 i = 0; i < len; i++) {
        if (buf[i] == ':') {
            colon = i + 1;
            has_colon = TRUE;
        }
    }
    const char *rest = buf + colon;
    /* no empty components ("//", leading '/'), nothing after "VOL:" */
    if (!*rest || rest[0] == '/') {
        return 1;
    }
    for (const char *q = rest; *q; q++) {
        if (q[0] == '/' && (q[1] == '/' || q[1] == 0)) {
            return 1;
        }
    }
    uint32 dir;
    const char *r2;
    struct Vol *v = fast_resolve(buf, &dir, &r2);
    if (!v) {
        return 1;
    }
    /* components; only the last may be a pattern */
    const char *comp[64];
    uint32 nc = 0;
    char cbuf[408];
    scopy(cbuf, rest, sizeof cbuf);
    for (char *q = cbuf;;) {
        if (nc == 64) {
            return 1; /* deeper than we keep: dos.library does it */
        }
        comp[nc++] = q;
        while (*q && *q != '/') {
            q++;
        }
        if (!*q) {
            break;
        }
        *q++ = 0;
    }
    char tmp[2 * 110 + 2];
    for (uint32 i = 0; i < nc; i++) {
        if (slen(comp[i]) > 107) {
            return 1;
        }
        int32 w = IDOS->ParsePatternNoCase(comp[i], tmp, sizeof tmp);
        if (w < 0 || (w && i + 1 < nc)) {
            return 1;
        }
    }
    int32 wild = IDOS->ParsePatternNoCase(comp[nc - 1], tmp, sizeof tmp);

    /* the fixed part, through the host (anything unusual: dos.library) */
    uint32 keys[64];
    struct Info infos[2];
    struct Info *last = &infos[0];
    uint32 nfixed = wild ? nc - 1 : nc;
    IExec->ObtainSemaphore(v->sem);
    if (v->ndos || v->inhibit) {
        IExec->ReleaseSemaphore(v->sem);
        return 1;
    }
    uint32 d = dir;
    for (uint32 i = 0; i < nfixed; i++) {
        int32 e = h_locate(v, d, comp[i], &keys[i]);
        if (!e) {
            e = h_examine(v, keys[i], last);
        }
        int32 t = e ? 0 : (int32)last->w[CF_IN_TYPE];
        if (e || t == ST_SOFTLINK || (i + 1 < nc && t <= 0) || keys[i] == v->rootkey) {
            IExec->ReleaseSemaphore(v->sem);
            return 1;
        }
        d = keys[i];
    }
    IExec->ReleaseSemaphore(v->sem);

    /* the anchor's own state, then the levels */
    struct MState *m = IExec->AllocVecTags(sizeof *m, AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_END);
    if (!m) {
        return 1;
    }
    m->ap = ap;
    m->bsize = v->blocksize ? v->blocksize : 512;
    m->exd = IDOS->AllocDosObjectTags(DOS_EXAMINEDATA, ADO_ExamineData_NameSize, 256, ADO_ExamineData_CommentSize,
                                      256, ADO_ExamineData_LinkSize, 256, TAG_END);
    if (wild) {
        m->pat = IExec->AllocVecTags(2 * slen(comp[nc - 1]) + 2, AVT_Type, MEMF_SHARED, TAG_END);
        if (m->pat) {
            IDOS->ParsePatternNoCase(comp[nc - 1], m->pat, 2 * slen(comp[nc - 1]) + 2);
        }
    }
    BOOL slot = FALSE;
    IExec->Forbid();
    for (int i = 0; i < MS_MAX; i++) {
        if (!ms_tab[i]) {
            ms_tab[i] = m;
            slot = TRUE;
            break;
        }
    }
    IExec->Permit();
    if (!slot || !m->exd || (wild && !m->pat)) {
        ms_end(m);
        return 1;
    }
    /* the path as written, up to each level */
    scopy(m->path, buf, colon + 1);
    uint32 plen = colon;
    struct MLevel *prev = NULL;
    BOOL ok = TRUE;
    IExec->ObtainSemaphore(v->sem);
    if (has_colon) {
        /* the base level: the directory the name starts from, empty name */
        struct MLevel *b = ml_new();
        if (!b || !ml_lock(b, v, dir)) {
            if (b) {
                ml_free_level(b);
            }
            ok = FALSE;
        } else {
            b->an_Info.fib_DirEntryType = ST_USERDIR;
            b->ent.w[CF_IN_TYPE] = ST_USERDIR;
            b->ent.w[CF_IN_KEY] = b->ent.w[CF_IN_REALKEY] = dir;
            b->pathlen = plen;
            ap->ap_Base = &b->ac;
            prev = b;
        }
    }
    d = dir;
    for (uint32 i = 0; ok && i < nc; i++) {
        struct MLevel *l = ml_new();
        if (!l || !ml_lock(l, v, d)) {
            if (l) {
                ml_free_level(l);
            }
            ok = FALSE;
            break;
        }
        l->pathlen = plen;
        if (i < nfixed) {
            /* a named object: its own data, the name as written */
            h_examine(v, keys[i], &l->ent);
            scopy(l->ent.name, comp[i], sizeof l->ent.name);
            fill_fib(&l->an_Info, &l->ent, m->bsize);
            if (i + 1 < nc) {
                uint32 cl = slen(comp[i]);
                scopy(m->path + plen, comp[i], sizeof m->path - plen);
                plen += cl;
                m->path[plen++] = '/';
                m->path[plen] = 0;
                d = keys[i];
            }
        } else {
            l->lists = TRUE;
            l->wild = TRUE;
        }
        if (prev) {
            prev->ac.an_Child = &l->ac;
            l->ac.an_Parent = &prev->ac;
        } else {
            ap->ap_Base = &l->ac;
        }
        prev = l;
    }
    IExec->ReleaseSemaphore(v->sem);
    m->top = prev;
    if (!ok) {
        ms_end(m);
        return 1;
    }
    if (!m->top->lists && st_of(&m->top->ent) == ST_SOFTLINK) {
        ms_end(m);
        return 1;
    }
    ap->ap_Flags = (ap->ap_Flags & ~(APF_ITSWILD | APF_DODIR | APF_DIDDIR | APF_DirChanged)) | APF_DirChanged |
                   (wild ? APF_ITSWILD : 0);
    ap->ap_FoundBreak = 0;
    if (wild && !ml_next(m, m->top)) {
        ap->ap_Current = &m->top->ac;
        return ERROR_NO_MORE_ENTRIES;
    }
    return ms_show(m, m->top);
}

static int32 APICALL fast_MatchFirst(struct DOSIFace *Self, CONST_STRPTR pat, struct AnchorPath *ap)
{
    struct MState *m = ms_of(ap);
    if (m) {
        ms_end(m); /* MatchFirst again without MatchEnd */
    } else if (ap && ap->ap_Base && ap->ap_StructSize == sizeof(struct AnchorPath)) {
        orig_MatchEnd(Self, ap); /* dos.library's earlier scan */
    }
    int32 r = ap ? ms_first(pat, ap) : 1;
    if (r == 1) {
        m = ms_of(ap);
        if (m) {
            ms_end(m);
        }
        return orig_MatchFirst(Self, pat, ap);
    }
    if (r) {
        /* nothing found: no state kept (programs often skip MatchEnd
           after a failed MatchFirst); MatchEnd later goes to dos.library,
           which has nothing to free either */
        m = ms_of(ap);
        if (m) {
            ms_end(m);
        }
    }
    IDOS->SetIoErr(r);
    return r;
}

static int32 APICALL fast_MatchNext(struct DOSIFace *Self, struct AnchorPath *ap)
{
    struct MState *m = ms_of(ap);
    if (!m) {
        return orig_MatchNext(Self, ap);
    }
    int32 r = ms_next(m);
    IDOS->SetIoErr(r);
    return r;
}

static void APICALL fast_MatchEnd(struct DOSIFace *Self, struct AnchorPath *ap)
{
    struct MState *m = ms_of(ap);
    if (!m) {
        orig_MatchEnd(Self, ap);
        return;
    }
    ms_end(m);
}

/*
 * Calls that change the disk, by name: Delete, Rename, CreateDir,
 * SetProtection, SetComment, SetDate and Open(MODE_NEWFILE). Through
 * dos.library each costs 40-110 us in the guest; here the name is split
 * into its directory and last part (the host walks the path) and the same
 * internal functions as dos.library's route are called, so results and
 * errors are the same. celfs does notification itself (see notify()),
 * so nothing is lost by bypassing dos.library. Anything unusual (soft
 * links on the way, missing directories, trailing '/', inhibited
 * volumes) goes to dos.library.
 */
static BOOL (*orig_Delete)(struct DOSIFace *, CONST_STRPTR);
static BOOL (*orig_Rename)(struct DOSIFace *, CONST_STRPTR, CONST_STRPTR);
static BPTR (*orig_CreateDir)(struct DOSIFace *, CONST_STRPTR);
static BOOL (*orig_SetProtection)(struct DOSIFace *, CONST_STRPTR, uint32);
static BOOL (*orig_SetComment)(struct DOSIFace *, CONST_STRPTR, CONST_STRPTR);
static BOOL (*orig_SetDate)(struct DOSIFace *, CONST_STRPTR, const struct DateStamp *);

/* the volume, the directory and the last part of a name; NULL: not ours.
   On success v->sem is held (released by the caller). */
static struct Vol *fast_parent(CONST_STRPTR name, uint32 *dir, char *last, uint32 lastsize)
{
    uint32 d0;
    const char *rest;
    struct Vol *v = fast_resolve(name, &d0, &rest);
    if (!v) {
        return NULL;
    }
    uint32 len = slen(rest);
    if (len == 0 || rest[len - 1] == '/' || rest[0] == '/') {
        return NULL;
    }
    uint32 cut = len;
    while (cut > 0 && rest[cut - 1] != '/') {
        cut--;
    }
    if (len - cut + 1 > lastsize) {
        return NULL;
    }
    scopy(last, rest + cut, lastsize);
    IExec->ObtainSemaphore(v->sem);
    if (v->ndos || v->inhibit || !v->writable) {
        IExec->ReleaseSemaphore(v->sem);
        return NULL;
    }
    if (cut == 0) {
        *dir = d0;
        return v;
    }
    char pp[408];
    if (cut > sizeof pp) {
        IExec->ReleaseSemaphore(v->sem);
        return NULL;
    }
    scopy(pp, rest, cut); /* without the '/' */
    for (uint32 i = 0; pp[i]; i++) {
        if (pp[i] == '/' && (pp[i + 1] == '/' || pp[i + 1] == 0)) {
            IExec->ReleaseSemaphore(v->sem);
            return NULL;
        }
    }
    uint32 k;
    struct Info in;
    if (h_locate(v, d0, pp, &k) || h_examine(v, k, &in) || (int32)in.w[CF_IN_TYPE] <= 0 ||
        (int32)in.w[CF_IN_TYPE] == ST_SOFTLINK) {
        IExec->ReleaseSemaphore(v->sem);
        return NULL;
    }
    *dir = k;
    return v;
}

static BOOL fast_result(int32 e)
{
    if (e) {
        IDOS->SetIoErr(e);
        return DOSFALSE;
    }
    return DOSTRUE;
}

/* the end of a fast-path change: v->sem released, then the notification
   hooks it fired called, as dos.library calls them (no file system lock
   held) */
static void fast_end(struct Vol *v)
{
    uint32 n = v->nhooks;
    struct Hook *hook[8];
    int32 action[8];
    char name[8][112];
    for (uint32 i = 0; i < n; i++) {
        hook[i] = v->hookq[i].hook;
        action[i] = v->hookq[i].action;
        scopy(name[i], v->hookq[i].name, sizeof name[i]);
    }
    v->nhooks = 0;
    v->fastcall = FALSE;
    IExec->ReleaseSemaphore(v->sem);
    for (uint32 i = 0; i < n; i++) {
        struct NotifyHookMsg hm = {sizeof hm, action[i], name[i]};
        IUtility->CallHookPkt(hook[i], NULL, &hm);
    }
}

static BOOL APICALL fast_Delete(struct DOSIFace *Self, CONST_STRPTR name)
{
    uint32 dir;
    char last[112];
    struct Vol *v = fast_parent(name, &dir, last, sizeof last);
    if (!v) {
        return orig_Delete(Self, name);
    }
    v->fastcall = TRUE;
    int32 e = do_delete(v, dir, last);
    fast_end(v);
    return fast_result(e);
}

static BOOL APICALL fast_SetProtection(struct DOSIFace *Self, CONST_STRPTR name, uint32 prot)
{
    uint32 dir;
    char last[112];
    struct Vol *v = fast_parent(name, &dir, last, sizeof last);
    if (!v) {
        return orig_SetProtection(Self, name, prot);
    }
    v->fastcall = TRUE;
    int32 e = do_attr(v, dir, last, ATTR_PROTECT, prot, NULL, NULL);
    fast_end(v);
    return fast_result(e);
}

static BOOL APICALL fast_SetComment(struct DOSIFace *Self, CONST_STRPTR name, CONST_STRPTR comment)
{
    uint32 dir;
    char last[112];
    struct Vol *v = comment ? fast_parent(name, &dir, last, sizeof last) : NULL;
    if (!v) {
        return orig_SetComment(Self, name, comment);
    }
    v->fastcall = TRUE;
    int32 e = do_attr(v, dir, last, ATTR_COMMENT, 0, comment, NULL);
    fast_end(v);
    return fast_result(e);
}

static BOOL APICALL fast_SetDate(struct DOSIFace *Self, CONST_STRPTR name, const struct DateStamp *ds)
{
    uint32 dir;
    char last[112];
    struct Vol *v = ds ? fast_parent(name, &dir, last, sizeof last) : NULL;
    if (!v) {
        return orig_SetDate(Self, name, ds);
    }
    v->fastcall = TRUE;
    int32 e = do_attr(v, dir, last, ATTR_DATE, 0, NULL, ds);
    fast_end(v);
    return fast_result(e);
}

/*
 * Notification asked for with NRF_DOS_NOTIFY_ONLY (Filer's listers and
 * Workbench, for two): dos.library keeps such a request itself and
 * notifies it from its own calls only, and the fast calls above change the
 * disk without it. So celfs keeps a shadow of each such request on a celfs
 * volume and notifies it, by dos.library's rules, for the changes made
 * through its fast paths (v->fastcall); everything else dos.library still
 * notifies itself, and the request stays dos.library's (nr_FullName,
 * nr_MsgCount, the initial message).
 */
static LONG (*orig_StartNotify)(struct DOSIFace *, struct NotifyRequest *);
static LONG (*orig_EndNotify)(struct DOSIFace *, struct NotifyRequest *);

static LONG APICALL fast_StartNotify(struct DOSIFace *Self, struct NotifyRequest *nr)
{
    LONG r = orig_StartNotify(Self, nr);
    if (!r || !(nr->nr_Flags & NRF_DOS_NOTIFY_ONLY) || !nr->nr_Name) {
        return r;
    }
    struct Process *me = (struct Process *)IExec->FindTask(NULL);
    if (me->pr_Task.tc_Node.ln_Type != NT_PROCESS) {
        return r;
    }
    /* the volume and path: the object's, else its drawer's (the object
       need not exist yet); no requester for a missing volume */
    APTR win = me->pr_WindowPtr;
    me->pr_WindowPtr = (APTR)-1;
    int32 oe = IDOS->IoErr();
    char path[600];
    struct Vol *v = NULL;
    BOOL ok = FALSE;
    /* the path dos.library watches (nr_FullName, assigns expanded): taken
       as text, as dos.library takes it, so a soft link is not followed and
       a drawer that does not exist yet is looked up when it is needed
       (nreq_resolve); only its volume is locked */
    const char *full = (const char *)nr->nr_FullName;
    const char *colon = full;
    while (colon && *colon && *colon != ':') {
        colon++;
    }
    if (colon && *colon != ':') {
        colon = NULL;
    }
    if (colon && (uint32)(colon - full) + 2 < sizeof path) {
        scopy(path, full, (uint32)(colon - full) + 2); /* "VOLUME:" */
        BPTR vl = IDOS->Lock(path, SHARED_LOCK);
        v = vl ? fast_vol_of_port(((struct Lock *)BADDR(vl))->fl_Port) : NULL;
        if (vl) {
            IDOS->UnLock(vl);
        }
        scopy(path, full, sizeof path);
        ok = v != NULL;
    } else {
        /* no full name: the object's lock, else its drawer's */
        BOOL obj = TRUE;
        BPTR l = IDOS->Lock(nr->nr_Name, SHARED_LOCK);
        if (!l) {
            scopy(path, nr->nr_Name, sizeof path);
            *IDOS->PathPart(path) = 0;
            l = IDOS->Lock(path, SHARED_LOCK);
            obj = FALSE;
        }
        v = l ? fast_vol_of_port(((struct Lock *)BADDR(l))->fl_Port) : NULL;
        ok = v && IDOS->NameFromLock(l, path, sizeof path) &&
             (obj || IDOS->AddPart(path, IDOS->FilePart(nr->nr_Name), sizeof path));
        if (l) {
            IDOS->UnLock(l);
        }
    }
    IDOS->SetIoErr(oe);
    me->pr_WindowPtr = win;
    if (ok) {
        IExec->ObtainSemaphore(v->sem);
        struct NReq *n = nreq_add(v, nr, path);
        if (n) {
            n->dosonly = TRUE;
        }
        IExec->ReleaseSemaphore(v->sem);
    }
    return r;
}

static LONG APICALL fast_EndNotify(struct DOSIFace *Self, struct NotifyRequest *nr)
{
    for (int i = 0; nr && i < CF_MAX_VOLUMES; i++) {
        struct Vol *v = fast_vols[i];
        if (!v) {
            continue;
        }
        IExec->ObtainSemaphore(v->sem);
        for (struct MinNode *nd = v->nreqs.mlh_Head; nd->mln_Succ; nd = nd->mln_Succ) {
            struct NReq *n = (struct NReq *)nd;
            if (n->nr == nr && n->dosonly) {
                nreq_end(v, n);
                break;
            }
        }
        IExec->ReleaseSemaphore(v->sem);
    }
    return orig_EndNotify(Self, nr);
}

static BPTR APICALL fast_CreateDir(struct DOSIFace *Self, CONST_STRPTR name)
{
    uint32 dir;
    char last[112];
    struct Vol *v = fast_parent(name, &dir, last, sizeof last);
    if (!v) {
        return orig_CreateDir(Self, name);
    }
    int32 e = 0;
    v->fastcall = TRUE;
    struct Lock *l = do_mkdir(v, dir, last, &e);
    fast_end(v);
    if (!l) {
        IDOS->SetIoErr(e);
        return 0;
    }
    return MKBADDR(l);
}

static BOOL APICALL fast_Rename(struct DOSIFace *Self, CONST_STRPTR from, CONST_STRPTR to)
{
    uint32 d1, d2;
    char l1[112], l2[112];
    struct Vol *v = fast_parent(from, &d1, l1, sizeof l1);
    if (!v) {
        return orig_Rename(Self, from, to);
    }
    IExec->ReleaseSemaphore(v->sem);
    struct Vol *v2 = fast_parent(to, &d2, l2, sizeof l2);
    if (v2 != v) {
        if (v2) {
            IExec->ReleaseSemaphore(v2->sem);
        }
        return orig_Rename(Self, from, to);
    }
    v->fastcall = TRUE;
    int32 e = do_rename(v, d1, l1, d2, l2);
    fast_end(v);
    return fast_result(e);
}

/* Open() for MODE_NEWFILE (fast_Open): the file is made (or
   truncated) here, the handle comes from dos.library's OpenFromLock() */
static BPTR fast_open_write(struct DOSIFace *Self, CONST_STRPTR name, LONG mode, BOOL *done)
{
    uint32 dir, key;
    char last[112];
    *done = FALSE;
    struct Vol *v = fast_parent(name, &dir, last, sizeof last);
    if (!v) {
        return 0;
    }
    BOOL truncate = mode == MODE_NEWFILE, created = FALSE;
    struct Info in;
    int32 e = h_locate(v, dir, last, &key);
    if (e == ERROR_OBJECT_NOT_FOUND) {
        e = name_call(v, CF_OP_CREATE, dir, last, (uint32)ST_FILE, &key);
        created = !e;
    } else if (!e) {
        e = h_examine(v, key, &in);
        if (!e && (int32)in.w[CF_IN_TYPE] == ST_SOFTLINK) {
            IExec->ReleaseSemaphore(v->sem);
            return 0; /* dos.library follows it */
        }
        if (!e && (int32)in.w[CF_IN_TYPE] >= 0) {
            e = ERROR_OBJECT_WRONG_TYPE;
        }
        if (!e && (in.w[CF_IN_PROTECT] & PROT_NO_WRITE)) {
            e = ERROR_WRITE_PROTECTED;
        }
        if (!e && truncate && key_in_use(v, in.w[CF_IN_REALKEY], FALSE, 0)) {
            e = ERROR_OBJECT_IN_USE;
        }
    }
    struct Lock *l = NULL;
    if (!e) {
        l = new_lock(v, key, truncate ? EXCLUSIVE_LOCK : SHARED_LOCK, &e);
    }
    if (l && truncate && !created && ((in.w[CF_IN_SIZEHI] | in.w[CF_IN_SIZELO]) != 0)) {
        struct Req rq;
        clear(&rq);
        rq.w[CF_RQ_A0] = in.w[CF_IN_REALKEY];
        stamp(&rq);
        e = call(v, &rq, CF_OP_SETSIZE);
        if (e) {
            free_lock(v, l);
            l = NULL;
        }
    }
    IExec->ReleaseSemaphore(v->sem);
    *done = TRUE;
    if (!l) {
        IDOS->SetIoErr(e);
        return 0;
    }
    BPTR fh = IDOS->OpenFromLock(MKBADDR(l));
    if (!fh) {
        int32 oe = IDOS->IoErr();
        IDOS->UnLock(MKBADDR(l));
        IDOS->SetIoErr(oe);
        return 0;
    }
    struct FileHandle *h = BADDR(fh);
    struct OpenFile *f = fh_file(h);
    if (f && (created || truncate)) {
        f->changed = TRUE;
        f->created = created;
    }
    return fh;
}

/* called by each volume's handler process once it is up */
static void fast_add(struct Vol *v)
{
    IExec->Forbid();
    for (int i = 0; i < CF_MAX_VOLUMES; i++) {
        if (!fast_vols[i]) {
            fast_vols[i] = v;
            break;
        }
    }
    BOOL install = !fast_installed;
    fast_installed = TRUE;
    IExec->Permit();
    if (!install || env_set("celfs-nofast")) {
        return;
    }
    exd_stats_on = env_set("celfs-stats");
    BOOL match = !env_set("celfs-nomatch");
    BOOL modify = !env_set("celfs-nomodify");
    struct Interface *i = (struct Interface *)IDOS;
    IExec->Forbid();
    orig_Lock = IExec->SetMethod(i, offsetof(struct DOSIFace, Lock), (APTR)fast_Lock);
    orig_Open = IExec->SetMethod(i, offsetof(struct DOSIFace, Open), (APTR)fast_Open);
    orig_ExamineObject = IExec->SetMethod(i, offsetof(struct DOSIFace, ExamineObject), (APTR)fast_ExamineObject);
    orig_ExamineObjectTags =
        IExec->SetMethod(i, offsetof(struct DOSIFace, ExamineObjectTags), (APTR)fast_ExamineObjectTags);
    orig_FreeDosObject = IExec->SetMethod(i, offsetof(struct DOSIFace, FreeDosObject), (APTR)fast_FreeDosObject);
    if (modify) {
        orig_Delete = IExec->SetMethod(i, offsetof(struct DOSIFace, Delete), (APTR)fast_Delete);
        orig_Rename = IExec->SetMethod(i, offsetof(struct DOSIFace, Rename), (APTR)fast_Rename);
        orig_CreateDir = IExec->SetMethod(i, offsetof(struct DOSIFace, CreateDir), (APTR)fast_CreateDir);
        orig_SetProtection = IExec->SetMethod(i, offsetof(struct DOSIFace, SetProtection), (APTR)fast_SetProtection);
        orig_SetComment = IExec->SetMethod(i, offsetof(struct DOSIFace, SetComment), (APTR)fast_SetComment);
        orig_SetDate = IExec->SetMethod(i, offsetof(struct DOSIFace, SetDate), (APTR)fast_SetDate);
        orig_StartNotify = IExec->SetMethod(i, offsetof(struct DOSIFace, StartNotify), (APTR)fast_StartNotify);
        orig_EndNotify = IExec->SetMethod(i, offsetof(struct DOSIFace, EndNotify), (APTR)fast_EndNotify);
        fast_modify = TRUE;
    }
    if (match) {
        orig_MatchFirst = IExec->SetMethod(i, offsetof(struct DOSIFace, MatchFirst), (APTR)fast_MatchFirst);
        orig_MatchNext = IExec->SetMethod(i, offsetof(struct DOSIFace, MatchNext), (APTR)fast_MatchNext);
        orig_MatchEnd = IExec->SetMethod(i, offsetof(struct DOSIFace, MatchEnd), (APTR)fast_MatchEnd);
    }
    exd_cache_on = TRUE;
    IExec->Permit();
    IExec->DebugPrintF("[celfs] dos.library fast paths for celfs volumes: Lock, Open, ExamineObject, "
                       "%s%sExamineData cache\n", match ? "MatchFirst/Next/End, " : "",
                       modify ? "Delete/Rename/CreateDir/SetProtection/SetComment/SetDate/Open MODE_NEWFILE, "
                                "StartNotify/EndNotify, " : "");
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
    struct Vol *v = IExec->AllocVecTags(sizeof *v, AVT_ClearWithValue, 0, TAG_END);
    if (!v) {
        return RETURN_FAIL;
    }
    v->port = &me->pr_MsgPort;
    IExec->NewMinList(&v->files);
    IExec->NewMinList(&v->nreqs);
    v->batch = IExec->AllocVecTags(64 * sizeof(struct Info), AVT_Type, MEMF_SHARED, TAG_END);

    struct DosPacket *pkt = IDOS->WaitPkt(&me->pr_MsgPort);
    int32 e = startup(v, pkt);
    if (e && ffs_seglist) {
        /* not ours: the FastFileSystem takes this partition, startup
           packet and all */
        IExec->FreeVec(v->batch);
        IExec->FreeVec(v);
        IExec->PutMsg(&me->pr_MsgPort, pkt->dp_Link);
        return IDOS->RunCommand(ffs_seglist, 65536, "", 0);
    }
    if (e) {
        IDOS->ReplyPkt(pkt, DOSFALSE, e);
        return RETURN_FAIL;
    }
    IDOS->ReplyPkt(pkt, DOSTRUE, 0);
    if (v->vp) {
        fast_add(v);
    }
    /* packets arrive at v->port (WaitPkt() only waits at pr_MsgPort) */
    for (;;) {
        struct Message *m;
        IExec->WaitPort(v->port);
        while ((m = IExec->GetMsg(v->port))) {
            if (m->mn_Node.ln_Type == NT_REPLYMSG && ((struct NotifyMessage *)m)->nm_Class == NOTIFY_CLASS) {
                notify_replied(v, (struct NotifyMessage *)m);
                continue;
            }
            struct DosPacket *p = (struct DosPacket *)m->mn_Node.ln_Name;
            if (!p || p->dp_Link != m) {
                IExec->ReplyMsg(m); /* not a DOS packet */
                continue;
            }
            IExec->ObtainSemaphore(v->sem);
            handle(v, p);
            IExec->ReleaseSemaphore(v->sem);
            if (v->dead) {
                /* packets sent before the device node lost its port; then
                   the port signals nobody (a vector port outlives this
                   process) */
                IExec->Forbid();
                v->port->mp_Flags = PA_IGNORE;
                IExec->Permit();
                while ((m = IExec->GetMsg(v->port))) {
                    struct DosPacket *q = (struct DosPacket *)m->mn_Node.ln_Name;
                    if (m->mn_Node.ln_Type == NT_REPLYMSG &&
                        ((struct NotifyMessage *)m)->nm_Class == NOTIFY_CLASS) {
                        notify_replied(v, (struct NotifyMessage *)m);
                    } else if (q && q->dp_Link == m) {
                        IDOS->ReplyPkt(q, DOSFALSE, ERROR_DEVICE_NOT_MOUNTED);
                    } else if (m->mn_Node.ln_Type != NT_REPLYMSG) {
                        IExec->ReplyMsg(m);
                    }
                }
                /* v stays allocated: a fast path may still hold it; so does
                   IDOS (the fast paths and other handlers use it) */
                return RETURN_OK;
            }
        }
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

/*
 * A warm reboot does not load the Kickstart modules again: this module's
 * data segment keeps the previous boot's values. Everything that points
 * at the previous boot (caches, hooks, tables, free lists) is cleared
 * here, before anything else runs.
 */
static void reset_statics(void)
{
    for (int i = 0; i < CF_MAXDEV; i++) {
        devs[i] = NULL;
    }
    ndevs = 0;
    ffs_seglist = 0;
    for (int i = 0; i < EXD_CACHE_MAX; i++) {
        exd_cache[i] = NULL;
    }
    exd_cached = st_exd_hit = st_exd_back = 0;
    exd_cache_on = exd_stats_on = FALSE;
    IUtility = NULL;
    for (int i = 0; i < CF_MAX_VOLUMES; i++) {
        fast_vols[i] = NULL;
    }
    fast_installed = fast_modify = FALSE;
    for (int i = 0; i < MS_MAX; i++) {
        ms_tab[i] = NULL;
    }
    ml_free = NULL;
    ml_nfree = 0;
    orig_Lock = NULL;
    orig_StartNotify = NULL;
    orig_EndNotify = NULL;
    orig_ExamineObject = NULL;
    orig_ExamineObjectTags = NULL;
    orig_Open = NULL;
    orig_FreeDosObject = NULL;
    orig_MatchFirst = NULL;
    orig_MatchNext = NULL;
    orig_MatchEnd = NULL;
    orig_Delete = NULL;
    orig_Rename = NULL;
    orig_CreateDir = NULL;
    orig_SetProtection = NULL;
    orig_SetComment = NULL;
    orig_SetDate = NULL;
}

static struct Library *libInit(struct Library *lib, BPTR seglist, struct ExecIFace *iexec)
{
    IExec = iexec;
    reset_statics();
    lib->lib_Node.ln_Type = NT_LIBRARY;
    lib->lib_Node.ln_Name = (STRPTR) "celfs.library";
    lib->lib_Flags = LIBF_SUMUSED | LIBF_CHANGED;
    lib->lib_Version = 0;
    lib->lib_Revision = 17;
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
