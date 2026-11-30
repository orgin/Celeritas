/*
 * modtest: runs the calls that change the disk with ordinary and unusual
 * arguments and prints each result, the error and what the object looks
 * like afterwards, to compare two implementations line by line. Uses the
 * matchtrace fixture (SYS:mt).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>

static void state(const char *name)
{
    struct ExamineData *d = IDOS->ExamineObjectTags(EX_StringNameInput, name, TAG_END);
    if (!d) {
        printf("    [%s] missing (%ld)\n", name, (long)IDOS->IoErr());
        return;
    }
    printf("    [%s] type %lx size %lld prot %lx comment [%s] date %ld/%ld/%ld\n", name, (unsigned long)d->Type,
           (long long)d->FileSize, (unsigned long)d->Protection, d->Comment, (long)d->Date.ds_Days,
           (long)d->Date.ds_Minute, (long)d->Date.ds_Tick);
    IDOS->FreeDosObject(DOS_EXAMINEDATA, d);
}

#define R(label, call)                                                                    \
    do {                                                                                  \
        IDOS->SetIoErr(0);                                                                \
        long r = (long)(call);                                                            \
        printf("%-40s rc=%s err=%ld\n", label, r ? "ok" : "0", r ? 0L : (long)IDOS->IoErr()); \
    } while (0)

static BPTR wfile(const char *name, int32 mode, const char *data)
{
    BPTR f = IDOS->Open(name, mode);
    printf("%-40s %s err=%ld\n", name, f ? "open" : "fail", f ? 0L : (long)IDOS->IoErr());
    if (f && data) {
        printf("    write %ld\n", (long)IDOS->Write(f, data, strlen(data)));
    }
    return f;
}

int main(void)
{
    struct DateStamp ds = {17002, 7, 9};
    char longc[120];
    memset(longc, 'c', sizeof longc - 1);
    longc[sizeof longc - 1] = 0;
    R("SetProtection a", IDOS->SetProtection("SYS:mt/a", 0x10));
    state("SYS:mt/a");
    R("SetProtection missing", IDOS->SetProtection("SYS:mt/nothing", 0));
    R("SetProtection missing dir", IDOS->SetProtection("SYS:mt/nodir/x", 0));
    R("SetProtection through a file", IDOS->SetProtection("SYS:mt/a/x", 0));
    R("SetProtection dir", IDOS->SetProtection("SYS:mt/sub", 0x20));
    state("SYS:mt/sub");
    R("SetProtection slink", IDOS->SetProtection("SYS:mt/slink", 0x40));
    R("SetProtection trailing /", IDOS->SetProtection("SYS:mt/sub/", 0));
    R("SetComment a", IDOS->SetComment("SYS:mt/a", "hello"));
    R("SetComment a too long", IDOS->SetComment("SYS:mt/a", longc));
    state("SYS:mt/a");
    R("SetDate a", IDOS->SetDate("SYS:mt/a", &ds));
    state("SYS:mt/a");
    R("SetDate via slink path", IDOS->SetDate("SYS:mt/slink/x", &ds));
    state("SYS:mt/sub/x");
    R("CreateDir nd", IDOS->CreateDir("SYS:mt/nd"));
    R("CreateDir nd again", IDOS->CreateDir("SYS:mt/nd"));
    R("CreateDir under file", IDOS->CreateDir("SYS:mt/a/nd"));
    R("CreateDir missing parent", IDOS->CreateDir("SYS:mt/nop/nd"));
    state("SYS:mt/nd");
    R("Delete missing", IDOS->Delete("SYS:mt/nothing"));
    R("Delete non-empty dir", IDOS->Delete("SYS:mt/sub"));
    {
        BPTR l = IDOS->Lock("SYS:mt/k2", SHARED_LOCK);
        R("Delete locked file", IDOS->Delete("SYS:mt/k2"));
        IDOS->UnLock(l);
    }
    R("Delete nd (empty dir, locked by CreateDir)", IDOS->Delete("SYS:mt/nd"));
    R("Rename a -> a2", IDOS->Rename("SYS:mt/a", "SYS:mt/a2"));
    state("SYS:mt/a");
    state("SYS:mt/a2");
    R("Rename a2 -> sub/a", IDOS->Rename("SYS:mt/a2", "SYS:mt/sub/a"));
    R("Rename sub/a -> a", IDOS->Rename("SYS:mt/sub/a", "SYS:mt/a"));
    R("Rename to existing", IDOS->Rename("SYS:mt/a", "SYS:mt/k2"));
    R("Rename missing", IDOS->Rename("SYS:mt/nothing", "SYS:mt/x"));
    R("Rename across volumes", IDOS->Rename("SYS:mt/a", "RAM:a"));
    R("Rename dir into itself", IDOS->Rename("SYS:mt/sub", "SYS:mt/sub/deep/s"));
    state("SYS:mt/a");
    BPTR f = wfile("SYS:mt/nf NEWFILE", MODE_NEWFILE, NULL);
    IDOS->Close(f);
    f = wfile("SYS:mt/nf", MODE_NEWFILE, "hello world");
    {
        BPTR g = IDOS->Open("SYS:mt/nf", MODE_NEWFILE);
        printf("    second NEWFILE while open: %s err=%ld\n", g ? "open" : "fail", g ? 0L : (long)IDOS->IoErr());
        if (g) {
            IDOS->Close(g);
        }
        g = IDOS->Open("SYS:mt/nf", MODE_OLDFILE);
        printf("    OLDFILE while NEWFILE open: %s err=%ld\n", g ? "open" : "fail", g ? 0L : (long)IDOS->IoErr());
        if (g) {
            IDOS->Close(g);
        }
    }
    IDOS->Close(f);
    state("SYS:mt/nf");
    f = wfile("SYS:mt/nf", MODE_READWRITE, "HE");
    IDOS->Close(f);
    state("SYS:mt/nf");
    f = wfile("SYS:mt/rw", MODE_READWRITE, "rw");
    IDOS->Close(f);
    state("SYS:mt/rw");
    f = wfile("SYS:mt/sub", MODE_NEWFILE, NULL);
    if (f) {
        IDOS->Close(f);
    }
    IDOS->SetProtection("SYS:mt/rw", 0x4);
    f = wfile("SYS:mt/rw", MODE_NEWFILE, NULL);
    if (f) {
        IDOS->Close(f);
    }
    IDOS->SetProtection("SYS:mt/rw", 0x1);
    R("Delete delete-protected", IDOS->Delete("SYS:mt/rw"));
    IDOS->SetProtection("SYS:mt/rw", 0);
    f = wfile("SYS:mt/slink/sl", MODE_NEWFILE, "via link");
    if (f) {
        IDOS->Close(f);
    }
    state("SYS:mt/sub/sl");
    {
        BPTR l = IDOS->Lock("SYS:mt", SHARED_LOCK);
        BPTR old = IDOS->SetCurrentDir(l);
        f = wfile("rel", MODE_NEWFILE, "relative");
        if (f) {
            IDOS->Close(f);
        }
        R("SetComment relative", IDOS->SetComment("rel", "rc"));
        R("Rename relative", IDOS->Rename("rel", "sub/rel"));
        R("Delete relative", IDOS->Delete("sub/rel"));
        R("CreateDir colon", IDOS->CreateDir(":mt/cd"));
        R("Delete colon", IDOS->Delete(":mt/cd"));
        IDOS->SetCurrentDir(old);
        IDOS->UnLock(l);
    }
    R("Delete nf", IDOS->Delete("SYS:mt/nf"));
    R("Delete rw", IDOS->Delete("SYS:mt/rw"));
    R("Delete sub/sl", IDOS->Delete("SYS:mt/sub/sl"));
    state("SYS:mt/nf");
    return 0;
}
