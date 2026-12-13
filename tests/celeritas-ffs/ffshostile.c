/*
 * ffshostile: the Celeritas host FFS engine on damaged or hostile disks.
 *
 * The disk belongs to the guest, so every chain on it (hash chains,
 * extension lists, link chains) may loop or run into another. Each case
 * plants one such chain, then runs the engine calls that walk it: every
 * call must come back with an error (or a result) quickly, without
 * touching memory it does not own. Run it under ASan.
 *
 * These are the 12-13 review's reproductions (bl_read and dc_records
 * capacities that wrapped at 32 bits, ord_build looping per hash slot).
 *
 *   cc -O1 -g -fsanitize=address,undefined -Iinclude -o ffshostile \
 *      tests/celeritas-ffs/ffshostile.c hw/misc/celeritas_ffs.c
 *   ./ffshostile
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include "hw/misc/celeritas_ffs.h"

#define BS 512
#define LONGS (BS / 4)
#define BLOCKS (1u << 25) /* 16 GB, sparse */
#define T_LIST 16
#define MAX_SECONDS 1.0   /* per engine call: a loop must be found, not walked out */

static uint8_t *disk;
static int fails, tests;

static int io(void *o, uint64_t off, void *buf, uint32_t len, bool wr)
{
    (void)o;
    if (off + len > (uint64_t)BLOCKS * BS) {
        return -1;
    }
    if (wr) {
        memcpy(disk + off, buf, len);
    } else {
        memcpy(buf, disk + off, len);
    }
    return 0;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24, p[1] = v >> 16, p[2] = v >> 8, p[3] = v;
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static uint8_t *blk(uint32_t key)
{
    return disk + (uint64_t)key * BS;
}

/* word n of a block; negative n counts from the end (L-n) */
static void pw(uint32_t key, int n, uint32_t v)
{
    put32(blk(key) + 4 * (n < 0 ? LONGS + n : n), v);
}

static void fixsum(uint32_t key)
{
    uint8_t *b = blk(key);
    put32(b + 20, 0);
    uint32_t s = 0;
    for (int i = 0; i < LONGS; i++) {
        s += get32(b + 4 * i);
    }
    put32(b + 20, -s);
}

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static FFSDate date0;

static FFSVol *fresh(uint32_t dostype)
{
    int e;
    memset(disk, 0, (size_t)4 << 20);
    madvise(disk, (size_t)BLOCKS * BS, MADV_DONTNEED);
    e = ffs_format(io, NULL, 0, BLOCKS, BS, 2, dostype, "T", &date0);
    FFSVol *v = e ? NULL : ffs_mount(io, NULL, NULL, 0, BLOCKS, BS, 2, false, &e);
    if (!v) {
        printf("FAIL format/mount %08x: %d\n", dostype, e);
        exit(1);
    }
    return v;
}

static FFSVol *remount(void)
{
    int e;
    FFSVol *v = ffs_mount(io, NULL, NULL, 0, BLOCKS, BS, 2, false, &e);
    if (!v) {
        printf("     (remount refused: %d)\n", e);
    }
    return v;
}

/* the call's result is free; it must come back fast */
#define CALL(what, expr)                                                       \
    do {                                                                       \
        double t0_ = now_s();                                                  \
        int r_ = (expr);                                                       \
        double dt_ = now_s() - t0_;                                            \
        tests++;                                                               \
        if (dt_ > MAX_SECONDS) {                                               \
            fails++;                                                           \
            printf("FAIL %s: %.2f s (result %d)\n", what, dt_, r_);            \
        } else {                                                               \
            printf("ok   %s: result %d, %.3f s\n", what, r_, dt_);             \
        }                                                                      \
    } while (0)

/* a file whose extension block links to itself (bl_read) */
static void ext_loop(void)
{
    FFSVol *v = fresh(0x444f5303);
    uint32_t key, done;
    ffs_create(v, 0, "f", FFS_ST_FILE, &date0, &key);
    ffs_unmount(v);
    uint32_t x = key + 1000;
    pw(key, 2, 72);
    pw(key, -2, x);
    for (int i = 0; i < 72; i++) {
        pw(key, -51 - i, 0x41414141);
    }
    pw(key, -47, 72 * BS);
    fixsum(key);
    memset(blk(x), 0, BS);
    pw(x, 0, T_LIST), pw(x, 1, x), pw(x, 2, 72), pw(x, -2, x), pw(x, -3, key), pw(x, -1, (uint32_t)-3);
    for (int i = 0; i < 72; i++) {
        pw(x, -51 - i, 0x42424242);
    }
    fixsum(x);
    v = remount();
    if (!v) {
        return;
    }
    CALL("write through a looping extension list", ffs_write(v, key, 0, "z", 1, &date0, &done));
    CALL("set size through a looping extension list", ffs_set_size(v, key, 0, &date0));
    CALL("delete through a looping extension list", ffs_delete(v, 0, "f", &date0));
    ffs_unmount(v);
}

/* a two-block extension cycle x -> y -> x (not a self-link) */
static void ext_cycle2(void)
{
    FFSVol *v = fresh(0x444f5301);
    uint32_t key, done;
    ffs_create(v, 0, "g", FFS_ST_FILE, &date0, &key);
    ffs_unmount(v);
    uint32_t x = key + 1000, y = key + 2000;
    pw(key, 2, 72), pw(key, -2, x), pw(key, -47, 72 * BS);
    fixsum(key);
    uint32_t xy[2] = {x, y};
    for (int j = 0; j < 2; j++) {
        uint32_t b = xy[j];
        memset(blk(b), 0, BS);
        pw(b, 0, T_LIST), pw(b, 1, b), pw(b, 2, 72), pw(b, -2, xy[!j]), pw(b, -3, key), pw(b, -1, (uint32_t)-3);
        fixsum(b);
    }
    v = remount();
    if (!v) {
        return;
    }
    CALL("write through a two-block extension cycle", ffs_write(v, key, 0, "z", 1, &date0, &done));
    ffs_unmount(v);
}

/* a header whose hash chain links to itself, on DOS\3 (sorted listing,
   lookup) and DOS\5 (directory cache rebuilt at commit: dc_records) */
static void hash_loop(uint32_t dostype)
{
    FFSVol *v = fresh(dostype);
    uint32_t key, k2;
    ffs_create(v, 0, "abcdefghijklmnopqrstuvwxyz0123", FFS_ST_FILE, &date0, &key);
    ffs_unmount(v);
    pw(key, -4, key);
    memset(blk(key) + 4 * (LONGS - 46), 79, 80); /* a long comment: big cache records */
    fixsum(key);
    v = remount();
    if (!v) {
        return;
    }
    uint64_t cur = 0;
    FFSInfo fi;
    char what[96];
    snprintf(what, sizeof what, "DOS\\%u listing a looping hash chain", dostype & 7);
    CALL(what, ffs_dir_next(v, 0, &cur, &fi) || ffs_dir_next(v, 0, &cur, &fi));
    snprintf(what, sizeof what, "DOS\\%u lookup along a looping hash chain", dostype & 7);
    CALL(what, ffs_locate(v, 0, "abcdefghijklmnopqrstuvwxyz0123x", &k2));
    snprintf(what, sizeof what, "DOS\\%u create, then commit (cache rebuild)", dostype & 7);
    CALL(what, ffs_create(v, 0, "x", FFS_ST_FILE, &date0, &k2) || ffs_commit(v));
    ffs_unmount(v);
}

/* a hard link whose target's link chain loops back to the target */
static void link_loop(void)
{
    FFSVol *v = fresh(0x444f5303);
    uint32_t key, lk;
    ffs_create(v, 0, "t", FFS_ST_FILE, &date0, &key);
    int e = ffs_make_link(v, 0, "l", key, NULL, &date0, &lk);
    ffs_commit(v);
    ffs_locate_entry(v, 0, "l", &lk);
    ffs_unmount(v);
    if (e) {
        printf("     (link not made: %d)\n", e);
        return;
    }
    pw(key, -10, key); /* the target's chain now loops on itself */
    fixsum(key);
    v = remount();
    if (!v) {
        return;
    }
    CALL("delete a hard link along a looping link chain", ffs_delete(v, 0, "l", &date0));
    ffs_unmount(v);
}

/* mount-time validation of a volume with a looping hash chain and a
   looping extension list (the bitmap marked invalid) */
static void validate_loops(void)
{
    FFSVol *v = fresh(0x444f5303);
    uint32_t a, b;
    ffs_create(v, 0, "a", FFS_ST_FILE, &date0, &a);
    ffs_create(v, 0, "b", FFS_ST_FILE, &date0, &b);
    ffs_unmount(v);
    pw(a, -4, a);
    fixsum(a);
    uint32_t x = b + 1000;
    pw(b, 2, 1), pw(b, -51, b + 5), pw(b, -2, x), pw(b, -47, 2 * BS);
    fixsum(b);
    memset(blk(x), 0, BS);
    pw(x, 0, T_LIST), pw(x, 1, x), pw(x, 2, 1), pw(x, -51, b + 6), pw(x, -2, x), pw(x, -3, b), pw(x, -1, (uint32_t)-3);
    fixsum(x);
    uint32_t root = (BLOCKS - 1 + 2) / 2;
    pw(root, -50, 0); /* bitmap flag: not valid */
    fixsum(root);
    int e;
    double t0 = now_s();
    v = ffs_mount(io, NULL, NULL, 0, BLOCKS, BS, 2, false, &e);
    double dt = now_s() - t0;
    tests++;
    if (dt > 10 * MAX_SECONDS) { /* validation reads the whole bitmap */
        fails++;
        printf("FAIL validating a volume with loops: %.2f s\n", dt);
    } else {
        printf("ok   validating a volume with loops: %s, %.3f s\n", v ? "mounted" : "refused", dt);
    }
    if (v) {
        ffs_unmount(v);
    }
}

/*
 * DOS\5: a tree of directories that fans out on itself (each one names
 * the next in every hash slot, as its parent), and one that names itself.
 * Enough directories dirtied that the commit rebuilds every directory's
 * cache from the root (dirty_all): the walk must visit each one once
 */
#define TREE_DEPTH 30
#define DIRTY_DIRS 1100
static void dir_tree_loop(void)
{
    FFSVol *v = fresh(0x444f5305);
    uint32_t d[TREE_DEPTH + 1], self, k;
    char name[16];
    d[0] = 0;
    for (int i = 1; i <= TREE_DEPTH; i++) {
        if (ffs_create(v, i == 1 ? 0 : d[i - 1], "d", FFS_ST_USERDIR, &date0, &d[i])) {
            printf("FAIL creating the tree\n");
            exit(1);
        }
    }
    ffs_create(v, 0, "self", FFS_ST_USERDIR, &date0, &self);
    uint32_t *many = malloc(DIRTY_DIRS * sizeof *many);
    for (int i = 0; i < DIRTY_DIRS; i++) {
        snprintf(name, sizeof name, "m%d", i);
        ffs_create(v, 0, name, FFS_ST_USERDIR, &date0, &many[i]);
    }
    ffs_unmount(v);
    for (int i = 1; i < TREE_DEPTH; i++) {
        for (int slot = 6; slot < LONGS - 50; slot++) {
            pw(d[i], slot, d[i + 1]);
        }
        fixsum(d[i]);
    }
    pw(self, -3, self);
    for (int slot = 6; slot < LONGS - 50; slot++) {
        pw(self, slot, self);
    }
    fixsum(self);
    v = remount();
    if (!v) {
        free(many);
        return;
    }
    for (int i = 0; i < DIRTY_DIRS; i++) {
        ffs_create(v, many[i], "f", FFS_ST_FILE, &date0, &k);
    }
    CALL("DOS\\5 commit: every directory cache, the tree loops", ffs_commit(v));
    ffs_unmount(v);
    free(many);
}

/* one entry's header with a bad checksum: the entries with lower keys
   are still listed, then the error (before: the listing failed at once) */
static void bad_entry(void)
{
    FFSVol *v = fresh(0x444f5303);
    uint32_t keys[8];
    char name[16];
    for (int i = 0; i < 8; i++) {
        snprintf(name, sizeof name, "f%d", i);
        ffs_create(v, 0, name, FFS_ST_FILE, &date0, &keys[i]);
    }
    ffs_unmount(v);
    uint32_t bad = keys[5];
    put32(blk(bad) + 20, get32(blk(bad) + 20) + 1);
    v = remount();
    if (!v) {
        return;
    }
    uint64_t cur = 0;
    FFSInfo fi;
    int n = 0, e;
    while ((e = ffs_dir_next(v, 0, &cur, &fi)) == FFS_OK) {
        n++;
    }
    int lower = 0;
    for (int i = 0; i < 8; i++) {
        lower += keys[i] < bad;
    }
    tests++;
    if (n == lower && e != FFS_ERR_NO_MORE_ENTRIES) {
        printf("ok   a bad entry: %d entries listed before it, then error %d\n", n, e);
    } else {
        fails++;
        printf("FAIL a bad entry: %d entries listed (must be %d), then %d\n", n, lower, e);
    }
    ffs_unmount(v);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    alarm(300); /* a loop that is walked out is a failure, not a hang */
    disk = mmap(NULL, (size_t)BLOCKS * BS, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (disk == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    ext_loop();
    ext_cycle2();
    hash_loop(0x444f5303);
    hash_loop(0x444f5305);
    link_loop();
    validate_loops();
    dir_tree_loop();
    bad_entry();
    printf("%s (%d of %d failed)\n", fails ? "FAILED" : "ALL PASSED", fails, tests);
    return fails != 0;
}
