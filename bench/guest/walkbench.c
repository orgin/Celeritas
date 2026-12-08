/*
 * walkbench: walks a directory tree and times it per entry, either through
 * MatchFirst/MatchNext with ALL (as List, Dir, Copy and Delete do) or with
 * a directory context per directory (ExamineDir).
 *
 *   walkbench match|examine DIR
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include "eclock.h"

static uint32 entries;

static void walk(BPTR dir)
{
    APTR c = IDOS->ObtainDirContextTags(EX_LockInput, dir, TAG_END);
    if (!c) {
        return;
    }
    struct ExamineData *d;
    while ((d = IDOS->ExamineDir(c))) {
        entries++;
        if (EXD_IS_DIRECTORY(d)) {
            BPTR old = IDOS->SetCurrentDir(dir);
            BPTR sub = IDOS->Lock(d->Name, SHARED_LOCK);
            IDOS->SetCurrentDir(old);
            if (sub) {
                walk(sub);
                IDOS->UnLock(sub);
            }
        }
    }
    IDOS->ReleaseDirContext(c);
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        printf("usage: walkbench match|examine DIR\n");
        return 20;
    }
    double a = eclock_now();
    if (!strcmp(argv[1], "match")) {
        struct AnchorPath *ap = IDOS->AllocDosObjectTags(DOS_ANCHORPATH, ADO_Strlen, 1024, TAG_END);
        char pat[512];
        snprintf(pat, sizeof pat, "%s#?", argv[2]);
        int32 e = IDOS->MatchFirst(pat, ap);
        while (!e) {
            entries++;
            if (ap->ap_Info.fib_DirEntryType > 0) {
                if (ap->ap_Flags & APF_DIDDIR) {
                    entries--;
                    ap->ap_Flags &= ~APF_DIDDIR;
                } else {
                    ap->ap_Flags |= APF_DODIR;
                }
            }
            e = IDOS->MatchNext(ap);
        }
        IDOS->MatchEnd(ap);
        IDOS->FreeDosObject(DOS_ANCHORPATH, ap);
    } else {
        BPTR l = IDOS->Lock(argv[2], SHARED_LOCK);
        if (l) {
            walk(l);
            IDOS->UnLock(l);
        }
    }
    double b = eclock_now();
    char line[160];
    snprintf(line, sizeof line, "WALKBENCH %s %lu entries %.3f s %.1f us/entry\n", argv[1], (unsigned long)entries,
             b - a, (b - a) * 1e6 / (entries ? entries : 1));
    printf("%s", line);
    IExec->DebugPrintF("%s", line);
    return 0;
}
