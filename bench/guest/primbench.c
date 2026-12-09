/*
 * primbench: the time per call of the exec, utility, dos and locale
 * primitives that dos.library calls most (see apps/run_prof.sh with
 * ENTRIES): one line each, "PRIMBENCH NAME ns=NANOSECONDS".
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>
#include <proto/locale.h>
#include "eclock.h"

static void report(const char *name, double secs, long n)
{
    char line[160];
    snprintf(line, sizeof line, "PRIMBENCH %s ns=%.0f\n", name, secs * 1e9 / n);
    printf("%s", line);
    IExec->DebugPrintF("%s", line);
}

#define BENCH(name, n, ...)                       \
    do {                                           \
        double a_ = eclock_now();                  \
        for (long i_ = 0; i_ < (n); i_++) {        \
            __VA_ARGS__;                           \
        }                                          \
        report(name, eclock_now() - a_, (n));      \
    } while (0)

int main(int argc, char **argv)
{
    long n = argc > 1 ? atol(argv[1]) : 200000;
    struct Library *ub = IExec->OpenLibrary("utility.library", 50);
    struct UtilityIFace *IU = (struct UtilityIFace *)IExec->GetInterface(ub, "main", 1, NULL);
    struct Library *lb = IExec->OpenLibrary("locale.library", 50);
    struct LocaleIFace *IL = lb ? (struct LocaleIFace *)IExec->GetInterface(lb, "main", 1, NULL) : NULL;
    struct TagItem tags[] = { { TAG_USER + 1, 1 }, { TAG_USER + 2, 2 }, { TAG_USER + 3, 3 }, { TAG_USER + 4, 4 },
                              { TAG_USER + 5, 5 }, { TAG_DONE, 0 } };
    struct MinList ml;
    struct SignalSemaphore *sem = IExec->AllocSysObjectTags(ASOT_SEMAPHORE, TAG_END);
    volatile uint32 sink = 0;

    BENCH("empty-loop", n, sink++);
    BENCH("Forbid+Permit", n, IExec->Forbid(); IExec->Permit());
    BENCH("Disable+Enable", n, IExec->Disable(); IExec->Enable());
    BENCH("FindTask(NULL)", n, sink += (uint32)IExec->FindTask(NULL));
    BENCH("NewMinList", n, IExec->NewMinList(&ml));
    BENCH("Obtain+ReleaseSemaphore", n, IExec->ObtainSemaphore(sem); IExec->ReleaseSemaphore(sem));
    BENCH("AllocVec+FreeVec(64)", n / 4, IExec->FreeVec(IExec->AllocVecTags(64, TAG_END)));
    BENCH("NextTagItem(5 tags)", n / 4, { struct TagItem *s = tags, *t; while ((t = IU->NextTagItem(&s))) sink++; });
    BENCH("FindTagItem(last of 5)", n, sink += (uint32)IU->FindTagItem(TAG_USER + 5, tags));
    BENCH("GetTagData(last of 5)", n, sink += IU->GetTagData(TAG_USER + 5, 0, tags));
    BENCH("IoErr", n, sink += IDOS->IoErr());
    BENCH("SetIoErr", n, IDOS->SetIoErr(0));
    BENCH("Supervisor-pair(SuperState+UserState)", n / 4, IExec->UserState(IExec->SuperState()));
    BENCH("AllocDosObject+Free(FIB)", n / 8, IDOS->FreeDosObject(DOS_FIB, IDOS->AllocDosObjectTags(DOS_FIB, TAG_END)));
    if (IL) {
        BENCH("OpenLocale+CloseLocale", n / 20, IL->CloseLocale(IL->OpenLocale(NULL)));
    }
    return 0;
}
