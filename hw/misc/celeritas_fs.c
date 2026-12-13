/*
 * Celeritas file system device: the guest's celfs handler sends AmigaDOS
 * file system work here, and the host does it on the disk image with the
 * FFS engine (hw/misc/celeritas_ffs.c). The disk is the same block backend
 * the emulated IDE drive uses (property "drive", the -drive id), so stock
 * QEMU and Celeritas run from the same image. See
 * include/hw/misc/celeritas_fs.h.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "exec/tb-flush.h"
#include "migration/blocker.h"
#include "qemu/range.h"
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "system/runstate.h"
#include "system/system.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "hw/core/cpu.h"
#include "hw/core/qdev-properties.h"
#include "exec/target_page.h"
#include "system/block-backend.h"
#include "system/tcg.h"
#include "accel/tcg/probe.h"
#include "accel/tcg/cpu-mmu-index.h"
#include "exec/tlb-flags.h"
#include "hw/misc/celeritas_fs.h"
#include "hw/misc/celeritas_guestmem.h"
#include "hw/misc/celeritas_ffs.h"

#define TYPE_CELERITAS_FS "celeritas-fs"
OBJECT_DECLARE_SIMPLE_TYPE(CFState, CELERITAS_FS)

struct CFState {
    PCIDevice parent_obj;
    Error *migration_blocker; /* host state that cannot be saved */
    MemoryRegion mmio;
    char *drive;
    char *devname;      /* the AmigaOS device and unit the drive is */
    uint32_t unit;
    uint32_t cache_mb;  /* file data cache per volume */
    uint32_t meta_mb;   /* metadata block cache per volume */
    BlockBackend *blk;
    /* mounted partitions; a slot stays in use (vol NULL) for a partition
       that holds no file system yet, so that it can be formatted */
    FFSVol *vol[CF_MAX_VOLUMES];
    struct {
        bool used, read_only;
        uint64_t off;
        uint32_t blocks, bsize, reserved;
    } slot[CF_MAX_VOLUMES];
    uint64_t calls;
    /* writes are kept briefly (as FFS's own delayed writes) and sent by
       this timer, on a large backlog, VM stop, reset and exit */
    QEMUTimer *commit_timer;
    uint32_t pending_ops;
    /* a volume idle for a while is marked clean on the disk */
    QEMUTimer *clean_timer;
    /* an error from writing a volume's queued blocks, given to the guest
       with its next change */
    int verr[CF_MAX_VOLUMES];
    /* writes failing: failures in a row (since the last clean commit), for
       the retry delay and one warning per streak */
    uint32_t fail_streak;
    bool stopped_on_error; /* werror stopped the VM: no error to the guest */
    VMChangeStateEntry *vmstate;
    Notifier exit_notifier;
    uint8_t *rbuf;      /* READ's bounce buffer (CF_READ_CHUNK), kept */
};

#define CF_COMMIT_DELAY_MS 50
#define CF_COMMIT_MAX_OPS  256
/*
 * Idle this long, the volume is marked clean on the disk (two flushes); the
 * next write marks it dirty first (one more). Each flush holds the BQL, so
 * the guest stops for it (about 3 ms on an SSD, 10-100 ms on a hard disk or
 * with macOS's full fsync). 5 s, as ext4's commit interval: work that writes
 * every few seconds no longer pays three flushes each time. A crash before
 * the clean mark means a validation at the next mount, as before.
 */
#define CF_CLEAN_DELAY_MS  5000
#define CF_RETRY_MS        1000 /* first retry of failed writes */
#define CF_COMMIT_MAX_BYTES (16u << 20) /* queued data that starts a commit at once */
/* queued while a commit is still being written: past this the guest waits
   for it (the queue would grow at the guest's speed, not the disk's) */
#define CF_COMMIT_WAIT_BYTES (64u << 20)
#define CF_READ_CHUNK (1u << 20)

/* ---- optional timing (CELERITAS_FS_STATS=1): printed when QEMU exits ---- */

static struct {
    bool on;
    uint64_t op_n[32], op_ns[32];
    uint64_t io_n[2], io_ns[2], io_bytes[2], mem_ns;
} stats;

static void stats_dump(void)
{
    for (int w = 0; w < 2; w++) {
        fprintf(stderr, "celeritas-fs stats: disk %s: %" PRIu64 " calls, %" PRIu64 " bytes, %.1f ms (%.2f us each)\n",
                w ? "writes" : "reads", stats.io_n[w], stats.io_bytes[w], stats.io_ns[w] / 1e6,
                stats.io_n[w] ? stats.io_ns[w] / 1e3 / stats.io_n[w] : 0.0);
    }
    fprintf(stderr, "celeritas-fs stats: guest memory %.1f ms\n", stats.mem_ns / 1e6);
    for (int i = 0; i < 32; i++) {
        if (stats.op_n[i]) {
            fprintf(stderr, "celeritas-fs stats: op %2d: %8" PRIu64 " calls, %8.2f us each\n", i, stats.op_n[i],
                    stats.op_ns[i] / 1e3 / stats.op_n[i]);
        }
    }
}

/* ---- guest memory, through the guest CPU's MMU ---- */

static void *guest_page(CPUState *cpu, uint32_t va, uint32_t len, bool write)
{
    if (!tcg_enabled()) {
        return NULL;
    }
    void *host = NULL;
    CPUTLBEntryFull *full;
    int flags = probe_access_full_mmu(cpu_env(cpu), va, len,
                                      write ? MMU_DATA_STORE : MMU_DATA_LOAD,
                                      cpu_mmu_index(cpu, false), &host, &full);
    return flags == 0 ? host : NULL;
}

static bool guest_rw(CPUState *cpu, uint32_t va, void *buf, uint32_t len, bool write)
{
    int64_t t0 = stats.on ? get_clock() : 0;
    uint32_t page = qemu_target_page_size();
    uint8_t *b = buf;
    while (len > 0) {
        uint32_t n = MIN(len, page - (va & (page - 1)));
        void *h = guest_page(cpu, va, n, write);
        if (h) {
            if (write) {
                memcpy(h, b, n);
            } else {
                memcpy(b, h, n);
            }
        } else if (!celeritas_guest_can_access(cpu, va, n, write) || cpu_memory_rw_debug(cpu, va, b, n, write)) {
            return false;
        }
        va += n;
        b += n;
        len -= n;
    }
    if (stats.on) {
        stats.mem_ns += get_clock() - t0;
    }
    return true;
}

/* a NUL-terminated string: read up to each page end, not byte by byte
   (the bytes after the NUL in that page are read too, never past it) */
static bool guest_string(CPUState *cpu, uint32_t va, char *out, uint32_t size)
{
    uint32_t page = qemu_target_page_size();
    for (uint32_t i = 0; i < size;) {
        uint32_t n = MIN(size - i, page - ((va + i) & (page - 1)));
        if (!guest_rw(cpu, va + i, &out[i], n, false)) {
            return false;
        }
        if (memchr(&out[i], 0, n)) {
            return true;
        }
        i += n;
    }
    out[size - 1] = 0;
    return false;
}

/* ---- disk ---- */

/*
 * A failed write: the drive's werror policy (as IDE): with "stop" or
 * "enospc" on a full disk the VM stops; the engine keeps the blocks
 * queued and writes them again after the VM goes on (cf_vm_state)
 */
static void cf_write_error(CFState *s, int ret)
{
    if (s->fail_streak++ == 0) {
        warn_report("celeritas-fs: writing to the disk failed (%d); the blocks stay queued and "
                    "are written again, less often while it keeps failing", ret);
    }
    if (runstate_is_running()) {
        BlockErrorAction a = blk_get_error_action(s->blk, false, -ret);
        if (a == BLOCK_ERROR_ACTION_STOP) {
            s->stopped_on_error = true;
            blk_error_action(s->blk, a, false, -ret);
        }
    }
}

/* the delay before queued writes are tried again: 1 s, doubling while
   they keep failing, up to 32 s */
static int64_t cf_retry_ms(CFState *s)
{
    return (int64_t)CF_RETRY_MS << MIN(s->fail_streak, 5u);
}

/* a commit's error for the guest (the next change hears of it), unless
   the VM stopped for it */
static void cf_note_error(CFState *s, int i, int e)
{
    if (!s->stopped_on_error) {
        s->verr[i] = e;
    }
}

static int disk_io(void *opaque, uint64_t off, void *buf, uint32_t len, bool write)
{
    CFState *s = opaque;
    int64_t t0 = stats.on ? get_clock() : 0;
    int r = write ? blk_pwrite(s->blk, off, len, buf, 0) : blk_pread(s->blk, off, len, buf, 0);
    if (stats.on) {
        stats.io_n[write]++;
        stats.io_bytes[write] += len;
        stats.io_ns[write] += get_clock() - t0;
    }
    if (r < 0 && write) {
        cf_write_error(s, r);
    }
    return r < 0 ? -1 : 0;
}

static int disk_flush(void *opaque)
{
    CFState *s = opaque;
    return blk_flush(s->blk) < 0 ? -1 : 0;
}

/* false: the guest buffer is not writable (the call fails, as READ) */
static bool put_info(CPUState *cpu, uint32_t va, const FFSInfo *fi)
{
    uint8_t b[CF_IN_BYTES];
    memset(b, 0, sizeof b);
    uint32_t w[11] = { fi->key, (uint32_t)fi->type, fi->real_key, fi->protect,
                       (uint32_t)(fi->size >> 32), (uint32_t)fi->size, fi->blocks,
                       fi->date.days, fi->date.mins, fi->date.ticks, fi->parent };
    for (int i = 0; i < 11; i++) {
        stl_be_p(b + 4 * i, w[i]);
    }
    memcpy(b + CF_IN_NAME_OFF, fi->name, sizeof fi->name);
    memcpy(b + CF_IN_COMMENT_OFF, fi->comment, sizeof fi->comment);
    return guest_rw(cpu, va, b, sizeof b, true);
}

/* ---- calls ---- */

/* one asynchronous write of a commit */
typedef struct CFWrite {
    CFState *s;
    FFSVol *v;
    QEMUIOVector qiov;
    uint64_t off;
    uint32_t len;
    int64_t t0;
} CFWrite;

static void cf_write_done(void *opaque, int ret)
{
    CFWrite *w = opaque;
    if (stats.on) {
        stats.io_n[1]++;
        stats.io_bytes[1] += w->len;
        stats.io_ns[1] += get_clock() - w->t0;
    }
    if (ret < 0) {
        cf_write_error(w->s, ret);
    }
    ffs_write_done(w->v, ret >= 0, w->off, w->len);
    qemu_iovec_destroy(&w->qiov);
    g_free(w);
}

static void cf_write_async(void *opaque, FFSVol *v, uint64_t off, const struct iovec *iov, uint32_t n)
{
    CFState *s = opaque;
    CFWrite *w = g_new0(CFWrite, 1);
    w->s = s;
    w->v = v;
    w->off = off;
    w->t0 = stats.on ? get_clock() : 0;
    qemu_iovec_init(&w->qiov, n);
    for (uint32_t i = 0; i < n; i++) {
        qemu_iovec_add(&w->qiov, iov[i].iov_base, iov[i].iov_len);
        w->len += iov[i].iov_len;
    }
    blk_aio_pwritev(s->blk, off, &w->qiov, 0, cf_write_done, w);
}

static void cf_commit_all(CFState *s);

/*
 * The queued writes of all volumes to the disk without waiting: the
 * guest goes on while QEMU's block layer writes them. A volume whose
 * previous commit is still being written waits for the next round.
 */
static void cf_commit_async_all(CFState *s)
{
    static int sync = -1;
    if (sync < 0) {
        const char *e = getenv("CELERITAS_FS_SYNC"); /* 1: commit synchronously, for comparisons */
        sync = e && *e == '1';
    }
    if (sync) {
        cf_commit_all(s);
        return;
    }
    if (s->fail_streak) {
        /* writes are failing: they are tried again from the clean timer,
           with a growing delay, not at each change */
        s->pending_ops = 0;
        timer_del(s->commit_timer);
        if (s->clean_timer && !timer_pending(s->clean_timer)) {
            timer_mod(s->clean_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + cf_retry_ms(s));
        }
        return;
    }
    bool again = false;
    for (int i = 0; i < CF_MAX_VOLUMES; i++) {
        if (s->vol[i]) {
            bool busy;
            int e = ffs_commit_async(s->vol[i], cf_write_async, &busy);
            if (busy && ffs_pending_bytes(s->vol[i]) > CF_COMMIT_WAIT_BYTES) {
                blk_drain(s->blk);
                e = ffs_commit_async(s->vol[i], cf_write_async, &busy);
            }
            if (e) {
                cf_note_error(s, i, e);
            }
            again |= busy;
        }
    }
    s->pending_ops = 0;
    if (again) {
        timer_mod(s->commit_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + CF_COMMIT_DELAY_MS);
    } else if (s->commit_timer) {
        timer_del(s->commit_timer);
    }
    if (s->clean_timer) {
        timer_mod(s->clean_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + CF_CLEAN_DELAY_MS);
    }
}

/* nothing written for a while: each volume flushed and marked clean, so
   that a crash from now on needs no validation */
static void cf_clean_timer(void *opaque)
{
    CFState *s = opaque;
    bool busy = s->pending_ops != 0;
    for (int i = 0; i < CF_MAX_VOLUMES; i++) {
        busy |= s->vol[i] && ffs_commit_in_flight(s->vol[i]);
    }
    if (busy) {
        timer_mod(s->clean_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + CF_CLEAN_DELAY_MS);
        return;
    }
    bool again = false;
    for (int i = 0; i < CF_MAX_VOLUMES; i++) {
        if (s->vol[i] && !ffs_is_clean(s->vol[i])) {
            int e = ffs_mark_clean(s->vol[i]);
            if (e) {
                cf_note_error(s, i, e);
                again = true;
            }
        }
    }
    if (!again && s->fail_streak) {
        info_report("celeritas-fs: the queued writes are on the disk again");
        s->fail_streak = 0;
    }
    /* failed writes stay queued: try again later (not while stopped) */
    if (again && runstate_is_running()) {
        s->fail_streak++;
        timer_mod(s->clean_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + cf_retry_ms(s));
    }
}

/* everything on the disk before returning (VM stop, exit, reset,
   unmount, an explicit flush) */
static void cf_commit_all(CFState *s)
{
    bool inflight = false;
    for (int i = 0; i < CF_MAX_VOLUMES; i++) {
        inflight |= s->vol[i] && ffs_commit_in_flight(s->vol[i]);
    }
    if (inflight && s->blk) {
        blk_drain(s->blk);
    }
    for (int i = 0; i < CF_MAX_VOLUMES; i++) {
        if (s->vol[i]) {
            int e = ffs_commit(s->vol[i]);
            if (!e) {
                e = ffs_mark_clean(s->vol[i]);
            }
            if (e) {
                cf_note_error(s, i, e);
            }
        }
    }
    s->pending_ops = 0;
    if (s->commit_timer) {
        timer_del(s->commit_timer);
    }
}

static void cf_commit_timer(void *opaque)
{
    cf_commit_async_all(opaque);
}

static void cf_vm_state(void *opaque, bool running, RunState state)
{
    CFState *s = opaque;
    if (!running) {
        cf_commit_all(s);
    } else if (s->clean_timer) {
        if (s->stopped_on_error) {
            /* the VM stopped for a write error (werror=stop): the guest
               hears nothing of it, the blocks are written again now */
            s->stopped_on_error = false;
            s->fail_streak = 0;
            for (int i = 0; i < CF_MAX_VOLUMES; i++) {
                s->verr[i] = 0;
                if (s->vol[i]) {
                    ffs_clear_error(s->vol[i]);
                }
            }
        }
        /* writes that failed before a stop (werror) go out again */
        timer_mod(s->clean_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + CF_RETRY_MS);
    }
}

static void cf_at_exit(Notifier *n, void *data)
{
    cf_commit_all(container_of(n, CFState, exit_notifier));
}

static void cf_unmount_all(CFState *s)
{
    cf_commit_all(s);
    for (int i = 0; i < CF_MAX_VOLUMES; i++) {
        ffs_unmount(s->vol[i]);
        s->vol[i] = NULL;
        s->slot[i].used = false;
    }
}

/* the guest is reset: its handlers mount again */
static void cf_reset(DeviceState *d)
{
    cf_unmount_all(CELERITAS_FS(d));
}

/*
 * A guest reboot on this machine does not reset the PCI devices, and
 * celfs never unmounts (a boot just ends): each boot would take more
 * volume slots. Every boot sets the BARs up again, so a write to the BAR
 * (or memory decoding turned off) commits and unmounts everything.
 */
static void cf_config_write(PCIDevice *dev, uint32_t addr, uint32_t val, int len)
{
    pci_default_write_config(dev, addr, val, len);
    if (ranges_overlap(addr, len, PCI_BASE_ADDRESS_0, 4) ||
        (ranges_overlap(addr, len, PCI_COMMAND, 2) && !(dev->config[PCI_COMMAND] & PCI_COMMAND_MEMORY))) {
        cf_unmount_all(CELERITAS_FS(dev));
        /* a new boot: translations of the old one go (the kernel's MSR
           helper is recognised at translation time, see translate.c) */
        if (tcg_enabled() && current_cpu) {
            queue_tb_flush(current_cpu);
        }
    }
}

/* mounts slot vi (its geometry is set); r[1], r[2]: dostype, root */
static int cf_mount_slot(CFState *s, uint32_t vi, uint32_t *r)
{
    int e;
    FFSVol *v = ffs_mount(disk_io, disk_flush, s, s->slot[vi].off, s->slot[vi].blocks, s->slot[vi].bsize,
                          s->slot[vi].reserved, s->slot[vi].read_only, &e);
    if (!v) {
        r[1] = r[2] = 0;
        return e;
    }
    ffs_set_data_cache(v, (uint64_t)s->cache_mb << 20);
    ffs_set_meta_cache(v, (uint64_t)s->meta_mb << 20);
    s->vol[vi] = v;
    r[1] = ffs_dostype(v);
    r[2] = ffs_root_key(v);
    return FFS_OK;
}

static int cf_call(CFState *s, CPUState *cpu, uint32_t *rq)
{
    uint32_t op = rq[CF_RQ_OP], vi = rq[CF_RQ_VOL];
    uint32_t *a = &rq[CF_RQ_A0], *r = &rq[CF_RQ_R0];
    char name[512];
    FFSInfo fi;
    int e;

    if (op == CF_OP_MOUNT) {
        if (!s->blk) {
            s->blk = blk_by_name(s->drive ? s->drive : "");
            if (!s->blk) {
                error_report("celeritas-fs: no drive '%s'", s->drive ? s->drive : "");
                /* not NOT_A_DOS_DISK: the handler takes that as mounted */
                return FFS_ERR_NO_DISK;
            }
        }
        /* only partitions of our drive: the guest's device name and unit */
        char dev[64];
        if (!guest_string(cpu, rq[CF_RQ_NAME], dev, sizeof dev) ||
            strcasecmp(dev, s->devname ? s->devname : "a1ide.device") || (a[5] >> 8) != s->unit) {
            return FFS_ERR_NO_DISK;
        }
        uint64_t off = ((uint64_t)a[0] << 32) | a[1], len = (uint64_t)a[2] * a[3];
        /* the partition must lie on the drive: the engine trusts num_blocks
           for its allocations and loop bounds (the guest chooses them).
           A failed mount, not NOT_A_DOS_DISK (the handler takes that as a
           mounted volume without a file system) */
        int64_t dlen = blk_getlength(s->blk);
        if (a[2] == 0 || a[3] == 0 || dlen < 0 || off > (uint64_t)dlen || len > (uint64_t)dlen - off) {
            return FFS_ERR_SEEK_ERROR;
        }
        /* one engine per partition: two would each keep their own bitmap */
        for (uint32_t i = 0; i < CF_MAX_VOLUMES; i++) {
            if (s->slot[i].used && off < s->slot[i].off + (uint64_t)s->slot[i].blocks * s->slot[i].bsize &&
                s->slot[i].off < off + len) {
                return FFS_ERR_OBJECT_IN_USE;
            }
        }
        for (vi = 0; vi < CF_MAX_VOLUMES && s->slot[vi].used; vi++) {
        }
        if (vi == CF_MAX_VOLUMES) {
            return FFS_ERR_NO_FREE_STORE;
        }
        s->slot[vi].used = true;
        s->slot[vi].off = off;
        s->slot[vi].blocks = a[2];
        s->slot[vi].bsize = a[3];
        s->slot[vi].reserved = a[4];
        s->slot[vi].read_only = (a[5] & CF_MOUNT_READONLY) != 0 || !blk_is_writable(s->blk);
        s->verr[vi] = 0;
        r[0] = vi;
        e = cf_mount_slot(s, vi, r);
        if (e && e != FFS_ERR_NOT_A_DOS_DISK) {
            s->slot[vi].used = false;
        }
        return e;
    }
    if (vi >= CF_MAX_VOLUMES || !s->slot[vi].used) {
        return FFS_ERR_NOT_A_DOS_DISK;
    }
    /* operations that also work without a file system; those that unmount
       or commit at once wait for writes still in flight */
    if ((op == CF_OP_UNMOUNT || op == CF_OP_FLUSH || op == CF_OP_REMOUNT || op == CF_OP_FORMAT) && s->vol[vi] &&
        ffs_commit_in_flight(s->vol[vi])) {
        blk_drain(s->blk);
    }
    /* an earlier write to the disk failed: the next change hears of it */
    if (op >= CF_OP_CREATE && op <= CF_OP_RELABEL && s->verr[vi]) {
        e = s->verr[vi];
        s->verr[vi] = 0;
        return e;
    }
    /* while writes keep failing, the queue does not grow without bound */
    if (op >= CF_OP_CREATE && op <= CF_OP_RELABEL && s->fail_streak && s->vol[vi] &&
        ffs_pending_bytes(s->vol[vi]) > CF_COMMIT_WAIT_BYTES) {
        return FFS_ERR_DISK_WRITE_PROTECTED;
    }
    switch (op) {
    case CF_OP_UNMOUNT:
        ffs_unmount(s->vol[vi]);
        s->vol[vi] = NULL;
        s->slot[vi].used = false;
        return FFS_OK;
    case CF_OP_FLUSH:
        /* everything on stable storage, the volume marked clean; an
           earlier failed write is reported after that */
        e = s->vol[vi] ? ffs_mark_clean(s->vol[vi]) : FFS_OK;
        if (!e && s->verr[vi]) {
            e = s->verr[vi];
        }
        s->verr[vi] = 0;
        if (a[0] & CF_FLUSH_DETACH) {
            /* Inhibit: tools may write the partition now; what this
               volume still holds (writes that failed) must not go over
               theirs later, from the timer or an unmount */
            ffs_discard(s->vol[vi]);
            s->vol[vi] = NULL;
        }
        return e;
    case CF_OP_REMOUNT:
        /* the partition again from the disk (after an inhibit: tools may
           have written it directly) */
        ffs_unmount(s->vol[vi]);
        s->vol[vi] = NULL;
        r[0] = vi;
        return cf_mount_slot(s, vi, r);
    case CF_OP_FORMAT: {
        if (s->slot[vi].read_only) {
            return FFS_ERR_DISK_WRITE_PROTECTED;
        }
        if (!guest_string(cpu, rq[CF_RQ_NAME], name, sizeof name)) {
            return FFS_ERR_INVALID_COMPONENT_NAME;
        }
        FFSDate fnow = { a[3], a[4], a[5] };
        ffs_unmount(s->vol[vi]);
        s->vol[vi] = NULL;
        e = ffs_format(disk_io, s, s->slot[vi].off, s->slot[vi].blocks, s->slot[vi].bsize, s->slot[vi].reserved,
                       a[1], name, &fnow);
        if (!e) {
            e = blk_flush(s->blk) < 0 ? FFS_ERR_DISK_WRITE_PROTECTED : FFS_OK;
        }
        r[0] = vi;
        int me = cf_mount_slot(s, vi, r);
        return e ? e : me;
    }
    }
    if (!s->vol[vi]) {
        return FFS_ERR_NOT_A_DOS_DISK;
    }
    FFSVol *v = s->vol[vi];
    switch (op) {
    case CF_OP_VOLINFO: {
        uint32_t tot, used, bs;
        memset(&fi, 0, sizeof fi);
        e = ffs_volume_info(v, fi.name, sizeof fi.name, &fi.date, &tot, &used, &bs);
        if (e) {
            return e;
        }
        fi.key = ffs_root_key(v);
        fi.type = FFS_ST_ROOT;
        fi.size = tot;
        fi.blocks = used;
        r[0] = bs;
        r[1] = ffs_writable(v);
        return put_info(cpu, rq[CF_RQ_BUF], &fi) ? FFS_OK : FFS_ERR_NO_FREE_STORE;
    }
    case CF_OP_LOCATE:
        if (!guest_string(cpu, rq[CF_RQ_NAME], name, sizeof name)) {
            return FFS_ERR_INVALID_COMPONENT_NAME;
        }
        return (a[1] & 1) ? ffs_locate_entry(v, a[0], name, &r[0]) : ffs_locate(v, a[0], name, &r[0]);
    case CF_OP_EXAMINE:
        e = ffs_examine(v, a[0], &fi);
        if (!e && !put_info(cpu, rq[CF_RQ_BUF], &fi)) {
            e = FFS_ERR_NO_FREE_STORE;
        }
        return e;
    case CF_OP_DIRNEXT: {
        uint64_t cur = ((uint64_t)a[1] << 32) | a[2];
        e = ffs_dir_next(v, a[0], &cur, &fi);
        if (!e) {
            r[0] = cur >> 32;
            r[1] = (uint32_t)cur;
            if (!put_info(cpu, rq[CF_RQ_BUF], &fi)) {
                e = FFS_ERR_NO_FREE_STORE;
            }
        }
        return e;
    }
    case CF_OP_DIRBATCH: {
        uint64_t cur = ((uint64_t)a[1] << 32) | a[2];
        uint32_t max = MIN(rq[CF_RQ_LEN], 256u), n = 0;
        e = FFS_OK;
        for (; n < max; n++) {
            uint64_t next = cur;
            e = ffs_dir_next(v, a[0], &next, &fi);
            if (e) {
                break;
            }
            if (!put_info(cpu, rq[CF_RQ_BUF] + n * CF_IN_BYTES, &fi)) {
                e = FFS_ERR_NO_FREE_STORE;
                break; /* the cursor stays before this entry */
            }
            cur = next;
        }
        r[0] = cur >> 32;
        r[1] = (uint32_t)cur;
        r[2] = n;
        return n ? 0 : e;
    }
    case CF_OP_PARENT:
        return ffs_parent(v, a[0], &r[0]);
    case CF_OP_READ: {
        uint64_t pos = ((uint64_t)a[1] << 32) | a[2];
        uint32_t len = rq[CF_RQ_LEN], va = rq[CF_RQ_BUF], total = 0;
        uint32_t csize = CF_READ_CHUNK;
        if (!s->rbuf) {
            s->rbuf = g_malloc(CF_READ_CHUNK);
        }
        uint8_t *chunk = s->rbuf;
        r[0] = 0;
        while (len > 0) {
            uint32_t n = MIN(len, csize), done;
            e = ffs_read(v, a[0], pos, chunk, n, &done);
            if (e) {
                return e;
            }
            if (done && !guest_rw(cpu, va, chunk, done, true)) {
                return FFS_ERR_NO_FREE_STORE;
            }
            total += done;
            r[0] = total;
            if (done < n) {
                break;
            }
            pos += done;
            va += done;
            len -= done;
        }
        return FFS_OK;
    }
    case CF_OP_READLINK: {
        char link[1024];
        e = ffs_read_softlink(v, a[0], link, sizeof link);
        if (e) {
            return e;
        }
        uint32_t n = strlen(link) + 1;
        if (n > rq[CF_RQ_LEN]) {
            return FFS_ERR_OBJECT_TOO_LARGE;
        }
        return guest_rw(cpu, rq[CF_RQ_BUF], link, n, true) ? FFS_OK : FFS_ERR_NO_FREE_STORE;
    }
    }

    /* ---- writing ---- */
    FFSDate now = { a[3], a[4], a[5] };
    uint32_t parent;
    const char *leaf;
    switch (op) {
    case CF_OP_CREATE:
        if (!guest_string(cpu, rq[CF_RQ_NAME], name, sizeof name)) {
            return FFS_ERR_INVALID_COMPONENT_NAME;
        }
        e = ffs_split_path(v, a[0], name, &parent, &leaf);
        return e ? e : ffs_create(v, parent, leaf, (int32_t)a[1], &now, &r[0]);
    case CF_OP_WRITE: {
        uint64_t pos = ((uint64_t)a[1] << 32) | a[2];
        uint32_t len = rq[CF_RQ_LEN], va = rq[CF_RQ_BUF], total = 0;
        uint8_t chunk[65536];
        r[0] = 0;
        while (len > 0) {
            uint32_t n = MIN(len, (uint32_t)sizeof chunk), done;
            if (!guest_rw(cpu, va, chunk, n, false)) {
                return FFS_ERR_NO_FREE_STORE;
            }
            e = ffs_write(v, a[0], pos, chunk, n, &now, &done);
            total += done;
            r[0] = total;
            if (e) {
                return e;
            }
            pos += done;
            va += done;
            len -= done;
        }
        return FFS_OK;
    }
    case CF_OP_SETSIZE:
        return ffs_set_size(v, a[0], ((uint64_t)a[1] << 32) | a[2], &now);
    case CF_OP_DELETE:
        if (!guest_string(cpu, rq[CF_RQ_NAME], name, sizeof name)) {
            return FFS_ERR_INVALID_COMPONENT_NAME;
        }
        e = ffs_split_path(v, a[0], name, &parent, &leaf);
        return e ? e : ffs_delete(v, parent, leaf, &now);
    case CF_OP_RENAME: {
        char name2[512];
        uint32_t parent2;
        const char *leaf2;
        if (!guest_string(cpu, rq[CF_RQ_NAME], name, sizeof name) ||
            !guest_string(cpu, rq[CF_RQ_NAME2], name2, sizeof name2)) {
            return FFS_ERR_INVALID_COMPONENT_NAME;
        }
        e = ffs_split_path(v, a[0], name, &parent, &leaf);
        if (!e) {
            e = ffs_split_path(v, a[1], name2, &parent2, &leaf2);
        }
        return e ? e : ffs_rename(v, parent, leaf, parent2, leaf2, &now);
    }
    case CF_OP_SETPROT:
        return ffs_set_protect(v, a[0], a[1]);
    case CF_OP_SETCOMMENT:
        if (!guest_string(cpu, rq[CF_RQ_NAME], name, sizeof name)) {
            return FFS_ERR_OBJECT_TOO_LARGE;
        }
        return ffs_set_comment(v, a[0], name);
    case CF_OP_SETDATE:
        return ffs_set_date(v, a[0], &now);
    case CF_OP_MAKELINK: {
        char text[512];
        if (!guest_string(cpu, rq[CF_RQ_NAME], name, sizeof name)) {
            return FFS_ERR_INVALID_COMPONENT_NAME;
        }
        if (a[2] && !guest_string(cpu, rq[CF_RQ_NAME2], text, sizeof text)) {
            return FFS_ERR_OBJECT_TOO_LARGE;
        }
        e = ffs_split_path(v, a[0], name, &parent, &leaf);
        return e ? e : ffs_make_link(v, parent, leaf, a[1], a[2] ? text : NULL, &now, &r[0]);
    }
    case CF_OP_RELABEL:
        if (!guest_string(cpu, rq[CF_RQ_NAME], name, sizeof name)) {
            return FFS_ERR_INVALID_COMPONENT_NAME;
        }
        return ffs_relabel(v, name, &now);
    }
    return FFS_ERR_ACTION_NOT_KNOWN;
}

static uint64_t cf_read(void *opaque, hwaddr addr, unsigned size)
{
    switch (addr) {
    case CF_REG_MAGIC:
        return CF_MAGIC;
    case CF_REG_VERSION:
        return CF_VERSION;
    case CF_REG_CAPS:
        return CF_CAPS;
    }
    return 0;
}

static void cf_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    CFState *s = opaque;
    CPUState *cpu = current_cpu;
    uint32_t rq[CF_RQ_WORDS];
    if (addr != CF_REG_CALL || !cpu) {
        return;
    }
    if (!guest_rw(cpu, val, rq, sizeof rq, false)) {
        return;
    }
    for (int i = 0; i < CF_RQ_WORDS; i++) {
        rq[i] = be32_to_cpu(rq[i]);
    }
    int64_t t0 = stats.on ? get_clock() : 0;
    uint32_t op = rq[CF_RQ_OP];
    rq[CF_RQ_ERROR] = cf_call(s, cpu, rq);
    /* writing operations: their blocks go to the disk shortly (each
       block once, however many operations wrote it) */
    if (op >= CF_OP_CREATE && op <= CF_OP_RELABEL) {
        uint32_t wvi = rq[CF_RQ_VOL];
        FFSVol *wv = wvi < CF_MAX_VOLUMES ? s->vol[wvi] : NULL;
        if (++s->pending_ops >= CF_COMMIT_MAX_OPS || (wv && ffs_pending_bytes(wv) > CF_COMMIT_MAX_BYTES)) {
            cf_commit_async_all(s);
        } else if (!timer_pending(s->commit_timer)) {
            timer_mod(s->commit_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + CF_COMMIT_DELAY_MS);
        }
    }
    s->calls++;
    if (stats.on && op < 32) {
        stats.op_n[op]++;
        stats.op_ns[op] += get_clock() - t0;
    }
    for (int i = 0; i < CF_RQ_WORDS; i++) {
        rq[i] = cpu_to_be32(rq[i]);
    }
    /* only the result words go back */
    guest_rw(cpu, val + 4 * CF_RQ_ERROR, &rq[CF_RQ_ERROR], 4, true);
    guest_rw(cpu, val + 4 * CF_RQ_R0, &rq[CF_RQ_R0], 6 * 4, true);
}

static const MemoryRegionOps cf_ops = {
    .read = cf_read,
    .write = cf_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void cf_realize(PCIDevice *dev, Error **errp)
{
    CFState *ms = CELERITAS_FS(dev);
    error_setg(&ms->migration_blocker,
               "celeritas-fs: the host file system (caches, bitmap, queued writes) cannot be saved or migrated");
    if (migrate_add_blocker(&ms->migration_blocker, errp) < 0) {
        return;
    }
    CFState *s = CELERITAS_FS(dev);
    memory_region_init_io(&s->mmio, OBJECT(s), &cf_ops, s, "celeritas-fs", 0x1000);
    pci_register_bar(dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->mmio);
    s->commit_timer = timer_new_ms(QEMU_CLOCK_REALTIME, cf_commit_timer, s);
    s->clean_timer = timer_new_ms(QEMU_CLOCK_REALTIME, cf_clean_timer, s);
    s->vmstate = qemu_add_vm_change_state_handler(cf_vm_state, s);
    s->exit_notifier.notify = cf_at_exit;
    qemu_add_exit_notifier(&s->exit_notifier);
    const char *st = getenv("CELERITAS_FS_STATS");
    if (st && *st && *st != '0' && !stats.on) {
        stats.on = true;
        atexit(stats_dump);
    }
}

static void cf_exit(PCIDevice *dev)
{
    migrate_del_blocker(&CELERITAS_FS(dev)->migration_blocker);
    CFState *s = CELERITAS_FS(dev);
    cf_unmount_all(s);
    qemu_remove_exit_notifier(&s->exit_notifier);
    qemu_del_vm_change_state_handler(s->vmstate);
    timer_free(s->commit_timer);
    timer_free(s->clean_timer);
    s->commit_timer = NULL;
    s->clean_timer = NULL;
    g_free(s->rbuf);
    s->rbuf = NULL;
}

static const Property cf_props[] = {
    DEFINE_PROP_STRING("drive", CFState, drive),
    DEFINE_PROP_STRING("devname", CFState, devname),
    DEFINE_PROP_UINT32("unit", CFState, unit, 0),
    DEFINE_PROP_UINT32("cache-mb", CFState, cache_mb, 64),
    DEFINE_PROP_UINT32("meta-mb", CFState, meta_mb, 64),
};

static void cf_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    k->realize = cf_realize;
    k->exit = cf_exit;
    k->config_write = cf_config_write;
    device_class_set_legacy_reset(dc, cf_reset);
    k->vendor_id = CF_VENDOR_ID;
    k->device_id = CF_DEVICE_ID;
    k->revision = 1;
    k->class_id = PCI_CLASS_OTHERS;
    dc->desc = "Celeritas file system (AmigaDOS file systems done by the host)";
    device_class_set_props(dc, cf_props);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo cf_info = {
    .name = TYPE_CELERITAS_FS,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(CFState),
    .class_init = cf_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void cf_register_types(void)
{
    type_register_static(&cf_info);
}

type_init(cf_register_types)
