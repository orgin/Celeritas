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
    *err = FFS_OK;
    return v;
}

void ffs_unmount(FFSVol *v)
{
    if (!v) {
        return;
    }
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
    uint32_t cur = dir ? dir : v->root;
    const char *p = strchr(path, ':');
    if (p) {
        cur = v->root;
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

/* the key of data block number idx of file header key */
static int data_block(FFSVol *v, uint32_t key, uint32_t idx, uint32_t *out)
{
    int e;
    uint32_t per = v->longs - 56;
    uint32_t k = key;
    const uint8_t *b = get_header(v, k, &e);
    if (!b) {
        return e;
    }
    while (idx >= per) {
        k = W(v, b, -2);
        idx -= per;
        if (!k) {
            return FFS_ERR_SEEK_ERROR;
        }
        b = get_block(v, k, &e);
        if (!b) {
            return e;
        }
        if (W(v, b, 0) != T_LIST || W(v, b, 1) != k) {
            return FFS_ERR_NOT_A_DOS_DISK;
        }
    }
    *out = W(v, b, -51 - (int)idx);
    return *out ? FFS_OK : FFS_ERR_SEEK_ERROR;
}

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
    uint8_t *out = buf;
    while (len > 0) {
        uint32_t idx = (uint32_t)(pos / v->bsize), off = (uint32_t)(pos % v->bsize);
        uint32_t n = v->bsize - off < len ? v->bsize - off : len;
        uint32_t dk = 0;
        e = data_block(v, key, idx, &dk);
        if (e) {
            return e;
        }
        /* whole blocks go straight to the caller; partial ones via the cache */
        if (off == 0 && n == v->bsize) {
            e = raw_read(v, dk, out);
        } else {
            const uint8_t *d = get_block(v, dk, &e);
            if (d) {
                memcpy(out, d + off, n);
            }
        }
        if (e) {
            return e;
        }
        out += n;
        pos += n;
        len -= n;
        *done += n;
    }
    return FFS_OK;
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
