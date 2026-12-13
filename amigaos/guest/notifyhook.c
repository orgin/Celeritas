/*
 * notifyhook: two cases of NRF_DOS_NOTIFY_ONLY notification on a celfs
 * volume (review 12-13 celfs L6, L7):
 *
 *  1. a request for DIR/later/f, made while drawer "later" does not exist:
 *     creating the drawer and then the file must notify it;
 *  2. a hook request on DIR whose hook asks another process to lock the
 *     volume and waits for its answer: a fast-path change used to call
 *     the hook with the volume's semaphore held (the helper then waits
 *     for the semaphore, the hook for the helper). It gives up after 3 s
 *     and reports a deadlock instead of hanging.
 *
 *   notifyhook DIR      DIR: a drawer on a celfs volume (made anew)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>

static char dir[256], later[300], file[300];
static struct Task *helper_waiter;
static uint32 sig_go, sig_done;
static struct Task *helper;
static volatile int hook_calls, hook_ok, hook_timeout;

static void helper_main(void)
{
    for (;;) {
        uint32 got = IExec->Wait(sig_go | SIGBREAKF_CTRL_C);
        if (got & SIGBREAKF_CTRL_C) {
            break;
        }
        BPTR l = IDOS->Lock(dir, SHARED_LOCK); /* the same volume */
        if (l) {
            IDOS->UnLock(l);
        }
        IExec->Signal(helper_waiter, sig_done);
    }
}

static uint32 hookfunc(struct Hook *h, APTR reserved, struct NotifyHookMsg *m)
{
    hook_calls++;
    helper_waiter = IExec->FindTask(NULL);
    IExec->SetSignal(0, sig_done);
    IExec->Signal(helper, sig_go);
    for (int i = 0; i < 60; i++) { /* 3 s */
        if (IExec->SetSignal(0, sig_done) & sig_done) {
            hook_ok++;
            return 0;
        }
        IDOS->Delay(2);
    }
    hook_timeout++;
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: notifyhook DIR\n");
        return 20;
    }
    int rc = 0;
    snprintf(dir, sizeof dir, "%s", argv[1]);
    snprintf(later, sizeof later, "%s/later", dir);
    snprintf(file, sizeof file, "%s/later/f", dir);
    IDOS->Delete(file);
    IDOS->Delete(later);
    BPTR d = IDOS->CreateDir(dir);
    if (d) {
        IDOS->UnLock(d);
    }
    int8 bs = IExec->AllocSignal(-1), bg = IExec->AllocSignal(-1), bd = IExec->AllocSignal(-1);
    sig_go = 1UL << bg;
    sig_done = 1UL << bd;

    /* 1: a file in a drawer that does not exist yet */
    struct NotifyRequest *n1 = IDOS->AllocDosObjectTags(DOS_NOTIFYREQUEST, ADO_NotifyName, file,
        ADO_NotifyMethod, NRF_SEND_SIGNAL, ADO_DOSMethodOnly, TRUE, ADO_NotifyTask, IExec->FindTask(NULL),
        ADO_NotifySignalNumber, bs, TAG_END);
    if (!n1 || !IDOS->StartNotify(n1)) {
        printf("NOTIFYHOOK FAIL StartNotify %s\n", file);
        return 20;
    }
    IExec->SetSignal(0, 1UL << bs);
    d = IDOS->CreateDir(later);
    if (d) {
        IDOS->UnLock(d);
    }
    BPTR fh = IDOS->Open(file, MODE_NEWFILE);
    if (fh) {
        IDOS->Write(fh, "x", 1);
        IDOS->Close(fh);
    }
    IDOS->Delay(10);
    BOOL got1 = (IExec->SetSignal(0, 1UL << bs) & (1UL << bs)) != 0;
    printf("NOTIFYHOOK %s a request for a file in a drawer made later is notified\n", got1 ? "ok" : "FAIL");
    rc |= !got1;
    IDOS->EndNotify(n1);
    IDOS->FreeDosObject(DOS_NOTIFYREQUEST, n1);

    /* 2: a hook that waits for another process using the volume */
    helper = (struct Task *)IDOS->CreateNewProcTags(NP_Entry, helper_main, NP_Name, "notifyhook helper",
                                                     NP_Child, TRUE, TAG_END);
    struct Hook hk = { .h_Entry = (HOOKFUNC)hookfunc };
    struct NotifyRequest *n2 = IDOS->AllocDosObjectTags(DOS_NOTIFYREQUEST, ADO_NotifyName, dir,
        ADO_NotifyMethod, NRF_CALL_HOOK, ADO_DOSMethodOnly, TRUE, ADO_NotifyHook, &hk, TAG_END);
    if (!helper || !n2 || !IDOS->StartNotify(n2)) {
        printf("NOTIFYHOOK FAIL hook request\n");
        return 20;
    }
    IDOS->Delete(file); /* a fast-path change in DIR/later: not DIR itself */
    IDOS->Delete(later); /* an entry of DIR goes: the hook runs */
    printf("NOTIFYHOOK %s hook calls %d, answered %d, timed out %d\n",
           hook_calls && !hook_timeout ? "ok" : "FAIL", hook_calls, hook_ok, hook_timeout);
    rc |= !hook_calls || hook_timeout;
    IDOS->EndNotify(n2);
    IDOS->FreeDosObject(DOS_NOTIFYREQUEST, n2);
    IExec->Signal(helper, SIGBREAKF_CTRL_C);
    IDOS->Delay(10);
    IExec->FreeSignal(bs);
    IExec->FreeSignal(bg);
    IExec->FreeSignal(bd);
    return rc ? 10 : 0;
}
