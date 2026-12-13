/*
 * Celeritas host FFS engine: see include/hw/misc/celeritas_ffs.h.
 *
 * On-disk format (all values big-endian 32-bit words; "L-n" is word n
 * counted from the end of a block of L words):
 *   root block       type 2 (T_SHORT), secondary type 1, hash table at 6,
 *                    bitmap flag L-50, bitmap pointers L-49..L-25, bitmap
 *                    extension L-24, dates L-23 / L-10 / L-7, name BSTR
 *                    L-20, blocks used L-11 and dostype L-4 (DOS\6, \7)
 *   entry header     own key 1, (file) block count 2, first data 4,
 *                    checksum 5, data/hash table 6.., protection L-48,
 *                    size L-47, comment BSTR L-46, date L-23, name BSTR
 *                    L-20 (long names: name+comment BSTRs at L-46, extra
 *                    comment block L-18, date L-15), hard link target L-11,
 *                    link chain L-10, hash chain L-4, parent L-3,
 *                    extension L-2, secondary type L-1
 *   bitmap           bit set = block free; bit 0 of word 1 of the first
 *                    bitmap block is block 'reserved'
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hw/misc/celeritas_ffs.h"
#ifdef _WIN32
/* Windows has no <sys/uio.h>. QEMU defines struct iovec there with these
   members (include/qemu/osdep.h), so celeritas_fs.c sees the same type. */
struct iovec {
    void *iov_base;
    size_t iov_len;
};
#else
#include <sys/uio.h>
#endif

#define T_SHORT 2
#define T_DATA 8
#define T_LIST 16
#define T_COMMENT 64
#define T_DIRCACHE 33

#define CACHE_SLOTS_MIN 4096 /* direct-mapped block cache: at mount, and the least */
#define READ_AHEAD 16        /* blocks read at once on a cache miss (aligned) */
#define IOV_PIECES 512       /* blocks per asynchronous write at most */
#define MIN_U64(a, b) ((a) < (b) ? (a) : (b))

typedef struct CacheSlot {
    uint32_t key;
    bool valid;
    bool hdr_ok;   /* checked as a header (get_header) since filled or stored */
    uint8_t *data;
} CacheSlot;

struct FFSVol {
    FFSBlockIO io;
    void *opaque;
    FFSFlush flush;     /* the disk's write cache to stable storage (or NULL) */
    /* the block lists of the files last written (blc_key), most recent
       first: programs that write two or three files in turn */
#define BLC_FILES 4
    struct BlockList *blc[BLC_FILES];
    uint32_t blc_key[BLC_FILES];
    /* directory listing order: the entries of ord_dir sorted by header key
       (FFS's own order); a link or unlink in ord_dir patches it (ord_add,
       ord_del), changes elsewhere leave it alone */
    uint32_t *ord_keys;
    uint32_t ord_n, ord_cap, ord_dir;
    bool ord_valid;
    bool disk_valid;    /* the root on the disk says "bitmap valid" */
    bool marking_clean;
    uint64_t part_offset;
    uint32_t num_blocks, bsize, longs, reserved, root;
    uint32_t dsize, dhdr; /* file data bytes per data block and where they start
                             (FFS: the whole block; OFS: after a 24-byte header) */
    uint32_t dostype;
    bool ffs, intl, longname, read_only;
    /* DOS\4, \5: directory caches. Directories whose cache must be rebuilt
       (marked by store(), rebuilt at ffs_commit) */
    bool dircache, dc_busy;
    uint32_t dirty_n, dirty[1024];
    bool dirty_all;
    uint32_t hash_size;
    /* metadata block cache (ffs_set_meta_cache): direct-mapped; a miss reads
       the aligned run of READ_AHEAD blocks around it and keeps the blocks
       whose slots are free */
    CacheSlot *cache;
    uint32_t cache_mask;
    uint8_t *cache_mem, *ra_buf;
    /* file data cache (ffs_set_data_cache): direct-mapped, write-through;
       dc_key[i] = block + 1, 0 = empty */
    uint32_t dc_slots, *dc_key;
    uint8_t *dc_data;
    uint8_t *tmp; /* one block of scratch */
    /* blocks written by the current operation, sent at ffs_commit():
       each block once, runs of consecutive blocks in one write */
    uint32_t pend_n, pend_cap, *pend_key, *pend_hash, pend_hsize;
    uint8_t *pend_data;
    int pend_err;
    /* blocks were lost (a failed write that could not be queued again):
       the volume is not marked clean again in this mount */
    bool io_lost;
    /* the validator could not walk part of the tree (val_dir) */
    bool val_incomplete;
    bool read_failed;   /* a disk read failed (raw_read), for val_dir */
    /* the validator's chain cuts (block, word), made only when the whole
       tree could be walked */
    uint32_t (*val_cuts)[2];
    uint32_t val_ncuts, val_cap;
    /* blocks of an asynchronous commit still being written (sorted keys);
       reads see them under the queued writes */
    uint32_t infl_n, infl_out, *infl_key, *infl_idx, *infl_owner_keys;
    uint8_t *infl_data;

    /* allocation bitmap (writable volumes): bit set = free; bit n is
       block reserved + n */
    uint32_t *bm;
    uint32_t bm_bits, bm_per;     /* map words per bitmap block */
    uint32_t bm_nblocks, *bm_keys;
    uint8_t *bm_dirty;
    uint32_t bm_free, bm_hint;
};

/*
 * Chains on the disk (hash chains, extension lists, link chains) are the
 * guest's to write, so they may loop. Brent's cycle check finds a loop
 * within about twice its length plus its lead-in, with no memory: call
 * loop_step() with each key of the chain; true means it was seen before.
 */
typedef struct LoopCheck {
    uint32_t mark, power, lam;
} LoopCheck;

#define LOOP_CHECK_INIT { 0, 1, 0 }

static bool loop_step(LoopCheck *c, uint32_t key)
{
    if (key == c->mark) {
        return true;
    }
    if (++c->lam == c->power) {
        c->mark = key;
        c->power <<= 1;
        c->lam = 0;
    }
    return false;
}

/* ---- big-endian words ---- */

static inline uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static inline void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

/* word n of block b; negative n counts from the end */
static inline uint32_t W(FFSVol *v, const uint8_t *b, int n)
{
    if (n < 0) {
        n += v->longs;
    }
    return be32(b + 4 * n);
}

/* ---- block access ---- */

static int64_t pend_find(FFSVol *v, uint32_t key);

/* the in-flight index of block key, or -1 */
static int64_t infl_find(FFSVol *v, uint32_t key)
{
    uint32_t lo = 0, hi = v->infl_n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (v->infl_key[mid] < key) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo < v->infl_n && v->infl_key[lo] == key ? (int64_t)lo : -1;
}

/* queued writes not yet on the disk win over what the disk has (those in
   flight first, then the newer queued ones) */
static void pend_overlay(FFSVol *v, uint32_t key, uint32_t count, uint8_t *buf)
{
    if (v->infl_n) {
        for (uint32_t i = 0; i < count; i++) {
            int64_t p = infl_find(v, key + i);
            if (p >= 0) {
                memcpy(buf + (uint64_t)i * v->bsize, v->infl_data + (uint64_t)v->infl_idx[p] * v->bsize, v->bsize);
            }
        }
    }
    if (!v->pend_n) {
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        int64_t p = pend_find(v, key + i);
        if (p >= 0) {
            memcpy(buf + (uint64_t)i * v->bsize, v->pend_data + (uint64_t)p * v->bsize, v->bsize);
        }
    }
}

static int raw_read(FFSVol *v, uint32_t key, void *buf)
{
    if (key >= v->num_blocks) {
        return FFS_ERR_OBJECT_NOT_FOUND;
    }
    if (v->io(v->opaque, v->part_offset + (uint64_t)key * v->bsize, buf, v->bsize, false)) {
        v->read_failed = true;
        return FFS_ERR_NOT_A_DOS_DISK;
    }
    pend_overlay(v, key, 1, buf);
    return FFS_OK;
}

/* a cached block; valid until the next get_block call that maps the same
   slot, so callers copy what they need before reading another block */
static const uint8_t *get_block(FFSVol *v, uint32_t key, int *err)
{
    CacheSlot *s = &v->cache[key & v->cache_mask];
    if (s->valid && s->key == key) {
        return s->data;
    }
    /* one read for the aligned run around it: FFS keeps headers and
       directory blocks close together. The other blocks go only into free
       slots, so no block a caller holds is replaced. */
    uint32_t base = key & ~(uint32_t)(READ_AHEAD - 1);
    uint32_t n = MIN_U64(READ_AHEAD, v->num_blocks - base);
    if (key < v->num_blocks && n > 1 &&
        !v->io(v->opaque, v->part_offset + (uint64_t)base * v->bsize, v->ra_buf, (uint64_t)n * v->bsize, false)) {
        pend_overlay(v, base, n, v->ra_buf);
        for (uint32_t i = 0; i < n; i++) {
            CacheSlot *o = &v->cache[(base + i) & v->cache_mask];
            if (base + i == key || !o->valid) {
                memcpy(o->data, v->ra_buf + (uint64_t)i * v->bsize, v->bsize);
                o->hdr_ok = false;
                o->key = base + i;
                o->valid = true;
            }
        }
        return s->data;
    }
    s->hdr_ok = false;
    *err = raw_read(v, key, s->data);
    if (*err) {
        s->valid = false;
        return NULL;
    }
    s->key = key;
    s->valid = true;
    return s->data;
}

/* (re)sizes the metadata block cache to about 'bytes' (emptied) */
static int meta_cache_alloc(FFSVol *v, uint64_t bytes)
{
    uint64_t want = bytes / v->bsize, slots = CACHE_SLOTS_MIN;
    while (slots * 2 <= want && slots < v->num_blocks) {
        slots *= 2;
    }
    CacheSlot *c = calloc(slots, sizeof *c);
    uint8_t *mem = malloc(slots * v->bsize);
    if (!c || !mem) {
        free(c);
        free(mem);
        return FFS_ERR_NO_FREE_STORE;
    }
    for (uint64_t i = 0; i < slots; i++) {
        c[i].data = mem + i * v->bsize;
    }
    free(v->cache);
    free(v->cache_mem);
    v->cache = c;
    v->cache_mem = mem;
    v->cache_mask = slots - 1;
    return FFS_OK;
}

void ffs_set_meta_cache(FFSVol *v, uint64_t bytes)
{
    /* the cache holds no unwritten data (queued writes are kept apart) */
    meta_cache_alloc(v, bytes);
}

static bool checksum_ok(FFSVol *v, const uint8_t *b, int chk_word)
{
    uint32_t sum = 0;
    for (uint32_t i = 0; i < v->longs; i++) {
        sum += be32(b + 4 * i);
    }
    (void)chk_word;
    return sum == 0;
}

/* header block (root, dir, file, link) with checksum and own key checked */
static const uint8_t *get_header(FFSVol *v, uint32_t key, int *err)
{
    const uint8_t *b = get_block(v, key, err);
    if (!b) {
        return NULL;
    }
    /* the checksum once per fill or store, not at every look-up */
    CacheSlot *s = &v->cache[key & v->cache_mask];
    bool cached = s->valid && s->key == key && s->data == b;
    if (cached && s->hdr_ok) {
        return b;
    }
    if (W(v, b, 0) != T_SHORT || !checksum_ok(v, b, 5) ||
        (key != v->root && W(v, b, 1) != key)) {
        *err = FFS_ERR_NOT_A_DOS_DISK;
        return NULL;
    }
    if (cached) {
        s->hdr_ok = true;
    }
    return b;
}

/* ---- names ---- */

static inline uint8_t up(FFSVol *v, uint8_t c)
{
    if (c >= 'a' && c <= 'z') {
        return c - 32;
    }
    if (v->intl && c >= 0xe0 && c <= 0xfe && c != 0xf7) {
        return c - 32;
    }
    return c;
}

static uint32_t name_hash(FFSVol *v, const uint8_t *name, uint32_t len)
{
    uint32_t h = len;
    for (uint32_t i = 0; i < len; i++) {
        h = (h * 13 + up(v, name[i])) & 0x7ff;
    }
    return h % v->hash_size;
}

static bool name_eq(FFSVol *v, const uint8_t *a, uint32_t alen, const uint8_t *b, uint32_t blen)
{
    if (alen != blen) {
        return false;
    }
    for (uint32_t i = 0; i < alen; i++) {
        if (up(v, a[i]) != up(v, b[i])) {
            return false;
        }
    }
    return true;
}

/* the name BSTR of an entry header (pointer into the block, length) */
static const uint8_t *entry_name(FFSVol *v, const uint8_t *b, uint32_t *len)
{
    const uint8_t *p;
    if (v->longname) {
        p = b + 4 * (v->longs - 46);
        *len = p[0] > 107 ? 107 : p[0];
    } else {
        p = b + 4 * (v->longs - 20);
        *len = p[0] > 30 ? 30 : p[0];
    }
    return p + 1;
}

/* ---- mount ---- */

/* the longest name of the format; longer ones are cut to it (as FFS does,
   for new names and lookups alike) */
static uint32_t max_name(FFSVol *v)
{
    return v->longname ? 107u : 30u;
}

static uint32_t name_len(FFSVol *v, const char *name)
{
    uint32_t n = (uint32_t)strlen(name);
    return n > max_name(v) ? max_name(v) : n;
}

static int load_bitmap(FFSVol *v);
static int ffs_validate(FFSVol *v);
static void blc_drop(FFSVol *v);

FFSVol *ffs_mount(FFSBlockIO io, FFSFlush flush, void *opaque, uint64_t part_offset,
                  uint32_t num_blocks, uint32_t block_size, uint32_t reserved,
                  bool read_only, int *err)
{
    if (block_size < 512 || block_size > 65536 || (block_size & 3) || num_blocks < reserved + 2) {
        *err = FFS_ERR_NOT_A_DOS_DISK;
        return NULL;
    }
    FFSVol *v = calloc(1, sizeof(*v));
    if (!v) {
        *err = FFS_ERR_NO_FREE_STORE;
        return NULL;
    }
    v->io = io;
    v->flush = flush;
    v->opaque = opaque;
    v->part_offset = part_offset;
    v->num_blocks = num_blocks;
    v->bsize = block_size;
    v->longs = block_size / 4;
    v->reserved = reserved;
    v->read_only = read_only;
    v->hash_size = v->longs - 56;
    v->tmp = malloc(block_size);
    v->ra_buf = malloc((size_t)block_size * READ_AHEAD);
    if (!v->tmp || !v->ra_buf || meta_cache_alloc(v, (uint64_t)CACHE_SLOTS_MIN * block_size)) {
        ffs_unmount(v);
        *err = FFS_ERR_NO_FREE_STORE;
        return NULL;
    }
    /* the boot block holds the dostype */
    int e = raw_read(v, 0, v->tmp);
    if (e) {
        ffs_unmount(v);
        *err = e;
        return NULL;
    }
    v->dostype = be32(v->tmp);
    if ((v->dostype & 0xffffff00) != 0x444f5300 || (v->dostype & 0xff) > 7) {
        ffs_unmount(v);
        *err = FFS_ERR_NOT_A_DOS_DISK;
        return NULL;
    }
    uint32_t variant = v->dostype & 0xff;
    v->ffs = variant & 1;
    v->dhdr = v->ffs ? 0 : 24;
    v->dsize = block_size - v->dhdr;
    v->intl = variant >= 2;
    v->longname = variant >= 6;
    v->dircache = variant == 4 || variant == 5;
    /* root in the middle of the partition (as FFS places it) */
    v->root = (num_blocks - 1 + reserved) / 2;
    const uint8_t *r = get_header(v, v->root, &e);
    if (!r || W(v, r, -1) != FFS_ST_ROOT) {
        ffs_unmount(v);
        *err = r ? FFS_ERR_NOT_A_DOS_DISK : e;
        return NULL;
    }
    /* the bitmap (read-only mounts too: Info counts from it) */
    if (load_bitmap(v) != FFS_OK) {
        /* no usable bitmap (and no validating on a read-only mount) */
        free(v->bm);
        free(v->bm_keys);
        free(v->bm_dirty);
        v->bm = NULL;
        v->bm_keys = NULL;
        v->bm_dirty = NULL;
        v->read_only = true;
    }
    *err = FFS_OK;
    return v;
}

void ffs_unmount(FFSVol *v)
{
    if (!v) {
        return;
    }
    /* queued writes (and directory caches to rebuild) go out first, then
       the bitmap is marked valid */
    if (v->bm || !v->dircache) {
        ffs_commit(v);
        ffs_mark_clean(v);
    }
    ffs_discard(v);
}

void ffs_discard(FFSVol *v)
{
    if (!v) {
        return;
    }
    blc_drop(v);
    free(v->bm);
    free(v->bm_keys);
    free(v->bm_dirty);
    free(v->cache);
    free(v->cache_mem);
    free(v->ra_buf);
    free(v->ord_keys);
    free(v->pend_key);
    free(v->pend_data);
    free(v->pend_hash);
    free(v->infl_key);
    free(v->infl_idx);
    free(v->infl_owner_keys);
    free(v->infl_data);
    free(v->dc_key);
    free(v->dc_data);
    free(v->tmp);
    free(v);
}

void ffs_set_data_cache(FFSVol *v, uint64_t bytes)
{
    free(v->dc_key);
    free(v->dc_data);
    v->dc_key = NULL;
    v->dc_data = NULL;
    v->dc_slots = 0;
    uint64_t n = bytes / v->bsize;
    if (n > v->num_blocks) {
        n = v->num_blocks;
    }
    if (n < 64) {
        return;
    }
    /* calloc: the pages are only really used once filled */
    v->dc_key = calloc(n, sizeof *v->dc_key);
    v->dc_data = calloc(n, v->bsize);
    if (!v->dc_key || !v->dc_data) {
        free(v->dc_key);
        free(v->dc_data);
        v->dc_key = NULL;
        v->dc_data = NULL;
        return;
    }
    v->dc_slots = (uint32_t)n;
}

/* the cached data of block key, or NULL */
static uint8_t *dc_get(FFSVol *v, uint32_t key)
{
    if (!v->dc_slots) {
        return NULL;
    }
    uint32_t i = key % v->dc_slots;
    return v->dc_key[i] == key + 1 ? v->dc_data + (uint64_t)i * v->bsize : NULL;
}

static void dc_put(FFSVol *v, uint32_t key, const void *data)
{
    if (v->dc_slots) {
        uint32_t i = key % v->dc_slots;
        memcpy(v->dc_data + (uint64_t)i * v->bsize, data, v->bsize);
        v->dc_key[i] = key + 1;
    }
}

uint32_t ffs_dostype(FFSVol *v) { return v->dostype; }
uint32_t ffs_root_key(FFSVol *v) { return v->root; }

int ffs_volume_info(FFSVol *v, char *name, uint32_t name_size, FFSDate *created,
                    uint32_t *blocks_total, uint32_t *blocks_used, uint32_t *block_size)
{
    int e;
    const uint8_t *r = get_header(v, v->root, &e);
    if (!r) {
        return e;
    }
    const uint8_t *n = r + 4 * (v->longs - 20);
    uint32_t len = n[0] > 30 ? 30 : n[0];
    if (len >= name_size) {
        len = name_size - 1;
    }
    memcpy(name, n + 1, len);
    name[len] = 0;
    created->days = W(v, r, -7);
    created->mins = W(v, r, -6);
    created->ticks = W(v, r, -5);
    *blocks_total = v->num_blocks;
    /* from the bitmap when it is loaded (every variant); else the root's
       count, which only DOS\6/\7 keep */
    if (v->bm) {
        *blocks_used = v->bm_bits - v->bm_free + v->reserved;
    } else {
        *blocks_used = v->longname ? W(v, r, -11) + v->reserved : 0;
    }
    *block_size = v->bsize;
    return FFS_OK;
}

/* ---- entries ---- */

int ffs_examine(FFSVol *v, uint32_t key, FFSInfo *info)
{
    int e;
    if (key == 0) {
        key = v->root;
    }
    const uint8_t *b = get_header(v, key, &e);
    if (!b) {
        return e;
    }
    memset(info, 0, sizeof(*info));
    info->key = key;
    info->type = (int32_t)W(v, b, -1);
    info->real_key = key;
    info->parent = key == v->root ? 0 : W(v, b, -3);
    if (key == v->root) {
        const uint8_t *n = b + 4 * (v->longs - 20);
        uint32_t len = n[0] > 30 ? 30 : n[0];
        memcpy(info->name, n + 1, len);
        info->date.days = W(v, b, -23);
        info->date.mins = W(v, b, -22);
        info->date.ticks = W(v, b, -21);
        return FFS_OK;
    }
    info->protect = W(v, b, -48);
    uint32_t nlen;
    const uint8_t *n = entry_name(v, b, &nlen);
    memcpy(info->name, n, nlen);
    info->name[nlen] = 0;
    uint32_t comment_block = 0;
    if (v->longname) {
        const uint8_t *c = n + nlen; /* comment BSTR follows the name */
        uint32_t clen = c[0];
        if (clen && nlen + 1 + 1 + clen <= 112) {
            memcpy(info->comment, c + 1, clen);
            info->comment[clen] = 0;
        } else {
            comment_block = W(v, b, -18);
        }
        info->date.days = W(v, b, -15);
        info->date.mins = W(v, b, -14);
        info->date.ticks = W(v, b, -13);
    } else {
        const uint8_t *c = b + 4 * (v->longs - 46);
        uint32_t clen = c[0] > 79 ? 79 : c[0];
        memcpy(info->comment, c + 1, clen);
        info->comment[clen] = 0;
        info->date.days = W(v, b, -23);
        info->date.mins = W(v, b, -22);
        info->date.ticks = W(v, b, -21);
    }
    uint32_t real = W(v, b, -11);
    int32_t type = info->type;
    if (type == FFS_ST_FILE) {
        info->size = W(v, b, -47);
        info->blocks = (uint32_t)((info->size + v->bsize - 1) / v->bsize);
    }
    if (comment_block) {
        const uint8_t *cb = get_block(v, comment_block, &e);
        if (cb && W(v, cb, 0) == T_COMMENT) {
            uint32_t clen = cb[24] > 220 ? 220 : cb[24];
            memcpy(info->comment, cb + 25, clen);
            info->comment[clen] = 0;
        }
    }
    if (type == FFS_ST_LINKFILE || type == FFS_ST_LINKDIR) {
        /* report the link with its target's type and size */
        info->real_key = real;
        const uint8_t *t = get_header(v, real, &e);
        if (t) {
            info->type = (int32_t)W(v, t, -1);
            if (info->type == FFS_ST_FILE) {
                info->size = W(v, t, -47);
                info->blocks = (uint32_t)((info->size + v->bsize - 1) / v->bsize);
            }
        }
    }
    return FFS_OK;
}

int ffs_parent(FFSVol *v, uint32_t key, uint32_t *parent)
{
    int e;
    *parent = 0;
    if (key == 0 || key == v->root) {
        *parent = 0;
        return FFS_ERR_OBJECT_NOT_FOUND;
    }
    const uint8_t *b = get_header(v, key, &e);
    if (!b) {
        return e;
    }
    *parent = W(v, b, -3);
    return FFS_OK;
}

/* finds name (len bytes) in directory dir; *key = its header (not resolved) */
static int dir_find(FFSVol *v, uint32_t dir, const uint8_t *name, uint32_t len, uint32_t *key)
{
    int e;
    const uint8_t *d = get_header(v, dir, &e);
    if (!d) {
        return e;
    }
    int32_t t = (int32_t)W(v, d, -1);
    if (t != FFS_ST_ROOT && t != FFS_ST_USERDIR) {
        return FFS_ERR_OBJECT_WRONG_TYPE;
    }
    uint32_t k = W(v, d, 6 + name_hash(v, name, len));
    LoopCheck lc = LOOP_CHECK_INIT;
    while (k && !loop_step(&lc, k)) {
        const uint8_t *b = get_header(v, k, &e);
        if (!b) {
            return e;
        }
        uint32_t nlen;
        const uint8_t *n = entry_name(v, b, &nlen);
        if (name_eq(v, n, nlen, name, len)) {
            *key = k;
            return FFS_OK;
        }
        k = W(v, b, -4);
    }
    return FFS_ERR_OBJECT_NOT_FOUND;
}

/* a hard link's target; other entries unchanged */
static int resolve_link(FFSVol *v, uint32_t key, uint32_t *out)
{
    int e;
    *out = key;
    const uint8_t *b = get_header(v, key, &e);
    if (!b) {
        return e;
    }
    int32_t t = (int32_t)W(v, b, -1);
    *out = (t == FFS_ST_LINKFILE || t == FFS_ST_LINKDIR) ? W(v, b, -11) : key;
    return FFS_OK;
}

static int locate(FFSVol *v, uint32_t dir, const char *path, uint32_t *key, bool entry);

int ffs_locate(FFSVol *v, uint32_t dir, const char *path, uint32_t *key)
{
    return locate(v, dir, path, key, false);
}

/* as ffs_locate, but a hard link at the end is not followed: the key of
   the entry itself (for Delete and attribute changes on a link's name) */
int ffs_locate_entry(FFSVol *v, uint32_t dir, const char *path, uint32_t *key)
{
    return locate(v, dir, path, key, true);
}

static int locate(FFSVol *v, uint32_t dir, const char *path, uint32_t *key, bool entry)
{
    int e;
    /* anything up to a colon (device, volume or assign name) was already
       resolved by DOS into the reference 'dir' (0 = root): skip it */
    uint32_t cur = dir ? dir : v->root;
    const char *p = strchr(path, ':');
    if (p) {
        path = p + 1;
    }
    while (*path) {
        const char *slash = strchr(path, '/');
        uint32_t len = slash ? (uint32_t)(slash - path) : (uint32_t)strlen(path);
        if (len == 0) {
            /* an empty component: the parent */
            uint32_t par = 0;
            if (cur == v->root) {
                return FFS_ERR_OBJECT_NOT_FOUND;
            }
            e = ffs_parent(v, cur, &par);
            if (e) {
                return e;
            }
            cur = par;
        } else {
            if (len > max_name(v)) {
                len = max_name(v); /* as FFS: a long name finds its cut entry */
            }
            uint32_t k = 0;
            e = dir_find(v, cur, (const uint8_t *)path, len, &k);
            if (e) {
                return e; /* a file on the way: ERROR_OBJECT_WRONG_TYPE, as FFS */
            }
            const uint8_t *b = get_header(v, k, &e);
            if (!b) {
                return e;
            }
            int32_t t = (int32_t)W(v, b, -1);
            if (t == FFS_ST_SOFTLINK && slash) {
                /* the rest of the path goes through a soft link: DOS resolves it */
                return FFS_ERR_IS_SOFT_LINK;
            }
            if (entry && !slash) {
                cur = k; /* the last part as it is */
            } else {
                e = resolve_link(v, k, &cur);
                if (e) {
                    return e;
                }
                if (t == FFS_ST_SOFTLINK) {
                    cur = k;
                }
            }
        }
        if (!slash) {
            break;
        }
        path = slash + 1;
    }
    *key = cur;
    return FFS_OK;
}

static int cmp_key(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

/* reads all entry keys of dir from its hash table and chains, sorted */
static int ord_build(FFSVol *v, uint32_t dir)
{
    int e;
    v->ord_valid = false;
    v->ord_n = 0;
    for (uint32_t slot = 0; slot < v->hash_size; slot++) {
        const uint8_t *d = get_header(v, dir, &e);
        if (!d) {
            return e;
        }
        uint32_t k = W(v, d, 6 + (int)slot);
        LoopCheck lc = LOOP_CHECK_INIT;
        while (k) {
            /* a loop, or more entries than the partition has blocks (chains
               that run into each other): a damaged directory */
            if (loop_step(&lc, k) || v->ord_n >= v->num_blocks) {
                return FFS_ERR_NOT_A_DOS_DISK;
            }
            if (v->ord_n == v->ord_cap) {
                size_t cap = v->ord_cap ? (size_t)v->ord_cap * 2 : 256;
                if (cap > v->num_blocks) {
                    cap = v->num_blocks; /* ord_n < num_blocks <= UINT32_MAX */
                }
                uint32_t *n = realloc(v->ord_keys, cap * sizeof *n);
                if (!n) {
                    return FFS_ERR_NO_FREE_STORE;
                }
                v->ord_keys = n;
                v->ord_cap = (uint32_t)cap;
            }
            v->ord_keys[v->ord_n++] = k;
            const uint8_t *h = get_header(v, k, &e);
            if (!h) {
                /* the chain ends here: the listing gives the entries
                   with lower keys, then this one's error (FFS lists up to
                   a bad entry; before, the whole listing failed) */
                break;
            }
            k = W(v, h, -4);
        }
    }
    qsort(v->ord_keys, v->ord_n, sizeof *v->ord_keys, cmp_key);
    v->ord_dir = dir;
    v->ord_valid = true;
    return FFS_OK;
}

/* the first index of ord_keys whose key is not below key */
static uint32_t ord_find(FFSVol *v, uint32_t key)
{
    uint32_t lo = 0, hi = v->ord_n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (v->ord_keys[mid] < key) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/* key was linked into dir's hash table: the listing order follows */
static void ord_add(FFSVol *v, uint32_t dir, uint32_t key)
{
    if (!v->ord_valid || v->ord_dir != dir) {
        return;
    }
    uint32_t i = ord_find(v, key);
    if (i < v->ord_n && v->ord_keys[i] == key) {
        return;
    }
    if (v->ord_n == v->ord_cap) {
        size_t cap = v->ord_cap ? (size_t)v->ord_cap * 2 : 256;
        uint32_t *n = cap <= v->num_blocks ? realloc(v->ord_keys, cap * sizeof *n) : NULL;
        if (!n) {
            v->ord_valid = false; /* built again at the next listing */
            return;
        }
        v->ord_keys = n;
        v->ord_cap = (uint32_t)cap;
    }
    memmove(v->ord_keys + i + 1, v->ord_keys + i, (size_t)(v->ord_n - i) * sizeof *v->ord_keys);
    v->ord_keys[i] = key;
    v->ord_n++;
}

/* key left dir's hash table (or dir itself went away) */
static void ord_del(FFSVol *v, uint32_t dir, uint32_t key)
{
    if (!v->ord_valid) {
        return;
    }
    if (key == v->ord_dir) {
        v->ord_valid = false;
        return;
    }
    if (v->ord_dir != dir) {
        return;
    }
    uint32_t i = ord_find(v, key);
    if (i < v->ord_n && v->ord_keys[i] == key) {
        memmove(v->ord_keys + i, v->ord_keys + i + 1, (size_t)(v->ord_n - i - 1) * sizeof *v->ord_keys);
        v->ord_n--;
    }
}

int ffs_dir_next(FFSVol *v, uint32_t dir, uint64_t *cursor, FFSInfo *info)
{
    /*
     * Entries come in ascending header key order, as AmigaOS 4's FFS lists
     * them (Mount DEVS:DOSDrivers/~(#?.info) and WBStartup depend on it).
     * cursor: the key last returned (low 32 bits; the high bits of older
     * cursors are ignored). The next entry is the smallest key above it,
     * so deleting the entry just returned (or any other) does not disturb
     * the scan.
     */
    int e;
    if (dir == 0) {
        dir = v->root;
    }
    uint32_t last = (uint32_t)*cursor;
    const uint8_t *d = get_header(v, dir, &e);
    if (!d) {
        return e;
    }
    int32_t t = (int32_t)W(v, d, -1);
    if (t != FFS_ST_ROOT && t != FFS_ST_USERDIR) {
        return FFS_ERR_OBJECT_WRONG_TYPE;
    }
    for (int pass = 0; pass < 2; pass++) {
        if (pass || !v->ord_valid || v->ord_dir != dir) {
            e = ord_build(v, dir);
            if (e) {
                return e;
            }
        }
        uint32_t lo = 0, hi = v->ord_n;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (v->ord_keys[mid] <= last) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        if (lo == v->ord_n) {
            return FFS_ERR_NO_MORE_ENTRIES;
        }
        uint32_t next = v->ord_keys[lo];
        const uint8_t *h = get_header(v, next, &e);
        if (!h) {
            /* an unreadable entry: the listing ends with its error; the
               entries after it in its chain are not known, so the order
               is built again next time (the error may not last) */
            v->ord_valid = false;
            return e;
        }
        if (W(v, h, -3) != dir && !pass) {
            continue; /* a change the order missed: read the table again */
        }
        *cursor = next;
        return ffs_examine(v, next, info);
    }
    return FFS_ERR_NO_MORE_ENTRIES;
}

/* ---- file data ---- */

/* count blocks from key on, read in one go */
static int raw_read_run(FFSVol *v, uint32_t key, uint32_t count, void *buf)
{
    if (key >= v->num_blocks || count > v->num_blocks - key) {
        return FFS_ERR_OBJECT_NOT_FOUND;
    }
    if (v->io(v->opaque, v->part_offset + (uint64_t)key * v->bsize, buf, count * v->bsize, false)) {
        return FFS_ERR_NOT_A_DOS_DISK;
    }
    pend_overlay(v, key, count, buf);
    return FFS_OK;
}

/*
 * Walks the file's block list once (header, then extension blocks) and
 * reads runs of consecutive data blocks with one disk read each; partial
 * first and last blocks go through the cache.
 */
int ffs_read(FFSVol *v, uint32_t key, uint64_t pos, void *buf, uint32_t len, uint32_t *done)
{
    int e;
    *done = 0;
    const uint8_t *h = get_header(v, key, &e);
    if (!h) {
        return e;
    }
    if ((int32_t)W(v, h, -1) != FFS_ST_FILE) {
        return FFS_ERR_OBJECT_WRONG_TYPE;
    }
    uint64_t size = W(v, h, -47);
    if (pos >= size) {
        return FFS_OK;
    }
    if (len > size - pos) {
        len = (uint32_t)(size - pos);
    }
    uint32_t per = v->longs - 56;
    uint32_t li = (uint32_t)(pos / v->dsize); /* index in the current list block */
    const uint8_t *lb = h;
    while (li >= per) {
        uint32_t k = W(v, lb, -2);
        li -= per;
        if (!k) {
            return FFS_ERR_SEEK_ERROR;
        }
        lb = get_block(v, k, &e);
        if (!lb) {
            return e;
        }
        if (W(v, lb, 0) != T_LIST || W(v, lb, 1) != k) {
            return FFS_ERR_NOT_A_DOS_DISK;
        }
    }
    /* our own copy: partial blocks below go through the cache */
    uint8_t *list = malloc(v->bsize);
    if (!list) {
        return FFS_ERR_NO_FREE_STORE;
    }
    memcpy(list, lb, v->bsize);
    uint8_t *out = buf;
    e = FFS_OK;
    while (len > 0) {
        if (li == per) {
            uint32_t k = W(v, list, -2);
            const uint8_t *nb = k ? get_block(v, k, &e) : NULL;
            if (!nb) {
                e = k ? e : FFS_ERR_SEEK_ERROR;
                break;
            }
            if (W(v, nb, 0) != T_LIST || W(v, nb, 1) != k) {
                e = FFS_ERR_NOT_A_DOS_DISK;
                break;
            }
            memcpy(list, nb, v->bsize);
            li = 0;
        }
        uint32_t dk = W(v, list, -51 - (int)li);
        if (!dk) {
            e = FFS_ERR_SEEK_ERROR;
            break;
        }
        uint32_t off = (uint32_t)(pos % v->dsize), n;
        const uint8_t *cached = dc_get(v, dk);
        if (v->ffs && off == 0 && len >= v->bsize && cached) {
            memcpy(out, cached, v->bsize);
            n = v->bsize;
            li++;
        } else if (v->ffs && off == 0 && len >= v->bsize) {
            /* whole blocks: as many consecutive uncached ones as this list
               block has, in one read */
            uint32_t run = 1;
            while (li + run < per && (run + 1) * v->bsize <= len && W(v, list, -51 - (int)(li + run)) == dk + run &&
                   !dc_get(v, dk + run)) {
                run++;
            }
            e = raw_read_run(v, dk, run, out);
            if (!e) {
                for (uint32_t i = 0; i < run; i++) {
                    dc_put(v, dk + i, out + (uint64_t)i * v->bsize);
                }
            }
            n = run * v->bsize;
            li += run;
        } else {
            /* a partial block, or any OFS block (its data after the header) */
            n = v->dsize - off < len ? v->dsize - off : len;
            if (!cached) {
                e = raw_read(v, dk, v->tmp);
                if (!e) {
                    dc_put(v, dk, v->tmp);
                    cached = dc_get(v, dk) ? dc_get(v, dk) : v->tmp;
                }
            }
            if (cached && !v->ffs && W(v, cached, 0) != T_DATA) {
                e = FFS_ERR_NOT_A_DOS_DISK;
                cached = NULL;
            }
            if (cached) {
                memcpy(out, cached + v->dhdr + off, n);
            }
            if (off + n == v->dsize) {
                li++;
            }
        }
        if (e) {
            break;
        }
        out += n;
        pos += n;
        len -= n;
        *done += n;
    }
    free(list);
    return e;
}

int ffs_read_softlink(FFSVol *v, uint32_t key, char *buf, uint32_t size)
{
    int e;
    const uint8_t *b = get_header(v, key, &e);
    if (!b) {
        return e;
    }
    if ((int32_t)W(v, b, -1) != FFS_ST_SOFTLINK) {
        return FFS_ERR_OBJECT_WRONG_TYPE;
    }
    const char *s = (const char *)b + 24;
    uint32_t max = v->bsize - 24 - 4 * 54;
    uint32_t n = (uint32_t)strnlen(s, max);
    if (n + 1 > size) {
        return FFS_ERR_OBJECT_TOO_LARGE;
    }
    memcpy(buf, s, n);
    buf[n] = 0;
    return FFS_OK;
}

/* ======================================================================
 * Writing
 * ====================================================================== */

#define CHK_NONE (-1)

/* a block into buf (from the cache or the disk) */
static int load(FFSVol *v, uint32_t key, uint8_t *buf)
{
    int e;
    const uint8_t *b = get_block(v, key, &e);
    if (!b) {
        return e;
    }
    memcpy(buf, b, v->bsize);
    return FFS_OK;
}

static int dc_flush_dirty(FFSVol *v);

static void dc_mark(FFSVol *v, uint32_t dir)
{
    if (!dir || v->dirty_all) {
        return;
    }
    for (uint32_t i = 0; i < v->dirty_n; i++) {
        if (v->dirty[i] == dir) {
            return;
        }
    }
    if (v->dirty_n == sizeof v->dirty / sizeof v->dirty[0]) {
        v->dirty_all = true; /* too many: every directory at commit */
        return;
    }
    v->dirty[v->dirty_n++] = dir;
}

/* the pending entry of block key, or -1 */
static int64_t pend_find(FFSVol *v, uint32_t key)
{
    if (!v->pend_hsize) {
        return -1;
    }
    for (uint32_t h = (key * 2654435761u) & (v->pend_hsize - 1);; h = (h + 1) & (v->pend_hsize - 1)) {
        uint32_t i = v->pend_hash[h];
        if (!i) {
            return -1;
        }
        if (v->pend_key[i - 1] == key) {
            return i - 1;
        }
    }
}

static void pend_index(FFSVol *v, uint32_t i)
{
    uint32_t h = (v->pend_key[i] * 2654435761u) & (v->pend_hsize - 1);
    while (v->pend_hash[h]) {
        h = (h + 1) & (v->pend_hsize - 1);
    }
    v->pend_hash[h] = i + 1;
}

/* queues block key for writing; false: out of memory */
static bool pend_put(FFSVol *v, uint32_t key, const uint8_t *buf)
{
    int64_t i = pend_find(v, key);
    if (i >= 0) {
        memcpy(v->pend_data + (uint64_t)i * v->bsize, buf, v->bsize);
        return true;
    }
    if (v->pend_n == v->pend_cap) {
        uint32_t cap = v->pend_cap ? v->pend_cap * 2 : 64;
        uint32_t *nk = realloc(v->pend_key, cap * sizeof *nk);
        if (nk) {
            v->pend_key = nk;
        }
        uint8_t *nd = nk ? realloc(v->pend_data, (uint64_t)cap * v->bsize) : NULL;
        if (nd) {
            v->pend_data = nd;
        }
        uint32_t *nh = nd ? calloc(cap * 2, sizeof *nh) : NULL;
        if (!nh) {
            return false;
        }
        free(v->pend_hash);
        v->pend_hash = nh;
        v->pend_hsize = cap * 2;
        v->pend_cap = cap;
        for (uint32_t j = 0; j < v->pend_n; j++) {
            pend_index(v, j);
        }
    }
    v->pend_key[v->pend_n] = key;
    memcpy(v->pend_data + (uint64_t)v->pend_n * v->bsize, buf, v->bsize);
    pend_index(v, v->pend_n);
    v->pend_n++;
    return true;
}

static int cmp_pend(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static int store(FFSVol *v, uint32_t key, uint8_t *buf, int chk_word);
static inline void PW(FFSVol *v, uint8_t *b, int n, uint32_t val);

/*
 * The root's "bitmap valid" flag goes to the disk as invalid (and is
 * flushed) before the first write after a clean state, so a crash part
 * way through leaves a volume that is validated at the next mount.
 */
static int mark_dirty(FFSVol *v)
{
    if (!v->disk_valid || v->read_only || v->marking_clean || !v->bm) {
        return FFS_OK;
    }
    uint8_t *b = malloc(v->bsize);
    if (!b) {
        return FFS_ERR_NO_FREE_STORE;
    }
    int e = load(v, v->root, b);
    if (!e) {
        PW(v, b, -50, 0);
        e = store(v, v->root, b, 5);
    }
    if (!e && v->io(v->opaque, v->part_offset + (uint64_t)v->root * v->bsize, b, v->bsize, true)) {
        e = FFS_ERR_DISK_WRITE_PROTECTED;
    }
    if (!e && v->flush && v->flush(v->opaque)) {
        e = FFS_ERR_DISK_WRITE_PROTECTED;
    }
    free(b);
    if (!e) {
        v->disk_valid = false;
    }
    return e;
}

int ffs_commit(FFSVol *v)
{
    if (v->pend_n || v->dirty_n || v->dirty_all) {
        int me = mark_dirty(v);
        if (me) {
            return me;
        }
    }
    if (v->dircache && (v->dirty_n || v->dirty_all)) {
        int de = dc_flush_dirty(v);
        if (de && !v->pend_err) {
            v->pend_err = de;
        }
    }
    int e = v->pend_err;
    v->pend_err = FFS_OK;
    if (!v->pend_n) {
        return e;
    }
    /* by block number: key << 32 | entry; failed: entries to write again */
    uint64_t *ord = malloc((uint64_t)v->pend_n * sizeof *ord);
    uint8_t *run = ord ? malloc((uint64_t)v->pend_n * v->bsize) : NULL;
    uint8_t *failed = calloc(v->pend_n, 1);
    bool any_failed = false;
    if (!run) {
        /* no memory for runs: one write per block */
        for (uint32_t i = 0; i < v->pend_n; i++) {
            if (v->io(v->opaque, v->part_offset + (uint64_t)v->pend_key[i] * v->bsize,
                      v->pend_data + (uint64_t)i * v->bsize, v->bsize, true)) {
                e = FFS_ERR_DISK_WRITE_PROTECTED;
                any_failed = true;
                if (failed) {
                    failed[i] = 1;
                }
            }
        }
    } else {
        for (uint32_t i = 0; i < v->pend_n; i++) {
            ord[i] = (uint64_t)v->pend_key[i] << 32 | i;
        }
        qsort(ord, v->pend_n, sizeof *ord, cmp_pend);
        for (uint32_t i = 0; i < v->pend_n;) {
            uint32_t first = (uint32_t)(ord[i] >> 32), n = 0;
            while (i + n < v->pend_n && (uint32_t)(ord[i + n] >> 32) == first + n) {
                memcpy(run + (uint64_t)n * v->bsize, v->pend_data + (uint64_t)(uint32_t)ord[i + n] * v->bsize,
                       v->bsize);
                n++;
            }
            if (v->io(v->opaque, v->part_offset + (uint64_t)first * v->bsize, run, n * v->bsize, true)) {
                e = FFS_ERR_DISK_WRITE_PROTECTED;
                any_failed = true;
                for (uint32_t j = 0; failed && j < n; j++) {
                    failed[(uint32_t)ord[i + j]] = 1;
                }
            }
            i += n;
        }
    }
    free(run);
    free(ord);
    /* the blocks that failed stay queued (all of them when there is no
       memory to tell which) */
    uint32_t keep = 0;
    for (uint32_t i = 0; any_failed && i < v->pend_n; i++) {
        if (!failed || failed[i]) {
            if (keep != i) {
                v->pend_key[keep] = v->pend_key[i];
                memmove(v->pend_data + (uint64_t)keep * v->bsize, v->pend_data + (uint64_t)i * v->bsize,
                        v->bsize);
            }
            keep++;
        }
    }
    free(failed);
    v->pend_n = keep;
    memset(v->pend_hash, 0, v->pend_hsize * sizeof *v->pend_hash);
    for (uint32_t i = 0; i < keep; i++) {
        pend_index(v, i);
    }
    if (keep) {
        return e;
    }
    /* keep a large buffer from one big write from staying around */
    if (v->pend_cap > 4096) {
        free(v->pend_key);
        free(v->pend_data);
        free(v->pend_hash);
        v->pend_key = v->pend_hash = NULL;
        v->pend_data = NULL;
        v->pend_cap = v->pend_hsize = 0;
    }
    return e;
}

/*
 * As ffs_commit, but the writes are handed to aw() and the call returns at
 * once; the device calls ffs_write_done() for each one. While a commit is
 * in flight another one does not start (*busy): writes of the same block
 * must reach the disk in order.
 */
int ffs_commit_async(FFSVol *v, FFSAsyncWrite aw, bool *busy)
{
    *busy = false;
    if (v->infl_out) {
        *busy = true;
        return FFS_OK;
    }
    if (v->pend_n || v->dirty_n || v->dirty_all) {
        int me = mark_dirty(v);
        if (me) {
            return me;
        }
    }
    if (v->dircache && (v->dirty_n || v->dirty_all)) {
        int de = dc_flush_dirty(v);
        if (de && !v->pend_err) {
            v->pend_err = de;
        }
    }
    int e = v->pend_err;
    v->pend_err = FFS_OK;
    if (!v->pend_n) {
        return e;
    }
    /* the queued blocks themselves go in flight (no copy): sorted keys,
       each with its index in the queue's data */
    uint64_t *ord = malloc((uint64_t)v->pend_n * sizeof *ord);
    uint32_t *keys = ord ? malloc((uint64_t)v->pend_n * sizeof *keys) : NULL;
    uint32_t *idx = keys ? malloc((uint64_t)v->pend_n * sizeof *idx) : NULL;
    struct iovec *iov = idx ? malloc((uint64_t)v->pend_n * sizeof *iov) : NULL;
    if (!iov) {
        free(ord);
        free(keys);
        free(idx);
        int se = ffs_commit(v);
        return e ? e : se;
    }
    for (uint32_t i = 0; i < v->pend_n; i++) {
        ord[i] = (uint64_t)v->pend_key[i] << 32 | i;
    }
    qsort(ord, v->pend_n, sizeof *ord, cmp_pend);
    /* writes: runs of consecutive blocks, at most IOV_PIECES blocks each
       (one iovec entry per block; the host takes at most IOV_MAX) */
    uint32_t n = v->pend_n, runs = 0, len = 0;
    for (uint32_t i = 0; i < n; i++) {
        keys[i] = (uint32_t)(ord[i] >> 32);
        idx[i] = (uint32_t)ord[i];
        if (i == 0 || keys[i] != keys[i - 1] + 1 || len == IOV_PIECES) {
            runs++;
            len = 0;
        }
        len++;
    }
    free(ord);
    v->infl_key = keys;
    v->infl_idx = idx;
    v->infl_data = v->pend_data;
    v->infl_owner_keys = v->pend_key;
    v->infl_n = n;
    v->infl_out = runs;
    /* a fresh queue */
    v->pend_n = 0;
    v->pend_cap = 0;
    v->pend_key = NULL;
    v->pend_data = NULL;
    free(v->pend_hash);
    v->pend_hash = NULL;
    v->pend_hsize = 0;
    for (uint32_t i = 0; i < n;) {
        uint32_t c = 1;
        iov[0].iov_base = v->infl_data + (uint64_t)idx[i] * v->bsize;
        iov[0].iov_len = v->bsize;
        while (i + c < n && c < IOV_PIECES && keys[i + c] == keys[i] + c) {
            iov[c].iov_base = v->infl_data + (uint64_t)idx[i + c] * v->bsize;
            iov[c].iov_len = v->bsize;
            c++;
        }
        aw(v->opaque, v, v->part_offset + (uint64_t)keys[i] * v->bsize, iov, c);
        i += c;
    }
    free(iov);
    return e;
}

uint64_t ffs_pending_bytes(FFSVol *v)
{
    return (uint64_t)v->pend_n * v->bsize;
}

void ffs_write_done(FFSVol *v, bool ok, uint64_t byte_offset, uint64_t len)
{
    if (!ok) {
        if (!v->pend_err) {
            v->pend_err = FFS_ERR_DISK_WRITE_PROTECTED;
        }
        /*
         * the run's blocks are queued again, unless a newer version of a
         * block is queued already; the run is consecutive keys, so it is
         * consecutive in the sorted in-flight keys
         */
        uint32_t key0 = (uint32_t)((byte_offset - v->part_offset) / v->bsize);
        uint32_t n = (uint32_t)(len / v->bsize), lo = 0, hi = v->infl_n;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (v->infl_key[mid] < key0) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        for (uint32_t c = 0; c < n; c++) {
            uint32_t p = lo + c;
            if (p >= v->infl_n || v->infl_key[p] != key0 + c) {
                v->io_lost = true;
                continue;
            }
            if (pend_find(v, key0 + c) < 0 &&
                !pend_put(v, key0 + c, v->infl_data + (uint64_t)v->infl_idx[p] * v->bsize)) {
                v->io_lost = true;
            }
        }
    }
    if (v->infl_out && --v->infl_out == 0) {
        free(v->infl_key);
        free(v->infl_idx);
        free(v->infl_data);
        free(v->infl_owner_keys);
        v->infl_key = v->infl_idx = v->infl_owner_keys = NULL;
        v->infl_data = NULL;
        v->infl_n = 0;
    }
}

bool ffs_commit_in_flight(FFSVol *v)
{
    return v->infl_out != 0;
}

/* writes buf as block key (queued until ffs_commit; the caches have it at
   once); chk_word: where the checksum goes (sum of all words = 0),
   CHK_NONE for data blocks */
static int store(FFSVol *v, uint32_t key, uint8_t *buf, int chk_word)
{
    if (chk_word >= 0) {
        uint32_t sum = 0;
        put_be32(buf + 4 * chk_word, 0);
        for (uint32_t i = 0; i < v->longs; i++) {
            sum += be32(buf + 4 * i);
        }
        put_be32(buf + 4 * chk_word, (uint32_t)-sum);
    }
    if (key >= v->num_blocks) {
        return FFS_ERR_DISK_WRITE_PROTECTED;
    }
    if (!pend_put(v, key, buf)) {
        /* no memory to queue it: write it now */
        if (v->io(v->opaque, v->part_offset + (uint64_t)key * v->bsize, buf, v->bsize, true)) {
            return FFS_ERR_DISK_WRITE_PROTECTED;
        }
    }
    if (v->dircache && !v->dc_busy && chk_word == 5 && W(v, buf, 0) == T_SHORT) {
        /* an entry changed: its directory's cache; a directory's hash
           table may have changed: its own */
        int32_t st = (int32_t)W(v, buf, -1);
        if (st == FFS_ST_ROOT || st == FFS_ST_USERDIR) {
            dc_mark(v, key);
        }
        if (st != FFS_ST_ROOT) {
            dc_mark(v, W(v, buf, -3));
        }
    }
    CacheSlot *s = &v->cache[key & v->cache_mask];
    if (chk_word >= 0 || (s->valid && s->key == key)) {
        /* metadata into the block cache; data only where it was there */
        memcpy(s->data, buf, v->bsize);
        s->hdr_ok = false;
        s->key = key;
        s->valid = true;
    }
    dc_put(v, key, buf); /* every write keeps the data cache current */
    return FFS_OK;
}

static inline void PW(FFSVol *v, uint8_t *b, int n, uint32_t val)
{
    if (n < 0) {
        n += v->longs;
    }
    put_be32(b + 4 * n, val);
}

/* ---- bitmap ---- */

static int load_bitmap(FFSVol *v)
{
    int e;
    uint8_t *r = malloc(v->bsize), *b = malloc(v->bsize);
    if (!r || !b) {
        free(r);
        free(b);
        return FFS_ERR_NO_FREE_STORE;
    }
    e = load(v, v->root, r);
    if (e) {
        free(r);
        free(b);
        return e;
    }
    bool flag_valid = W(v, r, -50) == 0xffffffff;
    v->bm_bits = v->num_blocks - v->reserved;
    v->bm_per = v->longs - 1;
    uint32_t words = (v->bm_bits + 31) / 32;
    v->bm_nblocks = (words + v->bm_per - 1) / v->bm_per;
    v->bm = calloc((size_t)v->bm_nblocks * v->bm_per, 4);
    v->bm_keys = calloc(v->bm_nblocks, 4);
    v->bm_dirty = calloc(v->bm_nblocks, 1);
    if (!v->bm || !v->bm_keys || !v->bm_dirty) {
        free(r);
        free(b);
        return FFS_ERR_NO_FREE_STORE;
    }
    /* bitmap block keys: 25 in the root, then extension blocks */
    uint32_t n = 0;
    for (int i = 0; i < 25 && n < v->bm_nblocks; i++) {
        v->bm_keys[n++] = W(v, r, -49 + i);
    }
    uint32_t ext = W(v, r, -24);
    while (n < v->bm_nblocks && ext) {
        e = load(v, ext, b);
        if (e) {
            break;
        }
        for (uint32_t i = 0; i < v->longs - 1 && n < v->bm_nblocks; i++) {
            v->bm_keys[n++] = W(v, b, i);
        }
        ext = W(v, b, -1);
    }
    e = n == v->bm_nblocks ? FFS_OK : FFS_ERR_DISK_NOT_VALIDATED;
    for (uint32_t i = 0; !e && i < v->bm_nblocks; i++) {
        e = load(v, v->bm_keys[i], b);
        if (!e && !checksum_ok(v, b, 0)) {
            e = FFS_ERR_DISK_NOT_VALIDATED;
        }
        for (uint32_t j = 0; !e && j < v->bm_per; j++) {
            v->bm[i * v->bm_per + j] = W(v, b, 1 + j);
        }
    }
    v->bm_free = 0;
    for (uint32_t k = 0; !e && k < v->bm_bits; k++) {
        if (v->bm[k / 32] & (1u << (k % 32))) {
            v->bm_free++;
        }
    }
    v->bm_hint = v->root - v->reserved;
    free(r);
    free(b);
    if (n != v->bm_nblocks) {
        return FFS_ERR_DISK_NOT_VALIDATED; /* no place for a bitmap */
    }
    v->disk_valid = flag_valid && !e;
    if (!v->disk_valid) {
        /* written to when it stopped (a crash, or another system): the
           bitmap is rebuilt from the directory tree, as FFS validates */
        e = ffs_validate(v);
    }
    return e;
}

static void bm_set(FFSVol *v, uint32_t key, bool free_it)
{
    uint32_t k = key - v->reserved;
    uint32_t bit = 1u << (k % 32);
    if (free_it) {
        if (!(v->bm[k / 32] & bit)) {
            v->bm[k / 32] |= bit;
            v->bm_free++;
        }
    } else if (v->bm[k / 32] & bit) {
        v->bm[k / 32] &= ~bit;
        v->bm_free--;
    }
    v->bm_dirty[k / 32 / v->bm_per] = 1;
}

/* a free block, preferably at or after goal */
static int alloc_block(FFSVol *v, uint32_t goal, uint32_t *key)
{
    if (!v->bm_free) {
        return FFS_ERR_DISK_FULL;
    }
    if (goal < v->reserved || goal >= v->num_blocks) {
        goal = v->bm_hint + v->reserved;
    }
    uint32_t start = goal - v->reserved;
    for (uint32_t i = 0; i < v->bm_bits; i++) {
        uint32_t k = start + i;
        if (k >= v->bm_bits) {
            k -= v->bm_bits;
        }
        /* skip whole words that are full (not the last, partial one) */
        if ((k % 32) == 0 && k + 32 <= v->bm_bits && v->bm[k / 32] == 0 && i + 32 <= v->bm_bits) {
            i += 31;
            continue;
        }
        if ((v->bm[k / 32] >> (k % 32)) & 1) {
            bm_set(v, k + v->reserved, false);
            v->bm_hint = k + 1 < v->bm_bits ? k + 1 : 0;
            *key = k + v->reserved;
            return FFS_OK;
        }
    }
    return FFS_ERR_DISK_FULL;
}

static void free_block(FFSVol *v, uint32_t key)
{
    if (key >= v->reserved && key < v->num_blocks) {
        bm_set(v, key, true);
    }
}

/* writes the changed bitmap blocks and the root (used count, dates) */
static int flush_meta(FFSVol *v, const FFSDate *now)
{
    int e;
    uint8_t *b = v->tmp;
    for (uint32_t i = 0; i < v->bm_nblocks; i++) {
        if (!v->bm_dirty[i]) {
            continue;
        }
        memset(b, 0, v->bsize);
        for (uint32_t j = 0; j < v->bm_per; j++) {
            put_be32(b + 4 * (1 + j), v->bm[i * v->bm_per + j]);
        }
        e = store(v, v->bm_keys[i], b, 0);
        if (e) {
            return e;
        }
        v->bm_dirty[i] = 0;
    }
    e = load(v, v->root, b);
    if (e) {
        return e;
    }
    if (v->longname) {
        PW(v, b, -11, v->bm_bits - v->bm_free);
    }
    if (now) {
        PW(v, b, -10, now->days);
        PW(v, b, -9, now->mins);
        PW(v, b, -8, now->ticks);
    }
    return store(v, v->root, b, 5);
}

/* ---- directory caches (DOS\4, \5) ----
 * A directory's header has its first cache block in the extension field
 * (L-2). A cache block: type 33, own key, parent, record count, next block,
 * checksum, then records from byte 24, each: entry key, size, protection,
 * uid, gid (16 bits), days, minutes, ticks (16 bits), secondary type (one
 * byte), name and comment (length byte each), padded to an even length.
 * Records do not cross blocks; a directory always has at least one block.
 * A directory's cache is rebuilt from its hash table whenever something in
 * it changed (dc_mark), before the operation's writes go out.
 */

/* a directory cache larger than this is refused (about 8 M entries) */
#define DC_RECORDS_MAX (1u << 30)

/* the records of directory dir into *out (*len bytes); NULL on error */
static uint8_t *dc_records(FFSVol *v, uint32_t dir, uint32_t *len, uint32_t *count, int *err)
{
    uint8_t *d = malloc(v->bsize);
    size_t cap = 4096, n = 0;
    uint32_t c = 0;
    uint8_t *out = malloc(cap);
    *err = FFS_OK;
    if (!d || !out || (*err = load(v, dir, d)) != FFS_OK) {
        *err = *err ? *err : FFS_ERR_NO_FREE_STORE;
        free(d);
        free(out);
        return NULL;
    }
    for (uint32_t slot = 0; slot < v->hash_size && !*err; slot++) {
        uint32_t k = W(v, d, 6 + (int)slot);
        LoopCheck lc = LOOP_CHECK_INIT;
        while (k) {
            /* a loop in a hash chain, more entries than blocks (chains that
               run into each other), or a cache too large to keep */
            if (loop_step(&lc, k) || c >= v->num_blocks || n > DC_RECORDS_MAX) {
                *err = FFS_ERR_NOT_A_DOS_DISK;
                break;
            }
            const uint8_t *h = get_header(v, k, err);
            if (!h) {
                break;
            }
            uint32_t nlen, clen;
            const uint8_t *nm = entry_name(v, h, &nlen);
            const uint8_t *cm = h + 4 * (v->longs - 46);
            clen = cm[0] > 79 ? 79 : cm[0];
            uint32_t rlen = (25 + nlen + clen + 1) & ~1u;
            if (n + rlen > cap) {
                cap = (n + rlen) * 2; /* size_t: n stays below DC_RECORDS_MAX + 136 */
                uint8_t *no = realloc(out, cap);
                if (!no) {
                    *err = FFS_ERR_NO_FREE_STORE;
                    break;
                }
                out = no;
            }
            uint8_t *r = out + n;
            int32_t st = (int32_t)W(v, h, -1);
            memset(r, 0, rlen);
            put_be32(r, k);
            put_be32(r + 4, st == FFS_ST_FILE ? W(v, h, -47) : 0);
            put_be32(r + 8, W(v, h, -48));
            r[16] = (uint8_t)(W(v, h, -23) >> 8);
            r[17] = (uint8_t)W(v, h, -23);
            r[18] = (uint8_t)(W(v, h, -22) >> 8);
            r[19] = (uint8_t)W(v, h, -22);
            r[20] = (uint8_t)(W(v, h, -21) >> 8);
            r[21] = (uint8_t)W(v, h, -21);
            r[22] = (uint8_t)st;
            r[23] = (uint8_t)nlen;
            memcpy(r + 24, nm, nlen);
            r[24 + nlen] = (uint8_t)clen;
            memcpy(r + 25 + nlen, cm + 1, clen);
            n += rlen;
            c++;
            k = W(v, h, -4);
        }
    }
    free(d);
    if (*err) {
        free(out);
        return NULL;
    }
    *len = (uint32_t)n;
    *count = c;
    return out;
}

/* the size of the record at r */
static uint32_t dc_rec_len(const uint8_t *r)
{
    return (25 + r[23] + r[24 + r[23]] + 1) & ~1u;
}

/* the cache block chain of dir (up to max keys) */
static uint32_t dc_chain(FFSVol *v, uint32_t dir, uint32_t *keys, uint32_t max)
{
    int e;
    const uint8_t *d = get_header(v, dir, &e);
    uint32_t n = 0, k = d ? W(v, d, -2) : 0;
    while (k && n < max) {
        const uint8_t *b = get_block(v, k, &e);
        if (!b || W(v, b, 0) != T_DIRCACHE || W(v, b, 1) != k) {
            break;
        }
        keys[n++] = k;
        k = W(v, b, 4);
    }
    return n;
}

#define DC_MAX_BLOCKS 65536

static int dc_rebuild(FFSVol *v, uint32_t dir)
{
    /* a directory deleted since it was marked: nothing to rebuild (its
       header block is free and may already be something else) */
    if (dir != v->root) {
        uint32_t k = dir - v->reserved;
        int he;
        const uint8_t *h = dir >= v->reserved && dir < v->num_blocks ? get_header(v, dir, &he) : NULL;
        if ((v->bm && k < v->bm_bits && (v->bm[k / 32] >> (k % 32)) & 1) || !h ||
            (int32_t)W(v, h, -1) != FFS_ST_USERDIR) {
            return FFS_OK;
        }
    }
    int e;
    {
        const uint8_t *d = get_header(v, dir, &e);
        int32_t st = d ? (int32_t)W(v, d, -1) : 0;
        if (!d || W(v, d, 0) != T_SHORT || (st != FFS_ST_ROOT && st != FFS_ST_USERDIR)) {
            return FFS_OK; /* no longer a directory (deleted meanwhile) */
        }
    }
    uint32_t len, count;
    uint8_t *recs = dc_records(v, dir, &len, &count, &e);
    if (!recs) {
        return e;
    }
    uint32_t room = v->bsize - 24;
    /* how many blocks: records do not cross blocks */
    uint32_t need = 1;
    for (uint32_t off = 0, used = 0; off < len;) {
        uint32_t rl = dc_rec_len(recs + off);
        if (used + rl > room) {
            need++;
            used = 0;
        }
        used += rl;
        off += rl;
    }
    uint32_t *keys = malloc((need > 64 ? need : 64) * sizeof *keys);
    uint32_t *old = malloc(DC_MAX_BLOCKS * sizeof *old);
    uint8_t *b = malloc(v->bsize);
    if (!keys || !old || !b) {
        e = FFS_ERR_NO_FREE_STORE;
        goto out;
    }
    uint32_t nold = dc_chain(v, dir, old, DC_MAX_BLOCKS);
    for (uint32_t i = 0; i < need; i++) {
        if (i < nold) {
            keys[i] = old[i];
        } else if ((e = alloc_block(v, i ? keys[i - 1] : dir, &keys[i])) != FFS_OK) {
            goto out;
        }
    }
    for (uint32_t i = need; i < nold; i++) {
        free_block(v, old[i]);
    }
    uint32_t off = 0;
    for (uint32_t i = 0; i < need; i++) {
        memset(b, 0, v->bsize);
        uint32_t used = 0, nrec = 0;
        while (off < len && used + dc_rec_len(recs + off) <= room) {
            uint32_t rl = dc_rec_len(recs + off);
            memcpy(b + 24 + used, recs + off, rl);
            used += rl;
            off += rl;
            nrec++;
        }
        PW(v, b, 0, T_DIRCACHE);
        PW(v, b, 1, keys[i]);
        PW(v, b, 2, dir);
        PW(v, b, 3, nrec);
        PW(v, b, 4, i + 1 < need ? keys[i + 1] : 0);
        if (i < nold) {
            /* a block whose records did not change, with a right checksum
               (word 5), is not written again (dc_chain has just read it) */
            int ge;
            const uint8_t *cur = get_block(v, keys[i], &ge);
            if (cur && !memcmp(cur, b, 20) && !memcmp(cur + 24, b + 24, v->bsize - 24) &&
                checksum_ok(v, cur, 5)) {
                continue;
            }
        }
        if ((e = store(v, keys[i], b, 5)) != FFS_OK) {
            goto out;
        }
    }
    if (!nold || old[0] != keys[0]) {
        if ((e = load(v, dir, b)) == FFS_OK) {
            PW(v, b, -2, keys[0]);
            e = store(v, dir, b, 5);
        }
    }
out:
    free(recs);
    free(keys);
    free(old);
    free(b);
    return e;
}

/* frees the cache blocks of a directory that is deleted */
static void dc_free_chain(FFSVol *v, uint32_t dir)
{
    uint32_t *keys = malloc(DC_MAX_BLOCKS * sizeof *keys);
    if (keys) {
        uint32_t n = dc_chain(v, dir, keys, DC_MAX_BLOCKS);
        for (uint32_t i = 0; i < n; i++) {
            free_block(v, keys[i]);
        }
        free(keys);
    }
}

/*
 * every directory below dir (for dirty_all). The disk is the guest's: a
 * directory is entered only from its parent (as val_dir checks) and once
 * (seen, a bit per block), so a tree that leads back into itself ends
 */
static int dc_rebuild_tree_at(FFSVol *v, uint32_t dir, int depth, uint8_t *seen)
{
    if (dir >= v->num_blocks || (seen[dir >> 3] & (1 << (dir & 7)))) {
        return FFS_OK;
    }
    seen[dir >> 3] |= 1 << (dir & 7);
    int e = dc_rebuild(v, dir);
    uint8_t *d = malloc(v->bsize);
    if (!d || depth > 100) {
        free(d);
        return e;
    }
    if (load(v, dir, d) == FFS_OK) {
        for (uint32_t slot = 0; slot < v->hash_size && !e; slot++) {
            LoopCheck lc = LOOP_CHECK_INIT;
            for (uint32_t k = W(v, d, 6 + (int)slot); k && !e;) {
                int ge;
                const uint8_t *h = !loop_step(&lc, k) ? get_header(v, k, &ge) : NULL;
                if (!h) {
                    break;
                }
                uint32_t next = W(v, h, -4);
                if ((int32_t)W(v, h, -1) == FFS_ST_USERDIR && W(v, h, -3) == dir) {
                    e = dc_rebuild_tree_at(v, k, depth + 1, seen);
                }
                k = next;
            }
        }
    }
    free(d);
    return e;
}

static int dc_rebuild_tree(FFSVol *v, uint32_t dir)
{
    uint8_t *seen = calloc(v->num_blocks / 8 + 1, 1);
    if (!seen) {
        return FFS_ERR_NO_FREE_STORE;
    }
    int e = dc_rebuild_tree_at(v, dir, 0, seen);
    free(seen);
    return e;
}

static int dc_flush_dirty(FFSVol *v)
{
    int e = FFS_OK;
    v->dc_busy = true;
    if (v->dirty_all) {
        e = dc_rebuild_tree(v, v->root);
    } else {
        for (uint32_t i = 0; i < v->dirty_n && !e; i++) {
            e = dc_rebuild(v, v->dirty[i]);
        }
    }
    /* new or freed cache blocks: the bitmap */
    int e2 = flush_meta(v, NULL);
    v->dc_busy = false;
    v->dirty_n = 0;
    v->dirty_all = false;
    return e ? e : e2;
}


int ffs_check_dircache(FFSVol *v, uint32_t dir, int depth)
{
    int e, bad = 0;
    if (!v->dircache) {
        return 0;
    }
    uint32_t len, count;
    uint8_t *want = dc_records(v, dir, &len, &count, &e);
    uint32_t *keys = malloc(DC_MAX_BLOCKS * sizeof *keys);
    if (!want || !keys) {
        free(want);
        free(keys);
        fprintf(stderr, "dircache: directory %u unreadable\n", dir);
        return 1;
    }
    uint32_t n = dc_chain(v, dir, keys, DC_MAX_BLOCKS);
    if (!n) {
        fprintf(stderr, "dircache: directory %u has no cache block\n", dir);
        bad++;
    }
    /* every stored record must be one we want, and all of them there */
    uint8_t *seen = calloc(count + 1, 1);
    for (uint32_t i = 0; i < n && seen; i++) {
        const uint8_t *b = get_block(v, keys[i], &e);
        if (!b || W(v, b, 2) != dir) {
            fprintf(stderr, "dircache: block %u of directory %u: wrong parent\n", keys[i], dir);
            bad++;
            continue;
        }
        uint32_t nr = W(v, b, 3), off = 24;
        for (uint32_t r = 0; r < nr; r++) {
            if (off + 25 > v->bsize || off + dc_rec_len(b + off) > v->bsize) {
                fprintf(stderr, "dircache: block %u: record %u outside the block\n", keys[i], r);
                bad++;
                break;
            }
            uint32_t rl = dc_rec_len(b + off), wo = 0, idx = 0;
            bool found = false;
            while (wo < len) {
                uint32_t wl = dc_rec_len(want + wo);
                /* uid/gid (12..15) are not compared */
                if (wl == rl && !memcmp(want + wo, b + off, 12) && !memcmp(want + wo + 16, b + off + 16, rl - 16)) {
                    found = true;
                    if (seen[idx]) {
                        fprintf(stderr, "dircache: directory %u: record twice\n", dir);
                        bad++;
                    }
                    seen[idx] = 1;
                    break;
                }
                wo += wl;
                idx++;
            }
            if (!found) {
                fprintf(stderr, "dircache: directory %u: stale record for %u (%.*s)\n", dir, be32(b + off),
                        b[off + 23], b + off + 24);
                bad++;
            }
            off += rl;
        }
    }
    for (uint32_t i = 0; seen && i < count; i++) {
        if (!seen[i]) {
            fprintf(stderr, "dircache: directory %u: an entry has no record\n", dir);
            bad++;
        }
    }
    free(seen);
    free(keys);
    free(want);
    /* the subdirectories */
    uint8_t *d = malloc(v->bsize);
    if (d && load(v, dir, d) == FFS_OK && depth < 100) {
        for (uint32_t slot = 0; slot < v->hash_size; slot++) {
            LoopCheck lc = LOOP_CHECK_INIT;
            for (uint32_t k = W(v, d, 6 + (int)slot); k;) {
                const uint8_t *h = !loop_step(&lc, k) ? get_header(v, k, &e) : NULL;
                if (!h) {
                    break;
                }
                uint32_t next = W(v, h, -4);
                /* entered from its parent only, as in dc_rebuild_tree */
                if ((int32_t)W(v, h, -1) == FFS_ST_USERDIR && W(v, h, -3) == dir && k != dir) {
                    bad += ffs_check_dircache(v, k, depth + 1);
                }
                k = next;
            }
        }
    }
    free(d);
    return bad;
}

/* ---- entry headers ---- */

static int check_name(FFSVol *v, const char *name, uint32_t *len)
{
    uint32_t n = (uint32_t)strlen(name);
    if (n == 0) {
        return FFS_ERR_INVALID_COMPONENT_NAME;
    }
    for (uint32_t i = 0; i < n; i++) {
        if (name[i] == ':' || name[i] == '/') {
            return FFS_ERR_INVALID_COMPONENT_NAME;
        }
    }
    *len = name_len(v, name);
    return FFS_OK;
}

/* name, comment (and the extra comment block for long names) of header b;
   *comment_block: the old one (freed if unused) and the new one */
static int put_name_comment(FFSVol *v, uint8_t *b, uint32_t key, const char *name, const char *comment)
{
    int e;
    uint32_t nlen = name_len(v, name), clen = (uint32_t)strlen(comment);
    if (v->longname) {
        uint32_t old_cb = W(v, b, -18), cb = 0;
        uint8_t *p = b + 4 * (v->longs - 46);
        memset(p, 0, 112);
        p[0] = nlen;
        memcpy(p + 1, name, nlen);
        if (clen > FFS_MAX_COMMENT) {
            clen = FFS_MAX_COMMENT;
        }
        if (nlen + clen <= 110) {
            p[1 + nlen] = clen;
            memcpy(p + 2 + nlen, comment, clen);
        } else {
            /* the comment goes to a comment block */
            p[1 + nlen] = 0;
            cb = old_cb;
            if (!cb) {
                e = alloc_block(v, key, &cb);
                if (e) {
                    return e;
                }
            }
            uint8_t *c = calloc(1, v->bsize);
            if (!c) {
                return FFS_ERR_NO_FREE_STORE;
            }
            PW(v, c, 0, T_COMMENT);
            PW(v, c, 1, cb);
            PW(v, c, 2, key);
            c[24] = clen;
            memcpy(c + 25, comment, clen);
            e = store(v, cb, c, 5);
            free(c);
            if (e) {
                return e;
            }
        }
        if (old_cb && old_cb != cb) {
            free_block(v, old_cb);
        }
        PW(v, b, -18, cb);
    } else {
        if (clen > FFS_MAX_COMMENT) {
            clen = FFS_MAX_COMMENT;
        }
        uint8_t *c = b + 4 * (v->longs - 46);
        memset(c, 0, 80);
        c[0] = clen;
        memcpy(c + 1, comment, clen);
        uint8_t *n = b + 4 * (v->longs - 20);
        memset(n, 0, 32);
        n[0] = nlen;
        memcpy(n + 1, name, nlen);
    }
    return FFS_OK;
}

static void put_date(FFSVol *v, uint8_t *b, const FFSDate *d)
{
    int at = v->longname ? -15 : -23;
    PW(v, b, at, d->days);
    PW(v, b, at + 1, d->mins);
    PW(v, b, at + 2, d->ticks);
}

/* the current comment of header b (for rewriting the name) */
static void get_comment(FFSVol *v, uint32_t key, char *out)
{
    FFSInfo fi;
    out[0] = 0;
    if (ffs_examine(v, key, &fi) == FFS_OK) {
        strcpy(out, fi.comment);
    }
}

/* sets the modification date of directory dir (root: its r_days) */
static int touch_dir(FFSVol *v, uint32_t dir, const FFSDate *now)
{
    uint8_t *b = malloc(v->bsize);
    if (!b) {
        return FFS_ERR_NO_FREE_STORE;
    }
    int e = load(v, dir, b);
    if (!e) {
        int at = (dir == v->root || !v->longname) ? -23 : -15;
        PW(v, b, at, now->days);
        PW(v, b, at + 1, now->mins);
        PW(v, b, at + 2, now->ticks);
        e = store(v, dir, b, 5);
    }
    free(b);
    return e;
}

/* links header key into directory dir (head of its hash chain) */
static int dir_link(FFSVol *v, uint32_t dir, uint32_t key, const char *name)
{
    int e;
    uint8_t *d = malloc(v->bsize), *h = malloc(v->bsize);
    if (!d || !h) {
        free(d);
        free(h);
        return FFS_ERR_NO_FREE_STORE;
    }
    uint32_t slot = 6 + name_hash(v, (const uint8_t *)name, name_len(v, name));
    e = load(v, dir, d);
    if (!e) {
        e = load(v, key, h);
    }
    if (!e) {
        PW(v, h, -4, W(v, d, slot));
        PW(v, h, -3, dir);
        e = store(v, key, h, 5);
    }
    if (!e) {
        PW(v, d, slot, key);
        e = store(v, dir, d, 5);
    }
    if (e) {
        v->ord_valid = false;
    } else {
        ord_add(v, dir, key);
    }
    free(d);
    free(h);
    return e;
}

/* takes header key out of its directory's hash chain */
static int dir_unlink(FFSVol *v, uint32_t dir, uint32_t key)
{
    int e;
    uint8_t *d = malloc(v->bsize), *h = malloc(v->bsize), *p = malloc(v->bsize);
    if (!d || !h || !p) {
        e = FFS_ERR_NO_FREE_STORE;
        goto out;
    }
    e = load(v, key, h);
    if (e) {
        goto out;
    }
    uint32_t nlen;
    const uint8_t *n = entry_name(v, h, &nlen);
    uint32_t slot = 6 + name_hash(v, n, nlen), next = W(v, h, -4);
    e = load(v, dir, d);
    if (e) {
        goto out;
    }
    if (W(v, d, slot) == key) {
        PW(v, d, slot, next);
        e = store(v, dir, d, 5);
        goto out;
    }
    uint32_t k = W(v, d, slot);
    LoopCheck lc = LOOP_CHECK_INIT;
    while (k && !loop_step(&lc, k)) {
        e = load(v, k, p);
        if (e) {
            goto out;
        }
        if (W(v, p, -4) == key) {
            PW(v, p, -4, next);
            e = store(v, k, p, 5);
            goto out;
        }
        k = W(v, p, -4);
    }
    e = FFS_ERR_OBJECT_NOT_FOUND;
out:
    if (e) {
        v->ord_valid = false;
    } else {
        ord_del(v, dir, key);
    }
    free(d);
    free(h);
    free(p);
    return e;
}

/* a new entry header of type t named name in dir; the caller fills the rest */
static int new_header(FFSVol *v, uint32_t dir, const char *name, int32_t t, const FFSDate *now,
                      uint32_t *key, uint8_t *b)
{
    uint32_t len, k;
    int e = check_name(v, name, &len);
    if (e) {
        return e;
    }
    e = dir_find(v, dir, (const uint8_t *)name, len, &k);
    if (e == FFS_OK) {
        return FFS_ERR_OBJECT_EXISTS;
    }
    if (e != FFS_ERR_OBJECT_NOT_FOUND) {
        return e;
    }
    e = alloc_block(v, dir, key);
    if (e) {
        return e;
    }
    memset(b, 0, v->bsize);
    PW(v, b, 0, T_SHORT);
    PW(v, b, 1, *key);
    PW(v, b, -1, (uint32_t)t);
    PW(v, b, -3, dir);
    put_name_comment(v, b, *key, name, "");
    put_date(v, b, now);
    return FFS_OK;
}

bool ffs_writable(FFSVol *v)
{
    return !v->read_only;
}

int ffs_create(FFSVol *v, uint32_t dir, const char *name, int32_t type, const FFSDate *now,
               uint32_t *key)
{
    /* the cached block lists stay: a new header changes no file's list
       (archive extractors create a file between writes to others) */
    if (v->read_only) {
        return FFS_ERR_DISK_WRITE_PROTECTED;
    }
    if (type != FFS_ST_FILE && type != FFS_ST_USERDIR) {
        return FFS_ERR_OBJECT_WRONG_TYPE;
    }
    if (!dir) {
        dir = v->root;
    }
    uint8_t *b = malloc(v->bsize);
    if (!b) {
        return FFS_ERR_NO_FREE_STORE;
    }
    int e = new_header(v, dir, name, type, now, key, b);
    if (!e) {
        e = store(v, *key, b, 5);
    }
    if (!e) {
        e = dir_link(v, dir, *key, name);
    }
    if (!e) {
        e = touch_dir(v, dir, now);
    }
    free(b);
    int e2 = flush_meta(v, now);
    return e ? e : e2;
}

/* ---- file data ---- */

/*
 * The table of data block keys of a file is kept in its header (words
 * L-51 downwards, block count in word 2) and continued in extension
 * blocks (T_LIST) chained through L-2. These helpers read the whole list
 * and write it back.
 */
typedef struct BlockList {
    uint32_t *data;   /* data block keys in file order */
    uint32_t n;
    uint32_t *ext;    /* extension block keys */
    uint32_t next;
} BlockList;

static void bl_free(BlockList *l)
{
    free(l->data);
    free(l->ext);
}

static int bl_read(FFSVol *v, uint32_t key, BlockList *l)
{
    int e;
    uint32_t per = v->longs - 56;
    memset(l, 0, sizeof *l);
    uint8_t *b = malloc(v->bsize);
    if (!b) {
        return FFS_ERR_NO_FREE_STORE;
    }
    e = load(v, key, b);
    size_t cap = 0, ecap = 0;
    uint32_t k = key;
    LoopCheck lc = LOOP_CHECK_INIT;
    while (!e) {
        uint32_t cnt = W(v, b, 2);
        /* a list cannot hold more blocks than the partition has: a longer
           one is a loop or garbage (the disk is the guest's to write) */
        if (cnt > per || (uint64_t)l->n + cnt > v->num_blocks || l->next > v->num_blocks / per + 1) {
            e = FFS_ERR_NOT_A_DOS_DISK;
            break;
        }
        if (l->n + cnt > cap) {
            /* size_t: num_blocks may be near 2^32, so cap * 4 needs 64 bits */
            cap = MIN_U64(((size_t)l->n + cnt) * 2 + 64, v->num_blocks);
            uint32_t *nd = realloc(l->data, cap * sizeof *nd);
            if (!nd) {
                e = FFS_ERR_NO_FREE_STORE;
                break;
            }
            l->data = nd;
        }
        for (uint32_t i = 0; i < cnt; i++) {
            l->data[l->n++] = W(v, b, -51 - (int)i);
        }
        uint32_t x = W(v, b, -2);
        if (!x) {
            break;
        }
        if (loop_step(&lc, x)) {
            e = FFS_ERR_NOT_A_DOS_DISK; /* the extension blocks loop */
            break;
        }
        if (l->next == ecap) {
            ecap = ecap ? ecap * 2 : 8;
            uint32_t *ne = realloc(l->ext, ecap * sizeof *ne);
            if (!ne) {
                e = FFS_ERR_NO_FREE_STORE;
                break;
            }
            l->ext = ne;
        }
        l->ext[l->next++] = x;
        k = x;
        e = load(v, k, b);
        if (!e && (W(v, b, 0) != T_LIST || W(v, b, 1) != k)) {
            e = FFS_ERR_NOT_A_DOS_DISK;
        }
    }
    free(b);
    if (e) {
        bl_free(l);
    }
    return e;
}

/*
 * The block list of the file being written is kept between calls, so that
 * appending does not read the whole list again each time. Dropped by every
 * operation that may change or free a list other than through ffs_write.
 */
static void blc_drop(FFSVol *v)
{
    for (int i = 0; i < BLC_FILES; i++) {
        if (v->blc[i]) {
            bl_free(v->blc[i]);
            free(v->blc[i]);
            v->blc[i] = NULL;
        }
    }
}

static int blc_get(FFSVol *v, uint32_t key, BlockList **out)
{
    int i = 0;
    while (i < BLC_FILES && !(v->blc[i] && v->blc_key[i] == key)) {
        i++;
    }
    BlockList *l;
    if (i < BLC_FILES) {
        l = v->blc[i];
    } else {
        l = malloc(sizeof *l);
        if (!l) {
            return FFS_ERR_NO_FREE_STORE;
        }
        int e = bl_read(v, key, l);
        if (e) {
            free(l);
            return e;
        }
        /* the least recent goes */
        i = BLC_FILES - 1;
        if (v->blc[i]) {
            bl_free(v->blc[i]);
            free(v->blc[i]);
        }
    }
    /* to the front */
    memmove(&v->blc[1], &v->blc[0], i * sizeof v->blc[0]);
    memmove(&v->blc_key[1], &v->blc_key[0], i * sizeof v->blc_key[0]);
    v->blc[0] = l;
    v->blc_key[0] = key;
    *out = l;
    return FFS_OK;
}

/*
 * Writes the block list l into the header (size, first data, date) and
 * as many extension blocks as needed, allocating or freeing extension
 * blocks. Data blocks are allocated/freed by the caller.
 */
static int bl_write(FFSVol *v, uint32_t key, BlockList *l, uint64_t size, const FFSDate *now, uint32_t from)
{
    /* from: the first entry that may have changed; extension blocks before
       the one holding it are left as they are */
    int e;
    uint32_t per = v->longs - 56;
    uint32_t need_ext = l->n > per ? (l->n - per + per - 1) / per : 0;
    uint32_t old_next = l->next;
    int start_x = from < per ? 0 : (int)((from - per) / per);
    if (need_ext != old_next) {
        /* the last block kept gets a new "next" pointer */
        int keep = (int)MIN_U64(old_next, need_ext) - 1;
        if (keep < start_x) {
            start_x = keep < 0 ? 0 : keep;
        }
    }
    /* allocate or free extension blocks */
    if (need_ext > l->next) {
        uint32_t *ne = realloc(l->ext, need_ext * 4);
        if (!ne) {
            return FFS_ERR_NO_FREE_STORE;
        }
        l->ext = ne;
        while (l->next < need_ext) {
            uint32_t goal = l->n ? l->data[l->n - 1] : key;
            e = alloc_block(v, goal, &l->ext[l->next]);
            if (e) {
                return e;
            }
            l->next++;
        }
    }
    while (l->next > need_ext) {
        free_block(v, l->ext[--l->next]);
    }
    uint8_t *b = malloc(v->bsize);
    if (!b) {
        return FFS_ERR_NO_FREE_STORE;
    }
    /* extension blocks, last to first (only those that changed) */
    for (int x = (int)need_ext - 1; x >= start_x; x--) {
        uint32_t first = per * (x + 1), cnt = l->n - first < per ? l->n - first : per;
        memset(b, 0, v->bsize);
        PW(v, b, 0, T_LIST);
        PW(v, b, 1, l->ext[x]);
        PW(v, b, 2, cnt);
        for (uint32_t i = 0; i < cnt; i++) {
            PW(v, b, -51 - (int)i, l->data[first + i]);
        }
        PW(v, b, -3, key);
        PW(v, b, -2, (uint32_t)x + 1 < need_ext ? l->ext[x + 1] : 0);
        PW(v, b, -1, (uint32_t)FFS_ST_FILE);
        e = store(v, l->ext[x], b, 5);
        if (e) {
            free(b);
            return e;
        }
    }
    e = load(v, key, b);
    if (!e) {
        uint32_t cnt = l->n < per ? l->n : per;
        for (uint32_t i = 0; i < per; i++) {
            PW(v, b, -51 - (int)i, i < cnt ? l->data[i] : 0);
        }
        PW(v, b, 2, cnt);
        PW(v, b, 4, l->n ? l->data[0] : 0);
        PW(v, b, -47, (uint32_t)size);
        PW(v, b, -2, need_ext ? l->ext[0] : 0);
        if (now) {
            put_date(v, b, now);
        }
        e = store(v, key, b, 5);
    }
    free(b);
    return e;
}

/* OFS data block header of block idx of file key (list l, file size) */
static void ofs_data_header(FFSVol *v, uint8_t *b, uint32_t key, const BlockList *l, uint32_t idx, uint64_t size)
{
    uint64_t start = (uint64_t)idx * v->dsize;
    uint32_t n = size > start ? (uint32_t)MIN_U64(size - start, v->dsize) : 0;
    PW(v, b, 0, T_DATA);
    PW(v, b, 1, key);
    PW(v, b, 2, idx + 1);
    PW(v, b, 3, n);
    PW(v, b, 4, idx + 1 < l->n ? l->data[idx + 1] : 0);
}

/* rewrites the header of OFS data block idx (next pointer, data size) */
static int ofs_fix_block(FFSVol *v, uint32_t key, const BlockList *l, uint32_t idx, uint64_t size)
{
    uint8_t *b = malloc(v->bsize);
    if (!b) {
        return FFS_ERR_NO_FREE_STORE;
    }
    int e = load(v, l->data[idx], b);
    if (!e) {
        ofs_data_header(v, b, key, l, idx, size);
        e = store(v, l->data[idx], b, 5);
    }
    free(b);
    return e;
}

int ffs_write(FFSVol *v, uint32_t key, uint64_t pos, const void *buf, uint32_t len,
              const FFSDate *now, uint32_t *done)
{
    int e;
    *done = 0;
    if (v->read_only) {
        return FFS_ERR_DISK_WRITE_PROTECTED;
    }
    FFSInfo fi;
    e = ffs_examine(v, key, &fi);
    if (e) {
        return e;
    }
    if (fi.type != FFS_ST_FILE || fi.key != fi.real_key) {
        return FFS_ERR_OBJECT_WRONG_TYPE;
    }
    uint64_t size = fi.size;
    if (pos > size) {
        return FFS_ERR_SEEK_ERROR;
    }
    if (pos + len > 0xffffffffull) {
        return FFS_ERR_OBJECT_TOO_LARGE;
    }
    BlockList *lp;
    e = blc_get(v, key, &lp);
    if (e) {
        return e;
    }
    uint64_t end = pos + len;
    uint32_t need = (uint32_t)((end + v->dsize - 1) / v->dsize);
    uint32_t old_n = lp->n;
    /* new data blocks, following the last one */
    if (need > lp->n) {
        uint32_t *nd = realloc(lp->data, need * 4);
        if (!nd) {
            blc_drop(v);
            return FFS_ERR_NO_FREE_STORE;
        }
        lp->data = nd;
        /* a full disk part way: what fits is written (DISK_FULL below) */
        while (lp->n < need && alloc_block(v, lp->n ? lp->data[lp->n - 1] + 1 : key + 1,
                                           &lp->data[lp->n]) == FFS_OK) {
            lp->n++;
        }
        /* and the extension blocks bl_write needs for them must fit too
           (also when every data block did) */
        uint32_t per = v->longs - 56;
        while (lp->n > old_n && (lp->n > per ? (lp->n - 1) / per : 0) > lp->next + v->bm_free) {
            free_block(v, lp->data[--lp->n]);
        }
    }
    uint32_t avail = (uint64_t)lp->n * v->dsize > pos ? (uint32_t)MIN_U64((uint64_t)lp->n * v->dsize - pos, len) : 0;
    uint64_t new_size = pos + avail > size ? pos + avail : size;
    uint8_t *b = malloc(v->bsize);
    if (!b) {
        e = FFS_ERR_NO_FREE_STORE;
    }
    const uint8_t *in = buf;
    uint64_t p = pos;
    uint32_t first_idx = (uint32_t)(pos / v->dsize);
    while (!e && *done < avail) {
        uint32_t idx = (uint32_t)(p / v->dsize), off = (uint32_t)(p % v->dsize);
        uint32_t n = v->dsize - off < avail - *done ? v->dsize - off : avail - *done;
        if (off == 0 && n == v->dsize) {
            memset(b, 0, v->dhdr);
            memcpy(b + v->dhdr, in, v->dsize);
        } else {
            /* partial block: keep what is there (beyond the old end: zeros) */
            if ((uint64_t)idx * v->dsize < size) {
                e = load(v, lp->data[idx], b);
            } else {
                memset(b, 0, v->bsize);
            }
            if (!e) {
                memcpy(b + v->dhdr + off, in, n);
            }
        }
        if (!e && !v->ffs) {
            ofs_data_header(v, b, key, lp, idx, new_size);
        }
        if (!e) {
            e = store(v, lp->data[idx], b, v->ffs ? CHK_NONE : 5);
        }
        if (!e) {
            in += n;
            p += n;
            *done += n;
        }
    }
    free(b);
    new_size = pos + *done > size ? pos + *done : size;
    /* blocks allocated beyond what was written (disk full part way) */
    uint32_t used = (uint32_t)((new_size + v->dsize - 1) / v->dsize);
    while (lp->n > used) {
        free_block(v, lp->data[--lp->n]);
    }
    if (!v->ffs) {
        /* OFS: the block before the written range (its next pointer, and
           its size when it was the last one) and the new last block */
        if (first_idx > 0 && first_idx - 1 < lp->n && first_idx - 1 < old_n) {
            int ex = ofs_fix_block(v, key, lp, first_idx - 1, new_size);
            e = e ? e : ex;
        }
        if (lp->n) {
            int ex = ofs_fix_block(v, key, lp, lp->n - 1, new_size);
            e = e ? e : ex;
        }
    }
    uint32_t old_next = lp->next;
    int e2 = bl_write(v, key, lp, new_size, now, MIN_U64(old_n, lp->n));
    if (e2 && e2 != FFS_ERR_NO_FREE_STORE && lp->n > old_n) {
        /* the list could not be stored (no block for an extension, a
           disk error): the blocks this call added are not the file's;
           they go back, and only what the old blocks hold was written */
        while (lp->n > old_n) {
            free_block(v, lp->data[--lp->n]);
        }
        while (lp->next > old_next) {
            free_block(v, lp->ext[--lp->next]);
        }
        uint64_t cap = (uint64_t)old_n * v->dsize;
        *done = cap > pos ? (uint32_t)MIN_U64(cap - pos, *done) : 0;
    }
    if (e || e2) {
        blc_drop(v); /* the list may be half updated: read it again next time */
    }
    int e3 = flush_meta(v, now);
    if (!e && *done < len) {
        e = FFS_ERR_DISK_FULL;
    }
    return e ? e : e2 ? e2 : e3;
}

int ffs_set_size(FFSVol *v, uint32_t key, uint64_t size, const FFSDate *now)
{
    int e;
    if (v->read_only) {
        return FFS_ERR_DISK_WRITE_PROTECTED;
    }
    FFSInfo fi;
    e = ffs_examine(v, key, &fi);
    if (e) {
        return e;
    }
    if (fi.type != FFS_ST_FILE || fi.key != fi.real_key) {
        return FFS_ERR_OBJECT_WRONG_TYPE;
    }
    if (size > 0xffffffffull) {
        return FFS_ERR_OBJECT_TOO_LARGE;
    }
    if (size > fi.size) {
        /* grow with zeros */
        static const uint8_t zero[4096];
        uint64_t p = fi.size;
        while (p < size) {
            uint32_t n = size - p < sizeof zero ? (uint32_t)(size - p) : (uint32_t)sizeof zero, done;
            e = ffs_write(v, key, p, zero, n, now, &done);
            if (e) {
                return e;
            }
            p += done;
        }
        return FFS_OK;
    }
    blc_drop(v);
    BlockList l;
    e = bl_read(v, key, &l);
    if (e) {
        return e;
    }
    uint32_t need = (uint32_t)((size + v->dsize - 1) / v->dsize);
    while (l.n > need) {
        free_block(v, l.data[--l.n]);
    }
    if (!v->ffs && l.n) {
        /* OFS: the new last block ends the chain */
        e = ofs_fix_block(v, key, &l, l.n - 1, size);
        if (e) {
            bl_free(&l);
            return e;
        }
    }
    e = bl_write(v, key, &l, size, now, need);
    bl_free(&l);
    int e2 = flush_meta(v, now);
    return e ? e : e2;
}

/* ---- delete, rename ---- */

/*
 * Deleting an object that hard links point at: the object takes the place
 * of the first link in its chain (the newest one), with that link's name,
 * protection, date and comment (as FFS does), keeping its own header block
 * (so data blocks and the other links stay valid). The link's block is
 * freed.
 */
static int move_to_link(FFSVol *v, uint32_t dir, uint32_t key, uint8_t *b, const FFSDate *now)
{
    int e;
    uint32_t lk = W(v, b, -10);
    uint8_t *lb = malloc(v->bsize);
    char lname[112], comment[256];
    if (!lb) {
        return FFS_ERR_NO_FREE_STORE;
    }
    e = load(v, lk, lb);
    if (e) {
        goto out;
    }
    int32_t lt = (int32_t)W(v, lb, -1);
    if ((lt != FFS_ST_LINKFILE && lt != FFS_ST_LINKDIR) || W(v, lb, -11) != key) {
        e = FFS_ERR_NOT_A_DOS_DISK;
        goto out;
    }
    uint32_t ldir = W(v, lb, -3), lnext = W(v, lb, -10), nlen;
    const uint8_t *n = entry_name(v, lb, &nlen);
    memcpy(lname, n, nlen);
    lname[nlen] = 0;
    get_comment(v, lk, comment);
    uint32_t lprot = W(v, lb, -48);
    int dat = v->longname ? -15 : -23;
    FFSDate ldate = { W(v, lb, dat), W(v, lb, dat + 1), W(v, lb, dat + 2) };
    e = dir_unlink(v, dir, key);
    if (!e) {
        e = dir_unlink(v, ldir, lk);
    }
    if (!e) {
        e = load(v, key, b);
    }
    if (!e) {
        e = put_name_comment(v, b, key, lname, comment);
    }
    if (!e) {
        PW(v, b, -10, lnext);
        PW(v, b, -48, lprot);
        put_date(v, b, &ldate);
        e = store(v, key, b, 5);
    }
    if (!e) {
        e = dir_link(v, ldir, key, lname);
    }
    if (!e) {
        if (v->longname && W(v, lb, -18)) {
            free_block(v, W(v, lb, -18));
        }
        free_block(v, lk);
        e = touch_dir(v, dir, now);
    }
    if (!e && ldir != dir) {
        e = touch_dir(v, ldir, now);
    }
out:
    free(lb);
    return e;
}

int ffs_delete(FFSVol *v, uint32_t dir, const char *name, const FFSDate *now)
{
    blc_drop(v);
    int e;
    if (v->read_only) {
        return FFS_ERR_DISK_WRITE_PROTECTED;
    }
    if (!dir) {
        dir = v->root;
    }
    uint32_t len, key;
    e = check_name(v, name, &len);
    if (e) {
        return e;
    }
    e = dir_find(v, dir, (const uint8_t *)name, len, &key);
    if (e) {
        return e;
    }
    uint8_t *b = malloc(v->bsize);
    if (!b) {
        return FFS_ERR_NO_FREE_STORE;
    }
    e = load(v, key, b);
    if (e) {
        goto out;
    }
    int32_t t = (int32_t)W(v, b, -1);
    if (W(v, b, -48) & FFS_PROT_DELETE) {
        e = FFS_ERR_DELETE_PROTECTED;
        goto out;
    }
    if (t == FFS_ST_USERDIR) {
        for (uint32_t i = 0; i < v->hash_size; i++) {
            if (W(v, b, 6 + (int)i)) {
                e = FFS_ERR_DIRECTORY_NOT_EMPTY;
                goto out;
            }
        }
    }
    if (W(v, b, -10) && (t == FFS_ST_FILE || t == FFS_ST_USERDIR)) {
        /* hard links point at the object: it moves to its newest link */
        e = move_to_link(v, dir, key, b, now);
        goto out;
    }
    if (t == FFS_ST_LINKFILE || t == FFS_ST_LINKDIR) {
        /* take this link out of the target's link chain */
        uint32_t real = W(v, b, -11), next = W(v, b, -10);
        uint8_t *r = malloc(v->bsize);
        if (!r) {
            e = FFS_ERR_NO_FREE_STORE;
            goto out;
        }
        uint32_t k = real;
        LoopCheck lc = LOOP_CHECK_INIT;
        while (k && !loop_step(&lc, k)) {
            e = load(v, k, r);
            if (e) {
                break;
            }
            if (W(v, r, -10) == key) {
                PW(v, r, -10, next);
                e = store(v, k, r, 5);
                break;
            }
            k = W(v, r, -10);
        }
        free(r);
        if (e) {
            goto out;
        }
    }
    e = dir_unlink(v, dir, key);
    if (e) {
        goto out;
    }
    if (t == FFS_ST_FILE) {
        BlockList l;
        e = bl_read(v, key, &l);
        if (!e) {
            for (uint32_t i = 0; i < l.n; i++) {
                free_block(v, l.data[i]);
            }
            for (uint32_t i = 0; i < l.next; i++) {
                free_block(v, l.ext[i]);
            }
            bl_free(&l);
        }
    }
    if (v->longname && W(v, b, -18)) {
        free_block(v, W(v, b, -18));
    }
    if (t == FFS_ST_USERDIR && v->dircache) {
        dc_free_chain(v, key);
    }
    free_block(v, key);
    e = touch_dir(v, dir, now);
out:
    free(b);
    {
        int e2 = flush_meta(v, now);
        return e ? e : e2;
    }
}

/* is 'key' the directory 'anc' or inside it? */
static bool is_inside(FFSVol *v, uint32_t key, uint32_t anc)
{
    for (int guard = 0; key && guard < 10000; guard++) {
        if (key == anc) {
            return true;
        }
        if (key == v->root) {
            return false;
        }
        uint32_t p;
        if (ffs_parent(v, key, &p)) {
            return false;
        }
        key = p;
    }
    return false;
}

int ffs_rename(FFSVol *v, uint32_t dir1, const char *name1, uint32_t dir2, const char *name2,
               const FFSDate *now)
{
    int e;
    if (v->read_only) {
        return FFS_ERR_DISK_WRITE_PROTECTED;
    }
    if (!dir1) {
        dir1 = v->root;
    }
    if (!dir2) {
        dir2 = v->root;
    }
    uint32_t l1, l2, key, other;
    if ((e = check_name(v, name1, &l1)) || (e = check_name(v, name2, &l2))) {
        return e;
    }
    e = dir_find(v, dir1, (const uint8_t *)name1, l1, &key);
    if (e) {
        return e;
    }
    e = dir_find(v, dir2, (const uint8_t *)name2, l2, &other);
    if (e == FFS_OK && other != key) {
        return FFS_ERR_OBJECT_EXISTS;
    }
    if (e && e != FFS_ERR_OBJECT_NOT_FOUND) {
        return e;
    }
    FFSInfo fi;
    e = ffs_examine(v, key, &fi);
    if (e) {
        return e;
    }
    if (fi.type == FFS_ST_USERDIR && fi.key == fi.real_key && is_inside(v, dir2, key)) {
        return FFS_ERR_OBJECT_IN_USE;
    }
    char comment[256];
    get_comment(v, key, comment);
    e = dir_unlink(v, dir1, key);
    if (e) {
        return e;
    }
    uint8_t *b = malloc(v->bsize);
    if (!b) {
        return FFS_ERR_NO_FREE_STORE;
    }
    e = load(v, key, b);
    if (!e) {
        e = put_name_comment(v, b, key, name2, comment);
    }
    if (!e) {
        e = store(v, key, b, 5);
    }
    free(b);
    if (!e) {
        e = dir_link(v, dir2, key, name2);
    }
    if (!e) {
        e = touch_dir(v, dir1, now);
    }
    if (!e && dir2 != dir1) {
        e = touch_dir(v, dir2, now);
    }
    int e2 = flush_meta(v, now);
    return e ? e : e2;
}

/* ---- attributes ---- */

/* key is the header of a file, directory or link (not just any block:
   keys come from the guest) */
static int check_entry(FFSVol *v, uint32_t key)
{
    int e;
    const uint8_t *h = key >= v->reserved && key < v->num_blocks ? get_header(v, key, &e) : NULL;
    if (!h) {
        return FFS_ERR_OBJECT_NOT_FOUND;
    }
    int32_t st = (int32_t)W(v, h, -1);
    if (st != FFS_ST_FILE && st != FFS_ST_USERDIR && st != FFS_ST_SOFTLINK && st != FFS_ST_LINKFILE &&
        st != FFS_ST_LINKDIR) {
        return FFS_ERR_OBJECT_NOT_FOUND;
    }
    return FFS_OK;
}

static int header_update(FFSVol *v, uint32_t key, int word, uint32_t val)
{
    if (v->read_only) {
        return FFS_ERR_DISK_WRITE_PROTECTED;
    }
    if (!key || key == v->root) {
        return FFS_ERR_OBJECT_WRONG_TYPE;
    }
    int ce = check_entry(v, key);
    if (ce) {
        return ce;
    }
    uint8_t *b = malloc(v->bsize);
    if (!b) {
        return FFS_ERR_NO_FREE_STORE;
    }
    int e = load(v, key, b);
    if (!e) {
        PW(v, b, word, val);
        e = store(v, key, b, 5);
    }
    free(b);
    return e;
}

int ffs_set_protect(FFSVol *v, uint32_t key, uint32_t protect)
{
    int e = header_update(v, key, -48, protect);
    int e2 = e ? e : flush_meta(v, NULL);
    return e ? e : e2;
}

int ffs_set_comment(FFSVol *v, uint32_t key, const char *comment)
{
    if (v->read_only) {
        return FFS_ERR_DISK_WRITE_PROTECTED;
    }
    if (!key || key == v->root) {
        return FFS_ERR_OBJECT_WRONG_TYPE;
    }
    if (strlen(comment) > FFS_MAX_COMMENT) {
        return FFS_ERR_COMMENT_TOO_BIG;
    }
    /* an entry's header, as SetProtection and SetDate check */
    int e = check_entry(v, key);
    if (e) {
        return e;
    }
    FFSInfo fi;
    e = ffs_examine(v, key, &fi);
    if (e) {
        return e;
    }
    uint8_t *b = malloc(v->bsize);
    if (!b) {
        return FFS_ERR_NO_FREE_STORE;
    }
    e = load(v, key, b);
    if (!e) {
        e = put_name_comment(v, b, key, fi.name, comment);
    }
    if (!e) {
        e = store(v, key, b, 5);
    }
    free(b);
    int e2 = flush_meta(v, NULL);
    return e ? e : e2;
}

int ffs_set_date(FFSVol *v, uint32_t key, const FFSDate *date)
{
    if (v->read_only) {
        return FFS_ERR_DISK_WRITE_PROTECTED;
    }
    if (!key) {
        key = v->root;
    }
    if (key != v->root) {
        int ce = check_entry(v, key);
        if (ce) {
            return ce;
        }
    }
    uint8_t *b = malloc(v->bsize);
    if (!b) {
        return FFS_ERR_NO_FREE_STORE;
    }
    int e = load(v, key, b);
    if (!e) {
        if (key == v->root) {
            PW(v, b, -23, date->days);
            PW(v, b, -22, date->mins);
            PW(v, b, -21, date->ticks);
        } else {
            put_date(v, b, date);
        }
        e = store(v, key, b, 5);
    }
    free(b);
    return e;
}

int ffs_make_link(FFSVol *v, uint32_t dir, const char *name, uint32_t target,
                  const char *soft_path, const FFSDate *now, uint32_t *key)
{
    blc_drop(v);
    int e;
    if (v->read_only) {
        return FFS_ERR_DISK_WRITE_PROTECTED;
    }
    if (!dir) {
        dir = v->root;
    }
    uint8_t *b = malloc(v->bsize);
    if (!b) {
        return FFS_ERR_NO_FREE_STORE;
    }
    if (soft_path) {
        uint32_t room = v->bsize - 24 - 4 * 54;
        if (strlen(soft_path) + 1 > room) {
            free(b);
            return FFS_ERR_OBJECT_TOO_LARGE;
        }
        e = new_header(v, dir, name, FFS_ST_SOFTLINK, now, key, b);
        if (!e) {
            strcpy((char *)b + 24, soft_path);
            e = store(v, *key, b, 5);
        }
    } else {
        FFSInfo fi;
        e = ffs_examine(v, target, &fi);
        if (!e && (fi.key != fi.real_key || fi.type == FFS_ST_SOFTLINK || target == v->root)) {
            e = FFS_ERR_OBJECT_WRONG_TYPE;
        }
        if (!e) {
            e = new_header(v, dir, name, fi.type == FFS_ST_FILE ? FFS_ST_LINKFILE : FFS_ST_LINKDIR, now,
                           key, b);
        }
        if (!e) {
            /* the new link goes at the head of the target's link chain */
            uint8_t *t = malloc(v->bsize);
            if (!t) {
                e = FFS_ERR_NO_FREE_STORE;
            } else {
                e = load(v, target, t);
                if (!e) {
                    PW(v, b, -11, target);
                    PW(v, b, -10, W(v, t, -10));
                    e = store(v, *key, b, 5);
                }
                if (!e) {
                    PW(v, t, -10, *key);
                    e = store(v, target, t, 5);
                }
                free(t);
            }
        }
    }
    free(b);
    if (!e) {
        e = dir_link(v, dir, *key, name);
    }
    if (!e) {
        e = touch_dir(v, dir, now);
    }
    int e2 = flush_meta(v, now);
    return e ? e : e2;
}

int ffs_relabel(FFSVol *v, const char *name, const FFSDate *now)
{
    if (v->read_only) {
        return FFS_ERR_DISK_WRITE_PROTECTED;
    }
    uint32_t len;
    int e = check_name(v, name, &len);
    if (e || len > 30) {
        return e ? e : FFS_ERR_INVALID_COMPONENT_NAME;
    }
    uint8_t *b = malloc(v->bsize);
    if (!b) {
        return FFS_ERR_NO_FREE_STORE;
    }
    e = load(v, v->root, b);
    if (!e) {
        uint8_t *n = b + 4 * (v->longs - 20);
        memset(n, 0, 32);
        n[0] = len;
        memcpy(n + 1, name, len);
        e = store(v, v->root, b, 5);
    }
    free(b);
    int e2 = flush_meta(v, now);
    return e ? e : e2;
}

int ffs_split_path(FFSVol *v, uint32_t dir, const char *path, uint32_t *parent, const char **leaf)
{
    const char *colon = strchr(path, ':');
    if (colon) {
        /* resolved by DOS into 'dir' already (see ffs_locate) */
        path = colon + 1;
    }
    if (!dir) {
        dir = v->root;
    }
    const char *slash = strrchr(path, '/');
    if (!slash) {
        *parent = dir;
        *leaf = path;
        return *path ? FFS_OK : FFS_ERR_OBJECT_WRONG_TYPE;
    }
    char pre[1024];
    size_t n = (size_t)(slash - path) + 1; /* keep the slash: "a/" or "/" (parent) */
    if (n >= sizeof pre) {
        return FFS_ERR_INVALID_COMPONENT_NAME;
    }
    memcpy(pre, path, n);
    pre[n] = 0;
    /* "a/b/" -> locate "a/b"; a lone "/" -> the parent */
    if (n > 1 && pre[n - 2] != '/') {
        pre[n - 1] = 0;
    }
    int e = ffs_locate(v, dir, pre, parent);
    if (e) {
        return e == FFS_ERR_OBJECT_NOT_FOUND ? FFS_ERR_DIR_NOT_FOUND : e;
    }
    *leaf = slash + 1;
    return *leaf[0] ? FFS_OK : FFS_ERR_OBJECT_WRONG_TYPE;
}

/* ---- formatting ---- */

int ffs_format(FFSBlockIO io, void *opaque, uint64_t part_offset, uint32_t num_blocks, uint32_t block_size,
               uint32_t reserved, uint32_t dostype, const char *name, const FFSDate *now)
{
    uint32_t longs = block_size / 4, nlen = (uint32_t)strlen(name);
    if (block_size < 512 || block_size > 65536 || (block_size & 3) || num_blocks < reserved + 8) {
        return FFS_ERR_NOT_A_DOS_DISK;
    }
    if ((dostype & 0xffffff00) != 0x444f5300 || (dostype & 0xff) > 7) {
        return FFS_ERR_NOT_A_DOS_DISK;
    }
    if (nlen == 0 || nlen > 30 || strchr(name, ':') || strchr(name, '/')) {
        return FFS_ERR_INVALID_COMPONENT_NAME;
    }
    uint32_t variant = dostype & 0xff;
    bool dc = variant == 4 || variant == 5;
    uint32_t root = (num_blocks - 1 + reserved) / 2;
    uint32_t bits = num_blocks - reserved, per = longs - 1;
    uint32_t nbm = (bits + 32 * per - 1) / (32 * per);
    uint32_t next = nbm > 25 ? (nbm - 25 + per - 1) / per : 0;
    /* root, the bitmap extension blocks, the bitmap blocks, the root's
       directory cache block: one after another from the root on */
    uint32_t used_end = root + 1 + next + nbm + (dc ? 1 : 0);
    if (used_end > num_blocks) {
        return FFS_ERR_DISK_FULL;
    }
    uint8_t *b = calloc(1, block_size);
    uint32_t *map = calloc(nbm * per, 4);
    if (!b || !map) {
        free(b);
        free(map);
        return FFS_ERR_NO_FREE_STORE;
    }
    int e = FFS_OK;
#define FPUT(k, buf) (io(opaque, part_offset + (uint64_t)(k) * block_size, (buf), block_size, true) ? \
                      FFS_ERR_DISK_WRITE_PROTECTED : FFS_OK)
#define FW(i, val) put_be32(b + 4 * ((i) < 0 ? (int)longs + (i) : (i)), (val))
    /* bitmap: everything free but our blocks */
    memset(map, 0xff, (size_t)nbm * per * 4);
    for (uint32_t k = root; k < used_end; k++) {
        uint32_t bit = k - reserved;
        map[bit / 32] &= ~(1u << (bit % 32));
    }
    /* boot block(s): the dostype, no boot code */
    for (uint32_t k = 0; k < reserved && !e; k++) {
        memset(b, 0, block_size);
        if (k == 0) {
            put_be32(b, dostype);
            put_be32(b + 8, root); /* where the root block is (as AmigaDOS writes it) */
        }
        e = FPUT(k, b);
    }
    /* bitmap blocks */
    uint32_t bm0 = root + 1 + next;
    for (uint32_t i = 0; i < nbm && !e; i++) {
        memset(b, 0, block_size);
        uint32_t sum = 0;
        for (uint32_t j = 0; j < per; j++) {
            put_be32(b + 4 * (1 + j), map[i * per + j]);
            sum += map[i * per + j];
        }
        put_be32(b, (uint32_t)-sum);
        e = FPUT(bm0 + i, b);
    }
    /* bitmap extension blocks: bitmap pointers after the root's 25 */
    for (uint32_t x = 0; x < next && !e; x++) {
        memset(b, 0, block_size);
        for (uint32_t j = 0; j < per && 25 + x * per + j < nbm; j++) {
            put_be32(b + 4 * j, bm0 + 25 + x * per + j);
        }
        put_be32(b + 4 * per, x + 1 < next ? root + 2 + x : 0);
        e = FPUT(root + 1 + x, b);
    }
    /* the root's (empty) directory cache */
    uint32_t dcb = dc ? used_end - 1 : 0;
    if (dc && !e) {
        memset(b, 0, block_size);
        FW(0, T_DIRCACHE);
        FW(1, dcb);
        FW(2, root);
        uint32_t sum = 0;
        for (uint32_t i = 0; i < longs; i++) {
            sum += be32(b + 4 * i);
        }
        FW(5, (uint32_t)-sum);
        e = FPUT(dcb, b);
    }
    /* the root block */
    if (!e) {
        memset(b, 0, block_size);
        FW(0, T_SHORT);
        FW(3, longs - 56);
        FW(-50, 0xffffffff);
        for (uint32_t i = 0; i < nbm && i < 25; i++) {
            FW(-49 + (int)i, bm0 + i);
        }
        FW(-24, next ? root + 1 : 0);
        FW(-23, now->days);
        FW(-22, now->mins);
        FW(-21, now->ticks);
        FW(-10, now->days);
        FW(-9, now->mins);
        FW(-8, now->ticks);
        FW(-7, now->days);
        FW(-6, now->mins);
        FW(-5, now->ticks);
        uint8_t *nm = b + 4 * (longs - 20);
        nm[0] = (uint8_t)nlen;
        memcpy(nm + 1, name, nlen);
        FW(-2, dcb);
        if (variant >= 6) {
            FW(-11, used_end - root);
            FW(-4, dostype);
        }
        FW(-1, (uint32_t)FFS_ST_ROOT);
        uint32_t sum = 0;
        for (uint32_t i = 0; i < longs; i++) {
            sum += be32(b + 4 * i);
        }
        FW(5, (uint32_t)-sum);
        e = FPUT(root, b);
    }
#undef FPUT
#undef FW
    free(b);
    free(map);
    return e;
}

bool ffs_is_clean(FFSVol *v)
{
    /* io_lost: blocks that could not be written again were lost; it
       cannot become clean this session (the error was reported once) */
    return v->disk_valid || v->read_only || !v->bm || v->io_lost;
}

void ffs_clear_error(FFSVol *v)
{
    v->pend_err = FFS_OK;
}

/*
 * Everything written, flushed, then the "bitmap valid" flag set on the
 * disk (and flushed): called when the volume is idle and before it goes
 * away. Nothing may be in flight (the caller waits for that).
 */
int ffs_mark_clean(FFSVol *v)
{
    if (v->read_only || !v->bm || v->infl_out) {
        return FFS_OK;
    }
    int e = ffs_commit(v);
    if (e || v->disk_valid) {
        return e;
    }
    /* blocks went missing: the next mount validates */
    if (v->io_lost) {
        return FFS_ERR_DISK_WRITE_PROTECTED;
    }
    if (v->flush && v->flush(v->opaque)) {
        return FFS_ERR_DISK_WRITE_PROTECTED;
    }
    uint8_t *b = malloc(v->bsize);
    if (!b) {
        return FFS_ERR_NO_FREE_STORE;
    }
    e = load(v, v->root, b);
    if (!e) {
        PW(v, b, -50, 0xffffffff);
        v->marking_clean = true;
        e = store(v, v->root, b, 5);
        if (!e) {
            e = ffs_commit(v);
        }
        if (e && !load(v, v->root, b)) {
            /* the root stays queued for another try: not with the flag,
               which must follow a flush of everything else */
            PW(v, b, -50, 0);
            store(v, v->root, b, 5);
        }
        v->marking_clean = false;
    }
    free(b);
    if (!e && v->flush && v->flush(v->opaque)) {
        e = FFS_ERR_DISK_WRITE_PROTECTED;
    }
    if (!e) {
        v->disk_valid = true;
    }
    return e;
}

/* marks key used for the validator; false when it already was (a loop) or
   is outside the partition */
static bool val_use(FFSVol *v, uint32_t key)
{
    if (key < v->reserved || key >= v->num_blocks) {
        return false;
    }
    uint32_t k = key - v->reserved;
    if (!(v->bm[k / 32] & (1u << (k % 32)))) {
        return false;
    }
    v->bm[k / 32] &= ~(1u << (k % 32));
    return true;
}

/* cuts a hash chain: slot 'slot' of directory dir (prev 0) or the chain
   link of header prev now ends there */
/* the chain ends before an entry: noted now, written by val_apply_cuts
   once the whole tree was walked (an incomplete walk writes nothing) */
static void val_cut(FFSVol *v, uint32_t dir, uint32_t slot, uint32_t prev)
{
    if (v->val_ncuts == v->val_cap) {
        uint32_t cap = v->val_cap ? v->val_cap * 2 : 16;
        void *n = realloc(v->val_cuts, cap * sizeof *v->val_cuts);
        if (!n) {
            v->val_incomplete = true;
            return;
        }
        v->val_cuts = n;
        v->val_cap = cap;
    }
    v->val_cuts[v->val_ncuts][0] = prev ? prev : dir;
    v->val_cuts[v->val_ncuts][1] = (uint32_t)(prev ? -4 : 6 + (int)slot);
    v->val_ncuts++;
}

static void val_apply_cuts(FFSVol *v)
{
    uint8_t *b = malloc(v->bsize);
    for (uint32_t i = 0; b && i < v->val_ncuts; i++) {
        uint32_t k = v->val_cuts[i][0];
        if (load(v, k, b) == FFS_OK) {
            PW(v, b, (int)v->val_cuts[i][1], 0);
            store(v, k, b, 5);
        }
    }
    if (v->val_ncuts) {
        v->ord_valid = false;
        if (v->dircache) {
            v->dirty_all = true;
        }
    }
    free(b);
}

/*
 * Marks every block below dir used. A part it cannot walk (too deep, a
 * file's block list it cannot read) would leave blocks in use marked free
 * for the allocator: val_incomplete, and the volume is not validated
 */
static void val_dir(FFSVol *v, uint32_t dir, int depth)
{
    const uint8_t *d;
    int e;
    if (depth > 1000) {
        v->val_incomplete = true;
        return;
    }
    if (v->dircache) {
        uint32_t *keys = malloc(DC_MAX_BLOCKS * sizeof *keys);
        if (keys) {
            uint32_t n = dc_chain(v, dir, keys, DC_MAX_BLOCKS);
            for (uint32_t i = 0; i < n; i++) {
                val_use(v, keys[i]);
            }
            free(keys);
        }
    }
    for (uint32_t slot = 0; slot < v->hash_size; slot++) {
        d = get_header(v, dir, &e);
        if (!d) {
            v->val_incomplete = true;
            return;
        }
        uint32_t k = W(v, d, 6 + (int)slot), prev = 0;
        while (k) {
            v->read_failed = false;
            const uint8_t *h = k >= v->reserved && k < v->num_blocks ? get_header(v, k, &e) : NULL;
            if (!h && v->read_failed) {
                /* the disk did not answer: not a damaged chain to cut */
                v->val_incomplete = true;
                break;
            }
            int32_t st = h ? (int32_t)W(v, h, -1) : 0;
            bool entry = h && W(v, h, -3) == dir &&
                         (st == FFS_ST_FILE || st == FFS_ST_USERDIR || st == FFS_ST_SOFTLINK ||
                          st == FFS_ST_LINKFILE || st == FFS_ST_LINKDIR);
            if (!entry || !val_use(v, k)) {
                /* a block that never reached the disk (a crash part way
                   through a commit), not an entry of this directory, or a
                   loop: the chain ends before it, as FFS's validator does */
                val_cut(v, dir, slot, prev);
                break;
            }
            uint32_t next = W(v, h, -4);
            /* the comment block of a long name (DOS\6, \7), any type */
            if (v->longname && W(v, h, -18)) {
                val_use(v, W(v, h, -18));
            }
            if (st == FFS_ST_USERDIR) {
                val_dir(v, k, depth + 1);
            } else if (st == FFS_ST_FILE) {
                BlockList l;
                if (bl_read(v, k, &l) == FFS_OK) {
                    for (uint32_t i = 0; i < l.n; i++) {
                        val_use(v, l.data[i]);
                    }
                    for (uint32_t i = 0; i < l.next; i++) {
                        val_use(v, l.ext[i]);
                    }
                    bl_free(&l);
                } else {
                    v->val_incomplete = true;
                }
            }
            prev = k;
            k = next;
        }
    }
}

/*
 * Rebuilds the bitmap from the directory tree (the root, the bitmap's own
 * blocks, every header, file list and data block, directory caches) and
 * writes it with the flag set, as FFS's validator does.
 */
static int ffs_validate(FFSVol *v)
{
    blc_drop(v);
    if (v->read_only) {
        return FFS_ERR_DISK_NOT_VALIDATED;
    }
    uint32_t words = (v->bm_bits + 31) / 32;
    for (uint32_t i = 0; i < words; i++) {
        v->bm[i] = 0xffffffff;
    }
    for (uint32_t i = words; i < v->bm_nblocks * v->bm_per; i++) {
        v->bm[i] = 0;
    }
    if (v->bm_bits % 32) {
        v->bm[words - 1] &= (1u << (v->bm_bits % 32)) - 1;
    }
    val_use(v, v->root);
    for (uint32_t i = 0; i < v->bm_nblocks; i++) {
        val_use(v, v->bm_keys[i]);
    }
    int e;
    const uint8_t *r = get_header(v, v->root, &e);
    if (!r) {
        return e;
    }
    LoopCheck lc = LOOP_CHECK_INIT;
    for (uint32_t ext = W(v, r, -24); ext && !loop_step(&lc, ext);) {
        uint8_t *b = malloc(v->bsize);
        if (!b || load(v, ext, b)) {
            free(b);
            break;
        }
        val_use(v, ext);
        ext = W(v, b, -1);
        free(b);
    }
    v->val_incomplete = false;
    v->val_ncuts = 0;
    val_dir(v, v->root, 0);
    if (v->val_incomplete) {
        /* read-only, as a read-only mount of an unvalidated volume; the
           cuts are not written either */
        free(v->val_cuts);
        v->val_cuts = NULL;
        v->val_ncuts = v->val_cap = 0;
        return FFS_ERR_DISK_NOT_VALIDATED;
    }
    val_apply_cuts(v);
    free(v->val_cuts);
    v->val_cuts = NULL;
    v->val_ncuts = v->val_cap = 0;
    if (v->dircache) {
        v->dirty_all = true; /* every directory cache rebuilt from its chains */
    }
    v->bm_free = 0;
    for (uint32_t k = 0; k < v->bm_bits; k++) {
        if (v->bm[k / 32] & (1u << (k % 32))) {
            v->bm_free++;
        }
    }
    memset(v->bm_dirty, 1, v->bm_nblocks);
    e = flush_meta(v, NULL);
    if (!e) {
        e = ffs_mark_clean(v);
    }
    return e;
}
