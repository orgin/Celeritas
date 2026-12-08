/*
 * dosbench: the cost of single dos.library calls on one volume, to see how
 * much of a file system operation is the file system and how much is
 * dos.library and the packet round trip.
 *
 *   dosbench DIR [LABEL] [N]
 *
 * Works in DIR/dosbench (created, removed at the end). Prints one line per
 * test, "DOSBENCH LABEL TEST us=MICROSECONDS-PER-CALL", to the console and
 * the debug output.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include "eclock.h"

static const char *label = "-";
static char base[512], file[600], dname[600];
static uint8 buf[4096];

/* progress to the debug output (DOSBENCH_TRACE set) */
static int trace;
#define STEP(x) do { if (trace) IExec->DebugPrintF("dosbench: %s\n", x); } while (0)

static void report(const char *test, double secs, long n)
{
    STEP(test);
    char line[200];
    snprintf(line, sizeof line, "DOSBENCH %s %s us=%.1f\n", label, test, secs * 1e6 / n);
    printf("%s", line);
    IExec->DebugPrintF("%s", line);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: dosbench DIR [LABEL] [N]\n");
        return 20;
    }
    if (argc > 2) {
        label = argv[2];
    }
    long n = argc > 3 ? atol(argv[3]) : 2000;
    char tv[8];
    trace = IDOS->GetVar("DOSBENCH_TRACE", tv, sizeof tv, 0) >= 0;
    snprintf(base, sizeof base, "%s%sdosbench", argv[1],
             argv[1][strlen(argv[1]) - 1] == ':' || argv[1][strlen(argv[1]) - 1] == '/' ? "" : "/");
    snprintf(file, sizeof file, "%s/file", base);
    snprintf(dname, sizeof dname, "%s/dir", base);

    STEP("createdir");
    BPTR l = IDOS->CreateDir(base);
    if (!l) {
        printf("cannot create %s (%ld)\n", base, (long)IDOS->IoErr());
        return 20;
    }
    IDOS->UnLock(l);
    l = IDOS->CreateDir(dname);
    IDOS->UnLock(l);
    STEP("file");
    memset(buf, 'x', sizeof buf);
    BPTR fh = IDOS->Open(file, MODE_NEWFILE);
    IDOS->Write(fh, buf, sizeof buf);
    IDOS->Close(fh);
    STEP("entries");
    for (int i = 0; i < 100; i++) {
        char p[700];
        snprintf(p, sizeof p, "%s/entry%03d", dname, i);
        fh = IDOS->Open(p, MODE_NEWFILE);
        IDOS->Write(fh, buf, 100);
        IDOS->Close(fh);
    }

    double a, b;
    STEP("nullpacket");
    /* the packet round trip alone */
    l = IDOS->Lock(base, SHARED_LOCK);
    struct MsgPort *port = ((struct Lock *)BADDR(l))->fl_Port;
    a = eclock_now();
    for (long i = 0; i < n; i++) {
        IDOS->DoPkt(port, ACTION_IS_FILESYSTEM, 0, 0, 0, 0, 0);
    }
    b = eclock_now();
    report("nullpacket", b - a, n);
    IDOS->UnLock(l);

    a = eclock_now();
    for (long i = 0; i < n; i++) {
        IDOS->UnLock(IDOS->Lock(file, SHARED_LOCK));
    }
    b = eclock_now();
    report("lock+unlock", b - a, n);

    l = IDOS->Lock(base, SHARED_LOCK);
    BPTR old = IDOS->SetCurrentDir(l);
    a = eclock_now();
    for (long i = 0; i < n; i++) {
        IDOS->UnLock(IDOS->Lock("file", SHARED_LOCK));
    }
    b = eclock_now();
    report("lock+unlock-rel", b - a, n);
    IDOS->SetCurrentDir(old);
    IDOS->UnLock(l);

    a = eclock_now();
    for (long i = 0; i < n; i++) {
        struct ExamineData *d = IDOS->ExamineObjectTags(EX_StringNameInput, file, TAG_END);
        IDOS->FreeDosObject(DOS_EXAMINEDATA, d);
    }
    b = eclock_now();
    report("examine", b - a, n);

    a = eclock_now();
    for (long i = 0; i < n; i++) {
        IDOS->Close(IDOS->Open(file, MODE_OLDFILE));
    }
    b = eclock_now();
    report("open+close", b - a, n);

    a = eclock_now();
    for (long i = 0; i < n; i++) {
        fh = IDOS->Open(file, MODE_OLDFILE);
        IDOS->Read(fh, buf, sizeof buf);
        IDOS->Close(fh);
    }
    b = eclock_now();
    report("open+read4k+close", b - a, n);

    fh = IDOS->Open(file, MODE_OLDFILE);
    a = eclock_now();
    for (long i = 0; i < n; i++) {
        IDOS->ChangeFilePosition(fh, 0, OFFSET_BEGINNING);
    }
    b = eclock_now();
    report("seek", b - a, n);
    a = eclock_now();
    for (long i = 0; i < n; i++) {
        IDOS->ChangeFilePosition(fh, 0, OFFSET_BEGINNING);
        IDOS->Read(fh, buf, 16);
    }
    b = eclock_now();
    report("seek+read16", b - a, n);
    a = eclock_now();
    for (long i = 0; i < n; i++) {
        IDOS->ChangeFilePosition(fh, 0, OFFSET_BEGINNING);
        IDOS->FRead(fh, buf, 1, 16);
    }
    b = eclock_now();
    report("seek+fread16", b - a, n);
    IDOS->Close(fh);

    long entries = 0;
    a = eclock_now();
    for (long i = 0; i < n / 20 + 1; i++) {
        APTR ctx = IDOS->ObtainDirContextTags(EX_StringNameInput, dname, EX_DataFields, EXF_ALL, TAG_END);
        while (IDOS->ExamineDir(ctx)) {
            entries++;
        }
        IDOS->ReleaseDirContext(ctx);
    }
    b = eclock_now();
    report("examinedir-entry", b - a, entries);

    /* the old directory calls (Examine() + ExNext(), still used by many
       programs), and pattern matching */
    entries = 0;
    struct FileInfoBlock *fib = IDOS->AllocDosObjectTags(DOS_FIB, TAG_END);
    a = eclock_now();
    for (long i = 0; i < n / 20 + 1 && fib; i++) {
        BPTR dl = IDOS->Lock(dname, SHARED_LOCK);
        if (dl && IDOS->OBSOLETEExamine(dl, fib)) {
            while (IDOS->OBSOLETEExNext(dl, fib)) {
                entries++;
            }
        }
        IDOS->UnLock(dl);
    }
    b = eclock_now();
    if (fib) {
        IDOS->FreeDosObject(DOS_FIB, fib);
    }
    report("exnext-entry", b - a, entries ? entries : 1);
    entries = 0;
    struct AnchorPath *ap = IDOS->AllocDosObjectTags(DOS_ANCHORPATH, ADO_Strlen, 512, TAG_END);
    char pat[700];
    snprintf(pat, sizeof pat, "%s/#?", dname);
    a = eclock_now();
    for (long i = 0; i < n / 20 + 1 && ap; i++) {
        for (int32 e = IDOS->MatchFirst(pat, ap); e == 0; e = IDOS->MatchNext(ap)) {
            entries++;
        }
        IDOS->MatchEnd(ap);
    }
    b = eclock_now();
    if (ap) {
        IDOS->FreeDosObject(DOS_ANCHORPATH, ap);
    }
    report("matchnext-entry", b - a, entries ? entries : 1);

    a = eclock_now();
    for (long i = 0; i < n / 4; i++) {
        char p[700];
        snprintf(p, sizeof p, "%s/new", base);
        fh = IDOS->Open(p, MODE_NEWFILE);
        IDOS->Write(fh, buf, 100);
        IDOS->Close(fh);
        IDOS->Delete(p);
    }
    b = eclock_now();
    report("create+write+delete", b - a, n / 4);

    /* where dos.library's time goes (the parts of a Lock or Examine) */
    char dev[300];
    snprintf(dev, sizeof dev, "%s", argv[1]);
    char *colon = strchr(dev, ':');
    if (colon) {
        colon[1] = 0;
    }
    a = eclock_now();
    for (long i = 0; i < n; i++) {
        struct DevProc *dp = IDOS->GetDeviceProcFlags(file, NULL, 0);
        IDOS->FreeDeviceProc(dp);
    }
    b = eclock_now();
    report("part:getdeviceproc", b - a, n);
    if (colon) {
        *colon = 0; /* the device or volume name alone */
        a = eclock_now();
        for (long i = 0; i < n; i++) {
            struct DosList *dl = IDOS->LockDosList(LDF_ALL | LDF_READ);
            IDOS->FindDosEntry(dl, dev, LDF_ALL);
            IDOS->UnLockDosList(LDF_ALL | LDF_READ);
        }
        b = eclock_now();
        report("part:finddosentry", b - a, n);
    }
    a = eclock_now();
    for (long i = 0; i < n; i++) {
        IDOS->FreeDosObject(DOS_LOCK, IDOS->AllocDosObjectTags(DOS_LOCK, TAG_END));
    }
    b = eclock_now();
    report("part:alloc-lock", b - a, n);
    a = eclock_now();
    for (long i = 0; i < n; i++) {
        IDOS->FreeDosObject(DOS_EXAMINEDATA,
                            IDOS->AllocDosObjectTags(DOS_EXAMINEDATA, ADO_ExamineData_NameSize, 8,
                                                     ADO_ExamineData_CommentSize, 1, ADO_ExamineData_LinkSize, 1,
                                                     TAG_END));
    }
    b = eclock_now();
    report("part:alloc-examinedata", b - a, n);
    a = eclock_now();
    for (long i = 0; i < n; i++) {
        IDOS->FreeDosObject(DOS_FILEHANDLE, IDOS->AllocDosObjectTags(DOS_FILEHANDLE, TAG_END));
    }
    b = eclock_now();
    report("part:alloc-filehandle", b - a, n);
    /* the file system's own Lock, called directly (the floor without DOS) */
    l = IDOS->Lock(base, SHARED_LOCK);
    struct FileSystemVectorPort *vp =
        IDOS->GetFileSystemVectorPort(((struct Lock *)BADDR(l))->fl_Port, FS_VECTORPORT_VERSION);
    if (vp && vp->FSV.FSLock && vp->FSV.FSUnLock) {
        struct Lock *rel = BADDR(l);
        a = eclock_now();
        for (long i = 0; i < n; i++) {
            int32 r2 = 0;
            struct Lock *x = vp->FSV.FSLock(vp, &r2, rel, "file", SHARED_LOCK);
            vp->FSV.FSUnLock(vp, &r2, x);
        }
        b = eclock_now();
        report("part:vector-lock+unlock", b - a, n);
        if (vp->FSV.FSExamineObj) {
            a = eclock_now();
            for (long i = 0; i < n; i++) {
                int32 r2 = 0;
                IDOS->FreeDosObject(DOS_EXAMINEDATA, vp->FSV.FSExamineObj(vp, &r2, rel, "file"));
            }
            b = eclock_now();
            report("part:vector-examine", b - a, n);
        }
    }
    IDOS->UnLock(l);

    for (int i = 0; i < 100; i++) {
        char p[700];
        snprintf(p, sizeof p, "%s/entry%03d", dname, i);
        IDOS->Delete(p);
    }
    IDOS->Delete(dname);
    IDOS->Delete(file);
    IDOS->Delete(base);
    return 0;
}
