/*
 * matchtrace: runs a fixed set of MatchFirst/MatchNext/MatchEnd cases and
 * prints everything a program can see after every call (result, flags,
 * full path, FileInfoBlock, ExamineData, chain depth, the directory lock's
 * name, the legacy per-level an_Info names), so that two implementations
 * can be compared line by line.
 *
 *   matchtrace setup     makes the fixture SYS:mt (fixed dates)
 *   matchtrace run FILE  writes the trace
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>

static FILE *out;

static void mkfile(const char *name, const char *data)
{
    BPTR f = IDOS->Open(name, MODE_NEWFILE);
    if (f) {
        IDOS->Write(f, data, strlen(data));
        IDOS->Close(f);
    }
}

static void setup(void)
{
    static const char *dirs[] = {"SYS:mt", "SYS:mt/sub", "SYS:mt/sub/deep", "SYS:mt/empty", "SYS:mt/Mixed Case Dir", NULL};
    static const char *files[] = {"SYS:mt/a", "SYS:mt/b.info", "SYS:mt/sub/x", "SYS:mt/sub/y.txt", "SYS:mt/sub/deep/z",
                                  "SYS:mt/Long name with spaces and more than thirty characters.txt",
                                  "SYS:mt/Mixed Case Dir/File.TXT", NULL};
    for (int i = 0; dirs[i]; i++) {
        BPTR l = IDOS->CreateDir(dirs[i]);
        if (l) {
            IDOS->UnLock(l);
        }
    }
    for (int i = 0; files[i]; i++) {
        mkfile(files[i], files[i]);
    }
    {
        static char k2[2048];
        memset(k2, 'k', sizeof k2);
        BPTR f = IDOS->Open("SYS:mt/k2", MODE_NEWFILE);
        if (f) {
            IDOS->Write(f, k2, sizeof k2);
            IDOS->Close(f);
        }
    }
    mkfile("SYS:mt/sub/c.info", "info");
    IDOS->SetComment("SYS:mt/a", "a comment");
    IDOS->SetProtection("SYS:mt/b.info", 0x15);
    IDOS->MakeLink("SYS:mt/slink", (APTR) "sub", LINK_SOFT);
    BPTR t = IDOS->Lock("SYS:mt/a", SHARED_LOCK);
    if (t) {
        IDOS->MakeLink("SYS:mt/hlink", (APTR)t, LINK_HARD);
        IDOS->UnLock(t);
    }
    static const char *all[] = {"SYS:mt/a", "SYS:mt/b.info", "SYS:mt/sub/x", "SYS:mt/sub/y.txt", "SYS:mt/sub/deep/z",
                                "SYS:mt/Long name with spaces and more than thirty characters.txt",
                                "SYS:mt/Mixed Case Dir/File.TXT", "SYS:mt/slink", "SYS:mt/k2", "SYS:mt/sub/c.info",
                                "SYS:mt/sub/deep", "SYS:mt/sub", "SYS:mt/empty", "SYS:mt/Mixed Case Dir", "SYS:mt", NULL};
    struct DateStamp ds = {17000, 600, 0};
    for (int i = 0; all[i]; i++) {
        IDOS->SetDate(all[i], &ds);
        ds.ds_Minute++;
    }
    printf("fixture ready\n");
}

struct Case {
    const char *pat;
    const char *cd;  /* current directory during the case, or NULL */
    int dodir;       /* 0 never, 1 every directory, 2 every second one */
    int strlen;      /* ADO_Strlen, 0 = none */
    int breakat;     /* entry before which ^C is set, 0 = never */
    int reuse;       /* MatchFirst again with this pattern without MatchEnd */
};

static const struct Case cases[] = {
    {"SYS:mt/#?", NULL, 0, 512, 0, 0},
    {"SYS:mt/#?", NULL, 1, 512, 0, 0},
    {"SYS:mt/#?", NULL, 2, 512, 0, 0},
    {"SYS:mt", NULL, 1, 512, 0, 0},
    {"SYS:mt/sub", NULL, 1, 512, 0, 0},
    {"SYS:mt/", NULL, 1, 512, 0, 0},
    {"SYS:mt/a", NULL, 1, 512, 0, 0},
    {"SYS:mt/#?.info", NULL, 0, 512, 0, 0},
    {"SYS:mt/~(#?.info)", NULL, 1, 512, 0, 0},
    {"sys:MT/SUB/#?", NULL, 1, 512, 0, 0},
    {"SYS:mt/nothing", NULL, 0, 512, 0, 0},
    {"SYS:mt/nothing#?", NULL, 0, 512, 0, 0},
    {"SYS:mt/#?", NULL, 1, 0, 0, 0},
    {"SYS:mt/#?", NULL, 1, 12, 0, 0},
    {"SYS:mt/#?", NULL, 1, 512, 3, 0},
    {"#?", "SYS:mt", 1, 512, 0, 0},
    {"sub", "SYS:mt", 1, 512, 0, 0},
    {":mt/#?", "SYS:mt", 0, 512, 0, 0},
    {"/mt/#?", "SYS:mt/sub", 0, 512, 0, 0},
    {"SYS:mt/empty/#?", NULL, 0, 512, 0, 0},
    {"SYS:mt/empty", NULL, 1, 512, 0, 0},
    {"SYS:mt/slink", NULL, 1, 512, 0, 0},
    {"SYS:mt/Mixed Case Dir/#?", NULL, 0, 512, 0, 0},
    {"SYS:mt/#?", NULL, 0, 512, 0, 1},
    {"SYS:Prefs/#?", NULL, 0, 512, 0, 0},
    {"SYS:Prefs/Presets", NULL, 1, 512, 0, 0},
    {"SYS:#?", NULL, 0, 512, 0, 0},
    {"SYS:", NULL, 0, 512, 0, 0},
    {"RAM:#?", NULL, 0, 512, 0, 0},
    {"SYS:mt/a", NULL, 0, 8, 0, 0},
    {"SYS:mt/a", NULL, 0, 9, 0, 0},
    {"SYS:mt/a", NULL, 0, 10, 0, 0},
    {"sys:MT/SUB", NULL, 1, 512, 0, 0},
    {"SYS:mt/#?.info", NULL, 1, 512, 0, 0},
    {"SYS:mt/s#?", NULL, 1, 512, 0, 0},
    {"SYS:mt/#?/#?", NULL, 0, 512, 0, 0},
    {"SYS:mt//mt/a", NULL, 0, 512, 0, 0},
    {"SYS:mt/sub/", NULL, 0, 512, 0, 0},
    {NULL, NULL, 0, 0, 0, 0}};

static void dump(int c, int n, const char *call, int32 rc, struct AnchorPath *ap)
{
    fprintf(out, "%d.%d %s rc=%ld fl=%lx", c, n, call, (long)rc, (unsigned long)(ap->ap_Flags & 0x1ff));
    if (rc && rc != ERROR_BREAK) {
        fprintf(out, "\n");
        return;
    }
    if (ap->ap_Strlen) {
        fprintf(out, " buf=[%s]", ap->ap_Buffer);
    }
    struct FileInfoBlock *f = &ap->ap_Info;
    fprintf(out, " fib=[%ld %s %lx %lu %lu %ld/%ld/%ld %s]", (long)f->fib_DirEntryType, f->fib_FileName,
            (unsigned long)f->fib_Protection, (unsigned long)f->fib_Size, (unsigned long)f->fib_NumBlocks,
            (long)f->fib_Date.ds_Days, (long)f->fib_Date.ds_Minute, (long)f->fib_Date.ds_Tick, f->fib_Comment);
    struct ExamineData *d = ap->ap_ExData;
    if (d) {
        fprintf(out, " exd=[%lx %lld %s %s %s %lx]", (unsigned long)d->Type, (long long)d->FileSize, d->Name,
                d->Comment, d->Link ? d->Link : "-", (unsigned long)d->Protection);
    }
    int depth = 0;
    for (struct AChain *a = ap->ap_Base; a && depth < 50; a = a->an_Child) {
        depth++;
    }
    char cd[512] = "-";
    if (ap->ap_Current && ap->ap_Current->an_Lock) {
        IDOS->NameFromLock(ap->ap_Current->an_Lock, cd, sizeof cd);
    }
    fprintf(out, " depth=%d cd=[%s] an=", depth, cd);
    for (struct AChain *a = ap->ap_Base; a && depth-- > 0; a = a->an_Child) {
        /* legacy V40 layout: an_Info (a FileInfoBlock) after an_Lock */
        struct FileInfoBlock *ai = (struct FileInfoBlock *)((uint8 *)a + 12);
        fprintf(out, "[%ld %s]", (long)ai->fib_DirEntryType, ai->fib_FileName);
    }
    fprintf(out, "\n");
}

static void run_case(int c, const struct Case *k)
{
    struct AnchorPath *ap = k->strlen
        ? IDOS->AllocDosObjectTags(DOS_ANCHORPATH, ADO_Strlen, k->strlen, ADO_Mask, SIGBREAKF_CTRL_C, TAG_END)
        : IDOS->AllocDosObjectTags(DOS_ANCHORPATH, ADO_Mask, SIGBREAKF_CTRL_C, TAG_END);
    if (!ap) {
        fprintf(out, "%d no anchor\n", c);
        return;
    }
    BPTR cdl = 0, old = 0;
    if (k->cd) {
        cdl = IDOS->Lock(k->cd, SHARED_LOCK);
        old = IDOS->SetCurrentDir(cdl);
    }
    fprintf(out, "%d case [%s] cd=%s dodir=%d strlen=%d aps=%lu break=%d reuse=%d\n", c, k->pat, k->cd ? k->cd : "-",
            k->dodir, k->strlen, (unsigned long)ap->ap_Strlen, k->breakat, k->reuse);
    int32 rc = IDOS->MatchFirst(k->pat, ap);
    int32 err = rc ? IDOS->IoErr() : 0;
    dump(c, 0, "first", rc, ap);
    if (rc) {
        fprintf(out, "%d.0 ioerr=%ld\n", c, (long)err);
    }
    if (k->reuse) {
        rc = IDOS->MatchFirst(k->pat, ap);
        dump(c, 0, "first2", rc, ap);
    }
    int n = 1, dirs = 0;
    while (!rc && n < 2000) {
        if (ap->ap_Info.fib_DirEntryType > 0 && !(ap->ap_Flags & APF_DIDDIR)) {
            dirs++;
            if (k->dodir == 1 || (k->dodir == 2 && (dirs & 1))) {
                ap->ap_Flags |= APF_DODIR;
            }
        }
        ap->ap_Flags &= ~APF_DIDDIR;
        if (k->breakat && n == k->breakat) {
            IExec->SetSignal(SIGBREAKF_CTRL_C, SIGBREAKF_CTRL_C);
        }
        rc = IDOS->MatchNext(ap);
        dump(c, n, "next", rc, ap);
        if (rc == ERROR_BREAK) {
            fprintf(out, "%d.%d found=%lx\n", c, n, (unsigned long)ap->ap_FoundBreak);
            IExec->SetSignal(0, SIGBREAKF_CTRL_C);
            rc = IDOS->MatchNext(ap);
            dump(c, n, "afterbreak", rc, ap);
        }
        n++;
    }
    IDOS->MatchEnd(ap);
    fprintf(out, "%d end base=%s current=%s\n", c, ap->ap_Base ? "set" : "null", ap->ap_Current ? "set" : "null");
    IDOS->MatchEnd(ap);
    if (k->cd) {
        IDOS->SetCurrentDir(old);
        IDOS->UnLock(cdl);
    }
    IDOS->FreeDosObject(DOS_ANCHORPATH, ap);
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "setup")) {
        setup();
        return 0;
    }
    if (argc < 3 || strcmp(argv[1], "run")) {
        printf("usage: matchtrace setup | run FILE\n");
        return 20;
    }
    out = fopen(argv[2], "w");
    if (!out) {
        return 20;
    }
    for (int c = 0; cases[c].pat; c++) {
        run_case(c, &cases[c]);
    }
    fclose(out);
    printf("trace written\n");
    return 0;
}
