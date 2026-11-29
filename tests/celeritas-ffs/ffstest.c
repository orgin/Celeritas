/*
 * ffstest: exercises the Celeritas host FFS engine on a disk image file.
 *
 *   ffstest IMAGE[:N] info
 *   ffstest IMAGE[:N] ls PATH
 *   ffstest IMAGE[:N] tree [PATH]     every entry: type size prot date crc32 path
 *   ffstest IMAGE[:N] cat FILE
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

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: ffstest IMAGE[:N] info|ls PATH|tree [PATH]|cat FILE\n");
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
    fd = open(img, O_RDONLY);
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
    vol = ffs_mount(io, NULL, off, blocks, bsize, res, true, &e);
    if (!vol) {
        fprintf(stderr, "mount failed: error %d\n", e);
        return 1;
    }
    const char *cmd = argv[2];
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
    ffs_unmount(vol);
    return n_err ? 1 : 0;
}
