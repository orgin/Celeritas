/*
 * dirnotify: notification on drawers as a file manager's listers use it.
 * Two drawers A and B in DIR are watched twice each, once with
 * NRF_DOS_NOTIFY_ONLY (dos.library's own notification, Filer's default)
 * and once by the file system, plus file A/f both ways. Each change that
 * a copy, move or delete makes is done in turn and the messages each
 * request got are printed. A and B are also watched with hooks, both ways:
 * its actions and nhm_Name are printed (+ add, ~ change, - delete,
 * ! initial). Run it on FFS and on celfs and compare.
 *
 *   dirnotify DIR       DIR: a drawer on the volume under test (made anew)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>

#define NREQ 6
#define NHOOK 4
static const char *label = "A(dos) A(fs) B(dos) B(fs) A/f(dos) A/f(fs)";
static char watch[NREQ][300];
static struct NotifyRequest *nr[NREQ], *hr[NHOOK];
static struct Hook hook[NHOOK];
static char got[NHOOK][400];
static const char *hname[NHOOK] = {"A(dos)", "A(fs)", "B(dos)", "B(fs)"};

static uint32 hookfunc(struct Hook *h, APTR reserved, struct NotifyHookMsg *m)
{
    int i = (int)(h - hook);
    uint32 l = strlen(got[i]);
    const char *a = m->nhm_Action == NHM_ACTION_ADD      ? "+"
                    : m->nhm_Action == NHM_ACTION_CHANGE ? "~"
                    : m->nhm_Action == NHM_ACTION_DELETE ? "-"
                                                         : "!";
    if (l + 4 + (m->nhm_Name ? strlen(m->nhm_Name) : 6) < sizeof got[i]) {
        snprintf(got[i] + l, sizeof got[i] - l, " %s%s", a, m->nhm_Name ? (const char *)m->nhm_Name : "(null)");
    }
    return 0;
}
static struct MsgPort *port;
static char base[256];

static const char *P(const char *rel)
{
    static char buf[4][512];
    static int i;
    i = (i + 1) & 3;
    snprintf(buf[i], sizeof buf[i], "%s/%s", base, rel);
    return buf[i];
}

static void drain(const char *what)
{
    int cnt[NREQ] = {0};
    for (int t = 0; t < 25; t++) {
        struct NotifyMessage *m;
        while ((m = (struct NotifyMessage *)IExec->GetMsg(port))) {
            for (int i = 0; i < NREQ; i++) {
                if (m->nm_NReq == nr[i]) {
                    cnt[i]++;
                }
            }
            IExec->ReplyMsg(&m->nm_ExecMessage);
        }
        IDOS->Delay(2);
    }
    printf("%-36s", what);
    for (int i = 0; i < NREQ; i++) {
        printf(" %d", cnt[i]);
    }
    printf("\n");
    for (int i = 0; i < NHOOK; i++) {
        if (got[i][0]) {
            printf("    hook %s:%s\n", hname[i], got[i]);
            got[i][0] = 0;
        }
    }
}

static void wr(const char *name, int32 mode, const char *data)
{
    BPTR f = IDOS->Open(name, mode);
    if (f) {
        if (data) {
            IDOS->Write(f, data, strlen(data));
        }
        IDOS->Close(f);
    } else {
        printf("    open %s failed %ld\n", name, (long)IDOS->IoErr());
    }
}

static void wipe(const char *dir)
{
    char cmd[600];
    snprintf(cmd, sizeof cmd, "C:Delete >NIL: \"%s\" ALL QUIET FORCE", dir);
    IDOS->SystemTags(cmd, TAG_END);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        printf("usage: dirnotify DIR\n");
        return 20;
    }
    snprintf(base, sizeof base, "%s", argv[1]);
    wipe(base);
    IDOS->UnLock(IDOS->CreateDir(base));
    IDOS->UnLock(IDOS->CreateDir(P("A")));
    IDOS->UnLock(IDOS->CreateDir(P("B")));
    wr(P("A/f"), MODE_NEWFILE, "f");
    port = IExec->AllocSysObject(ASOT_PORT, NULL);
    const char *rel[NREQ] = {"A", "A", "B", "B", "A/f", "A/f"};
    for (int i = 0; i < NREQ; i++) {
        snprintf(watch[i], sizeof watch[i], "%s", P(rel[i]));
        nr[i] = IDOS->AllocDosObjectTags(DOS_NOTIFYREQUEST, ADO_NotifyName, watch[i], ADO_NotifyPort, port,
                                         ADO_NotifyMethod, NRF_SEND_MESSAGE, ADO_DOSMethodOnly, (i & 1) == 0,
                                         TAG_END);
        if (!nr[i] || !IDOS->StartNotify(nr[i])) {
            printf("StartNotify %s failed %ld\n", watch[i], (long)IDOS->IoErr());
            if (nr[i]) {
                IDOS->FreeDosObject(DOS_NOTIFYREQUEST, nr[i]);
                nr[i] = NULL; /* not ended or freed again at the end */
            }
        }
    }
    for (int i = 0; i < NHOOK; i++) {
        hook[i].h_Entry = (HOOKFUNC)hookfunc;
        const char *w = watch[i < 2 ? 0 : 2];
        hr[i] = IDOS->AllocDosObjectTags(DOS_NOTIFYREQUEST, ADO_NotifyName, w, ADO_NotifyHook, &hook[i],
                                         ADO_NotifyMethod, NRF_CALL_HOOK, ADO_DOSMethodOnly, (i & 1) == 0, TAG_END);
        if (!hr[i] || !IDOS->StartNotify(hr[i])) {
            printf("StartNotify (hook) %s failed %ld\n", w, (long)IDOS->IoErr());
            if (hr[i]) {
                IDOS->FreeDosObject(DOS_NOTIFYREQUEST, hr[i]);
                hr[i] = NULL;
            }
        }
    }
    printf("requests: %s\n", label);
    drain("start");
    wr(P("A/n"), MODE_NEWFILE, NULL);
    drain("create A/n (empty)");
    wr(P("A/c"), MODE_NEWFILE, "copied data");
    drain("create+write A/c");
    wr(P("A/c"), MODE_OLDFILE, "xx");
    drain("oldfile+write A/c");
    wr(P("A/c"), MODE_READWRITE, "yy");
    drain("readwrite+write A/c");
    wr(P("A/c"), MODE_READWRITE, NULL);
    drain("readwrite A/c, no write");
    wr(P("A/c"), MODE_OLDFILE, NULL);
    drain("oldfile A/c, no write");
    wr(P("A/c"), MODE_NEWFILE, "over");
    drain("newfile+write over A/c");
    wr(P("A/c"), MODE_NEWFILE, NULL);
    drain("newfile over A/c, no write");
    wr(P("A/r"), MODE_READWRITE, "rw");
    drain("readwrite+write new A/r");
    wr(P("A/r2"), MODE_READWRITE, NULL);
    drain("readwrite new A/r2, no write");
    IDOS->Delete(P("A/r"));
    drain("delete A/r");
    IDOS->Delete(P("A/r2"));
    drain("delete A/r2");
    IDOS->Rename(P("A/c"), P("A/d"));
    drain("rename A/c -> A/d");
    IDOS->Rename(P("A/d"), P("B/d"));
    drain("rename A/d -> B/d");
    IDOS->Rename(P("B/d"), P("A/d"));
    drain("rename B/d -> A/d");
    IDOS->Delete(P("A/d"));
    drain("delete A/d");
    IDOS->Delete(P("A/n"));
    drain("delete A/n");
    {
        char t[512];
        snprintf(t, sizeof t, "%s", P("A/f"));
        IDOS->MakeLink(P("B/sl"), (APTR)t, LINK_SOFT);
        drain("softlink B/sl");
        BPTR l = IDOS->Lock(P("A/f"), SHARED_LOCK);
        IDOS->MakeLink(P("B/hl"), (APTR)l, LINK_HARD);
        IDOS->UnLock(l);
        drain("hardlink B/hl -> A/f");
        IDOS->Delete(P("B/sl"));
        drain("delete B/sl");
        IDOS->Delete(P("B/hl"));
        drain("delete B/hl");
    }
    IDOS->UnLock(IDOS->CreateDir(P("B/sub")));
    drain("createdir B/sub");
    wr(P("B/sub/q"), MODE_NEWFILE, "q");
    drain("create B/sub/q");
    IDOS->Delete(P("B/sub/q"));
    drain("delete B/sub/q");
    IDOS->Delete(P("B/sub"));
    drain("delete B/sub");
    IDOS->SetProtection(P("A/f"), 0x10);
    drain("SetProtection A/f");
    IDOS->SetComment(P("A/f"), "note");
    drain("SetComment A/f");
    struct DateStamp ds = {17001, 5, 0};
    IDOS->SetDate(P("A/f"), &ds);
    drain("SetDate A/f");
    IDOS->SetProtection(P("A"), 0);
    drain("SetProtection A");
    IDOS->Rename(P("A/f"), P("B/f"));
    drain("rename A/f -> B/f");
    IDOS->Rename(P("B/f"), P("A/f"));
    drain("rename B/f -> A/f");
    for (int i = 0; i < NREQ; i++) {
        if (nr[i]) {
            IDOS->EndNotify(nr[i]);
            IDOS->FreeDosObject(DOS_NOTIFYREQUEST, nr[i]);
        }
    }
    for (int i = 0; i < NHOOK; i++) {
        if (hr[i]) {
            IDOS->EndNotify(hr[i]);
            IDOS->FreeDosObject(DOS_NOTIFYREQUEST, hr[i]);
        }
    }
    drain("after EndNotify, none");
    wr(P("A/z"), MODE_NEWFILE, "z");
    drain("create A/z (ended)");
    IExec->FreeSysObject(ASOT_PORT, port);
    wipe(base);
    printf("== done\n");
    return 0;
}
