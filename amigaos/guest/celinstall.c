/*
 * CelInstall: installs the Celeritas guest parts from the drawer it is in,
 * or takes them out again.
 *
 *   CelInstall            install (again: updates the files)
 *   CelInstall STARTUP    only the startup file changes (the Installer
 *                         script copies the files itself)
 *   CelInstall UNINSTALL  take its lines out of the startup files and the
 *                         Kicklayout again,
 *                         delete the files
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
 * 1.2: STARTUP and KICKSTART. KICKSTART copies Kickstart/celfs.kmod to
 * SYS:Kickstart/ and adds "MODULE Kickstart/celfs.kmod" after every
 * "MODULE Kickstart/fastfilesystem" line of SYS:Kickstart/Kicklayout
 * (original kept as SYS:Kickstart/Kicklayout.pre-celeritas). Without the
 * celeritas-fs device the module does nothing.
 *
 * 1.5: C:celclip (the clipboard shared with the host) and a block in
 * S:User-Startup that runs it in the background ("Run >NIL: C:celclip",
 * between two Celeritas comment lines; the file is made when missing).
 * Uninstall takes the block out again and stops a running celclip. celclip quits at once without the
 * device, so the line is harmless on other QEMUs or real hardware.
 *
 * 1.6: KICKSTART removed (Celeritas runs only under QEMU, where the
 * Kickstart comes from a zip on the PC). UNINSTALL still deletes
 * SYS:Kickstart/celfs.kmod and restores Kicklayout.pre-celeritas that
 * older versions made.
 *
 * 1.7: the Network-Startup patch keeps CelProbe's result in a local
 * variable (CelRoadshow) that each AddNetInterface line tests; before,
 * "If WARN" before the second line tested the first interface's result,
 * so on QEMU without Celeritas only the first interface started. A file
 * patched that way is changed in place.
 *
 * 1.8: UNINSTALL takes out only CelInstall's own lines (from
 * Network-Startup, Startup-Sequence and Kicklayout) instead of copying the
 * install-time backups back over later changes, and deletes celfs.kmod
 * only when Kicklayout no longer loads it. Files are replaced through a
 * temporary file (a reset part way leaves the old one) and keep their
 * protection bits. "C:AddNetInterface" and "Run ... AddNetInterface" lines
 * are recognised too.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <ctype.h>
#include <string.h>
#include <strings.h>
#include <proto/exec.h>
#include <proto/dos.h>

#define VSTRING "CelInstall 1.8 (13.12.2026)"
static const char __attribute__((used)) verstag[] = "\0$VER: " VSTRING; /* a string of its own for strings(1) */

#define NS "S:Network-Startup"
#define NS_BACKUP "S:Network-Startup.pre-celeritas"
#define KL "SYS:Kickstart/Kicklayout"
#define KL_BACKUP "SYS:Kickstart/Kicklayout.pre-celeritas"
#define KMOD "SYS:Kickstart/celfs.kmod"
#define SS "S:Startup-Sequence"
#define SS_BACKUP "S:Startup-Sequence.pre-celeritas"
#define MARK "; Celeritas: CelProbe"
#define US "S:User-Startup"
#define US_MARK "; Celeritas: celclip"
#define US_END "; Celeritas: end of celclip\n"

static const char *libs[] = { "bsdsocket.library", "celaccel.library", "celdt.library", "celxad.library" };
static const char *cmds[] = { "CelProbe", "celeritasprobe", "celclip" };
#define NCMDS (sizeof cmds / sizeof cmds[0])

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

/*
 * The file replaced by the text: written to PATH.celtmp first, then renamed
 * over it, so that a full disk or a reset part way leaves the old file (a
 * truncated Startup-Sequence does not boot). The protection bits stay those
 * of the old file (a new one gets the script bit).
 */
static int write_text(const char *path, const char *t)
{
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s.celtmp", path);
    uint32 prot = EXDF_SCRIPT;
    struct ExamineData *ed = IDOS->ExamineObjectTags(EX_StringNameInput, path, TAG_END);
    if (ed) {
        prot = ed->Protection;
        IDOS->FreeDosObject(DOS_EXAMINEDATA, ed);
    }
    BPTR f = IDOS->Open(tmp, MODE_NEWFILE);
    if (!f) {
        return 0;
    }
    int32 len = strlen(t);
    int ok = IDOS->Write(f, t, len) == len;
    ok &= IDOS->Close(f) != DOSFALSE;
    if (!ok) {
        IDOS->Delete(tmp);
        return 0;
    }
    IDOS->Delete(path); /* Rename does not replace */
    if (!IDOS->Rename(tmp, path)) {
        printf("  %s could not be replaced; the new text is in %s\n", path, tmp);
        return 0;
    }
    IDOS->SetProtection(path, prot);
    return 1;
}

/* the line's command, lower case, without leading blanks and a "C:" */
static void line_cmd(const char *line, size_t l, char *buf, size_t size)
{
    const char *p = line;
    while (p < line + l && (*p == ' ' || *p == '\t')) {
        p++;
    }
    snprintf(buf, size, "%.*s", (int)(line + l - p), p);
    for (char *c = buf; *c; c++) {
        *c = tolower((unsigned char)*c);
    }
    if (!strncmp(buf, "c:", 2)) {
        memmove(buf, buf + 2, strlen(buf + 2) + 1);
    }
}

/* a line that starts Roadshow: AddNetInterface, C:AddNetInterface, or
   Run ... AddNetInterface */
static int is_addnet(const char *line, size_t l)
{
    char buf[256];
    line_cmd(line, l, buf, sizeof buf);
    return !strncmp(buf, "addnetinterface", 15) ||
           (!strncmp(buf, "run", 3) && (buf[3] == ' ' || buf[3] == '\t') && strstr(buf, "addnetinterface"));
}

static char *put(char *o, const char *s)
{
    size_t n = strlen(s);
    memcpy(o, s, n);
    return o + n;
}

/*
 * A Network-Startup patched by CelInstall 1.6 or older: "If WARN" before
 * each AddNetInterface line, so from the second one on it tested the line
 * before, not CelProbe. Changed in place (later edits stay): CelProbe's
 * result goes to a variable after its line, and each test uses it.
 */
static int fix_old_patch(const char *t)
{
    static const char probe[] = "C:CelProbe >NIL:\n";
    static const char old[] = "If WARN\n  AddNetInterface";
    static const char set[] = "If WARN\n  Set CelRoadshow 1\nElse\n  Set CelRoadshow 0\nEndIf\n";
    static const char test[] = "If $CelRoadshow EQ 1\n  AddNetInterface";
    const char *pr = strstr(t, probe);
    if (!pr || !strstr(t, old) || strstr(t, "CelRoadshow")) {
        printf("%s already runs CelProbe.\n", NS);
        return 1;
    }
    size_t len = strlen(t);
    char *out = IExec->AllocVecTags(len * 2 + 256, AVT_ClearWithValue, 0, TAG_DONE);
    if (!out) {
        return 0;
    }
    char *o = out;
    for (const char *p = t; *p;) {
        if (p == pr) {
            o = put(o, probe);
            o = put(o, set);
            p += sizeof probe - 1;
        } else if (!strncmp(p, old, sizeof old - 1) && (p == t || p[-1] == '\n')) {
            o = put(o, test);
            p += sizeof old - 1;
        } else {
            *o++ = *p++;
        }
    }
    *o = 0;
    int ok = write_text(NS, out);
    printf(ok ? "%s: each AddNetInterface line now tests CelProbe's result (not the line before).\n"
              : "Writing %s failed.\n",
           NS);
    IExec->FreeVec(out);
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
        int r = fix_old_patch(t);
        IExec->FreeVec(t);
        return r;
    }
    size_t len = strlen(t);
    char *out = IExec->AllocVecTags(len * 2 + 1024, AVT_ClearWithValue, 0, TAG_DONE);
    if (!out) {
        IExec->FreeVec(t);
        printf("Not enough memory for %s.\n", NS);
        return 0;
    }
    int found = 0;
    char *o = out;
    for (char *line = t; *line;) {
        char *end = strchr(line, '\n');
        size_t l = end ? (size_t)(end - line) : strlen(line);
        const char *p = line;
        while (p < line + l && (*p == ' ' || *p == '\t')) {
            p++;
        }
        if (is_addnet(p, line + l - p)) {
            if (!found) {
                /* CelProbe's result in a variable: each interface line
                   tests it (a second "If WARN" would test the line before) */
                o += sprintf(o, "%s loads the Celeritas parts; Roadshow only without the\n"
                                "; Celeritas network device (CelProbe returns 5). Undo: CelInstall UNINSTALL\n"
                                "C:CelProbe >NIL:\n"
                                "If WARN\n  Set CelRoadshow 1\nElse\n  Set CelRoadshow 0\nEndIf\n",
                             MARK);
            }
            found = 1;
            o += sprintf(o, "If $CelRoadshow EQ 1\n  %.*s\nEndIf\n", (int)(line + l - p), p);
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
    if (!out) {
        IExec->FreeVec(t);
        printf("Not enough memory for %s.\n", SS);
        return 0;
    }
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

/* the celclip block at the end of S:User-Startup (the file made if missing) */
static int patch_user_startup(void)
{
    char *t = read_text(US);
    if (t && strstr(t, US_MARK)) {
        printf("%s already starts celclip.\n", US);
        IExec->FreeVec(t);
        return 1;
    }
    size_t len = t ? strlen(t) : 0;
    char *out = IExec->AllocVecTags(len + 512, AVT_ClearWithValue, 0, TAG_DONE);
    if (!out) {
        IExec->FreeVec(t);
        printf("Not enough memory for %s.\n", US);
        return 0;
    }
    if (len) {
        memcpy(out, t, len);
        if (out[len - 1] != '\n') {
            out[len++] = '\n';
        }
    }
    sprintf(out + len, "%s shares the clipboard with the host (quits at once without\n"
                       "; the Celeritas device). Undo: CelInstall UNINSTALL\n"
                       "Run >NIL: C:celclip\n%s",
            US_MARK, US_END);
    int ok = write_text(US, out);
    printf(ok ? "%s now starts celclip.\n" : "Writing %s failed: start C:celclip yourself.\n", US);
    IExec->FreeVec(out);
    IExec->FreeVec(t);
    return ok;
}

/* the celclip block out of S:User-Startup again, and a running celclip stopped */
static void unpatch_user_startup(void)
{
    IExec->Forbid();
    struct MsgPort *mp = IExec->FindPort("celclip");
    if (mp) {
        IExec->Signal(mp->mp_SigTask, SIGBREAKF_CTRL_C);
    }
    IExec->Permit();
    char *t = read_text(US);
    char *a = t ? strstr(t, US_MARK) : NULL;
    char *b = a ? strstr(a, US_END) : NULL;
    if (b) {
        memmove(a, b + strlen(US_END), strlen(b + strlen(US_END)) + 1);
        if (write_text(US, t)) {
            printf("%s no longer starts celclip.\n", US);
        }
    }
    IExec->FreeVec(t);
}

/*
 * UNINSTALL: CelInstall's lines out of a startup file again, the rest (OS
 * updates and the user's edits since the install) left as it is: the
 * marked block (its comment lines, C:CelProbe, the CelRoadshow variable)
 * and the If/EndIf around each line that starts Roadshow. Returns 1 when
 * the file has none of them now.
 */
static int unpatch_startup(const char *path)
{
    static const char set[] = "If WARN\n  Set CelRoadshow 1\nElse\n  Set CelRoadshow 0\nEndIf\n";
    char *t = read_text(path);
    if (!t || !strstr(t, MARK)) {
        IExec->FreeVec(t);
        return 1;
    }
    char *out = IExec->AllocVecTags(strlen(t) + 1, AVT_ClearWithValue, 0, TAG_DONE);
    if (!out) {
        IExec->FreeVec(t);
        return 0;
    }
    char *o = out;
    int block = 0;
    for (const char *p = t; *p;) {
        const char *end = strchr(p, '\n');
        size_t l = end ? (size_t)(end - p) : strlen(p);
        const char *next = end ? end + 1 : p + l;
        char cmd[256];
        line_cmd(p, l, cmd, sizeof cmd);
        if (!strncmp(p, MARK, strlen(MARK))) {
            block = 1;
            p = next;
            continue;
        }
        if (block) {
            block = 0;
            if (cmd[0] == ';') {
                block = 1; /* the block's comment lines */
                p = next;
                continue;
            }
            if (!strncmp(cmd, "celprobe", 8)) {
                p = next;
                if (!strncmp(p, set, sizeof set - 1)) {
                    p += sizeof set - 1;
                }
                continue;
            }
        }
        /* If $CelRoadshow EQ 1 (or If WARN) / a Roadshow line / EndIf */
        if ((!strcmp(cmd, "if $celroadshow eq 1") || !strcmp(cmd, "if warn")) && end) {
            const char *l2 = next, *e2 = strchr(l2, '\n');
            const char *l3 = e2 ? e2 + 1 : NULL;
            const char *e3 = l3 ? strchr(l3, '\n') : NULL;
            char c3[32] = "";
            if (l3) {
                line_cmd(l3, e3 ? (size_t)(e3 - l3) : strlen(l3), c3, sizeof c3);
            }
            if (e2 && is_addnet(l2, e2 - l2) && !strcmp(c3, "endif")) {
                const char *q = l2;
                while (q < e2 && (*q == ' ' || *q == '\t')) {
                    q++;
                }
                memcpy(o, q, e2 - q);
                o += e2 - q;
                *o++ = '\n';
                p = e3 ? e3 + 1 : l3 + strlen(l3);
                continue;
            }
        }
        memcpy(o, p, l);
        o += l;
        if (end) {
            *o++ = '\n';
        }
        p = next;
    }
    *o = 0;
    int ok = !strstr(out, MARK) && write_text(path, out);
    printf(ok ? "%s: the Celeritas lines taken out.\n" : "%s: the Celeritas lines could not be taken out.\n", path);
    IExec->FreeVec(out);
    IExec->FreeVec(t);
    return ok;
}

/* the "MODULE Kickstart/celfs.kmod" lines (CelInstall 1.2-1.5 KICKSTART)
   out of Kicklayout; 1: none left */
static int unpatch_kicklayout(void)
{
    char *t = read_text(KL);
    if (!t || !strstr(t, "celfs.kmod")) {
        IExec->FreeVec(t);
        return 1;
    }
    char *out = IExec->AllocVecTags(strlen(t) + 1, AVT_ClearWithValue, 0, TAG_DONE);
    char *o = out;
    for (const char *p = t; out && *p;) {
        const char *end = strchr(p, '\n');
        size_t l = end ? (size_t)(end - p) : strlen(p);
        char cmd[256];
        line_cmd(p, l, cmd, sizeof cmd);
        if (!(strncmp(cmd, "module", 6) == 0 && strstr(cmd, "celfs.kmod"))) {
            memcpy(o, p, l);
            o += l;
            if (end) {
                *o++ = '\n';
            }
        }
        p = end ? end + 1 : p + l;
    }
    int ok = out && write_text(KL, out);
    printf(ok ? "%s: the celfs.kmod lines taken out.\n" : "%s: the celfs.kmod lines could not be taken out.\n", KL);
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
    for (size_t i = 0; i < sizeof libs / sizeof libs[0]; i++) {
        snprintf(from, sizeof from, "PROGDIR:Libs/%s", libs[i]);
        snprintf(to, sizeof to, "SYS:Celeritas/%s", libs[i]);
        ok &= copy_file(from, to);
    }
    for (size_t i = 0; i < NCMDS; i++) {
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
    int us = patch_user_startup();
    if (!ns || !ss || !us) {
        return 5;
    }
    printf("Done. After the next boot, celeritasprobe shows what is active.\n");
    return 0;
}

static int uninstall(void)
{
    char path[300];
    printf("%s: taking the Celeritas guest parts out\n", VSTRING);
    /* only CelInstall's own lines come out: the .pre-celeritas copies
       are from install time and would undo every change made since */
    if (unpatch_startup(NS)) {
        IDOS->Delete(NS_BACKUP);
    }
    if (unpatch_startup(SS)) {
        IDOS->Delete(SS_BACKUP);
    }
    unpatch_user_startup();
    for (size_t i = 0; i < sizeof libs / sizeof libs[0]; i++) {
        snprintf(path, sizeof path, "SYS:Celeritas/%s", libs[i]);
        IDOS->Delete(path);
    }
    IDOS->Delete("SYS:Celeritas");
    IDOS->Delete("SYS:Celeritas.info"); /* the drawer icon the Installer makes */
    for (size_t i = 0; i < NCMDS; i++) {
        snprintf(path, sizeof path, "C:%s", cmds[i]);
        IDOS->Delete(path);
    }
    /* the module only once Kicklayout no longer loads it (a missing
       module stops the boot) */
    if (unpatch_kicklayout()) {
        IDOS->Delete(KL_BACKUP);
        if (exists(KMOD) && IDOS->Delete(KMOD)) {
            printf("%s deleted.\n", KMOD);
        }
    } else if (exists(KMOD)) {
        printf("%s kept: %s still loads it.\n", KMOD, KL);
    }
    printf("Done. The libraries already loaded stay in memory until the next boot.\n");
    return 0;
}

int main(void)
{
    int32 args[2] = { 0, 0 };
    struct RDArgs *rda = IDOS->ReadArgs("UNINSTALL/S,STARTUP/S", args, NULL);
    if (!rda) {
        IDOS->PrintFault(IDOS->IoErr(), "CelInstall");
        return 10;
    }
    int rc;
    if (args[0]) {
        rc = uninstall();
    } else if (args[1]) {
        printf("%s: startup changes\n", VSTRING);
        int ns = patch_startup();
        int ss = patch_startup_sequence();
        int us = patch_user_startup();
        rc = ns && ss && us ? 0 : 5;
    } else {
        rc = install();
    }
    IDOS->FreeArgs(rda);
    return rc;
}
