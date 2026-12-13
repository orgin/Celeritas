/*
 * reaptest - Celeritas bsdsocket.library: a suspended process keeps its
 * sockets. A child process opens bsdsocket, makes a socket and binds it,
 * then waits; the parent suspends it (SuspendTask: it is then in neither
 * the ready nor the wait list) and opens the library from another new
 * process, which makes the library look for contexts of tasks that have
 * gone. Then the child is restarted and asks for its socket's name: it
 * must still be there. Before the fix the suspended child's context was
 * freed (its sockets closed) and getsockname failed.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/bsdsocket.h>
#include <netinet/in.h>
#include <string.h>

static struct Task *parent;
static volatile int32 child_result = -1;
static volatile uint16 child_port;
static uint32 sig_ready, sig_done;

static void child(void)
{
    struct Library *sb = IExec->OpenLibrary("bsdsocket.library", 4);
    struct SocketIFace *ISocket = sb ? (struct SocketIFace *)IExec->GetInterface(sb, "main", 1, NULL) : NULL;
    int32 s = -1;
    if (ISocket) {
        s = ISocket->socket(AF_INET, SOCK_DGRAM, 0);
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_len = sizeof a;
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (s >= 0 && ISocket->bind(s, (struct sockaddr *)&a, sizeof a) == 0) {
            socklen_t l = sizeof a;
            ISocket->getsockname(s, (struct sockaddr *)&a, &l);
            child_port = ntohs(a.sin_port);
        }
    }
    IExec->Signal(parent, sig_ready);
    IExec->Wait(SIGBREAKF_CTRL_F); /* suspended meanwhile */
    if (ISocket && s >= 0) {
        struct sockaddr_in a;
        socklen_t l = sizeof a;
        memset(&a, 0, sizeof a);
        child_result = ISocket->getsockname(s, (struct sockaddr *)&a, &l) == 0 && ntohs(a.sin_port) == child_port
                           ? 0
                           : ISocket->Errno();
        ISocket->CloseSocket(s);
    }
    if (ISocket) {
        IExec->DropInterface((struct Interface *)ISocket);
    }
    if (sb) {
        IExec->CloseLibrary(sb);
    }
    IExec->Signal(parent, sig_done);
}

static void other(void)
{
    /* a new task's first open: the library reaps contexts of gone tasks */
    struct Library *sb = IExec->OpenLibrary("bsdsocket.library", 4);
    if (sb) {
        IExec->CloseLibrary(sb);
    }
    IExec->Signal(parent, sig_ready);
}

static int run(void);

int main(void)
{
    parent = IExec->FindTask(NULL);
    int8 b1 = IExec->AllocSignal(-1), b2 = IExec->AllocSignal(-1);
    sig_ready = 1UL << b1;
    sig_done = 1UL << b2;
    int rc = run();
    IExec->FreeSignal(b1);
    IExec->FreeSignal(b2);
    return rc;
}

static int run(void)
{
    struct Process *c = IDOS->CreateNewProcTags(NP_Entry, child, NP_Name, "reaptest child", NP_Child, TRUE, TAG_END);
    if (!c) {
        IDOS->Printf("REAPTEST FAIL no child process\n");
        return RETURN_FAIL;
    }
    IExec->Wait(sig_ready);
    if (!child_port) {
        IDOS->Printf("REAPTEST skip no socket (stock bsdsocket.library?)\n");
        IExec->Signal((struct Task *)c, SIGBREAKF_CTRL_F);
        IExec->Wait(sig_done);
        return RETURN_WARN;
    }
    IExec->SuspendTask((struct Task *)c, 0);
    IDOS->CreateNewProcTags(NP_Entry, other, NP_Name, "reaptest other", NP_Child, TRUE, TAG_END);
    IExec->Wait(sig_ready);
    IExec->RestartTask((struct Task *)c, 0);
    IExec->Signal((struct Task *)c, SIGBREAKF_CTRL_F);
    IExec->Wait(sig_done);
    IDOS->Delay(10); /* the children end */
    if (child_result == 0) {
        IDOS->Printf("REAPTEST ok a suspended process kept its socket (port %ld)\n", (int32)child_port);
        return RETURN_OK;
    }
    IDOS->Printf("REAPTEST FAIL the suspended process lost its socket (error %ld)\n", child_result);
    return RETURN_FAIL;
}
