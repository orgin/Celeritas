/*
 * allocbench: allocate and free one kind of memory or DOS object N times,
 * timed; run under the profiling plugin's instruction counts to see which
 * kinds make the kernel map and unmap pages.
 *
 *   allocbench KIND [N]
 *
 * KIND: vec-private, vec-shared, vec-locked, vec-big, vec-SIZE, dircontext,
 * dirscan (SYS:Prefs, one level), mem, examinedata,
 * fib, lock-object, filehandle, anchorpath, sysobj-port, pool, poolcreate,
 * poolcreate-alloc, dircontext-lock (from a lock, no name), ctxinfo (prints
 * a directory context's fields once), ctxreset (EX_ResetContext to
 * another directory), ctxreset-scan (reset, then read SYS:Prefs)
 * Prints "ALLOCBENCH KIND us=MICROSECONDS-PER-PAIR".
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include "eclock.h"

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: allocbench KIND [N]\n");
        return 20;
    }
    const char *k = argv[1];
    long n = argc > 2 ? atol(argv[2]) : 2000;
    /* allocbench KIND N [PATH] (setprot, createdel, openclose) */
    APTR pool = NULL;
    if (!strcmp(k, "pool")) {
        pool = IExec->AllocSysObjectTags(ASOT_MEMPOOL, ASOPOOL_Puddle, 16384, ASOPOOL_Threshold, 4096, TAG_END);
    }
    BPTR lock = 0;
    BPTR lock2 = 0;
    APTR rc = NULL;
    if (!strcmp(k, "dircontext-lock") || !strncmp(k, "ctxreset", 8) || !strcmp(k, "info") ||
        !strcmp(k, "setcd")) {
        lock = IDOS->Lock("SYS:", SHARED_LOCK);
        lock2 = IDOS->Lock("SYS:Prefs", SHARED_LOCK);
        rc = IDOS->ObtainDirContextTags(EX_LockInput, lock, TAG_END);
    }
    if (!strcmp(k, "ctxinfo")) {
        struct PRIVATE_ExamineDirContext *c = IDOS->ObtainDirContextTags(EX_StringNameInput, "SYS:Prefs", TAG_END);
        printf("ctx %p size %lu pool %p port %p ref %p fspriv %p cd %lx lock %lx name %p fb %p trk %p\n", c,
               (unsigned long)c->StructSize, c->MemoryPool, c->MessagePort, c->ReferenceLock, c->FSPrivateMemPtr,
               (unsigned long)c->DOSPrivateCD, (unsigned long)c->DOSPrivateLock, c->DOSPrivateName,
               c->DOSPrivateFallback, c->DOSPrivateResourceTracker);
        struct ExamineData *d = IDOS->ExamineDir(c);
        printf("first exd %p (ctx %+ld)\n", d, d ? (long)((char *)d - (char *)c) : 0L);
        IDOS->ReleaseDirContext(c);
        return 0;
    }
    BPTR nilfh = 0;
    struct AnchorPath *ap = NULL;
    if (!strcmp(k, "vfprintf-nil") || !strcmp(k, "fputs-nil")) {
        nilfh = IDOS->Open("NIL:", MODE_NEWFILE);
    }
    if (!strncmp(k, "match", 5)) {
        ap = IDOS->AllocDosObjectTags(DOS_ANCHORPATH, ADO_Strlen, 1024, TAG_END);
    }
    struct DateTime dt;
    char dbuf[3][32];
    memset(&dt, 0, sizeof dt);
    IDOS->DateStamp(&dt.dat_Stamp);
    dt.dat_Format = FORMAT_DOS;
    dt.dat_StrDay = dbuf[0];
    dt.dat_StrDate = dbuf[1];
    dt.dat_StrTime = dbuf[2];
    double a = eclock_now();
    for (long i = 0; i < n; i++) {
        if (!strcmp(k, "vec-private")) {
            IExec->FreeVec(IExec->AllocVecTags(64, AVT_Type, MEMF_PRIVATE, TAG_END));
        } else if (!strcmp(k, "vec-shared")) {
            IExec->FreeVec(IExec->AllocVecTags(64, AVT_Type, MEMF_SHARED, TAG_END));
        } else if (!strcmp(k, "vec-locked")) {
            IExec->FreeVec(IExec->AllocVecTags(64, AVT_Type, MEMF_PRIVATE, AVT_Lock, TRUE, TAG_END));
        } else if (!strcmp(k, "vec-big")) {
            IExec->FreeVec(IExec->AllocVecTags(16384, AVT_Type, MEMF_PRIVATE, TAG_END));
        } else if (!strncmp(k, "vec-", 4) && k[4] >= '0' && k[4] <= '9') {
            /* vec-SIZE: AllocVec of SIZE bytes */
            IExec->FreeVec(IExec->AllocVecTags(atol(k + 4), AVT_Type, MEMF_PRIVATE, TAG_END));
        } else if (!strcmp(k, "dircontext")) {
            IDOS->ReleaseDirContext(IDOS->ObtainDirContextTags(EX_StringNameInput, "SYS:", TAG_END));
        } else if (!strcmp(k, "dircontext-lock")) {
            IDOS->ReleaseDirContext(IDOS->ObtainDirContextTags(EX_LockInput, lock, TAG_END));
        } else if (!strcmp(k, "ctxreset")) {
            /* reset an existing context to another directory and back */
            rc = IDOS->ObtainDirContextTags(EX_ResetContext, rc, EX_LockInput, (i & 1) ? lock : lock2, TAG_END);
        } else if (!strcmp(k, "ctxreset-scan")) {
            rc = IDOS->ObtainDirContextTags(EX_ResetContext, rc, EX_LockInput, lock2, TAG_END);
            while (IDOS->ExamineDir(rc)) {
            }
        } else if (!strcmp(k, "datetostr")) {
            IDOS->DateToStr(&dt);
        } else if (!strcmp(k, "vfprintf-nil")) {
            uint32 args[2] = {(uint32)"name", 1234};
            IDOS->VFPrintf(nilfh, "%-24s %ld\n", args);
        } else if (!strcmp(k, "fputs-nil")) {
            IDOS->FPuts(nilfh, "some file name.info  1234 ----rwed Today 12:00:00\n");
        } else if (!strcmp(k, "matchfirst")) {
            /* one MatchFirst and MatchEnd on a small directory (as List per directory) */
            IDOS->MatchFirst("SYS:Prefs/Presets/#?", ap);
            IDOS->MatchEnd(ap);
        } else if (!strncmp(k, "multi-", 6)) {
            /* multi-SIZE-N: N blocks of SIZE held at once, then freed */
            APTR b[64];
            long size = atol(k + 6), cnt = atol(strchr(k + 6, '-') + 1);
            for (long j = 0; j < cnt && j < 64; j++) {
                b[j] = IExec->AllocVecTags(size, AVT_Type, MEMF_PRIVATE, TAG_END);
            }
            for (long j = 0; j < cnt && j < 64; j++) {
                IExec->FreeVec(b[j]);
            }
        } else if (!strcmp(k, "setprot")) {
            IDOS->SetProtection(argc > 3 ? argv[3] : "SYS:mt/a", (i & 1) ? 0 : 0x10);
        } else if (!strcmp(k, "createdel")) {
            /* create an empty file and delete it */
            const char *f = argc > 3 ? argv[3] : "SYS:mt/tmpfile";
            BPTR fh = IDOS->Open(f, MODE_NEWFILE);
            IDOS->Close(fh);
            IDOS->Delete(f);
        } else if (!strcmp(k, "openclose")) {
            BPTR fh = IDOS->Open(argc > 3 ? argv[3] : "SYS:mt/a", MODE_OLDFILE);
            IDOS->Close(fh);
        } else if (!strcmp(k, "matchfirst-ram")) {
            IDOS->MatchFirst("RAM:#?", ap);
            IDOS->MatchEnd(ap);
        } else if (!strcmp(k, "matchfirst-nowild")) {
            IDOS->MatchFirst("SYS:Prefs/Presets", ap);
            IDOS->MatchEnd(ap);
        } else if (!strcmp(k, "matchdir")) {
            /* all entries of one directory with MatchFirst/MatchNext */
            int32 e = IDOS->MatchFirst("SYS:Prefs/#?", ap);
            while (!e) {
                e = IDOS->MatchNext(ap);
            }
            IDOS->MatchEnd(ap);
        } else if (!strcmp(k, "infodata")) {
            IDOS->FreeDosObject(DOS_INFODATA, IDOS->AllocDosObjectTags(DOS_INFODATA, TAG_END));
        } else if (!strcmp(k, "info")) {
            struct InfoData *id = IDOS->AllocDosObjectTags(DOS_INFODATA, TAG_END);
            IDOS->Info(lock, id);
            IDOS->FreeDosObject(DOS_INFODATA, id);
        } else if (!strcmp(k, "setcd")) {
            IDOS->SetCurrentDir(IDOS->SetCurrentDir(lock));
        } else if (!strcmp(k, "checksignal")) {
            IDOS->CheckSignal(SIGBREAKF_CTRL_C);
        } else if (!strcmp(k, "poolcreate")) {
            IExec->FreeSysObject(ASOT_MEMPOOL, IExec->AllocSysObjectTags(ASOT_MEMPOOL, TAG_END));
        } else if (!strcmp(k, "poolcreate-alloc")) {
            APTR p = IExec->AllocSysObjectTags(ASOT_MEMPOOL, TAG_END);
            IExec->AllocPooled(p, 64);
            IExec->FreeSysObject(ASOT_MEMPOOL, p);
        } else if (!strcmp(k, "dirscan")) {
            APTR c = IDOS->ObtainDirContextTags(EX_StringNameInput, "SYS:Prefs", TAG_END);
            while (IDOS->ExamineDir(c)) {
            }
            IDOS->ReleaseDirContext(c);
        } else if (!strcmp(k, "mem")) {
            IExec->FreeMem(IExec->AllocMem(64, MEMF_ANY), 64);
        } else if (!strcmp(k, "examinedata")) {
            IDOS->FreeDosObject(DOS_EXAMINEDATA,
                                IDOS->AllocDosObjectTags(DOS_EXAMINEDATA, ADO_ExamineData_NameSize, 16,
                                                         ADO_ExamineData_CommentSize, 1, ADO_ExamineData_LinkSize,
                                                         1, TAG_END));
        } else if (!strcmp(k, "fib")) {
            IDOS->FreeDosObject(DOS_FIB, IDOS->AllocDosObjectTags(DOS_FIB, TAG_END));
        } else if (!strcmp(k, "lock-object")) {
            IDOS->FreeDosObject(DOS_LOCK, IDOS->AllocDosObjectTags(DOS_LOCK, TAG_END));
        } else if (!strcmp(k, "filehandle")) {
            IDOS->FreeDosObject(DOS_FILEHANDLE, IDOS->AllocDosObjectTags(DOS_FILEHANDLE, TAG_END));
        } else if (!strcmp(k, "anchorpath")) {
            IDOS->FreeDosObject(DOS_ANCHORPATH, IDOS->AllocDosObjectTags(DOS_ANCHORPATH, TAG_END));
        } else if (!strcmp(k, "sysobj-port")) {
            IExec->FreeSysObject(ASOT_PORT, IExec->AllocSysObject(ASOT_PORT, NULL));
        } else if (!strcmp(k, "pool")) {
            IExec->FreePooled(pool, IExec->AllocPooled(pool, 64), 64);
        } else {
            printf("unknown kind %s\n", k);
            return 20;
        }
    }
    double b = eclock_now();
    if (nilfh) {
        IDOS->Close(nilfh);
    }
    if (ap) {
        IDOS->FreeDosObject(DOS_ANCHORPATH, ap);
    }
    if (rc) {
        IDOS->ReleaseDirContext(rc);
    }
    if (lock) {
        IDOS->UnLock(lock);
        IDOS->UnLock(lock2);
    }
    if (pool) {
        IExec->FreeSysObject(ASOT_MEMPOOL, pool);
    }
    char line[120];
    snprintf(line, sizeof line, "ALLOCBENCH %s us=%.2f\n", k, (b - a) * 1e6 / n);
    printf("%s", line);
    IExec->DebugPrintF("%s", line);
    return 0;
}
