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

#define T_SHORT 2
#define T_DATA 8
#define T_LIST 16
#define T_COMMENT 64

#define CACHE_SLOTS 4096 /* direct-mapped block cache */
#define MIN_U64(a, b) ((a) < (b) ? (a) : (b))

typedef struct CacheSlot {
    uint32_t key;
    bool valid;
    uint8_t *data;
} CacheSlot;

struct FFSVol {
    FFSBlockIO io;
    void *opaque;
    uint64_t part_offset;
    uint32_t num_blocks, bsize, longs, reserved, root;
    uint32_t dostype;
    bool ffs, intl, longname, read_only;
    uint32_t hash_size;
    CacheSlot cache[CACHE_SLOTS];
    uint8_t *tmp; /* one block of scratch */

    /* allocation bitmap (writable volumes): bit set = free; bit n is
       block reserved + n */
    uint32_t *bm;
    uint32_t bm_bits, bm_per;     /* map words per bitmap block */
    uint32_t bm_nblocks, *bm_keys;
    uint8_t *bm_dirty;
    uint32_t bm_free, bm_hint;
};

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

static int raw_read(FFSVol *v, uint32_t key, void *buf)
{
    if (key >= v->num_blocks) {
        return FFS_ERR_OBJECT_NOT_FOUND;
    }
    return v->io(v->opaque, v->part_offset + (uint64_t)key * v->bsize, buf, v->bsize, false)
               ? FFS_ERR_NOT_A_DOS_DISK : FFS_OK;
}

/* a cached block; valid until the next get_block call that maps the same
   slot, so callers copy what they need before reading another block */
static const uint8_t *get_block(FFSVol *v, uint32_t key, int *err)
{
    CacheSlot *s = &v->cache[key % CACHE_SLOTS];
    if (s->valid && s->key == key) {
        return s->data;
    }
    *err = raw_read(v, key, s->data);
    if (*err) {
        s->valid = false;
        return NULL;
    }
    s->key = key;
    s->valid = true;
    return s->data;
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
    if (W(v, b, 0) != T_SHORT || !checksum_ok(v, b, 5) ||
        (key != v->root && W(v, b, 1) != key)) {
        *err = FFS_ERR_NOT_A_DOS_DISK;
        return NULL;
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

static int load_bitmap(FFSVol *v);

FFSVol *ffs_mount(FFSBlockIO io, void *opaque, uint64_t part_offset,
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
    v->opaque = opaque;
    v->part_offset = part_offset;
    v->num_blocks = num_blocks;
    v->bsize = block_size;
    v->longs = block_size / 4;
    v->reserved = reserved;
    v->read_only = read_only;
    v->hash_size = v->longs - 56;
    v->tmp = malloc(block_size);
    for (int i = 0; i < CACHE_SLOTS; i++) {
        v->cache[i].data = malloc(block_size);
        if (!v->cache[i].data) {
            ffs_unmount(v);
            *err = FFS_ERR_NO_FREE_STORE;
            return NULL;
        }
    }
    /* the boot block holds the dostype */
    int e = raw_read(v, 0, v->tmp);
    if (e) {
        ffs_unmount(v);
        *err = e;
        return NULL;
    }
    v->dostype = be32(v->tmp);
    if ((v->dostype & 0xffffff00) != 0x444f5300 || !(v->dostype & 1) || (v->dostype & 0xff) > 7) {
        /* only the FFS variants (odd): DOS\1, \3, \5, \7 */
        ffs_unmount(v);
        *err = FFS_ERR_NOT_A_DOS_DISK;
        return NULL;
    }
    uint32_t variant = v->dostype & 0xff;
    v->ffs = true;
    v->intl = variant >= 2;
    v->longname = variant >= 6;
    if (variant == 5) {
        /* directory caches (DOS\5) are not supported yet */
        ffs_unmount(v);
        *err = FFS_ERR_NOT_A_DOS_DISK;
        return NULL;
    }
    /* root in the middle of the partition (as FFS places it) */
    v->root = (num_blocks - 1 + reserved) / 2;
    const uint8_t *r = get_header(v, v->root, &e);
    if (!r || W(v, r, -1) != FFS_ST_ROOT) {
        ffs_unmount(v);
        *err = r ? FFS_ERR_NOT_A_DOS_DISK : e;
        return NULL;
    }
    if (!read_only && load_bitmap(v) != FFS_OK) {
        /* no valid bitmap (the disk needs validating): read-only */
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
    free(v->bm);
    free(v->bm_keys);
    free(v->bm_dirty);
    for (int i = 0; i < CACHE_SLOTS; i++) {
        free(v->cache[i].data);
    }
    free(v->tmp);
    free(v);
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
    *blocks_used = v->longname ? W(v, r, -11) + v->reserved : 0;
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
    for (int guard = 0; k && guard < 1000000; guard++) {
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

int ffs_locate(FFSVol *v, uint32_t dir, const char *path, uint32_t *key)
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
            if (len > (v->longname ? 107u : 30u)) {
                return FFS_ERR_INVALID_COMPONENT_NAME;
            }
            uint32_t k = 0;
            e = dir_find(v, cur, (const uint8_t *)path, len, &k);
            if (e) {
                return e == FFS_ERR_OBJECT_WRONG_TYPE ? FFS_ERR_OBJECT_NOT_FOUND : e;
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
            e = resolve_link(v, k, &cur);
            if (e) {
                return e;
            }
            if (t == FFS_ST_SOFTLINK) {
                cur = k;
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

int ffs_dir_next(FFSVol *v, uint32_t dir, uint64_t *cursor, FFSInfo *info)
{
    /* cursor: hash slot (high 32 bits) and the key last returned (low 32) */
    int e;
    if (dir == 0) {
        dir = v->root;
    }
    uint32_t slot = *cursor >> 32;
    uint32_t last = (uint32_t)*cursor;
    const uint8_t *d = get_header(v, dir, &e);
    if (!d) {
        return e;
    }
    int32_t t = (int32_t)W(v, d, -1);
    if (t != FFS_ST_ROOT && t != FFS_ST_USERDIR) {
        return FFS_ERR_OBJECT_WRONG_TYPE;
    }
    uint32_t next = 0;
    if (last) {
        const uint8_t *b = get_header(v, last, &e);
        if (!b) {
            return e;
        }
        next = W(v, b, -4);
        if (!next) {
            slot++;
        }
    }
    while (!next && slot < v->hash_size) {
        d = get_header(v, dir, &e);
        if (!d) {
            return e;
        }
        next = W(v, d, 6 + slot);
        if (!next) {
            slot++;
        }
    }
    if (!next) {
        return FFS_ERR_NO_MORE_ENTRIES;
    }
    *cursor = ((uint64_t)slot << 32) | next;
    return ffs_examine(v, next, info);
}

/* ---- file data ---- */

/* count blocks from key on, read in one go */
static int raw_read_run(FFSVol *v, uint32_t key, uint32_t count, void *buf)
{
    if (key >= v->num_blocks || count > v->num_blocks - key) {
        return FFS_ERR_OBJECT_NOT_FOUND;
    }
    return v->io(v->opaque, v->part_offset + (uint64_t)key * v->bsize, buf, count * v->bsize, false)
               ? FFS_ERR_NOT_A_DOS_DISK : FFS_OK;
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
    uint32_t li = (uint32_t)(pos / v->bsize); /* index in the current list block */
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
        uint32_t off = (uint32_t)(pos % v->bsize), n;
        if (off == 0 && len >= v->bsize) {
            /* whole blocks: as many consecutive ones as this list block has */
            uint32_t run = 1;
            while (li + run < per && (run + 1) * v->bsize <= len && W(v, list, -51 - (int)(li + run)) == dk + run) {
                run++;
            }
            e = raw_read_run(v, dk, run, out);
            n = run * v->bsize;
            li += run;
        } else {
            n = v->bsize - off < len ? v->bsize - off : len;
            const uint8_t *d = get_block(v, dk, &e);
            if (d) {
                memcpy(out, d + off, n);
            }
            if (off + n == v->bsize) {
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

/* writes buf as block key; chk_word: where the checksum goes (sum of all
   words = 0), CHK_NONE for data blocks */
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
    if (key >= v->num_blocks ||
        v->io(v->opaque, v->part_offset + (uint64_t)key * v->bsize, buf, v->bsize, true)) {
        return FFS_ERR_DISK_WRITE_PROTECTED;
    }
    CacheSlot *s = &v->cache[key % CACHE_SLOTS];
    memcpy(s->data, buf, v->bsize);
    s->key = key;
    s->valid = true;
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
    if (e || W(v, r, -50) != 0xffffffff) {
        free(r);
        free(b);
        return e ? e : FFS_ERR_DISK_NOT_VALIDATED;
    }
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
        /* skip whole words that are full */
        if ((k % 32) == 0 && v->bm[k / 32] == 0 && i + 32 <= v->bm_bits) {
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

/* ---- entry headers ---- */

static int check_name(FFSVol *v, const char *name, uint32_t *len)
{
    uint32_t n = (uint32_t)strlen(name);
    if (n == 0 || n > (v->longname ? 107u : 30u)) {
        return FFS_ERR_INVALID_COMPONENT_NAME;
    }
    for (uint32_t i = 0; i < n; i++) {
        if (name[i] == ':' || name[i] == '/') {
            return FFS_ERR_INVALID_COMPONENT_NAME;
        }
    }
    *len = n;
    return FFS_OK;
}

/* name, comment (and the extra comment block for long names) of header b;
   *comment_block: the old one (freed if unused) and the new one */
static int put_name_comment(FFSVol *v, uint8_t *b, uint32_t key, const char *name, const char *comment)
{
    int e;
    uint32_t nlen = (uint32_t)strlen(name), clen = (uint32_t)strlen(comment);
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
    uint32_t slot = 6 + name_hash(v, (const uint8_t *)name, (uint32_t)strlen(name));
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
    for (int guard = 0; k && guard < 1000000; guard++) {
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
    uint32_t cap = 0;
    uint32_t k = key;
    for (int guard = 0; !e && guard < 10000000; guard++) {
        uint32_t cnt = W(v, b, 2);
        if (cnt > per) {
            e = FFS_ERR_NOT_A_DOS_DISK;
            break;
        }
        if (l->n + cnt > cap) {
            cap = (l->n + cnt) * 2 + 64;
            uint32_t *nd = realloc(l->data, cap * 4);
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
        uint32_t *ne = realloc(l->ext, (l->next + 1) * 4);
        if (!ne) {
            e = FFS_ERR_NO_FREE_STORE;
            break;
        }
        l->ext = ne;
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
 * Writes the block list l into the header (size, first data, date) and
 * as many extension blocks as needed, allocating or freeing extension
 * blocks. Data blocks are allocated/freed by the caller.
 */
static int bl_write(FFSVol *v, uint32_t key, BlockList *l, uint64_t size, const FFSDate *now)
{
    int e;
    uint32_t per = v->longs - 56;
    uint32_t need_ext = l->n > per ? (l->n - per + per - 1) / per : 0;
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
    /* extension blocks, last to first */
    for (int x = (int)need_ext - 1; x >= 0; x--) {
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
    BlockList l;
    e = bl_read(v, key, &l);
    if (e) {
        return e;
    }
    uint64_t end = pos + len;
    uint32_t need = (uint32_t)((end + v->bsize - 1) / v->bsize);
    /* new data blocks, following the last one */
    if (need > l.n) {
        uint32_t *nd = realloc(l.data, need * 4);
        if (!nd) {
            bl_free(&l);
            return FFS_ERR_NO_FREE_STORE;
        }
        l.data = nd;
        while (l.n < need) {
            uint32_t goal = l.n ? l.data[l.n - 1] + 1 : key + 1;
            e = alloc_block(v, goal, &l.data[l.n]);
            if (e) {
                break;
            }
            l.n++;
        }
    }
    uint32_t avail = l.n * v->bsize > pos ? (uint32_t)MIN_U64((uint64_t)l.n * v->bsize - pos, len) : 0;
    uint8_t *b = malloc(v->bsize);
    const uint8_t *in = buf;
    uint64_t p = pos;
    while (!e && *done < avail) {
        uint32_t idx = (uint32_t)(p / v->bsize), off = (uint32_t)(p % v->bsize);
        uint32_t n = v->bsize - off < avail - *done ? v->bsize - off : avail - *done;
        if (off == 0 && n == v->bsize) {
            memcpy(b, in, v->bsize);
        } else {
            /* partial block: keep what is there (beyond the old end: zeros) */
            if ((uint64_t)idx * v->bsize < size) {
                e = load(v, l.data[idx], b);
            } else {
                memset(b, 0, v->bsize);
            }
            if (!e) {
                memcpy(b + off, in, n);
            }
        }
        if (!e) {
            e = store(v, l.data[idx], b, CHK_NONE);
        }
        if (!e) {
            in += n;
            p += n;
            *done += n;
        }
    }
    free(b);
    uint64_t new_size = pos + *done > size ? pos + *done : size;
    /* blocks allocated beyond what was written (disk full part way) */
    uint32_t used = (uint32_t)((new_size + v->bsize - 1) / v->bsize);
    while (l.n > used) {
        free_block(v, l.data[--l.n]);
    }
    int e2 = bl_write(v, key, &l, new_size, now);
    bl_free(&l);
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
    BlockList l;
    e = bl_read(v, key, &l);
    if (e) {
        return e;
    }
    uint32_t need = (uint32_t)((size + v->bsize - 1) / v->bsize);
    while (l.n > need) {
        free_block(v, l.data[--l.n]);
    }
    e = bl_write(v, key, &l, size, now);
    bl_free(&l);
    int e2 = flush_meta(v, now);
    return e ? e : e2;
}

/* ---- delete, rename ---- */

int ffs_delete(FFSVol *v, uint32_t dir, const char *name, const FFSDate *now)
{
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
    if (W(v, b, -10) && (t == FFS_ST_FILE || t == FFS_ST_USERDIR)) {
        /* the object has hard links pointing at it */
        e = FFS_ERR_OBJECT_LINKED;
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
    if (t == FFS_ST_LINKFILE || t == FFS_ST_LINKDIR) {
        /* take this link out of the target's link chain */
        uint32_t real = W(v, b, -11), next = W(v, b, -10);
        uint8_t *r = malloc(v->bsize);
        if (!r) {
            e = FFS_ERR_NO_FREE_STORE;
            goto out;
        }
        uint32_t k = real;
        for (int guard = 0; k && guard < 100000; guard++) {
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

static int header_update(FFSVol *v, uint32_t key, int word, uint32_t val)
{
    if (v->read_only) {
        return FFS_ERR_DISK_WRITE_PROTECTED;
    }
    if (!key || key == v->root) {
        return FFS_ERR_OBJECT_WRONG_TYPE;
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
    FFSInfo fi;
    int e = ffs_examine(v, key, &fi);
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
