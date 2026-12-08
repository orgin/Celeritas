/*
 * readbench: Read() speed of a 16 MB file by chunk size, into a buffer the
 * program has just written itself (pages dirty) and into a fresh one.
 *
 *   readbench [FILE]       (default SYS:readbench.tmp; written, then deleted)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include "eclock.h"

#define SIZE (16u << 20)

static void run(const char *path, uint32 chunk, BOOL touch, const char *what)
{
    uint8 *buf = IExec->AllocVecTags(chunk, AVT_Type, MEMF_PRIVATE, TAG_DONE);
    BPTR f = buf ? IDOS->Open(path, MODE_OLDFILE) : 0;
    if (!f) {
        printf("READBENCH %s: cannot open\n", what);
        IExec->FreeVec(buf);
        return;
    }
    if (touch) {
        memset(buf, 1, chunk);
    }
    double t0 = eclock_now();
    uint32 total = 0;
    int32 n;
    while ((n = IDOS->Read(f, buf, chunk)) > 0) {
        total += n;
    }
    double t = eclock_now() - t0;
    IDOS->Close(f);
    IExec->FreeVec(buf);
    printf("READBENCH %-7lu %-22s %8.1f MB/s (%lu bytes)\n", chunk, what, total / t / 1048576.0, total);
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "SYS:readbench.tmp";
    uint8 *buf = IExec->AllocVecTags(65536, AVT_Type, MEMF_PRIVATE, AVT_ClearWithValue, 0x5a, TAG_DONE);
    BPTR f = IDOS->Open(path, MODE_NEWFILE);
    if (!buf || !f) {
        printf("READBENCH cannot create %s\n", path);
        return 10;
    }
    double t0 = eclock_now();
    for (uint32 done = 0; done < SIZE; done += 65536) {
        IDOS->Write(f, buf, 65536);
    }
    IDOS->Close(f);
    printf("READBENCH write 64 KB chunks         %8.1f MB/s\n", 16 / (eclock_now() - t0));
    IExec->FreeVec(buf);
    static const uint32 chunks[] = { 4096, 65536, 1048576, 16u << 20 };
    for (int i = 0; i < 4; i++) {
        run(path, chunks[i], TRUE, "buffer written first");
        run(path, chunks[i], FALSE, "fresh buffer");
    }
    IDOS->Delete(path);
    eclock_close();
    return 0;
}
