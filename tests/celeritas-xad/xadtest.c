/*
 * xadtest: checks the Celeritas archive decoders (hw/misc/celeritas_xad.c)
 * on the host. It walks LhA (header levels 0-2), Zip (central directory)
 * gzip and Amiga LZX files itself, decodes every entry with a method the host does,
 * and compares size and CRC with the archive's.
 *
 *   xadtest [-t] [-r] FILE...   -t: timings, -r: LZX decoder runs
 *
 * Build: cc -O2 -DCXA_STANDALONE -I include tests/celeritas-xad/xadtest.c
 *        hw/misc/celeritas_xad.c -lz
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include "hw/misc/celeritas_accel.h"
#include "hw/misc/celeritas_xad.h"

static int timings, showruns;
static unsigned ok, bad, skipped;
static double total_s;
static uint64_t total_bytes;

static uint16_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static double secs(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void entry(const char *file, const char *name, const char *what, int rc, uint32_t got, uint32_t want,
                  double t, uint64_t size)
{
    int good = rc == 0 && got == want;
    if (good) {
        ok++;
        total_s += t;
        total_bytes += size;
    } else {
        bad++;
    }
    if (!good || timings) {
        printf("%s %s: %s %s crc %08x/%08x %.3f s\n", good ? "ok  " : "FAIL", file, name, what, got, want, t);
    }
}

static void lha(const char *file, const uint8_t *d, size_t n)
{
    size_t pos = 0;
    while (pos + 22 < n && d[pos] != 0) {
        const uint8_t *h = d + pos;
        unsigned level = h[20];
        uint32_t packed = le32(h + 7), orig = le32(h + 11);
        char method[6];
        memcpy(method, h + 2, 5);
        method[5] = 0;
        size_t data;
        uint16_t crc;
        char name[256] = "";
        if (level == 0 || level == 1) {
            unsigned hsize = h[0], nl = h[21];
            memcpy(name, h + 22, nl < 255 ? nl : 255);
            crc = le16(h + 22 + nl);
            data = pos + 2 + hsize;
            if (level == 1) {
                uint16_t next = le16(h + 2 + hsize - 2);
                while (next) {
                    if (data + next > n) {
                        return;
                    }
                    data += next;
                    packed -= next;
                    next = le16(d + data - 2);
                }
            }
        } else if (level == 2) {
            unsigned total = le16(h);
            crc = le16(h + 21);
            size_t e = pos + 24;
            uint16_t next = le16(d + e);
            e += 2;
            while (next && e + next <= pos + total) {
                if (d[e] == 1) {
                    memcpy(name, d + e + 1, next - 3 < 255 ? next - 3 : 255);
                }
                e += next;
                next = le16(d + e - 2);
            }
            data = pos + total;
        } else {
            printf("skip %s: header level %u\n", file, level);
            return;
        }
        if (data + packed > n) {
            printf("skip %s: %s truncated\n", file, name);
            skipped++;
            return;
        }
        unsigned dicbit = !strcmp(method, "-lh4-") ? 12 : !strcmp(method, "-lh5-") ? 13
                        : !strcmp(method, "-lh6-") ? 15 : !strcmp(method, "-lh7-") ? 16 : 0;
        if (dicbit && orig) {
            uint8_t *out = malloc(orig);
            double t0 = secs();
            int rc = cxa_unlha(d + data, packed, out, orig, dicbit);
            double t1 = secs();
            entry(file, name, method, rc, rc ? 0 : cxa_crc16(0, out, orig), crc, t1 - t0, orig);
            free(out);
        } else {
            skipped++;
        }
        pos = data + packed;
    }
}

static void zip(const char *file, const uint8_t *d, size_t n)
{
    size_t e = n >= 22 ? n - 22 : 0;
    while (e > 0 && le32(d + e) != 0x06054b50) {
        e--;
    }
    if (le32(d + e) != 0x06054b50) {
        printf("skip %s: no end of central directory\n", file);
        return;
    }
    unsigned count = le16(d + e + 10);
    size_t c = le32(d + e + 16);
    for (unsigned i = 0; i < count && c + 46 <= n && le32(d + c) == 0x02014b50; i++) {
        unsigned flags = le16(d + c + 8), method = le16(d + c + 10);
        uint32_t crc = le32(d + c + 16), csize = le32(d + c + 20), usize = le32(d + c + 24);
        unsigned nl = le16(d + c + 28), xl = le16(d + c + 30), cl = le16(d + c + 32);
        size_t lo = le32(d + c + 42);
        char name[256] = "";
        memcpy(name, d + c + 46, nl < 255 ? nl : 255);
        c += 46 + nl + xl + cl;
        if (method != 8 || (flags & 1) || usize == 0 || lo + 30 > n) {
            skipped++;
            continue;
        }
        size_t data = lo + 30 + le16(d + lo + 26) + le16(d + lo + 28);
        if (data + csize > n) {
            skipped++;
            continue;
        }
        uint8_t *out = malloc(usize);
        double t0 = secs();
        size_t used = 0;
        int rc = cxa_inflate(d + data, csize, out, usize, &used) || used != csize ? -1 : 0; /* as the device */
        double t1 = secs();
        entry(file, name, "deflate", rc, rc ? 0 : cxa_crc32(~0u, out, usize) ^ ~0u, crc, t1 - t0, usize);
        free(out);
    }
}

static void lzx(const char *file, const uint8_t *d, size_t n)
{
    struct { char name[256]; uint32_t size, crc; } m[4096];
    unsigned nm = 0;
    size_t pos = 10;
    while (pos + 31 <= n) {
        const uint8_t *h = d + pos;
        uint32_t usize = le32(h + 2), psize = le32(h + 6), crc = le32(h + 22);
        unsigned mode = h[11], cl = h[14], nl = h[30];
        if (nm < 4096) {
            memcpy(m[nm].name, h + 31, nl);
            m[nm].name[nl] = 0;
            m[nm].size = usize;
            m[nm].crc = crc;
            nm++;
        }
        pos += 31 + nl + cl;
        if (!psize) {
            continue; /* merged with the next ones: the data follows the group's last header */
        }
        uint64_t total = 0;
        for (unsigned i = 0; i < nm; i++) {
            total += m[i].size;
        }
        if (pos + psize > n) {
            printf("skip %s: group truncated\n", file);
            skipped += nm;
            return;
        }
        if (mode == 2 && total) {
            uint8_t *out = malloc(total);
            double t0 = secs();
            uint64_t *runs = NULL;
            size_t nruns = 0;
            int rc = cxa_unlzx_runs(d + pos, psize, out, total, &runs, &nruns);
            double t1 = secs();
            if (showruns && !rc) {
                printf("runs %s group of %u:", file, nm);
                for (size_t k = 0; k < nruns && k < 12; k++) {
                    printf(" %llu", (unsigned long long)(runs[k] - (k ? runs[k - 1] : 0)));
                }
                printf("\n");
            }
            free(runs);
            uint64_t off = 0;
            for (unsigned i = 0; i < nm; i++) {
                entry(file, m[i].name, "lzx", rc, rc ? 0 : cxa_crc32(~0u, out + off, m[i].size) ^ ~0u, m[i].crc,
                      i ? 0 : t1 - t0, i ? 0 : total);
                off += m[i].size;
            }
            free(out);
        } else {
            skipped += nm;
        }
        pos += psize;
        nm = 0;
    }
}

static void gz(const char *file, const uint8_t *d, size_t n)
{
    if (n < 18) {
        return;
    }
    unsigned flg = d[3];
    size_t p = 10;
    if (flg & 4) {
        p += 2 + le16(d + p);
    }
    if (flg & 8) {
        p += strlen((const char *)d + p) + 1;
    }
    if (flg & 16) {
        p += strlen((const char *)d + p) + 1;
    }
    if (flg & 2) {
        p += 2;
    }
    uint32_t crc = le32(d + n - 8), isize = le32(d + n - 4);
    uint8_t *out = malloc(isize ? isize : 1);
    size_t used;
    double t0 = secs();
    int rc = cxa_inflate(d + p, n - p - 8, out, isize, &used) || used != n - p - 8 ? -1 : 0; /* as the device */
    double t1 = secs();
    entry(file, "(gzip)", "deflate", rc, rc ? 0 : cxa_crc32(~0u, out, isize) ^ ~0u, crc, t1 - t0, isize);
    free(out);
}

int main(int argc, char **argv)
{
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        timings |= !strcmp(argv[i], "-t");
        showruns |= !strcmp(argv[i], "-r");
    }
    for (; i < argc; i++) {
        FILE *f = fopen(argv[i], "rb");
        if (!f) {
            perror(argv[i]);
            continue;
        }
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint8_t *d = malloc(n + 64);
        memset(d + n, 0, 64);
        if (fread(d, 1, n, f) != (size_t)n) {
            n = 0;
        }
        fclose(f);
        const char *b = strrchr(argv[i], '/') ? strrchr(argv[i], '/') + 1 : argv[i];
        if (n > 7 && d[2] == '-' && d[3] == 'l' && d[6] == '-') {
            lha(b, d, n);
        } else if (n > 4 && le32(d) == 0x04034b50) {
            zip(b, d, n);
        } else if (n > 10 && d[0] == 'L' && d[1] == 'Z' && d[2] == 'X') {
            lzx(b, d, n);
        } else if (n > 3 && d[0] == 0x1f && d[1] == 0x8b) {
            gz(b, d, n);
        } else {
            printf("skip %s: not LhA, Zip or gzip\n", b);
        }
        free(d);
    }
    printf("XADTEST ok=%u failed=%u skipped=%u decoded=%.1f MB in %.3f s\n", ok, bad, skipped, total_bytes / 1e6,
           total_s);
    return bad ? 1 : 0;
}
