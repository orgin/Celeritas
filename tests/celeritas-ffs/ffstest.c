/*
 * ffstest: exercises the Celeritas host FFS engine on a disk image file.
 *
 *   ffstest IMAGE[:N] info
 *   ffstest IMAGE[:N] ls PATH
 *   ffstest IMAGE[:N] tree [PATH]     every entry: type size prot date crc32 path
 *   ffstest IMAGE[:N] cat FILE
 *   writing (each one call of the engine):
 *   ffstest IMAGE mkdir PATH | put HOSTFILE PATH | putat HOSTFILE PATH POS
 *           | trunc PATH SIZE | rm PATH | mv PATH NEWPATH | comment PATH TEXT
 *           | prot PATH HEXBITS | date PATH DAYS MINS TICKS
 *           | link PATH TARGETPATH | slink PATH TEXT | relabel NAME
 *
 * IMAGE is a raw disk with a Rigid Disk Block (partition N, default 0) or
 * a bare FFS partition (no RDB; IMAGE@BS gives its block size, default
 * 512; 2 blocks reserved).
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include "hw/misc/celeritas_ffs.h"

static int fd;
static uint32_t bare_bs = 512;

static int io(void *opaque, uint64_t off, void *buf, uint32_t len, bool write)
{
    ssize_t n = write ? pwrite(fd, buf, len, off) : pread(fd, buf, len, off);
    return n == (ssize_t)len ? 0 : -1;
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* partition n of the RDB: byte offset, blocks, block size, reserved */
static int find_part(int n, uint64_t *off, uint32_t *blocks, uint32_t *bsize, uint32_t *res)
{
    uint8_t b[512];
    for (int i = 0; i < 16; i++) {
        if (pread(fd, b, 512, i * 512) != 512) {
            return -1;
        }
        if (be32(b) != 0x5244534b) { /* RDSK */
            continue;
        }
        uint32_t part = be32(b + 28);
        while (part != 0xffffffff) {
            if (pread(fd, b, 512, (uint64_t)part * 512) != 512 || be32(b) != 0x50415254) {
                return -1;
            }
            if (n-- == 0) {
                const uint8_t *de = b + 128; /* DosEnvec */
                uint32_t sec_bytes = be32(de + 4) * 4;
                uint32_t surf = be32(de + 12), spb = be32(de + 16), bpt = be32(de + 20);
                uint32_t reserved = be32(de + 24), low = be32(de + 36), high = be32(de + 40);
                uint32_t sectors_per_block = spb ? spb : 1;
                uint64_t start = (uint64_t)low * surf * bpt * sec_bytes;
                uint64_t total = (uint64_t)(high - low + 1) * surf * bpt * sec_bytes;
                *bsize = sec_bytes * sectors_per_block;
                *off = start;
                *blocks = (uint32_t)(total / *bsize);
                *res = reserved;
                return 0;
            }
            part = be32(b + 16);
        }
        return -1;
    }
    struct stat st;
    fstat(fd, &st);
    *off = 0;
    *bsize = bare_bs;
    *blocks = (uint32_t)(st.st_size / bare_bs);
    *res = 2;
    return 0;
}

static uint32_t crc_table[256];
static uint32_t crc32(uint32_t c, const uint8_t *p, size_t n)
{
    if (!crc_table[1]) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t r = i;
            for (int k = 0; k < 8; k++) {
                r = r & 1 ? 0xedb88320 ^ (r >> 1) : r >> 1;
            }
            crc_table[i] = r;
        }
    }
    c = ~c;
    while (n--) {
        c = crc_table[(c ^ *p++) & 0xff] ^ (c >> 8);
    }
    return ~c;
}

static FFSVol *vol;
static long n_files, n_dirs, n_err;

static int file_crc(uint32_t key, uint64_t size, uint32_t *crc)
{
    static uint8_t buf[1 << 20];
    uint64_t pos = 0;
    *crc = 0;
    while (pos < size) {
        uint32_t done;
        int e = ffs_read(vol, key, pos, buf, sizeof buf, &done);
        if (e) {
            return e;
        }
        if (!done) {
            return -1;
        }
        *crc = crc32(*crc, buf, done);
        pos += done;
    }
    return 0;
}

static void tree(uint32_t dir, const char *prefix, int depth)
{
    uint64_t cur = 0;
    FFSInfo fi;
    int e;
    if (depth > 64) {
        return;
    }
    while ((e = ffs_dir_next(vol, dir, &cur, &fi)) == FFS_OK) {
        char path[4096];
        snprintf(path, sizeof path, "%s%s%s", prefix, *prefix ? "/" : "", fi.name);
        if (fi.type == FFS_ST_FILE) {
            uint32_t crc = 0;
            int r = file_crc(fi.real_key, fi.size, &crc);
            if (r) {
                n_err++;
            }
            printf("F %10llu %08x %08x %s%s\n", (unsigned long long)fi.size, fi.protect, crc, path,
                   r ? " READ-ERROR" : "");
            n_files++;
        } else if (fi.type == FFS_ST_USERDIR) {
            printf("D %10s %08x %8s %s\n", "", fi.protect, "", path);
            n_dirs++;
            if (fi.real_key == fi.key) {
                tree(fi.key, path, depth + 1);
            }
        } else {
            char t[1024] = "";
            ffs_read_softlink(vol, fi.key, t, sizeof t);
            printf("L %10s %08x %8s %s -> %s\n", "", fi.protect, "", path, t);
        }
    }
    if (e != FFS_ERR_NO_MORE_ENTRIES) {
        printf("ERROR %d listing %s\n", e, prefix);
        n_err++;
    }
}

/* "dir/name" -> key of dir, name */
static int split(const char *path, uint32_t *dir, const char **name)
{
    static char buf[4096];
    snprintf(buf, sizeof buf, "%s", path);
    char *slash = strrchr(buf, '/');
    *dir = 0;
    if (!slash) {
        *name = path;
        return 0;
    }
    *slash = 0;
    *name = path + (slash - buf) + 1;
    return ffs_locate(vol, 0, buf, dir);
}

static uint8_t *slurp(const char *f, size_t *n)
{
    FILE *fp = fopen(f, "rb");
    if (!fp) {
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    *n = ftell(fp);
    rewind(fp);
    uint8_t *b = malloc(*n ? *n : 1);
    if (fread(b, 1, *n, fp) != *n) {
        *n = 0;
    }
    fclose(fp);
    return b;
}

static int do_write(int argc, char **argv)
{
    static const FFSDate now = { 17865, 600, 0 };
    const char *cmd = argv[0], *name;
    uint32_t dir, key;
    int e;
    if (!ffs_writable(vol)) {
        return FFS_ERR_DISK_WRITE_PROTECTED;
    }
    if (!strcmp(cmd, "relabel") && argc > 1) {
        return ffs_relabel(vol, argv[1], &now);
    }
    if (argc < 2) {
        return FFS_ERR_ACTION_NOT_KNOWN;
    }
    if (!strcmp(cmd, "mkdir")) {
        return (e = split(argv[1], &dir, &name)) ? e : ffs_create(vol, dir, name, FFS_ST_USERDIR, &now, &key);
    }
    if (!strcmp(cmd, "put") || !strcmp(cmd, "putat")) {
        size_t n;
        uint8_t *data = slurp(argv[1], &n);
        if (!data || argc < 3) {
            return FFS_ERR_OBJECT_NOT_FOUND;
        }
        uint64_t pos = 0;
        if (!strcmp(cmd, "putat")) {
            if (argc < 4 || (e = ffs_locate(vol, 0, argv[2], &key))) {
                return argc < 4 ? FFS_ERR_ACTION_NOT_KNOWN : e;
            }
            pos = strtoull(argv[3], NULL, 0);
        } else {
            if ((e = split(argv[2], &dir, &name))) {
                return e;
            }
            e = ffs_create(vol, dir, name, FFS_ST_FILE, &now, &key);
            if (e == FFS_ERR_OBJECT_EXISTS) {
                /* replace: truncate the existing file */
                if ((e = ffs_locate(vol, 0, argv[2], &key)) || (e = ffs_set_size(vol, key, 0, &now))) {
                    return e;
                }
            } else if (e) {
                return e;
            }
        }
        /* in uneven pieces, to exercise partial blocks */
        size_t at = 0;
        uint32_t piece = 1000;
        while (at < n) {
            uint32_t m = n - at < piece ? (uint32_t)(n - at) : piece, done;
            if ((e = ffs_write(vol, key, pos + at, data + at, m, &now, &done))) {
                return e;
            }
            at += done;
            piece = piece * 7 % 65521 + 300;
        }
        free(data);
        return 0;
    }
    if ((e = ffs_locate(vol, 0, argv[1], &key)) && strcmp(cmd, "link") && strcmp(cmd, "slink")) {
        return e;
    }
    if (!strcmp(cmd, "trunc") && argc > 2) {
        return ffs_set_size(vol, key, strtoull(argv[2], NULL, 0), &now);
    }
    if (!strcmp(cmd, "rm")) {
        return (e = split(argv[1], &dir, &name)) ? e : ffs_delete(vol, dir, name, &now);
    }
    if (!strcmp(cmd, "mv") && argc > 2) {
        uint32_t dir2;
        const char *name2;
        if ((e = split(argv[1], &dir, &name))) {
            return e;
        }
        static char n1[4096];
        snprintf(n1, sizeof n1, "%s", name);
        if ((e = split(argv[2], &dir2, &name2))) {
            return e;
        }
        return ffs_rename(vol, dir, n1, dir2, name2, &now);
    }
    if (!strcmp(cmd, "comment") && argc > 2) {
        return ffs_set_comment(vol, key, argv[2]);
    }
    if (!strcmp(cmd, "prot") && argc > 2) {
        return ffs_set_protect(vol, key, strtoul(argv[2], NULL, 16));
    }
    if (!strcmp(cmd, "date") && argc > 4) {
        FFSDate d = { strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0), strtoul(argv[4], NULL, 0) };
        return ffs_set_date(vol, key, &d);
    }
    if (!strcmp(cmd, "link") && argc > 2) {
        uint32_t target;
        if ((e = ffs_locate(vol, 0, argv[2], &target)) || (e = split(argv[1], &dir, &name))) {
            return e;
        }
        return ffs_make_link(vol, dir, name, target, NULL, &now, &key);
    }
    if (!strcmp(cmd, "slink") && argc > 2) {
        return (e = split(argv[1], &dir, &name)) ? e : ffs_make_link(vol, dir, name, 0, argv[2], &now, &key);
    }
    return FFS_ERR_ACTION_NOT_KNOWN;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: ffstest IMAGE[:N] info|ls PATH|tree [PATH]|cat FILE|dccheck|format NAME DOSTYPE\n");
        return 2;
    }
    char img[4096];
    int part = 0;
    snprintf(img, sizeof img, "%s", argv[1]);
    char *at = strrchr(img, '@');
    if (at) {
        bare_bs = atoi(at + 1);
        *at = 0;
    }
    char *colon = strrchr(img, ':');
    if (colon) {
        part = atoi(colon + 1);
        *colon = 0;
    }
    bool wr = strcmp(argv[2], "info") && strcmp(argv[2], "ls") && strcmp(argv[2], "tree") &&
              strcmp(argv[2], "cat") && strcmp(argv[2], "dccheck");
    fd = open(img, wr ? O_RDWR : O_RDONLY);
    if (fd < 0) {
        perror(img);
        return 1;
    }
    uint64_t off;
    uint32_t blocks, bsize, res;
    if (find_part(part, &off, &blocks, &bsize, &res)) {
        fprintf(stderr, "no partition %d\n", part);
        return 1;
    }
    int e;
    if (!strcmp(argv[2], "format")) {
        /* format NAME DOSTYPE (hex, e.g. 444f5305) */
        if (argc < 5) {
            fprintf(stderr, "format NAME DOSTYPE\n");
            return 2;
        }
        FFSDate now = { 17000, 600, 0 };
        e = ffs_format(io, NULL, off, blocks, bsize, res, (uint32_t)strtoul(argv[4], NULL, 16), argv[3], &now);
        if (e) {
            fprintf(stderr, "format: error %d\n", e);
        }
        return e ? 1 : 0;
    }
    vol = ffs_mount(io, NULL, NULL, off, blocks, bsize, res, !wr, &e);
    if (!vol) {
        fprintf(stderr, "mount failed: error %d\n", e);
        return 1;
    }
    /* a small data cache, so that tests also go through eviction
       (FFSTEST_CACHE_KB: another size, 0 = none) */
    const char *ck = getenv("FFSTEST_CACHE_KB");
    ffs_set_data_cache(vol, (uint64_t)(ck ? atol(ck) : 2048) << 10);
    /* FFSTEST_META_KB: the metadata cache (default: the engine's 4096 blocks) */
    const char *mk = getenv("FFSTEST_META_KB");
    if (mk) {
        ffs_set_meta_cache(vol, (uint64_t)atol(mk) << 10);
    }
    const char *cmd = argv[2];
    if (!strcmp(cmd, "dccheck")) {
        /* directory caches (DOS\4, \5) against the directories */
        int bad = ffs_check_dircache(vol, ffs_root_key(vol), 0);
        ffs_unmount(vol);
        return bad ? 1 : 0;
    }
    if (!strcmp(cmd, "info")) {
        char name[64];
        FFSDate d;
        uint32_t tot, used, bs;
        ffs_volume_info(vol, name, sizeof name, &d, &tot, &used, &bs);
        printf("volume '%s' dostype %08x blocks %u used %u block size %u root %u\n", name,
               ffs_dostype(vol), tot, used, bs, ffs_root_key(vol));
    } else if (!strcmp(cmd, "ls") || !strcmp(cmd, "tree")) {
        uint32_t key = 0;
        const char *path = argc > 3 ? argv[3] : "";
        if (*path && (e = ffs_locate(vol, 0, path, &key))) {
            fprintf(stderr, "%s: error %d\n", path, e);
            return 1;
        }
        if (!strcmp(cmd, "tree")) {
            tree(key, path, 0);
            fprintf(stderr, "%ld files, %ld dirs, %ld errors\n", n_files, n_dirs, n_err);
        } else {
            uint64_t cur = 0;
            FFSInfo fi;
            while (ffs_dir_next(vol, key, &cur, &fi) == FFS_OK) {
                printf("%-40s %s %10llu %08x %u/%u/%u %s\n", fi.name,
                       fi.type == FFS_ST_USERDIR ? "dir " : fi.type == FFS_ST_FILE ? "file" : "link",
                       (unsigned long long)fi.size, fi.protect, fi.date.days, fi.date.mins,
                       fi.date.ticks, fi.comment);
            }
        }
    } else if (!strcmp(cmd, "cat") && argc > 3) {
        uint32_t key;
        FFSInfo fi;
        if ((e = ffs_locate(vol, 0, argv[3], &key)) || (e = ffs_examine(vol, key, &fi))) {
            fprintf(stderr, "%s: error %d\n", argv[3], e);
            return 1;
        }
        static uint8_t buf[1 << 20];
        uint64_t pos = 0;
        while (pos < fi.size) {
            uint32_t done;
            if ((e = ffs_read(vol, fi.real_key, pos, buf, sizeof buf, &done)) || !done) {
                fprintf(stderr, "read error %d\n", e);
                return 1;
            }
            fwrite(buf, 1, done, stdout);
            pos += done;
        }
    }
    else if (wr) {
        e = do_write(argc - 2, argv + 2);
        if (e) {
            fprintf(stderr, "%s: error %d\n", cmd, e);
            ffs_unmount(vol);
            return 1;
        }
    }
    ffs_unmount(vol);
    return n_err ? 1 : 0;
}
