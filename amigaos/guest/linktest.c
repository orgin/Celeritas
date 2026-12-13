/*
 * linktest: soft and hard links as a file manager copies and moves them.
 * Makes links with MakeLink(), then prints what each way of looking at
 * them gives: ExamineObject with EX_RawStringNameInput (the link itself)
 * and with EX_StringNameInput (followed), Lock + examine, ReadSoftLink()
 * and an ExamineDir() listing. Then copies the links as links (to the
 * same volume and to RAM:), renames and deletes them. Run it on FFS and
 * on celfs and compare the outputs: they must be the same.
 *
 *   linktest DIR        DIR: a drawer on the volume under test (made anew)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>

static char base[256];

static const char *P(const char *rel)
{
    static char buf[4][512];
    static int i;
    i = (i + 1) & 3;
    snprintf(buf[i], sizeof buf[i], "%s/%s", base, rel);
    return buf[i];
}

static const char *kind(uint32 t)
{
    if ((t & FSO_TYPE_MASK) == FSO_TYPE_SOFTLINK) {
        return "SOFT";
    }
    if (t & FSOF_LINK) {
        return (t & FSO_TYPE_MASK) == FSO_TYPE_DIRECTORY ? "HDIR" : "HFILE";
    }
    switch (t & FSO_TYPE_MASK) {
    case FSO_TYPE_FILE:
        return "FILE";
    case FSO_TYPE_DIRECTORY:
        return "DIR";
    default:
        return "OTHER";
    }
}

static void exd(const char *what, const char *name, struct ExamineData *d)
{
    if (!d) {
        printf("%-7s %-14s FAIL %ld\n", what, name, (long)IDOS->IoErr());
        return;
    }
    printf("%-7s %-14s %-5s %08lx size %lld prot %08lx name '%s' link '%s'\n", what, name, kind(d->Type),
           (unsigned long)d->Type,
           (long long)(EXD_IS_FILE(d) ? d->FileSize : -1), (unsigned long)d->Protection, d->Name,
           d->Link ? d->Link : "");
    IDOS->FreeDosObject(DOS_EXAMINEDATA, d);
}

static void look(const char *rel)
{
    const char *p = P(rel);
    exd("raw", rel, IDOS->ExamineObjectTags(EX_RawStringNameInput, p, TAG_END));
    exd("follow", rel, IDOS->ExamineObjectTags(EX_StringNameInput, p, TAG_END));
    BPTR l = IDOS->Lock(p, SHARED_LOCK);
    if (l) {
        exd("lock", rel, IDOS->ExamineObjectTags(EX_LockInput, l, TAG_END));
        IDOS->UnLock(l);
    } else {
        printf("%-7s %-14s FAIL %ld\n", "lock", rel, (long)IDOS->IoErr());
    }
    /* ReadSoftLink on the link's own drawer */
    char dir[512], buf[512];
    snprintf(dir, sizeof dir, "%s", p);
    *IDOS->PathPart(dir) = 0;
    BPTR dl = IDOS->Lock(dir, SHARED_LOCK);
    if (dl) {
        struct Lock *fl = BADDR(dl);
        buf[0] = 0;
        int32 r = IDOS->ReadSoftLink(fl->fl_Port, dl, IDOS->FilePart(p), buf, sizeof buf);
        if (r >= 0) {
            printf("%-7s %-14s rc %ld '%s'\n", "readsl", rel, (long)r, buf);
        } else {
            printf("%-7s %-14s rc %ld err %ld\n", "readsl", rel, (long)r, (long)IDOS->IoErr());
        }
        IDOS->UnLock(dl);
    }
}

static void listing(const char *rel)
{
    APTR ctx = IDOS->ObtainDirContextTags(EX_StringNameInput, P(rel), EX_DataFields, EXF_ALL, TAG_END);
    if (!ctx) {
        printf("dir     %-14s FAIL %ld\n", rel, (long)IDOS->IoErr());
        return;
    }
    /* sorted by name, so that the order of the directory doesn't matter */
    char lines[32][200];
    int n = 0;
    struct ExamineData *d;
    while (n < 32 && (d = IDOS->ExamineDir(ctx))) {
        snprintf(lines[n++], sizeof lines[0], "dir     %-14s %-5s %-10s link '%s'", rel, kind(d->Type), d->Name,
                 d->Link ? d->Link : "");
    }
    IDOS->ReleaseDirContext(ctx);
    for (int i = 0; i < n; i++) {
        for (int j = i + 1; j < n; j++) {
            if (strcmp(lines[j], lines[i]) < 0) {
                char t[200];
                strcpy(t, lines[i]);
                strcpy(lines[i], lines[j]);
                strcpy(lines[j], t);
            }
        }
    }
    for (int i = 0; i < n; i++) {
        printf("%s\n", lines[i]);
    }
}

#define R(label, call)                                                                     \
    do {                                                                                   \
        IDOS->SetIoErr(0);                                                                 \
        long r_ = (long)(call);                                                            \
        printf("%-36s rc=%s err=%ld\n", label, r_ ? "ok" : "0", r_ ? 0L : (long)IDOS->IoErr()); \
    } while (0)

static void wipe(const char *dir)
{
    char cmd[600];
    snprintf(cmd, sizeof cmd, "C:Delete >NIL: \"%s\" ALL QUIET FORCE", dir);
    IDOS->SystemTags(cmd, TAG_END);
}

static void hardlink(const char *link, const char *target)
{
    BPTR t = IDOS->Lock(P(target), SHARED_LOCK);
    char label[100];
    snprintf(label, sizeof label, "hardlink %s -> %s", link, target);
    R(label, t && IDOS->MakeLink(P(link), (APTR)t, LINK_HARD));
    if (t) {
        IDOS->UnLock(t);
    }
}

static void softlink(const char *link, const char *where, const char *text)
{
    char label[100];
    snprintf(label, sizeof label, "softlink %s -> %s", link, text);
    R(label, IDOS->MakeLink(where, (APTR)text, LINK_SOFT));
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        printf("usage: linktest DIR\n");
        return 20;
    }
    snprintf(base, sizeof base, "%s", argv[1]);
    wipe(base);
    wipe("RAM:lt");
    BPTR l = IDOS->CreateDir(base);
    IDOS->UnLock(l);
    IDOS->UnLock(IDOS->CreateDir(P("src")));
    IDOS->UnLock(IDOS->CreateDir(P("dst")));
    IDOS->UnLock(IDOS->CreateDir(P("src/tdir")));
    IDOS->UnLock(IDOS->CreateDir("RAM:lt"));
    BPTR f = IDOS->Open(P("src/target.txt"), MODE_NEWFILE);
    if (!f) {
        printf("FAIL cannot create %s (%ld)\n", P("src/target.txt"), (long)IDOS->IoErr());
        return 20;
    }
    IDOS->Write(f, "target data\n", 12);
    IDOS->Close(f);

    printf("== make\n");
    char abs[512];
    snprintf(abs, sizeof abs, "%s", P("src/target.txt"));
    softlink("src/sl", P("src/sl"), abs);
    softlink("src/srel", P("src/srel"), "target.txt");
    softlink("src/sdir", P("src/sdir"), "tdir");
    softlink("src/snone", P("src/snone"), "nothing");
    hardlink("src/hl", "src/target.txt");
    hardlink("src/hd", "src/tdir");
    printf("== look\n");
    const char *names[] = {"src/target.txt", "src/sl", "src/srel", "src/sdir", "src/snone", "src/hl", "src/hd"};
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
        look(names[i]);
    }
    listing("src");

    printf("== copy as links (same volume)\n");
    softlink("dst/sl", P("dst/sl"), abs);
    softlink("dst/srel", P("dst/srel"), abs);
    hardlink("dst/hl", "src/hl");
    look("dst/sl");
    look("dst/srel");
    look("dst/hl");
    listing("dst");
    printf("== the same names again (must fail: object exists)\n");
    softlink("dst/sl", P("dst/sl"), abs);
    hardlink("dst/hl", "src/hl");

    printf("== copy as links (RAM:)\n");
    softlink("RAM:lt/sl", "RAM:lt/sl", abs);
    {
        BPTR t = IDOS->Lock(P("src/hl"), SHARED_LOCK);
        R("hardlink RAM:lt/hl (other volume)", t && IDOS->MakeLink("RAM:lt/hl", (APTR)t, LINK_HARD));
        if (t) {
            IDOS->UnLock(t);
        }
    }
    exd("raw", "RAM:lt/sl", IDOS->ExamineObjectTags(EX_RawStringNameInput, "RAM:lt/sl", TAG_END));

    printf("== rename and delete links\n");
    R("rename src/srel -> dst/srel2", IDOS->Rename(P("src/srel"), P("dst/srel2")));
    look("dst/srel2");
    R("rename dst/hl -> dst/hl2", IDOS->Rename(P("dst/hl"), P("dst/hl2")));
    look("dst/hl2");
    R("delete dst/sl", IDOS->Delete(P("dst/sl")));
    look("src/target.txt");
    R("delete src/target.txt (hard links left)", IDOS->Delete(P("src/target.txt")));
    look("src/hl");
    look("dst/hl2");
    listing("src");
    listing("dst");
    wipe("RAM:lt");
    wipe(base);
    printf("== done\n");
    return 0;
}
