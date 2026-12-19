/*
 * sharetest - Celeritas bsdsocket.library: a task that calls through
 * another task's library base uses that base's sockets and errno, as under
 * Roadshow (SBTC_CAN_SHARE_LIBRARY_BASES). That is how smb2-handler works:
 * DOS runs its file system functions in the calling task (Shell,
 * Workbench), which then use the handler's socket. Before Celeritas 1.6
 * every task had its own sockets, and those calls failed with EBADF.
 *
 * main opens the library, sets an errno pointer and makes a connected
 * pair of TCP sockets over 127.0.0.1. Plain task T (not a child) has a
 * base of its own with its own errno variable; through main's base it
 * sends on main's socket, gets EWOULDBLOCK in main's errno variable (not
 * its own), closes its own socket through its own base, and waits for
 * main's reply with WaitSelect. Process U opens the library itself: main's
 * socket numbers must not be valid on its own base.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/bsdsocket.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <string.h>
#include <stdio.h>

static struct SocketIFace *MainSocket;
static struct Task *mainTask;
static uint32 sigDone, sigSent;
static volatile int32 merrno;
static int32 cfd, afd;
static volatile int t_send, t_wouldblock, t_tvar, t_ownclose, t_sel, t_recv, u_badf;
static char t_buf[8];

/* T is a plain task, not a child process, like the Shell or Workbench
   task that DOS runs a file system's functions in. It has a library base
   of its own too, with its own errno variable, and uses both. */
static void t_main(void)
{
    t_ownclose = -100;
    struct Library *sb = IExec->OpenLibrary("bsdsocket.library", 4);
    struct SocketIFace *IS = sb ? (struct SocketIFace *)IExec->GetInterface(sb, "main", 1, NULL) : NULL;
    volatile int32 tvar = 0;
    int32 tfd = -1;
    if (IS) {
        IS->SocketBaseTags(SBTM_SETVAL(SBTC_ERRNOLONGPTR), (int32 *)&tvar, TAG_END);
        tfd = IS->socket(AF_INET, SOCK_DGRAM, 0); /* on its own base */
    }
    t_send = MainSocket->send(cfd, (APTR) "ping", 4, 0);
    int32 on = 1;
    MainSocket->IoctlSocket(cfd, FIONBIO, (APTR)&on);
    merrno = 0;
    tvar = 0;
    char b[4];
    int32 r = MainSocket->recv(cfd, b, sizeof b, 0);
    t_wouldblock = r < 0 ? merrno : -1000 - r;
    t_tvar = tvar;
    if (IS) {
        t_ownclose = IS->CloseSocket(tfd); /* its own socket again, after the shared calls */
    }
    IExec->Signal(mainTask, sigSent); /* main answers now */
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(cfd, &rd);
    struct timeval tv = { 3, 0 };
    t_sel = MainSocket->WaitSelect(cfd + 1, &rd, NULL, NULL, &tv, NULL);
    t_recv = MainSocket->recv(cfd, t_buf, 4, 0);
    if (IS) {
        IExec->DropInterface((struct Interface *)IS);
    }
    IExec->CloseLibrary(sb);
    IExec->Signal(mainTask, sigDone);
}

static void u_main(void)
{
    struct Library *sb = IExec->OpenLibrary("bsdsocket.library", 4);
    struct SocketIFace *IS = sb ? (struct SocketIFace *)IExec->GetInterface(sb, "main", 1, NULL) : NULL;
    if (IS) {
        char b[4];
        int32 e = 0;
        IS->SocketBaseTags(SBTM_SETVAL(SBTC_ERRNOLONGPTR), &e, TAG_END);
        u_badf = IS->recv(afd, b, sizeof b, MSG_DONTWAIT) < 0 && e == 9;
        IExec->DropInterface((struct Interface *)IS);
    }
    IExec->CloseLibrary(sb);
    IExec->Signal(mainTask, sigDone);
}

/* waits for sig at most secs seconds (a hung helper must not hang the test) */
static int waitsig(uint32 sig, int secs)
{
    for (int i = 0; i < secs * 10; i++) {
        if (IExec->SetSignal(0, sig) & sig) {
            return 1;
        }
        IDOS->Delay(5);
    }
    return 0;
}

int main(void)
{
    struct Library *sb = IExec->OpenLibrary("bsdsocket.library", 4);
    MainSocket = sb ? (struct SocketIFace *)IExec->GetInterface(sb, "main", 1, NULL) : NULL;
    if (!MainSocket) {
        printf("SHARETEST FAIL no bsdsocket.library\n");
        return 20;
    }
    MainSocket->SocketBaseTags(SBTM_SETVAL(SBTC_ERRNOLONGPTR), (int32 *)&merrno,
                               SBTM_SETVAL(SBTC_CAN_SHARE_LIBRARY_BASES), TRUE, TAG_END);
    mainTask = IExec->FindTask(NULL);
    int8 b1 = IExec->AllocSignal(-1), b2 = IExec->AllocSignal(-1);
    sigDone = 1UL << b1;
    sigSent = 1UL << b2;

    int32 lfd = MainSocket->socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_len = sizeof sa;
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t sl = sizeof sa;
    if (lfd < 0 || MainSocket->bind(lfd, (struct sockaddr *)&sa, sizeof sa) < 0 || MainSocket->listen(lfd, 1) < 0 ||
        MainSocket->getsockname(lfd, (struct sockaddr *)&sa, &sl) < 0) {
        printf("SHARETEST FAIL listen: errno %ld\n", (long)merrno);
        return 20;
    }
    cfd = MainSocket->socket(AF_INET, SOCK_STREAM, 0);
    if (cfd < 0 || MainSocket->connect(cfd, (struct sockaddr *)&sa, sizeof sa) < 0 ||
        (afd = MainSocket->accept(lfd, NULL, NULL)) < 0) {
        printf("SHARETEST FAIL connect: errno %ld\n", (long)merrno);
        return 20;
    }

    struct Task *t = IExec->CreateTask("sharetest T", 0, (APTR)t_main, 65536, TAG_END);
    char got[8] = { 0 };
    int tdone = 0;
    if (t && waitsig(sigSent, 10)) {
        MainSocket->recv(afd, got, 4, MSG_DONTWAIT);
        MainSocket->send(afd, (APTR) "pong", 4, 0);
        tdone = waitsig(sigDone, 10);
    }
    if (!tdone) {
        printf("SHARETEST FAIL task T did not finish (hung or crashed): send %d\n", t_send);
        return 10; /* T may still use our sockets: no cleanup */
    }
    int ok1 = t_send == 4 && memcmp(got, "ping", 4) == 0;
    int ok2 = t_wouldblock == 35 && t_tvar == 0; /* EWOULDBLOCK in main's variable, not T's own */
    int ok3 = t_sel == 1 && t_recv == 4 && memcmp(t_buf, "pong", 4) == 0;
    int ok4 = t_ownclose == 0;
    printf("SHARETEST %s another task sends on the opener's socket: send %d, opener got '%.4s'\n",
           ok1 ? "ok" : "FAIL", t_send, got);
    printf("SHARETEST %s its errno goes to the opener's variable: %d (35 expected), its own: %d (0 expected)\n",
           ok2 ? "ok" : "FAIL", t_wouldblock, t_tvar);
    printf("SHARETEST %s its own base still has its own socket afterwards: CloseSocket %d\n", ok4 ? "ok" : "FAIL",
           t_ownclose);
    printf("SHARETEST %s it waits on the socket and reads the reply: WaitSelect %d, recv %d '%.4s'\n",
           ok3 ? "ok" : "FAIL", t_sel, t_recv, t_buf);

    IDOS->CreateNewProcTags(NP_Entry, u_main, NP_Name, "sharetest U", NP_Child, TRUE, TAG_END);
    if (!waitsig(sigDone, 10)) {
        printf("SHARETEST FAIL process U did not finish\n");
        return 10;
    }
    printf("SHARETEST %s a task with a base of its own does not see them: %s\n", u_badf ? "ok" : "FAIL",
           u_badf ? "EBADF" : "visible");

    IDOS->Delay(10); /* T and U have ended */
    MainSocket->CloseSocket(cfd);
    MainSocket->CloseSocket(afd);
    MainSocket->CloseSocket(lfd);
    IExec->FreeSignal(b1);
    IExec->FreeSignal(b2);
    IExec->DropInterface((struct Interface *)MainSocket);
    IExec->CloseLibrary(sb);
    return ok1 && ok2 && ok3 && ok4 && u_badf ? 0 : 10;
}
