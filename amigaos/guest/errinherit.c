/*
 * errinherit - Celeritas bsdsocket.library: a thread takes its parent's
 * errno pointer and error hook (SBTC_CAN_SHARE_LIBRARY_BASES), and drops
 * them once the parent has closed the library (review 12-13 B-L12: the
 * hook could be in code that is gone).
 *
 * main keeps the library open; process P opens it too, sets an errno
 * pointer and an error hook, starts thread C. C makes a call that fails:
 * the error must reach P's pointer and hook. P closes the library and
 * ends; C fails again: neither may be used any more.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/bsdsocket.h>
#include <stdio.h>

static struct SocketIFace *MainSocket;
static struct Task *mainTask;
static struct Task *pTask;
static volatile int32 perrno;
static volatile int hookcalls;
static volatile int c_errno1, c_hook1, c_errno2, c_hook2;
static uint32 sigP, sigC; /* main's signals: P done, C done */

static uint32 errhook(struct Hook *h, APTR o, APTR m)
{
    hookcalls++;
    return 0;
}
static struct Hook hook = { .h_Entry = (HOOKFUNC)errhook };

static void c_main(void)
{
    char b[4];
    perrno = 0;
    MainSocket->recv(-1, b, 1, 0); /* EBADF */
    c_errno1 = perrno;
    c_hook1 = hookcalls;
    IExec->Signal(pTask, SIGBREAKF_CTRL_E); /* P may close now */
    IExec->Wait(SIGBREAKF_CTRL_F);           /* P has gone */
    perrno = 0;
    int h0 = hookcalls;
    MainSocket->recv(-1, b, 1, 0);
    c_errno2 = perrno;
    c_hook2 = hookcalls - h0;
    IExec->Signal(mainTask, sigC);
}

static struct Task *cTask;

static void p_main(void)
{
    struct Library *sb = IExec->OpenLibrary("bsdsocket.library", 4);
    struct SocketIFace *ISocket = sb ? (struct SocketIFace *)IExec->GetInterface(sb, "main", 1, NULL) : NULL;
    if (ISocket) {
        ISocket->SocketBaseTags(SBTM_SETVAL(SBTC_ERRNOLONGPTR), (int32 *)&perrno,
                                SBTM_SETVAL(SBTC_ERROR_HOOK), &hook, TAG_END);
        cTask = (struct Task *)IDOS->CreateNewProcTags(NP_Entry, c_main, NP_Name, "errinherit C", NP_Child, TRUE,
                                                        TAG_END);
        if (cTask) {
            IExec->Wait(SIGBREAKF_CTRL_E);
        }
        IExec->DropInterface((struct Interface *)ISocket);
    }
    IExec->CloseLibrary(sb);
    IExec->Signal(mainTask, sigP);
}

int main(void)
{
    struct Library *sb = IExec->OpenLibrary("bsdsocket.library", 4);
    MainSocket = sb ? (struct SocketIFace *)IExec->GetInterface(sb, "main", 1, NULL) : NULL;
    if (!MainSocket) {
        printf("ERRINHERIT FAIL no bsdsocket.library\n");
        return 20;
    }
    mainTask = IExec->FindTask(NULL);
    int8 bp = IExec->AllocSignal(-1), bc = IExec->AllocSignal(-1);
    sigP = 1UL << bp;
    sigC = 1UL << bc;
    pTask = (struct Task *)IDOS->CreateNewProcTags(NP_Entry, p_main, NP_Name, "errinherit P", NP_Child, TRUE,
                                                    TAG_END);
    IExec->Wait(sigP);
    IDOS->Delay(25); /* P has ended */
    if (cTask) {
        IExec->Signal(cTask, SIGBREAKF_CTRL_F);
        IExec->Wait(sigC);
    }
    int ok1 = c_errno1 == 9 && c_hook1 > 0;
    int ok2 = c_errno2 == 0 && c_hook2 == 0;
    printf("ERRINHERIT %s while the parent has the library: errno %d, hook calls %d\n", ok1 ? "ok" : "FAIL",
           c_errno1, c_hook1);
    printf("ERRINHERIT %s after the parent closed it: errno %d, hook calls %d\n", ok2 ? "ok" : "FAIL", c_errno2,
           c_hook2);
    IExec->FreeSignal(bp);
    IExec->FreeSignal(bc);
    IExec->DropInterface((struct Interface *)MainSocket);
    IExec->CloseLibrary(sb);
    return ok1 && ok2 ? 0 : 10;
}
