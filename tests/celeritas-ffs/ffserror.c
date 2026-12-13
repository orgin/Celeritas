/*
 * ffserror: the Celeritas host FFS engine when the disk refuses writes,
 * and the mount-time validator (the 12-13 review's items 9 and 10, and
 * celfs M1).
 *
 * - A failed write (a full host disk: the root can still be rewritten,
 *   new blocks cannot) must not leave the volume marked valid, and the
 *   blocks must reach the disk once it takes writes again: by a later
 *   commit (synchronous) or after the run is reported failed
 *   (asynchronous).
 * - The validator at mount writes the "valid" flag only after flushing
 *   everything else.
 * - The validator keeps the comment blocks of long names (DOS\7) in use.
 *
 *   cc -O1 -g -fsanitize=address,undefined -Iinclude -o ffserror \
 *      tests/celeritas-ffs/ffserror.c hw/misc/celeritas_ffs.c
 *   ./ffserror
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#ifdef _WIN32
/* as in hw/misc/celeritas_ffs.c: Windows has no <sys/uio.h> */
struct iovec {
    void *iov_base;
    size_t iov_len;
};
#else
#include <sys/uio.h>
#endif
#include "hw/misc/celeritas_ffs.h"

#define BS 512
#define LONGS (BS / 4)
#define BLOCKS 16384u /* 8 MB */
#define ROOT ((BLOCKS - 1 + 2) / 2)

static uint8_t disk[(size_t)BLOCKS * BS];
static int fails, tests;
static bool fail_writes;      /* every write fails but the root's */
static int writes_since_flush, flushes;
static bool flag_before_flush; /* the root went out valid with writes not flushed */

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24, p[1] = v >> 16, p[2] = v >> 8, p[3] = v;
}

static uint32_t rw(uint32_t key, int n)
{
    return get32(disk + (uint64_t)key * BS + 4 * (n < 0 ? LONGS + n : n));
}

static void fixsum(uint32_t key)
{
    uint8_t *b = disk + (uint64_t)key * BS;
    put32(b + 20, 0);
    uint32_t s = 0;
    for (int i = 0; i < LONGS; i++) {
        s += get32(b + 4 * i);
    }
    put32(b + 20, -s);
}

static int io(void *o, uint64_t off, void *buf, uint32_t len, bool wr)
{
    (void)o;
    if (off + len > sizeof disk) {
        return -1;
    }
    if (!wr) {
        memcpy(buf, disk + off, len);
        return 0;
    }
    bool root = off == (uint64_t)ROOT * BS && len == BS;
    if (fail_writes && !root) {
        return -1;
    }
    if (root && get32((uint8_t *)buf + 4 * (LONGS - 50)) == 0xffffffff && writes_since_flush) {
        flag_before_flush = true;
    }
    memcpy(disk + off, buf, len);
    writes_since_flush += !root;
    return 0;
}

static int flush(void *o)
{
    (void)o;
    flushes++;
    writes_since_flush = 0;
    return 0;
}

static void check(const char *what, bool ok)
{
    tests++;
    fails += !ok;
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}

static FFSDate date0;

static FFSVol *mount(void)
{
    int e;
    FFSVol *v = ffs_mount(io, flush, NULL, 0, BLOCKS, BS, 2, false, &e);
    if (!v) {
        printf("FAIL mount: %d\n", e);
        exit(1);
    }
    return v;
}

static FFSVol *fresh(uint32_t dostype)
{
    memset(disk, 0, sizeof disk);
    if (ffs_format(io, NULL, 0, BLOCKS, BS, 2, dostype, "T", &date0)) {
        printf("FAIL format\n");
        exit(1);
    }
    return mount();
}

static uint8_t data[64 << 10];

/* the file "f" is there and holds data */
static bool file_ok(void)
{
    FFSVol *v = mount();
    uint32_t key, done = 0;
    static uint8_t back[sizeof data];
    bool ok = !ffs_locate(v, 0, "f", &key) && !ffs_read(v, key, 0, back, sizeof back, &done) &&
              done == sizeof back && !memcmp(back, data, sizeof data);
    ffs_unmount(v);
    return ok;
}

/* synchronous commits: the error comes back, the flag stays clear, and
   the blocks go out at the next commit after the disk is back */
static void sync_error(void)
{
    FFSVol *v = fresh(0x444f5303);
    uint32_t key, done;
    ffs_create(v, 0, "f", FFS_ST_FILE, &date0, &key);
    ffs_write(v, key, 0, data, sizeof data, &date0, &done);
    fail_writes = true;
    int e = ffs_commit(v);
    check("sync: the commit reports the failed writes", e != 0);
    e = ffs_mark_clean(v);
    check("sync: marking clean fails while blocks are not on the disk", e != 0);
    check("sync: the flag on the disk is not valid", rw(ROOT, -50) != 0xffffffff);
    e = ffs_commit(v);
    check("sync: the next commit reports the error again", e != 0);
    fail_writes = false;
    e = ffs_commit(v);
    check("sync: with the disk back, the commit writes them", e == 0);
    e = ffs_mark_clean(v);
    check("sync: then the volume is marked clean", e == 0 && rw(ROOT, -50) == 0xffffffff);
    ffs_unmount(v);
    check("sync: after a remount the file is whole", file_ok());
}

/* asynchronous commits: each run is reported failed; the blocks are
   queued again and a later commit writes them */
static struct { uint64_t off, len; } runs[4096];
static int nruns;

static void aw(void *o, FFSVol *v, uint64_t off, const struct iovec *iov, uint32_t n)
{
    (void)o, (void)v, (void)iov;
    runs[nruns].off = off;
    runs[nruns].len = (uint64_t)n * BS;
    nruns++;
}

static void async_error(void)
{
    FFSVol *v = fresh(0x444f5303);
    uint32_t key, done;
    bool busy;
    ffs_create(v, 0, "f", FFS_ST_FILE, &date0, &key);
    ffs_write(v, key, 0, data, sizeof data, &date0, &done);
    nruns = 0;
    ffs_commit_async(v, aw, &busy);
    for (int i = 0; i < nruns; i++) {
        ffs_write_done(v, false, runs[i].off, runs[i].len);
    }
    check("async: the failed runs' blocks are queued again", ffs_pending_bytes(v) >= sizeof data);
    fail_writes = true;
    int e = ffs_mark_clean(v);
    check("async: marking clean fails while the disk refuses", e != 0 && rw(ROOT, -50) != 0xffffffff);
    fail_writes = false;
    e = ffs_mark_clean(v);
    check("async: with the disk back, the volume is written and marked clean",
          e == 0 && rw(ROOT, -50) == 0xffffffff);
    ffs_unmount(v);
    check("async: after a remount the file is whole", file_ok());
}

/* DOS\7: a long name with a comment has a comment block; an unclean
   volume is validated at mount and must keep it */
static void longname_comment(void)
{
    FFSVol *v = fresh(0x444f5307);
    char name[101], comment[71];
    memset(name, 'n', 100), name[100] = 0;
    memset(comment, 'c', 70), comment[70] = 0;
    uint32_t key, done;
    ffs_create(v, 0, name, FFS_ST_FILE, &date0, &key);
    ffs_set_comment(v, key, comment);
    ffs_unmount(v);
    uint32_t cb = rw(key, -18);
    check("DOS\\7: the entry has a comment block", cb != 0);
    /* as after a crash: the flag clear */
    put32(disk + (uint64_t)ROOT * BS + 4 * (LONGS - 50), 0);
    fixsum(ROOT);
    flushes = 0;
    flag_before_flush = false;
    v = mount();
    check("validation flushes before it sets the flag", flushes > 0 && !flag_before_flush &&
          rw(ROOT, -50) == 0xffffffff);
    /* new blocks: the allocator starts at the root, where the comment is */
    uint32_t k2;
    ffs_create(v, 0, "g", FFS_ST_FILE, &date0, &k2);
    ffs_write(v, k2, 0, data, sizeof data, &date0, &done);
    ffs_commit(v);
    FFSInfo fi;
    ffs_examine(v, key, &fi);
    check("DOS\\7: after validation and new writes the comment is intact", !strcmp(fi.comment, comment));
    ffs_unmount(v);
}

/* a write larger than the free space writes what fits, then DISK_FULL;
   extra < 0: the data blocks fit, the extension blocks they need do not */
static void disk_full(int extra)
{
    FFSVol *v = fresh(0x444f5303);
    uint32_t total, used, bs, key, done = 0;
    char name[32], what[96];
    FFSDate d;
    ffs_volume_info(v, name, sizeof name, &d, &total, &used, &bs);
    uint32_t free_blocks = total - used;
    size_t len = (size_t)(free_blocks + extra) * BS;
    uint8_t *big = malloc(len);
    for (size_t i = 0; i < len; i++) {
        big[i] = (uint8_t)(i * 7 + i / BS);
    }
    ffs_create(v, 0, "h", FFS_ST_FILE, &date0, &key);
    int e = ffs_write(v, key, 0, big, (uint32_t)len, &date0, &done);
    snprintf(what, sizeof what, "disk full (free %+d blocks)", extra);
    printf("     %s: result %d, %u of %zu bytes\n", what, e, done, len);
    /* the extension blocks take one block in 72 */
    check("disk full: the write says so", e == FFS_ERR_DISK_FULL);
    check("disk full: the part that fits is written",
          done >= (uint64_t)(free_blocks - free_blocks / 70 - 4) * BS);
    ffs_unmount(v);
    v = mount();
    FFSInfo fi;
    ffs_examine(v, key, &fi);
    check("disk full: after a remount the file's size is what was written", fi.size == done);
    uint8_t *back = malloc(done + 1);
    uint32_t got = 0;
    ffs_read(v, key, 0, back, done, &got);
    check("disk full: and it reads back", got == done && !memcmp(back, big, done));
    ffs_volume_info(v, name, sizeof name, &d, &total, &used, &bs);
    uint32_t file_blocks = (done + BS - 1) / BS;
    file_blocks += 1 + (file_blocks > 72 ? (file_blocks - 1) / 72 : 0); /* header, extensions */
    check("disk full: no blocks leaked", used == total - free_blocks + file_blocks);
    free(back);
    free(big);
    ffs_unmount(v);
}

int main(void)
{
    for (size_t i = 0; i < sizeof data; i++) {
        data[i] = (uint8_t)(i * 7 + 3);
    }
    sync_error();
    async_error();
    longname_comment();
    disk_full(100);
    disk_full(-100);
    printf("%s (%d of %d failed)\n", fails ? "FAILED" : "ALL PASSED", fails, tests);
    return fails != 0;
}
