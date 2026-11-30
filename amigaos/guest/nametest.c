/*
 * nametest: what Lock(), Open() and ExamineObject() give for a list of
 * names: result, IoErr, NameFromLock, type, size, protection and, for
 * Open, the first bytes' CRC. Run once with celfs's dos.library fast paths
 * and once without (global variable celfs-nofast): the outputs must be the
 * same.
 *
 *   nametest CURRENTDIR NAME... [TO FILE]
 *
 * Each NAME is tried with Lock (shared), Lock (exclusive), Open
 * (MODE_OLDFILE) and ExamineObjectTags(EX_StringNameInput), with the
 * current directory set to CURRENTDIR.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>

static uint32 crc_table[256];

static uint32 crc32(const uint8 *p, int32 n)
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
    uint32 c = ~0u;
    while (n-- > 0) {
        c = crc_table[(c ^ *p++) & 0xff] ^ (c >> 8);
    }
    return ~c;
}

static FILE *out;

static void show_lock(const char *what, const char *name, BPTR l)
{
    if (!l) {
        fprintf(out, "%-8s %-40s FAIL %ld\n", what, name, (long)IDOS->IoErr());
        return;
    }
    char path[512] = "";
    IDOS->NameFromLock(l, path, sizeof path);
    struct ExamineData *d = IDOS->ExamineObjectTags(EX_LockInput, l, TAG_END);
    fprintf(out, "%-8s %-40s ok   %s", what, name, path);
    if (d) {
        fprintf(out, " type %08lx size %lld prot %08lx name '%s'", (unsigned long)d->Type, (long long)d->FileSize,
                (unsigned long)d->Protection, d->Name);
        IDOS->FreeDosObject(DOS_EXAMINEDATA, d);
    }
    fprintf(out, "\n");
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        printf("usage: nametest CURRENTDIR NAME... [TO FILE]\n");
        return 20;
    }
    out = stdout;
    int last = argc;
    if (argc > 3 && !strcasecmp(argv[argc - 2], "TO")) {
        out = fopen(argv[argc - 1], "w");
        if (!out) {
            return 20;
        }
        last = argc - 2;
    }
    BPTR cd = IDOS->Lock(argv[1], SHARED_LOCK);
    BPTR old = cd ? IDOS->SetCurrentDir(cd) : 0;
    static uint8 buf[4096];
    for (int i = 2; i < last; i++) {
        const char *name = argv[i];
        BPTR l = IDOS->Lock(name, SHARED_LOCK);
        show_lock("lock", name, l);
        /* an exclusive lock while the shared one is held, then alone */
        BPTR x = IDOS->Lock(name, EXCLUSIVE_LOCK);
        show_lock("lockx+", name, x);
        if (x) {
            IDOS->UnLock(x);
        }
        if (l) {
            IDOS->UnLock(l);
        }
        x = IDOS->Lock(name, EXCLUSIVE_LOCK);
        show_lock("lockx", name, x);
        if (x) {
            IDOS->UnLock(x);
        }
        BPTR fh = IDOS->Open(name, MODE_OLDFILE);
        if (fh) {
            int32 n = IDOS->Read(fh, buf, sizeof buf);
            char path[512] = "";
            IDOS->NameFromFH(fh, path, sizeof path);
            fprintf(out, "%-8s %-40s ok   %s read %ld crc %08lx\n", "open", name, path, (long)n,
                    (unsigned long)crc32(buf, n > 0 ? n : 0));
            IDOS->Close(fh);
        } else {
            fprintf(out, "%-8s %-40s FAIL %ld\n", "open", name, (long)IDOS->IoErr());
        }
        struct ExamineData *d = IDOS->ExamineObjectTags(EX_StringNameInput, name, TAG_END);
        if (d) {
            fprintf(out, "%-8s %-40s ok   type %08lx size %lld prot %08lx name '%s' comment '%s' link '%s'\n",
                    "examine", name, (unsigned long)d->Type, (long long)d->FileSize, (unsigned long)d->Protection,
                    d->Name, d->Comment, d->Link ? d->Link : "");
            IDOS->FreeDosObject(DOS_EXAMINEDATA, d);
        } else {
            fprintf(out, "%-8s %-40s FAIL %ld\n", "examine", name, (long)IDOS->IoErr());
        }
    }
    if (cd) {
        IDOS->SetCurrentDir(old);
        IDOS->UnLock(cd);
    }
    if (out != stdout) {
        fclose(out);
    }
    return 0;
}
