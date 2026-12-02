/*
 * bytetest: dos.library's buffered byte I/O (FGetC, FPutC) in every mode,
 * with a hash over every return value, IoErr() and the files written, so
 * runs with and without Celeritas's host fast paths compare; and the time
 * per byte.
 *
 *   bytetest [DIR]        (default RAM:; files bytetest.a/.b, deleted)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <dos/stdio.h>
#include <dos/dostags.h>
#include "eclock.h"

static uint32 hash = 2166136261u;
static void mix(uint32 v)
{
    for (int i = 0; i < 4; i++) {
        hash = (hash ^ ((v >> (8 * i)) & 255)) * 16777619u;
    }
}

static void buffering(BPTR f, int32 mode, int32 size)
{
    if (size > 0) {
        IDOS->SetFileHandleAttrTags(f, FH_BufferMode, mode, FH_BufferSize, size, TAG_END);
    } else {
        IDOS->SetFileHandleAttrTags(f, FH_BufferMode, mode, TAG_END);
    }
}

static uint32 file_hash(const char *path)
{
    BPTR f = IDOS->Open(path, MODE_OLDFILE);
    uint32 h = 2166136261u;
    if (!f) {
        return 0;
    }
    static uint8 buf[4096];
    int32 n;
    while ((n = IDOS->Read(f, buf, sizeof buf)) > 0) {
        for (int32 i = 0; i < n; i++) {
            h = (h ^ buf[i]) * 16777619u;
        }
    }
    IDOS->Close(f);
    return h;
}

/* writes n bytes with FPutC in the given buffering, then reads them back */
static void round_trip(const char *path, int32 mode, int32 size, uint32 n, const char *what)
{
    BPTR f = IDOS->Open(path, MODE_NEWFILE);
    if (!f) {
        printf("BYTETEST cannot open %s\n", path);
        return;
    }
    if (mode >= 0) {
        buffering(f, mode, size);
    }
    uint32 h0 = hash;
    for (uint32 i = 0; i < n; i++) {
        int32 c = (i * 7 + (i >> 9)) & 255;
        if (i % 97 == 0) {
            c = 10; /* newlines, CRs and NULs for line-buffered handles */
        } else if (i % 101 == 0) {
            c = 13;
        } else if (i % 103 == 0) {
            c = 0;
        }
        mix(IDOS->FPutC(f, c));
    }
    mix(IDOS->FFlush(f));
    IDOS->Close(f);
    mix(file_hash(path));
    f = IDOS->Open(path, MODE_OLDFILE);
    if (mode >= 0) {
        buffering(f, mode, size);
    }
    for (uint32 i = 0; i < n + 3; i++) {
        mix(IDOS->FGetC(f));
    }
    mix(IDOS->IoErr());
    IDOS->Close(f);
    printf("BYTETEST %-26s %08lx\n", what, hash ^ h0);
}

/* reading and writing mixed on one handle, with UnGetC, seeks and FRead */
static void mixed(const char *path)
{
    uint32 h0 = hash;
    BPTR f = IDOS->Open(path, MODE_NEWFILE);
    for (int i = 0; i < 20000; i++) {
        IDOS->FPutC(f, 'a' + i % 26);
    }
    IDOS->Close(f);
    f = IDOS->Open(path, MODE_READWRITE);
    uint8 buf[300];
    for (int round = 0; round < 200; round++) {
        mix(IDOS->FGetC(f));
        mix(IDOS->FGetC(f));
        mix(IDOS->FUnGetC(f, -1));
        mix(IDOS->FGetC(f));
        if (round % 3 == 0) {
            mix(IDOS->FPutC(f, '0' + round % 10));
        }
        if (round % 5 == 0) {
            mix(IDOS->FRead(f, buf, 1, 37));
            mix(buf[0] | buf[36] << 8);
        }
        if (round % 7 == 0) {
            mix(IDOS->ChangeFilePosition(f, (round * 131) % 19000, OFFSET_BEGINNING));
        }
        if (round % 11 == 0) {
            mix(IDOS->FFlush(f));
        }
    }
    IDOS->Close(f);
    mix(file_hash(path));
    printf("BYTETEST %-26s %08lx\n", "mixed read/write", hash ^ h0);
}

int main(int argc, char **argv)
{
    char a[256], b[256];
    const char *dir = argc > 1 ? argv[1] : "RAM:";
    strlcpy(a, dir, sizeof a);
    IDOS->AddPart(a, "bytetest.a", sizeof a);
    strlcpy(b, dir, sizeof b);
    IDOS->AddPart(b, "bytetest.b", sizeof b);
    round_trip(a, -1, 0, 300000, "default buffering");
    round_trip(a, BUF_FULL, 512, 100000, "full, 512");
    round_trip(a, BUF_FULL, 65536, 300000, "full, 64K");
    round_trip(a, BUF_LINE, 4096, 100000, "line, 4K");
    round_trip(a, BUF_NONE, 0, 20000, "unbuffered");
    round_trip(a, BUF_FULL, 7, 50000, "full, tiny buffer");
    mixed(b);
    /* timing: plain byte loops */
    BPTR f = IDOS->Open(a, MODE_NEWFILE);
    double t0 = eclock_now();
    for (int i = 0; i < 1000000; i++) {
        IDOS->FPutC(f, i & 255);
    }
    double tw = eclock_now() - t0;
    IDOS->Close(f);
    f = IDOS->Open(a, MODE_OLDFILE);
    t0 = eclock_now();
    uint32 sum = 0;
    for (int i = 0; i < 1000000; i++) {
        sum += IDOS->FGetC(f);
    }
    double tr = eclock_now() - t0;
    IDOS->Close(f);
    mix(sum);
    IDOS->Delete(a);
    IDOS->Delete(b);
    printf("BYTETEST all results %08lx\n", hash);
    printf("BYTETEST time FPutC %.1f ns per byte, FGetC %.1f ns per byte\n", tw * 1000, tr * 1000);
    eclock_close();
    return 0;
}
