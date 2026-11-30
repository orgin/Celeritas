/*
 * notifytest: which notifications arrive for which changes. Watches a
 * file, its directory, a file that does not exist yet, a subdirectory and
 * the volume's root, makes a series of changes and prints, per change,
 * the number of messages each request got. Run it with two
 * implementations and compare. Uses the matchtrace fixture (SYS:mt).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>

#define NREQ 6
static const char *watch[NREQ] = {"SYS:mt/a", "SYS:mt", "SYS:mt/newf", "SYS:mt/sub", "SYS:", "SYS:mt/k2"};
static struct NotifyRequest *nr[NREQ];
static struct MsgPort *port;
static int cnt[NREQ];

static void drain(const char *what)
{
    for (int i = 0; i < NREQ; i++) {
        cnt[i] = 0;
    }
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
    printf("%-28s", what);
    for (int i = 0; i < NREQ; i++) {
        printf(" %d", cnt[i]);
    }
    printf("\n");
}

static void wr(const char *name, int32 mode, const char *data)
{
    BPTR f = IDOS->Open(name, mode);
    if (f) {
        if (data) {
            IDOS->Write(f, data, strlen(data));
        }
        IDOS->Close(f);
    }
}

int main(void)
{
    port = IExec->AllocSysObject(ASOT_PORT, NULL);
    IDOS->Delete("SYS:mt/newf");
    IDOS->Delete("SYS:mt/newg");
    for (int i = 0; i < NREQ; i++) {
        nr[i] = IDOS->AllocDosObjectTags(DOS_NOTIFYREQUEST, ADO_NotifyName, watch[i], ADO_NotifyPort, port,
                                         ADO_NotifyMethod, NRF_SEND_MESSAGE, TAG_END);
        if (i == 5) {
            nr[i]->nr_Flags |= NRF_NOTIFY_INITIAL;
        }
        int32 r = IDOS->StartNotify(nr[i]);
        if (!r) {
            printf("StartNotify %s failed %ld\n", watch[i], (long)IDOS->IoErr());
        }
    }
    printf("requests: a mt newf sub SYS: k2(initial)\n");
    drain("start");
    IDOS->SetProtection("SYS:mt/a", 0x10);
    drain("SetProtection a");
    IDOS->SetComment("SYS:mt/a", "changed");
    drain("SetComment a");
    struct DateStamp ds = {17001, 5, 0};
    IDOS->SetDate("SYS:mt/a", &ds);
    drain("SetDate a");
    wr("SYS:mt/a", MODE_OLDFILE, NULL);
    drain("open+close a, no write");
    wr("SYS:mt/a", MODE_OLDFILE, "xy");
    drain("open+write+close a");
    wr("SYS:mt/a", MODE_READWRITE, "zz");
    drain("readwrite+write+close a");
    {
        BPTR f = IDOS->Open("SYS:mt/a", MODE_OLDFILE);
        IDOS->Write(f, "w", 1);
        drain("write a, not yet closed");
        IDOS->Close(f);
        drain("then close");
    }
    wr("SYS:mt/newf", MODE_NEWFILE, NULL);
    drain("create newf (empty)");
    wr("SYS:mt/newf", MODE_NEWFILE, "data");
    drain("newfile newf again + write");
    IDOS->Rename("SYS:mt/newf", "SYS:mt/newg");
    drain("rename newf -> newg");
    IDOS->Rename("SYS:mt/newg", "SYS:mt/newf");
    drain("rename newg -> newf");
    IDOS->Delete("SYS:mt/newf");
    drain("delete newf");
    BPTR d = IDOS->CreateDir("SYS:mt/nd");
    IDOS->UnLock(d);
    drain("createdir nd");
    IDOS->Delete("SYS:mt/nd");
    drain("delete nd");
    wr("SYS:mt/sub/q", MODE_NEWFILE, "q");
    drain("create sub/q");
    IDOS->Delete("SYS:mt/sub/q");
    drain("delete sub/q");
    IDOS->SetProtection("SYS:mt/sub", 0);
    drain("SetProtection sub");
    wr("SYS:topf", MODE_NEWFILE, "t");
    drain("create SYS:topf");
    IDOS->Delete("SYS:topf");
    drain("delete SYS:topf");
    for (int i = 0; i < NREQ; i++) {
        IDOS->EndNotify(nr[i]);
    }
    drain("after EndNotify, none");
    IDOS->SetProtection("SYS:mt/a", 0);
    drain("SetProtection a (ended)");
    return 0;
}
