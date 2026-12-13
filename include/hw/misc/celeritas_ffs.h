/*
 * Celeritas host FFS engine: the AmigaDOS Fast File System (DOS\1, \3, \7
 * and their OFS-free variants) on a partition of a disk image, done on the
 * host. Plain C without QEMU types, so it can also be tested on its own
 * (tools/ffstest.c). Blocks are read and written through a callback.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CELERITAS_FFS_H
#define CELERITAS_FFS_H

#include <stdbool.h>
#include <stdint.h>

/* AmigaDOS error codes (dos/dos.h) */
enum {
    FFS_OK = 0,
    FFS_ERR_NO_FREE_STORE = 103,
    FFS_ERR_OBJECT_IN_USE = 202,
    FFS_ERR_OBJECT_EXISTS = 203,
    FFS_ERR_DIR_NOT_FOUND = 204,
    FFS_ERR_OBJECT_NOT_FOUND = 205,
    FFS_ERR_BAD_STREAM_NAME = 206,
    FFS_ERR_OBJECT_TOO_LARGE = 207,
    FFS_ERR_COMMENT_TOO_BIG = 220,
    FFS_ERR_ACTION_NOT_KNOWN = 209,
    FFS_ERR_INVALID_COMPONENT_NAME = 210,
    FFS_ERR_INVALID_LOCK = 211,
    FFS_ERR_OBJECT_WRONG_TYPE = 212,
    FFS_ERR_DISK_NOT_VALIDATED = 213,
    FFS_ERR_DISK_WRITE_PROTECTED = 214,
    FFS_ERR_RENAME_ACROSS_DEVICES = 215,
    FFS_ERR_DIRECTORY_NOT_EMPTY = 216,
    FFS_ERR_SEEK_ERROR = 219,
    FFS_ERR_DISK_FULL = 221,
    FFS_ERR_DELETE_PROTECTED = 222,
    FFS_ERR_WRITE_PROTECTED = 223,
    FFS_ERR_READ_PROTECTED = 224,
    FFS_ERR_NOT_A_DOS_DISK = 225,
    FFS_ERR_NO_DISK = 226,
    FFS_ERR_NO_MORE_ENTRIES = 232,
    FFS_ERR_IS_SOFT_LINK = 233,
    FFS_ERR_OBJECT_LINKED = 234,
    FFS_ERR_NOT_IMPLEMENTED = 236,
};

/* entry types (fib_DirEntryType / secondary type) */
enum {
    FFS_ST_ROOT = 1,
    FFS_ST_USERDIR = 2,
    FFS_ST_SOFTLINK = 3,
    FFS_ST_LINKDIR = 4,
    FFS_ST_FILE = -3,
    FFS_ST_LINKFILE = -4,
};

/* protection bits that deny (set = not allowed) */
#define FFS_PROT_DELETE  (1u << 0)
#define FFS_PROT_EXECUTE (1u << 1)
#define FFS_PROT_WRITE   (1u << 2)
#define FFS_PROT_READ    (1u << 3)

/* the longest comment, for every format: FFS (53.2) refuses longer ones and
   cannot read them, even where a DOS\6/\7 comment block would hold more */
#define FFS_MAX_COMMENT 79

typedef struct FFSDate {
    uint32_t days, mins, ticks;
} FFSDate;

/* everything an Examine reports about an entry */
typedef struct FFSInfo {
    uint32_t key;           /* header block (for links: the link's own header) */
    int32_t type;           /* FFS_ST_* (links resolved: see real_key) */
    uint32_t real_key;      /* the object a hard link points to (else key) */
    uint32_t protect;
    uint64_t size;
    uint32_t blocks;        /* data blocks */
    FFSDate date;
    uint32_t parent;
    char name[112];         /* up to 107 characters (long names) */
    char comment[256];      /* up to FFS_MAX_COMMENT */
} FFSInfo;

typedef int (*FFSBlockIO)(void *opaque, uint64_t byte_offset, void *buf,
                          uint32_t len, bool write);

typedef struct FFSVol FFSVol;

/* makes the disk's written data stable (a write cache flush); 0 or -1 */
typedef int (*FFSFlush)(void *opaque);

/*
 * Mounts the partition [part_offset, part_offset + num_blocks * block_size)
 * of the disk. reserved: blocks before the bitmap range (DosEnvec
 * de_Reserved, normally 2). flush (may be NULL): makes written data
 * stable; validation at mount uses it before it marks the volume valid.
 * On error returns NULL and sets *err.
 */
FFSVol *ffs_mount(FFSBlockIO io, FFSFlush flush, void *opaque, uint64_t part_offset,
                  uint32_t num_blocks, uint32_t block_size, uint32_t reserved,
                  bool read_only, int *err);
void ffs_unmount(FFSVol *v);
/* frees the volume without writing anything (queued writes are lost) */
void ffs_discard(FFSVol *v);
/* a write-through cache of file data of up to 'bytes' (0: none) */
void ffs_set_data_cache(FFSVol *v, uint64_t bytes);
/* the metadata block cache: about 'bytes' (default 4096 blocks) */
void ffs_set_meta_cache(FFSVol *v, uint64_t bytes);

uint32_t ffs_dostype(FFSVol *v);
uint32_t ffs_root_key(FFSVol *v);
int ffs_volume_info(FFSVol *v, char *name, uint32_t name_size, FFSDate *created,
                    uint32_t *blocks_total, uint32_t *blocks_used,
                    uint32_t *block_size);

/*
 * Looks up an Amiga path relative to directory dir (0 = root): "a/b",
 * "/" for the parent. A "name:" prefix (device, volume or assign, which
 * DOS has already turned into 'dir') is skipped. On success
 * *key is the header of the object (a hard link resolves to its target).
 * A soft link inside the path gives FFS_ERR_IS_SOFT_LINK.
 */
int ffs_locate(FFSVol *v, uint32_t dir, const char *path, uint32_t *key);
int ffs_locate_entry(FFSVol *v, uint32_t dir, const char *path, uint32_t *key);
int ffs_examine(FFSVol *v, uint32_t key, FFSInfo *info);
int ffs_parent(FFSVol *v, uint32_t key, uint32_t *parent);

/*
 * Directory listing: *cursor starts at 0; each call returns the next entry
 * and advances it; FFS_ERR_NO_MORE_ENTRIES at the end.
 */
int ffs_dir_next(FFSVol *v, uint32_t dir, uint64_t *cursor, FFSInfo *info);

/* reads up to len bytes of file key at pos; *done = bytes read */
int ffs_read(FFSVol *v, uint32_t key, uint64_t pos, void *buf, uint32_t len,
             uint32_t *done);
int ffs_read_softlink(FFSVol *v, uint32_t key, char *buf, uint32_t size);

/*
 * Writing (only on a volume mounted read-write with a valid bitmap). Every
 * call, once committed (ffs_commit), leaves the partition consistent.
 * 'now' is the guest's current date, used for modification dates.
 */
bool ffs_writable(FFSVol *v);
/*
 * Writes go to the disk when ffs_commit() is called (the engine's own
 * reads see them at once): the caller commits after each operation, or
 * group of operations. Each block is written once, runs of consecutive
 * blocks in one write. Returns a disk error from writing, if any.
 */
int ffs_commit(FFSVol *v);
/* the queued writes handed to aw(), which must call ffs_write_done() for
   each write when it has finished; *busy: an earlier commit is still in
   flight, nothing was started.
   A write that fails (here or in ffs_commit) keeps its blocks queued: the
   next commit writes them again and reports the error again while they
   fail, and the volume is not marked clean until they are on the disk */
struct iovec;
/* one run of consecutive blocks at byte_offset, in n pieces (one block
   each; valid until ffs_write_done() for the last run) */
typedef void (*FFSAsyncWrite)(void *opaque, FFSVol *v, uint64_t byte_offset, const struct iovec *iov, uint32_t n);
int ffs_commit_async(FFSVol *v, FFSAsyncWrite aw, bool *busy);
/* the run aw() was given at byte_offset, of len bytes */
void ffs_write_done(FFSVol *v, bool ok, uint64_t byte_offset, uint64_t len);
/* forgets a write error not yet reported (the VM stopped for it, as the
   drive's werror says: the blocks are written again after it goes on) */
void ffs_clear_error(FFSVol *v);
bool ffs_commit_in_flight(FFSVol *v);
/* bytes queued for the next commit */
uint64_t ffs_pending_bytes(FFSVol *v);
/*
 * Crash safety as in FFS: the root's "bitmap valid" flag is cleared on the
 * disk before the first write after a clean state, and set again by
 * ffs_mark_clean() (everything written and flushed first), which the
 * device calls when the volume is idle and before unmounting. A volume
 * found with the flag clear is validated (bitmap rebuilt) at mount.
 */
int ffs_mark_clean(FFSVol *v);
bool ffs_is_clean(FFSVol *v);
/* for tests: compares the directory caches (DOS\4, \5) below dir with
   the directories' contents; prints differences, returns their number */
int ffs_check_dircache(FFSVol *v, uint32_t dir, int depth);
int ffs_create(FFSVol *v, uint32_t dir, const char *name, int32_t type, const FFSDate *now,
               uint32_t *key);
int ffs_write(FFSVol *v, uint32_t key, uint64_t pos, const void *buf, uint32_t len,
              const FFSDate *now, uint32_t *done);
int ffs_set_size(FFSVol *v, uint32_t key, uint64_t size, const FFSDate *now);
int ffs_delete(FFSVol *v, uint32_t dir, const char *name, const FFSDate *now);
int ffs_rename(FFSVol *v, uint32_t dir1, const char *name1, uint32_t dir2, const char *name2,
               const FFSDate *now);
int ffs_set_protect(FFSVol *v, uint32_t key, uint32_t protect);
int ffs_set_comment(FFSVol *v, uint32_t key, const char *comment);
int ffs_set_date(FFSVol *v, uint32_t key, const FFSDate *date);
/* hard link to target (a key) or, with soft_path, a soft link */
int ffs_make_link(FFSVol *v, uint32_t dir, const char *name, uint32_t target,
                  const char *soft_path, const FFSDate *now, uint32_t *key);
int ffs_relabel(FFSVol *v, const char *name, const FFSDate *now);

/*
 * Writes a new, empty file system of type dostype (DOS\0 .. DOS\7) named
 * name on the partition (not mounted meanwhile; mount it afterwards).
 */
int ffs_format(FFSBlockIO io, void *opaque, uint64_t part_offset, uint32_t num_blocks, uint32_t block_size,
               uint32_t reserved, uint32_t dostype, const char *name, const FFSDate *now);

/* "a/b/c" relative to dir: *parent = key of "a/b", *leaf points to "c"
   (inside path); a path ending in '/' or naming the root has no leaf */
int ffs_split_path(FFSVol *v, uint32_t dir, const char *path, uint32_t *parent,
                   const char **leaf);

#endif
