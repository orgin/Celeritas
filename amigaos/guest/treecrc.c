/*
 * treecrc: walks a directory tree with ExamineDir() and prints one line per
 * entry: type, size, protection, date, CRC-32 of the data (files), path and
 * comment. Used to compare a partition read through different file systems
 * (the guest's FFS and the Celeritas host one).
 *
 *   treecrc DIR [TO FILE]     with TO the lines go to FILE; the time taken
 *                             goes to the debug output as "APPTEST treecrc"
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include "eclock.h"

static uint32 crc_table[256];
static uint8 buf[256 * 1024];
static long nfiles, ndirs, nerr;
static uint64 nbytes;
static FILE *out;

static uint32 crc32(uint32 c, const uint8 *p, int32 n)
{
    if (!crc_table[1]) {
        for (uint32 i = 0; i < 256; i++) {
            uint32 r = i;
            for (int k = 0; k < 8; k++) {
                r = r & 1 ? 0xedb88320 ^ (r >> 1) : r >> 1;
            }
            crc_table[i] = r;
        }
    }
    c = ~c;
    while (n-- > 0) {
        c = crc_table[(c ^ *p++) & 0xff] ^ (c >> 8);
    }
    return ~c;
}

static int file_crc(const char *path, uint32 *crc)
{
    BPTR fh = IDOS->Open(path, MODE_OLDFILE);
    if (!fh) {
        return -1;
    }
    int32 n;
    *crc = 0;
    while ((n = IDOS->Read(fh, buf, sizeof buf)) > 0) {
        *crc = crc32(*crc, buf, n);
        nbytes += n;
    }
    IDOS->Close(fh);
    return n < 0 ? -1 : 0;
}

static void walk(const char *dir, const char *rel)
{
    APTR ctx = IDOS->ObtainDirContextTags(EX_StringNameInput, dir, EX_DataFields, EXF_ALL, TAG_END);
    if (!ctx) {
        fprintf(out, "ERROR cannot scan %s\n", rel);
        nerr++;
        return;
    }
    struct ExamineData *d;
    while ((d = IDOS->ExamineDir(ctx))) {
        char path[1024], r[1024];
        snprintf(path, sizeof path, "%s%s%s", dir, dir[strlen(dir) - 1] == ':' ? "" : "/", d->Name);
        snprintf(r, sizeof r, "%s%s%s", rel, *rel ? "/" : "", d->Name);
        if (EXD_IS_LINK(d) && EXD_IS_SOFTLINK(d)) {
            fprintf(out, "L %10s %08lx %8s %s -> %s\n", "", d->Protection, "", r, d->Link);
        } else if (EXD_IS_FILE(d)) {
            uint32 crc = 0;
            int e = file_crc(path, &crc);
            if (e) {
                nerr++;
            }
            fprintf(out, "F %10lld %08lx %08lx %s%s%s%s\n", d->FileSize, d->Protection, crc, r,
                    e ? " READ-ERROR" : "", *d->Comment ? " # " : "", d->Comment);
            nfiles++;
        } else if (EXD_IS_DIRECTORY(d)) {
            fprintf(out, "D %10s %08lx %8s %s%s%s\n", "", d->Protection, "", r, *d->Comment ? " # " : "",
                    d->Comment);
            ndirs++;
            walk(path, r);
        }
    }
    if (IDOS->IoErr() != ERROR_NO_MORE_ENTRIES) {
        fprintf(out, "ERROR %ld scanning %s\n", IDOS->IoErr(), rel);
        nerr++;
    }
    IDOS->ReleaseDirContext(ctx);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: treecrc DIR [TO FILE]\n");
        return 20;
    }
    out = stdout;
    if (argc >= 4) {
        out = fopen(argv[3], "w");
        if (!out) {
            printf("cannot open %s\n", argv[3]);
            return 20;
        }
    }
    double t0 = eclock_now();
    walk(argv[1], "");
    double t = eclock_now() - t0;
    if (out != stdout) {
        fclose(out);
    }
    printf("%ld files, %ld dirs, %llu bytes, %ld errors, %.3f s\n", nfiles, ndirs, nbytes, nerr, t);
    IExec->DebugPrintF("APPTEST treecrc rc=%ld secs=%.3f files=%ld dirs=%ld errors=%ld\n", nerr ? 10L : 0L, t,
                       nfiles, ndirs, nerr);
    return nerr ? 10 : 0;
}
