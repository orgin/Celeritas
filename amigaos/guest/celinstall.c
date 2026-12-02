/*
 * CelInstall: installs the Celeritas guest parts from the drawer it is in,
 * or takes them out again.
 *
 *   CelInstall            install (again: updates the files)
 *   CelInstall UNINSTALL  restore S:Network-Startup, delete the files
 *
 * Installing copies Libs/#?.library to SYS:Celeritas/ and C/CelProbe and
 * C/celeritasprobe to C:, and changes S:Network-Startup once (a copy of
 * the original is kept as S:Network-Startup.pre-celeritas): CelProbe runs
 * first, and each line that starts Roadshow (AddNetInterface) runs only
 * when CelProbe reports no Celeritas network device (return code 5). The
 * same disk then still boots on QEMU without Celeritas: CelProbe returns 5,
 * Roadshow starts as before, and the Celeritas libraries do not start.
 *
 * 1.1: also S:Startup-Sequence (original kept as
 * S:Startup-Sequence.pre-celeritas): C:CelProbe right before the line that
 * mounts DEVS:DOSDrivers, so the Celeritas bsdsocket.library is in memory
 * before a handler started at mount (sftp-handler, webdav-handler) or
 * S:User-Startup opens bsdsocket.library; otherwise Roadshow's is loaded
 * first and exec hands that one out.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <ctype.h>
#include <string.h>
#include <strings.h>
#include <proto/exec.h>
#include <proto/dos.h>

#define VSTRING "CelInstall 1.1 (2.12.2026)"
static const char __attribute__((used)) verstag[] = "$VER: " VSTRING;

#define NS "S:Network-Startup"
#define NS_BACKUP "S:Network-Startup.pre-celeritas"
#define SS "S:Startup-Sequence"
#define SS_BACKUP "S:Startup-Sequence.pre-celeritas"
#define MARK "; Celeritas: CelProbe"

static const char *libs[] = { "bsdsocket.library", "celaccel.library", "celdt.library" };
static const char *cmds[] = { "CelProbe", "celeritasprobe" };

static int exists(const char *path)
{
    BPTR l = IDOS->Lock(path, SHARED_LOCK);
    if (l) {
        IDOS->UnLock(l);
    }
    return l != 0;
}

static int copy_file(const char *from, const char *to)
{
    BPTR in = IDOS->Open(from, MODE_OLDFILE);
    if (!in) {
        printf("  cannot read %s\n", from);
        return 0;
    }
    BPTR out = IDOS->Open(to, MODE_NEWFILE);
    if (!out) {
        printf("  cannot write %s\n", to);
        IDOS->Close(in);
        return 0;
    }
    static char buf[32768];
    int32 n;
    int ok = 1;
    while ((n = IDOS->Read(in, buf, sizeof buf)) > 0) {
        if (IDOS->Write(out, buf, n) != n) {
            ok = 0;
            break;
        }
    }
    if (n < 0) {
        ok = 0;
    }
    IDOS->Close(in);
    IDOS->Close(out);
    if (ok) {
        IDOS->SetProtection(to, 0); /* rwed, as a fresh file */
        printf("  %s\n", to);
    } else {
        printf("  copying %s failed\n", to);
    }
    return ok;
}

/* the whole file as a NUL-terminated string (AllocVec), or NULL */
static char *read_text(const char *path)
{
    BPTR f = IDOS->Open(path, MODE_OLDFILE);
    if (!f) {
        return NULL;
    }
    int64 size = IDOS->GetFileSize(f);
    char *t = size >= 0 && size < 1000000 ? IExec->AllocVecTags(size + 1, AVT_ClearWithValue, 0, TAG_DONE) : NULL;
    if (t && IDOS->Read(f, t, size) != size) {
        IExec->FreeVec(t);
        t = NULL;
    }
    IDOS->Close(f);
    return t;
}

static int write_text(const char *path, const char *t)
{
    BPTR f = IDOS->Open(path, MODE_NEWFILE);
    if (!f) {
        return 0;
    }
    int32 len = strlen(t);
    int ok = IDOS->Write(f, t, len) == len;
    IDOS->Close(f);
    if (ok) {
        IDOS->SetProtection(path, EXDF_SCRIPT); /* a script (s, rwed), as before */
    }
    return ok;
}

static int patch_startup(void)
{
    char *t = read_text(NS);
    if (!t) {
        printf("No %s: start C:CelProbe yourself before Roadshow, and Roadshow only when it returns 5.\n", NS);
        return 0;
    }
    if (strstr(t, MARK)) {
        printf("%s already runs CelProbe.\n", NS);
        IExec->FreeVec(t);
        return 1;
    }
    size_t len = strlen(t);
    char *out = IExec->AllocVecTags(len * 2 + 1024, AVT_ClearWithValue, 0, TAG_DONE);
    int found = 0;
    char *o = out;
    for (char *line = t; *line;) {
        char *end = strchr(line, '\n');
        size_t l = end ? (size_t)(end - line) : strlen(line);
        const char *p = line;
        while (p < line + l && (*p == ' ' || *p == '\t')) {
            p++;
        }
        if (!strncasecmp(p, "AddNetInterface", 15)) {
            if (!found) {
                o += sprintf(o, "%s loads the Celeritas parts; Roadshow only without the\n"
                                "; Celeritas network device (CelProbe returns 5). Undo: CelInstall UNINSTALL\n"
                                "C:CelProbe >NIL:\n",
                             MARK);
            }
            found = 1;
            o += sprintf(o, "If WARN\n  %.*s\nEndIf\n", (int)(line + l - p), p);
        } else {
            memcpy(o, line, l);
            o += l;
            *o++ = '\n';
        }
        line = end ? end + 1 : line + l;
    }
    *o = 0;
    int ok = 0;
    if (!found) {
        printf("%s has no AddNetInterface line: start C:CelProbe yourself before Roadshow,\n"
               "and Roadshow only when it returns 5.\n",
               NS);
    } else if (!exists(NS_BACKUP) && !copy_file(NS, NS_BACKUP)) {
        printf("No copy of %s could be made: not changed.\n", NS);
    } else if (!write_text(NS, out)) {
        printf("Writing %s failed; the original is %s.\n", NS, NS_BACKUP);
    } else {
        printf("%s now runs CelProbe first (the original: %s).\n", NS, NS_BACKUP);
        ok = 1;
    }
    IExec->FreeVec(out);
    IExec->FreeVec(t);
    return ok;
}

/* C:CelProbe before the DOSDrivers are mounted */
static int patch_startup_sequence(void)
{
    char *t = read_text(SS);
    if (!t) {
        printf("No %s: run C:CelProbe early in your startup yourself.\n", SS);
        return 0;
    }
    if (strstr(t, MARK)) {
        printf("%s already runs CelProbe.\n", SS);
        IExec->FreeVec(t);
        return 1;
    }
    size_t len = strlen(t);
    char *out = IExec->AllocVecTags(len + 1024, AVT_ClearWithValue, 0, TAG_DONE);
    char *o = out;
    int found = 0;
    for (char *line = t; *line;) {
        char *end = strchr(line, '\n');
        size_t l = end ? (size_t)(end - line) : strlen(line);
        const char *p = line;
        while (p < line + l && (*p == ' ' || *p == '\t')) {
            p++;
        }
        char buf[256];
        snprintf(buf, sizeof buf, "%.*s", (int)(line + l - p), p);
        for (char *c = buf; *c; c++) {
            *c = tolower((unsigned char)*c);
        }
        if (!found && !strncmp(buf, "mount", 5) && strstr(buf, "dosdrivers")) {
            found = 1;
            o += sprintf(o, "%s loads the Celeritas parts before anything opens\n"
                            "; bsdsocket.library (handlers mounted below, User-Startup). Undo: CelInstall UNINSTALL\n"
                            "C:CelProbe >NIL:\n",
                         MARK);
        }
        memcpy(o, line, l);
        o += l;
        *o++ = '\n';
        line = end ? end + 1 : line + l;
    }
    *o = 0;
    int ok = 0;
    if (!found) {
        printf("%s has no \"Mount ... DOSDrivers\" line: put C:CelProbe early in it yourself.\n", SS);
    } else if (!exists(SS_BACKUP) && !copy_file(SS, SS_BACKUP)) {
        printf("No copy of %s could be made: not changed.\n", SS);
    } else if (!write_text(SS, out)) {
        printf("Writing %s failed; the original is %s.\n", SS, SS_BACKUP);
    } else {
        printf("%s now runs CelProbe before the DOSDrivers are mounted (the original: %s).\n", SS, SS_BACKUP);
        ok = 1;
    }
    IExec->FreeVec(out);
    IExec->FreeVec(t);
    return ok;
}

static int install(void)
{
    char from[300], to[300];
    printf("%s: installing the Celeritas guest parts\n", VSTRING);
    BPTR l = IDOS->CreateDir("SYS:Celeritas");
    if (l) {
        IDOS->UnLock(l);
    }
    int ok = 1;
    for (int i = 0; i < 3; i++) {
        snprintf(from, sizeof from, "PROGDIR:Libs/%s", libs[i]);
        snprintf(to, sizeof to, "SYS:Celeritas/%s", libs[i]);
        ok &= copy_file(from, to);
    }
    for (int i = 0; i < 2; i++) {
        snprintf(from, sizeof from, "PROGDIR:C/%s", cmds[i]);
        snprintf(to, sizeof to, "C:%s", cmds[i]);
        ok &= copy_file(from, to);
    }
    if (!ok) {
        printf("Some files were not copied: S:Network-Startup was not changed.\n");
        return 10;
    }
    int ns = patch_startup();
    int ss = patch_startup_sequence();
    if (!ns || !ss) {
        return 5;
    }
    printf("Done. After the next boot, celeritasprobe shows what is active.\n");
    return 0;
}

static int uninstall(void)
{
    char path[300];
    printf("%s: taking the Celeritas guest parts out\n", VSTRING);
    if (exists(NS_BACKUP)) {
        if (copy_file(NS_BACKUP, NS)) {
            IDOS->SetProtection(NS, EXDF_SCRIPT);
            IDOS->Delete(NS_BACKUP);
            printf("%s restored.\n", NS);
        }
    } else {
        printf("No %s: %s left as it is.\n", NS_BACKUP, NS);
    }
    if (exists(SS_BACKUP)) {
        if (copy_file(SS_BACKUP, SS)) {
            IDOS->SetProtection(SS, EXDF_SCRIPT);
            IDOS->Delete(SS_BACKUP);
            printf("%s restored.\n", SS);
        }
    }
    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof path, "SYS:Celeritas/%s", libs[i]);
        IDOS->Delete(path);
    }
    IDOS->Delete("SYS:Celeritas");
    for (int i = 0; i < 2; i++) {
        snprintf(path, sizeof path, "C:%s", cmds[i]);
        IDOS->Delete(path);
    }
    printf("Done. The libraries already loaded stay in memory until the next boot.\n");
    return 0;
}

int main(void)
{
    int32 args[1] = { 0 };
    struct RDArgs *rda = IDOS->ReadArgs("UNINSTALL/S", args, NULL);
    if (!rda) {
        IDOS->PrintFault(IDOS->IoErr(), "CelInstall");
        return 10;
    }
    int rc = args[0] ? uninstall() : install();
    IDOS->FreeArgs(rda);
    return rc;
}
