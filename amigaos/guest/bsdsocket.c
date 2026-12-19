/*
 * Celeritas bsdsocket.library: the Roadshow interface on top of the
 * Celeritas socket device. Every call is handed to QEMU, which runs it as
 * the host's own socket call (include/hw/misc/celeritas_net.h).
 *
 * Proof of concept: the "main" interface only (no 68k jump table); the
 * calls a typical TCP/UDP program uses are implemented, the rest of the
 * Roadshow API answers ENOSYS.
 *
 * State is kept per task: errno, the signal the device wakes the task with,
 * and the device context that holds the task's sockets. As under Roadshow,
 * every OpenLibrary() gets a library base of its own, and the sockets
 * belong to that base: another task that calls through it (a thread, or a
 * file system whose functions DOS calls in the caller's task) uses the
 * opener's sockets and errno (SBTC_CAN_SHARE_LIBRARY_BASES).
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <exec/exec.h>
#include <exec/execbase.h>
#include <dos/dosextens.h>
#include <exec/interfaces.h>
#include <exec/resident.h>
#include <exec/exectags.h>
#include <exec/interrupts.h>
#include <exec/emulation.h>
#include <expansion/pci.h>
#include <interfaces/exec.h>
#include <interfaces/dos.h>
#include <interfaces/expansion.h>
#include <interfaces/bsdsocket.h>
#include <libraries/bsdsocket.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <netdb.h>
#include <stdarg.h>
#include "celeritas_net.h"

#define LIBNAME "bsdsocket.library"
#define VERSION 4
#define REVISION 906
#define VSTRING "bsdsocket.library 4.906 (19.12.2026) Celeritas"
static const char __attribute__((used)) verstag[] = "$VER: " VSTRING;

/* errno values (Roadshow's sys/errno.h) */
#define E_INTR 4
#define E_BADF 9
#define E_NOMEM 12
#define E_FAULT 14
#define E_INVAL 22
#define E_NOSPC 28
#define E_AFNOSUPPORT 47
#define E_NOSYS 78

struct ExecIFace *IExec;
static struct PCIIFace *IPCI;
static struct Library *ExpansionBase;

struct Ctx {
    struct MinNode node;
    struct Task *task;
    uint32 pid;        /* the process's ID (0 for a plain task): a new
                          task at a dead one's address is another task */
    int32 opens;
    uint32 reap_pass;  /* the reap pass that found its process alive */
    uint32 id;
    int32 sigbit;
    uint32 sigmask;
    uint32 breakmask;
    int32 err;
    APTR errptr;
    int32 errsize;
    int32 herr;
    int32 *herrptr;
    struct Hook *errhook; /* SBTC_ERROR_HOOK: told of every errno/h_errno change */
    uint32 inh_pid;  /* the process errptr/herrptr/errhook were taken from (inherit) */
    uint32 inh_mask; /* which of them still are the parent's: INH_* */
    uint32 share;    /* the device context whose sockets this one uses
                        (CN_OP_SHARE), CN_NONE for its own */
    struct Ctx *via; /* this call came through the library base that task
                        opened: that base's errno and break mask apply */
    uint32 rq[16];
    struct hostent he;
    char *he_aliases[1];
    char *he_addrs[33];
    uint32 he_addr[32];
    char he_name[256];
    struct servent se;
    char *se_aliases[1];
    struct protoent pe;
    char *pe_aliases[1];
    char ntoa[20];
    uint8 resolve[512];
};

/* the library base an OpenLibrary() call gets: the sockets of its opener's
   context, whichever task calls through it */
struct OpenBase {
    struct Library lib;
    struct MinNode node;  /* in SockBase.opens */
    struct Ctx *owner;    /* NULL once the opener's context is gone */
};

struct SockBase {
    struct Library lib;
    BPTR seglist;
    struct PCIDevice *pci;
    volatile uint32 *regs;
    uint32 irqnum;
    struct Interrupt irq;
    BOOL irqAdded;
    struct MinList ctxs;
    struct DOSIFace *idos;   /* for ProcessScan (reap), opened when first needed */
    uint32 reap_pass;
    struct Ctx *byId[CN_MAX_CTX];
    struct Ctx *last;
    struct MinList opens;  /* struct OpenBase, via their node */
    struct MinList closed; /* closed ones, used again by later opens (never
                              freed: a program or exec may still touch one) */
    BOOL noshare;          /* the device has no CN_OP_SHARE (an older QEMU) */
};

#define OB_OF(n) ((struct OpenBase *)((uint8 *)(n) - __builtin_offsetof(struct OpenBase, node)))

static struct SockBase *base;

/* ---- small C library pieces (no C library in here) ------------------------- */

void *memcpy(void *d, const void *s, size_t n)
{
    uint8 *dd = d;
    const uint8 *ss = s;
    while (n--) {
        *dd++ = *ss++;
    }
    return d;
}

void *memset(void *d, int c, size_t n)
{
    uint8 *dd = d;
    while (n--) {
        *dd++ = c;
    }
    return d;
}

static uint32 slen(const char *s)
{
    uint32 n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

static int seq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++, b++;
    }
    return *a == *b;
}

static void scopy(char *d, const char *s, uint32 max)
{
    uint32 i = 0;
    if (max == 0) {
        return;
    }
    while (s[i] && i < max - 1) {
        d[i] = s[i];
        i++;
    }
    d[i] = 0;
}

/* ---- per-task state ---------------------------------------------------------- */

/* The SBTC_ERROR_HOOK hook runs in the calling task, so a program can keep
   errno per thread (clib4 does). Native hooks only. */
static void callerrhook(struct Ctx *c, uint32 action, int32 e)
{
    struct Hook *h = c->errhook;
    if (h && h->h_Entry) {
        struct ErrorHookMsg m = { sizeof m, action, e };
        if (IExec->IsNative(h->h_Entry)) {
            ((uint32(*)(struct Hook *, APTR, APTR))h->h_Entry)(h, NULL, &m);
        } else {
            /* a 68k program's hook: A0 the hook, A2 the object, A1 the message */
            IExec->EmulateTags(h->h_Entry, ET_RegisterA0, h, ET_RegisterA2, NULL, ET_RegisterA1, &m, TAG_END);
        }
    }
}

#define INH_ERR 1
#define INH_HERR 2
#define INH_HOOK 4

/* A thread's errno pointers and error hook taken from its parent point into
   the parent's memory and code: once the parent's state is gone (it closed
   the library or ended), they are dropped, as they may be freed or
   unloaded. */
static void inherited_check(struct Ctx *c)
{
    if (!c->inh_mask) {
        return;
    }
    BOOL alive = FALSE;
    IExec->Disable();
    for (struct Ctx *p = (struct Ctx *)base->ctxs.mlh_Head; p->node.mln_Succ;
         p = (struct Ctx *)p->node.mln_Succ) {
        if (p != c && p->pid == c->inh_pid) {
            alive = TRUE;
            break;
        }
    }
    IExec->Enable();
    if (!alive) {
        if (c->inh_mask & INH_ERR) {
            c->errptr = NULL;
        }
        if (c->inh_mask & INH_HERR) {
            c->herrptr = NULL;
        }
        if (c->inh_mask & INH_HOOK) {
            c->errhook = NULL;
        }
        c->inh_mask = 0;
    }
}

/* The settings of the base a call came through: under Roadshow the errno
   pointers, error hook and break mask belong to the library base, so a
   call through another task's base uses (and SocketBaseTags sets) that
   base's, whatever the calling task set on its own. (A base whose opener
   set nothing leaves a thread with what it took from its parent.) */
static struct Ctx *basectx(struct Ctx *c)
{
    return c->via ? c->via : c;
}

static struct Ctx *errctx(struct Ctx *c)
{
    struct Ctx *v = c->via;
    if (v && (v->errptr || v->herrptr || v->errhook)) {
        return v;
    }
    return c; /* its own, or what it took from its parent (inherit) */
}

static uint32 brkmask(struct Ctx *c)
{
    return basectx(c)->breakmask;
}

static void seterr(struct Ctx *c, int32 e)
{
    inherited_check(c);
    c->err = e;
    struct Ctx *t = errctx(c);
    if (t != c) {
        t->err = e;
    }
    if (t->errptr) {
        if (t->errsize == 1) {
            *(int8 *)t->errptr = e;
        } else if (t->errsize == 2) {
            *(int16 *)t->errptr = e;
        } else {
            *(int32 *)t->errptr = e;
        }
    }
    callerrhook(t, EHMA_Set_errno, e);
}

static void setherr(struct Ctx *c, int32 e)
{
    inherited_check(c);
    c->herr = e;
    struct Ctx *t = errctx(c);
    if (t != c) {
        t->herr = e;
    }
    if (t->herrptr) {
        *t->herrptr = e;
    }
    callerrhook(t, EHMA_Set_h_errno, e);
}

static inline void call(struct Ctx *c, uint32 op)
{
    c->rq[CN_RQ_OP] = op;
    c->rq[CN_RQ_CTX] = c->id;
    __asm__ volatile("sync" ::: "memory");
    base->regs[CN_REG_CALL / 4] = (uint32)c->rq;
    __asm__ volatile("sync" ::: "memory");
}

static inline void args(struct Ctx *c, uint32 a0, uint32 a1, uint32 a2, uint32 a3, uint32 a4, uint32 a5)
{
    uint32 *a = &c->rq[CN_RQ_ARG];
    a[0] = a0, a[1] = a1, a[2] = a2, a[3] = a3, a[4] = a4, a[5] = a5;
}

static int32 result(struct Ctx *c)
{
    int32 r = (int32)c->rq[CN_RQ_RESULT];
    if (r < 0) {
        seterr(c, c->rq[CN_RQ_ERRNO]);
    }
    return r;
}

static uint32 task_pid(struct Task *t)
{
    return t->tc_Node.ln_Type == NT_PROCESS ? ((struct Process *)t)->pr_ProcessID : 0;
}

/* is task t (with that process ID) still there? */
static BOOL task_alive(struct Task *t, uint32 pid)
{
    struct ExecBase *sb = (struct ExecBase *)IExec->Data.LibBase;
    BOOL alive = FALSE;
    IExec->Disable();
    if (IExec->FindTask(NULL) == t) {
        alive = TRUE;
    }
    struct List *lists[2] = { &sb->TaskReady, &sb->TaskWait };
    for (int i = 0; i < 2 && !alive; i++) {
        for (struct Node *n = lists[i]->lh_Head; n->ln_Succ; n = n->ln_Succ) {
            if ((struct Task *)n == t) {
                alive = TRUE;
                break;
            }
        }
    }
    if (alive && pid && task_pid(t) != pid) {
        alive = FALSE; /* the address belongs to another task now */
    }
    IExec->Enable();
    return alive;
}

static void freectx(struct Ctx *c);

struct PScan {
    struct Task *t;
    uint32 pid;
};

static int32 pscan_hook(struct Hook *h, APTR userdata, struct Process *p)
{
    const struct PScan *ps = userdata;
    return (struct Task *)p == ps->t && p->pr_ProcessID == ps->pid;
}

/* is process t (with that ID) in dos.library's process list? Also when
   it is not ready or waiting: suspended, or crashed and held by the
   GrimReaper (debugger, "ignore") */
static BOOL process_listed(struct Task *t, uint32 pid)
{
    if (!base->idos) {
        struct Library *db = IExec->OpenLibrary("dos.library", 52);
        base->idos = db ? (struct DOSIFace *)IExec->GetInterface(db, "main", 1, NULL) : NULL;
        if (!base->idos) {
            if (db) {
                IExec->CloseLibrary(db);
            }
            return TRUE; /* cannot tell: kept */
        }
    }
    struct Hook h = { .h_Entry = (HOOKFUNC)pscan_hook };
    struct PScan ps = { t, pid };
    return base->idos->ProcessScan(&h, &ps, 0) != 0;
}

/* contexts of tasks that have gone (subtasks that used the library
   without opening it, programs that ended without closing it): their
   host sockets and the device's slot are freed. A process not ready or
   waiting is looked up in dos.library's process list before its context
   goes (ProcessScan takes a semaphore: not under Forbid) */
static void reap(void)
{
    uint32 pass = ++base->reap_pass;
    for (;;) {
        struct Ctx *cand = NULL;
        struct Task *t = NULL;
        uint32 pid = 0;
        IExec->Forbid(); /* the list must not change while it is walked */
        for (struct Ctx *c = (struct Ctx *)base->ctxs.mlh_Head; c->node.mln_Succ;
             c = (struct Ctx *)c->node.mln_Succ) {
            if (c->task != IExec->FindTask(NULL) && c->reap_pass != pass && !task_alive(c->task, c->pid)) {
                if (!c->pid) {
                    freectx(c); /* a plain task: only the ready and wait lists know it */
                    c = (struct Ctx *)&base->ctxs; /* again from the start */
                    continue;
                }
                cand = c;
                t = c->task;
                pid = c->pid;
                break;
            }
        }
        IExec->Permit();
        if (!cand) {
            break;
        }
        BOOL alive = process_listed(t, pid);
        IExec->Forbid();
        /* still there (another task may have freed it meanwhile)? */
        for (struct Ctx *c = (struct Ctx *)base->ctxs.mlh_Head; c->node.mln_Succ;
             c = (struct Ctx *)c->node.mln_Succ) {
            if (c == cand && c->task == t && c->pid == pid) {
                if (alive) {
                    c->reap_pass = pass;
                } else {
                    freectx(c);
                }
                break;
            }
        }
        IExec->Permit();
    }
}

static struct Ctx *newctx(struct Task *me)
{
    reap();
    struct Ctx *c = IExec->AllocVecTags(sizeof(struct Ctx), AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0,
                                        TAG_DONE);
    if (c == NULL) {
        return NULL;
    }
    c->task = me;
    c->pid = task_pid(me);
    c->sigbit = IExec->AllocSignal(-1);
    if (c->sigbit < 0) {
        IExec->FreeVec(c);
        return NULL;
    }
    c->sigmask = 1UL << c->sigbit;
    c->breakmask = SIGBREAKF_CTRL_C;
    c->share = CN_NONE;
    c->id = 0;
    call(c, CN_OP_OPEN);
    if ((int32)c->rq[CN_RQ_RESULT] < 0) {
        IExec->FreeSignal(c->sigbit);
        IExec->FreeVec(c);
        return NULL;
    }
    c->id = c->rq[CN_RQ_RESULT];
    IExec->Disable(); /* the interrupt server reads byId */
    base->byId[c->id] = c;
    IExec->AddTail((struct List *)&base->ctxs, (struct Node *)&c->node);
    IExec->Enable();
    return c;
}

static void freectx(struct Ctx *c)
{
    call(c, CN_OP_CLOSECTX); /* the device drops the other contexts' shares of it */
    IExec->Disable();
    base->byId[c->id] = NULL;
    IExec->Remove((struct Node *)&c->node);
    if (base->last == c) {
        base->last = NULL;
    }
    for (struct MinNode *n = base->opens.mlh_Head; n->mln_Succ; n = n->mln_Succ) {
        if (OB_OF(n)->owner == c) {
            OB_OF(n)->owner = NULL;
        }
    }
    for (struct Ctx *o = (struct Ctx *)base->ctxs.mlh_Head; o->node.mln_Succ;
         o = (struct Ctx *)o->node.mln_Succ) {
        if (o->via == c) {
            o->via = NULL;
        }
        if (o->share == c->id) {
            o->share = CN_NONE;
        }
    }
    IExec->Enable();
    /* a signal belongs to its task: freed only by that task (a dead
       task's signals went with it) */
    if (c->task == IExec->FindTask(NULL)) {
        IExec->FreeSignal(c->sigbit);
    }
    IExec->FreeVec(c);
}

static struct Ctx *findctx(struct Task *me)
{
    struct Ctx *c;
    IExec->Disable();
    uint32 pid = task_pid(me);
    for (c = (struct Ctx *)base->ctxs.mlh_Head; c->node.mln_Succ; c = (struct Ctx *)c->node.mln_Succ) {
        if (c->task == me && c->pid == pid) {
            break;
        }
    }
    IExec->Enable();
    return c->node.mln_Succ ? c : NULL;
}

/* A task that uses the library without opening it (a program's thread)
   shares the opener's library base under Roadshow, and with it the errno
   pointers and the error hook (SBTC_CAN_SHARE_LIBRARY_BASES). Here every
   task has its own state, so a new one takes them from its parent
   process. Without that, clib4's threads (curl's in Quasar) never saw
   errno: a non-blocking connect looked like a failure. */
static void inherit(struct Ctx *c, struct Task *me)
{
    if (me->tc_Node.ln_Type != NT_PROCESS) {
        return;
    }
    uint32 ppid = ((struct Process *)me)->pr_ParentID;
    if (ppid == 0) {
        return;
    }
    IExec->Disable();
    for (struct Ctx *p = (struct Ctx *)base->ctxs.mlh_Head; p->node.mln_Succ;
         p = (struct Ctx *)p->node.mln_Succ) {
        if (p != c && p->pid == ppid) {
            c->errptr = p->errptr;
            c->errsize = p->errsize;
            c->herrptr = p->herrptr;
            c->errhook = p->errhook;
            c->inh_pid = ppid;
            c->inh_mask = (p->errptr ? INH_ERR : 0) | (p->herrptr ? INH_HERR : 0) | (p->errhook ? INH_HOOK : 0);
            break;
        }
    }
    IExec->Enable();
}

/* The calling task's state; made on first use by a task that did not open
   the library itself (Roadshow does not allow that, many programs do it). */
static struct Ctx *getctx(void)
{
    struct Task *me = IExec->FindTask(NULL);
    struct Ctx *c = base->last;
    if (c && c->task == me && c->pid == task_pid(me)) {
        return c;
    }
    c = findctx(me);
    if (c == NULL && (c = newctx(me)) != NULL) {
        inherit(c, me);
    }
    base->last = c;
    return c;
}

/* The calling task's state for a call through library base lb: through a
   base another task opened, its context uses that task's sockets. */
static struct Ctx *getctx_lib(struct Library *lb)
{
    struct Ctx *c = getctx();
    if (c == NULL) {
        return NULL;
    }
    struct Ctx *own = NULL;
    uint32 want = CN_NONE;
    if (lb != &base->lib) {
        IExec->Forbid(); /* the owner's context may be going (reap, close) */
        own = ((struct OpenBase *)lb)->owner;
        if (own) {
            want = own->id;
        }
        IExec->Permit();
        if (own == NULL) {
            /* a base whose opener's sockets are gone (closed, or the
               opener ended): no socket is valid through it */
            c->via = NULL;
            seterr(c, E_BADF);
            return NULL;
        }
        if (own == c) {
            own = NULL;
            want = CN_NONE;
        }
    }
    c->via = own;
    if (c->share != want && !base->noshare) {
        args(c, want, 0, 0, 0, 0, 0);
        call(c, CN_OP_SHARE);
        if ((int32)c->rq[CN_RQ_RESULT] < 0 && c->rq[CN_RQ_ERRNO] == E_NOSYS) {
            base->noshare = TRUE; /* an older device: every task keeps its own sockets */
            IExec->DebugPrintF("[celeritas bsdsocket] this Celeritas cannot share sockets between tasks\n");
        } else if ((int32)c->rq[CN_RQ_RESULT] >= 0) {
            c->share = want;
        }
    }
    return c;
}

/* A call that may have to wait: the task sleeps until the device signals
   it, then makes the same call again. Ctrl-C (the break mask) ends it. */
static int32 blockcall(struct Ctx *c, uint32 op)
{
    for (;;) {
        IExec->SetSignal(0, c->sigmask);
        call(c, op);
        if (c->rq[CN_RQ_STATUS] != CN_PENDING) {
            return result(c);
        }
        uint32 bm = brkmask(c);
        uint32 got = IExec->Wait(c->sigmask | bm);
        uint32 brk = got & bm & ~c->sigmask;
        if (brk) {
            call(c, CN_OP_CANCEL);
            IExec->SetSignal(brk, brk); /* the program sees its break too */
            seterr(c, E_INTR);
            return -1;
        }
    }
}

static uint32 irqHandler(APTR ectx, struct ExecBase *sysBase, APTR data)
{
    uint32 id;
    while ((id = base->regs[CN_REG_NEXTREADY / 4]) != CN_NONE) {
        if (id < CN_MAX_CTX && base->byId[id]) {
            IExec->Signal(base->byId[id]->task, base->byId[id]->sigmask);
        }
    }
    return 0; /* the line may be shared */
}

static void notimpl(struct SocketIFace *Self, const char *name)
{
    IExec->DebugPrintF("[celeritas bsdsocket] %s is not supported yet\n", name);
    struct Ctx *c = getctx_lib(Self->Data.LibBase);
    if (c) {
        seterr(c, E_NOSYS);
    }
}

#define CTX(fail)                                        \
    struct Ctx *c = getctx_lib(Self->Data.LibBase);      \
    if (c == NULL) {                 \
        return fail;                 \
    }

/* ---- the interface -------------------------------------------------------------- */

static uint32 APICALL _Socket_Obtain(struct SocketIFace *Self) { return ++Self->Data.RefCount; }
static uint32 APICALL _Socket_Release(struct SocketIFace *Self) { return --Self->Data.RefCount; }

static int32 APICALL _Socket_socket(struct SocketIFace *Self, int32 domain, int32 type, int32 protocol)
{
    CTX(-1);
    args(c, domain, type, protocol, 0, 0, 0);
    call(c, CN_OP_SOCKET);
    return result(c);
}

static int32 APICALL _Socket_bind(struct SocketIFace *Self, int32 s, struct sockaddr *name, socklen_t len)
{
    CTX(-1);
    args(c, s, (uint32)name, len, 0, 0, 0);
    call(c, CN_OP_BIND);
    return result(c);
}

static int32 APICALL _Socket_listen(struct SocketIFace *Self, int32 s, int32 backlog)
{
    CTX(-1);
    args(c, s, backlog, 0, 0, 0, 0);
    call(c, CN_OP_LISTEN);
    return result(c);
}

static int32 APICALL _Socket_accept(struct SocketIFace *Self, int32 s, struct sockaddr *addr, socklen_t *len)
{
    CTX(-1);
    args(c, s, (uint32)addr, (uint32)len, 0, 0, 0);
    return blockcall(c, CN_OP_ACCEPT);
}

static int32 APICALL _Socket_connect(struct SocketIFace *Self, int32 s, struct sockaddr *name, socklen_t len)
{
    CTX(-1);
    args(c, s, (uint32)name, len, 0, 0, 0);
    return blockcall(c, CN_OP_CONNECT);
}

static int32 APICALL _Socket_sendto(struct SocketIFace *Self, int32 s, APTR buf, int32 len, int32 flags,
                                    struct sockaddr *to, socklen_t tolen)
{
    CTX(-1);
    int32 done = 0;
    do {
        args(c, s, (uint32)buf + done, len - done, flags, (uint32)to, tolen);
        int32 r = blockcall(c, CN_OP_SEND);
        if (r < 0) {
            return done ? done : -1;
        }
        done += r;
        /* a blocking send hands over everything; a non-blocking one stops
           at EWOULDBLOCK, which ends the loop above */
    } while (done < len);
    return done;
}

static int32 APICALL _Socket_send(struct SocketIFace *Self, int32 s, APTR buf, int32 len, int32 flags)
{
    return _Socket_sendto(Self, s, buf, len, flags, NULL, 0);
}

static int32 APICALL _Socket_recvfrom(struct SocketIFace *Self, int32 s, APTR buf, int32 len, int32 flags,
                                      struct sockaddr *from, socklen_t *fromlen)
{
    CTX(-1);
    int32 done = 0;
    for (;;) {
        args(c, s, (uint32)buf + done, len - done, flags & ~MSG_WAITALL, (uint32)from, (uint32)fromlen);
        int32 r = blockcall(c, CN_OP_RECV);
        if (r < 0) {
            return done ? done : -1;
        }
        done += r;
        if (!(flags & MSG_WAITALL) || r == 0 || done >= len) {
            return done;
        }
    }
}

static int32 APICALL _Socket_recv(struct SocketIFace *Self, int32 s, APTR buf, int32 len, int32 flags)
{
    return _Socket_recvfrom(Self, s, buf, len, flags, NULL, NULL);
}

static int32 APICALL _Socket_shutdown(struct SocketIFace *Self, int32 s, int32 how)
{
    CTX(-1);
    args(c, s, how, 0, 0, 0, 0);
    call(c, CN_OP_SHUTDOWN);
    return result(c);
}

static int32 APICALL _Socket_setsockopt(struct SocketIFace *Self, int32 s, int32 level, int32 name, APTR val,
                                        socklen_t len)
{
    CTX(-1);
    args(c, s, level, name, (uint32)val, len, 0);
    call(c, CN_OP_SETSOCKOPT);
    return result(c);
}

static int32 APICALL _Socket_getsockopt(struct SocketIFace *Self, int32 s, int32 level, int32 name, APTR val,
                                        socklen_t *len)
{
    CTX(-1);
    args(c, s, level, name, (uint32)val, (uint32)len, 0);
    call(c, CN_OP_GETSOCKOPT);
    return result(c);
}

static int32 APICALL _Socket_getsockname(struct SocketIFace *Self, int32 s, struct sockaddr *name, socklen_t *len)
{
    CTX(-1);
    args(c, s, (uint32)name, (uint32)len, 0, 0, 0);
    call(c, CN_OP_GETSOCKNAME);
    return result(c);
}

static int32 APICALL _Socket_getpeername(struct SocketIFace *Self, int32 s, struct sockaddr *name, socklen_t *len)
{
    CTX(-1);
    args(c, s, (uint32)name, (uint32)len, 0, 0, 0);
    call(c, CN_OP_GETPEERNAME);
    return result(c);
}

static int32 APICALL _Socket_IoctlSocket(struct SocketIFace *Self, int32 s, uint32 req, APTR argp)
{
    CTX(-1);
    args(c, s, req, (uint32)argp, 0, 0, 0);
    call(c, CN_OP_IOCTL);
    return result(c);
}

static int32 APICALL _Socket_CloseSocket(struct SocketIFace *Self, int32 s)
{
    CTX(-1);
    args(c, s, 0, 0, 0, 0, 0);
    call(c, CN_OP_CLOSE);
    return result(c);
}

static int32 APICALL _Socket_WaitSelect(struct SocketIFace *Self, int32 nfds, APTR rd, APTR wr, APTR ex,
                                        struct timeval *tv, uint32 *sigs)
{
    CTX(-1);
    uint32 user = sigs ? *sigs : 0;
    if (nfds > CN_MAX_FD) {
        nfds = CN_MAX_FD;
    }
    args(c, nfds, (uint32)rd, (uint32)wr, (uint32)ex, (uint32)tv, 0);
    IExec->SetSignal(0, c->sigmask);
    call(c, CN_OP_SELECT);
    while (c->rq[CN_RQ_STATUS] == CN_PENDING) {
        uint32 bm = brkmask(c);
        uint32 got = IExec->Wait(c->sigmask | user | bm);
        uint32 other = got & (user | bm) & ~c->sigmask;
        if (other) {
            call(c, CN_OP_CANCEL);
            uint32 words = (nfds + 31) / 32;
            for (uint32 i = 0; i < words; i++) {
                if (rd) ((uint32 *)rd)[i] = 0;
                if (wr) ((uint32 *)wr)[i] = 0;
                if (ex) ((uint32 *)ex)[i] = 0;
            }
            if (other & bm) {
                uint32 brk = other & bm;
                IExec->SetSignal(brk, brk);
                if (sigs) {
                    *sigs = got & user;
                }
                seterr(c, E_INTR);
                return -1;
            }
            if (sigs) {
                *sigs = other;
            }
            return 0;
        }
        args(c, nfds, (uint32)rd, (uint32)wr, (uint32)ex, (uint32)tv, 1);
        IExec->SetSignal(0, c->sigmask);
        call(c, CN_OP_SELECT);
    }
    if (sigs) {
        *sigs = 0;
    }
    return result(c);
}

static void APICALL _Socket_SetSocketSignals(struct SocketIFace *Self, uint32 intr, uint32 io, uint32 urg)
{
    CTX();
    basectx(c)->breakmask = intr;
}

static int32 APICALL _Socket_getdtablesize(struct SocketIFace *Self) { return CN_MAX_FD; }

static int32 APICALL _Socket_Errno(struct SocketIFace *Self)
{
    CTX(0);
    return errctx(c)->err;
}

static void APICALL _Socket_SetErrnoPtr(struct SocketIFace *Self, APTR ptr, int32 size)
{
    CTX();
    struct Ctx *b = basectx(c);
    b->errptr = ptr;
    b->errsize = size;
    b->inh_mask &= ~INH_ERR;
}

static int32 APICALL _Socket_Dup2Socket(struct SocketIFace *Self, int32 from, int32 to)
{
    CTX(-1);
    args(c, from, to, 0, 0, 0, 0);
    call(c, CN_OP_DUP);
    return result(c);
}

/* ObtainSocket's domain, type and protocol are not checked: the socket
   keeps what it was made with. */
static int32 APICALL _Socket_ObtainSocket(struct SocketIFace *Self, int32 id, int32 domain, int32 type,
                                          int32 protocol)
{
    CTX(-1);
    args(c, id, 0, 0, 0, 0, 0);
    call(c, CN_OP_OBTAIN);
    return result(c);
}

static int32 APICALL _Socket_ReleaseSocket(struct SocketIFace *Self, int32 s, int32 id)
{
    CTX(-1);
    args(c, s, id, 0, 0, 0, 0);
    call(c, CN_OP_RELEASE);
    return result(c);
}

static int32 APICALL _Socket_ReleaseCopyOfSocket(struct SocketIFace *Self, int32 s, int32 id)
{
    CTX(-1);
    args(c, s, id, 1, 0, 0, 0);
    call(c, CN_OP_RELEASE);
    return result(c);
}

/* ---- addresses ---------------------------------------------------------------- */

static char *utoa(uint32 v, char *p)
{
    char t[12];
    int n = 0;
    do {
        t[n++] = '0' + v % 10;
        v /= 10;
    } while (v);
    while (n) {
        *p++ = t[--n];
    }
    return p;
}

static void ntoa(uint32 a, char *out)
{
    char *p = out;
    for (int i = 3; i >= 0; i--) {
        p = utoa((a >> (8 * i)) & 0xff, p);
        if (i) {
            *p++ = '.';
        }
    }
    *p = 0;
}

/* inet_aton rules: a, a.b, a.b.c, a.b.c.d; decimal, octal (0..) or hex (0x..) */
static int aton(const char *cp, uint32 *out)
{
    uint32 parts[4], n = 0;
    for (;;) {
        uint32 v = 0, basen = 10, digits = 0;
        if (*cp == '0') {
            basen = 8, cp++, digits = 1;
            if (*cp == 'x' || *cp == 'X') {
                basen = 16, cp++, digits = 0;
            }
        }
        for (;; cp++) {
            uint32 d;
            if (*cp >= '0' && *cp <= '9') d = *cp - '0';
            else if (basen == 16 && *cp >= 'a' && *cp <= 'f') d = *cp - 'a' + 10;
            else if (basen == 16 && *cp >= 'A' && *cp <= 'F') d = *cp - 'A' + 10;
            else break;
            if (d >= basen) return 0;
            v = v * basen + d;
            digits++;
        }
        if (!digits || n == 4) return 0;
        parts[n++] = v;
        if (*cp != '.') break;
        cp++;
    }
    if (*cp && *cp != ' ' && *cp != '\t' && *cp != '\n') return 0;
    uint32 a;
    switch (n) {
    case 1: a = parts[0]; break;
    case 2: if (parts[0] > 255 || parts[1] > 0xffffff) return 0; a = parts[0] << 24 | parts[1]; break;
    case 3: if (parts[0] > 255 || parts[1] > 255 || parts[2] > 0xffff) return 0;
        a = parts[0] << 24 | parts[1] << 16 | parts[2]; break;
    default: if (parts[0] > 255 || parts[1] > 255 || parts[2] > 255 || parts[3] > 255) return 0;
        a = parts[0] << 24 | parts[1] << 16 | parts[2] << 8 | parts[3]; break;
    }
    *out = a;
    return 1;
}

static STRPTR APICALL _Socket_Inet_NtoA(struct SocketIFace *Self, in_addr_t ip)
{
    CTX(NULL);
    ntoa(ip, c->ntoa);
    return c->ntoa;
}

static in_addr_t APICALL _Socket_inet_addr(struct SocketIFace *Self, STRPTR cp)
{
    uint32 a;
    return aton(cp, &a) ? a : INADDR_NONE;
}

static int32 APICALL _Socket_inet_aton(struct SocketIFace *Self, STRPTR cp, struct in_addr *addr)
{
    uint32 a;
    if (!aton(cp, &a)) {
        return 0;
    }
    if (addr) {
        addr->s_addr = a;
    }
    return 1;
}

static in_addr_t APICALL _Socket_Inet_LnaOf(struct SocketIFace *Self, in_addr_t in)
{
    if (IN_CLASSA(in)) return in & IN_CLASSA_HOST;
    if (IN_CLASSB(in)) return in & IN_CLASSB_HOST;
    return in & IN_CLASSC_HOST;
}

static in_addr_t APICALL _Socket_Inet_NetOf(struct SocketIFace *Self, in_addr_t in)
{
    if (IN_CLASSA(in)) return (in & IN_CLASSA_NET) >> IN_CLASSA_NSHIFT;
    if (IN_CLASSB(in)) return (in & IN_CLASSB_NET) >> IN_CLASSB_NSHIFT;
    return (in & IN_CLASSC_NET) >> IN_CLASSC_NSHIFT;
}

static in_addr_t APICALL _Socket_Inet_MakeAddr(struct SocketIFace *Self, in_addr_t net, in_addr_t host)
{
    if (net < 128) return (net << IN_CLASSA_NSHIFT) | (host & IN_CLASSA_HOST);
    if (net < 65536) return (net << IN_CLASSB_NSHIFT) | (host & IN_CLASSB_HOST);
    if (net < 16777216) return (net << IN_CLASSC_NSHIFT) | (host & IN_CLASSC_HOST);
    return net | host;
}

static in_addr_t APICALL _Socket_inet_network(struct SocketIFace *Self, STRPTR cp)
{
    uint32 parts[4], n = 0;
    while (n < 4) {
        uint32 v = 0, d = 0;
        while (*cp >= '0' && *cp <= '9') {
            v = v * 10 + (*cp++ - '0');
            d++;
        }
        if (!d) return INADDR_NONE;
        parts[n++] = v;
        if (*cp != '.') break;
        cp++;
    }
    uint32 a = 0;
    for (uint32 i = 0; i < n; i++) {
        a = a << 8 | (parts[i] & 0xff);
    }
    return a;
}

static STRPTR APICALL _Socket_inet_ntop(struct SocketIFace *Self, int32 af, APTR src, STRPTR dst, int32 size)
{
    char t[16];
    if (af != AF_INET) {
        notimpl(Self, "inet_ntop");
        return NULL;
    }
    ntoa(*(uint32 *)src, t);
    if ((int32)slen(t) >= size) {
        CTX(NULL);
        seterr(c, E_NOSPC);
        return NULL;
    }
    scopy(dst, t, size);
    return dst;
}

static int32 APICALL _Socket_inet_pton(struct SocketIFace *Self, int32 af, STRPTR src, APTR dst)
{
    uint32 parts = 0, v = 0, digits = 0, a = 0;
    if (af != AF_INET) {
        CTX(-1);
        seterr(c, E_AFNOSUPPORT);
        return -1;
    }
    for (;; src++) {
        if (*src >= '0' && *src <= '9') {
            v = v * 10 + (*src - '0');
            if (++digits > 3 || v > 255) return 0;
        } else if ((*src == '.' || *src == 0) && digits) {
            a = a << 8 | v;
            parts++;
            v = digits = 0;
            if (*src == 0) break;
            if (parts == 4) return 0;
        } else {
            return 0;
        }
    }
    if (parts != 4) return 0;
    *(uint32 *)dst = a;
    return 1;
}

/* ---- names ------------------------------------------------------------------------ */

static struct hostent *fillhost(struct Ctx *c, const char *name, const uint32 *addrs, int n)
{
    scopy(c->he_name, name, sizeof c->he_name);
    c->he_aliases[0] = NULL;
    for (int i = 0; i < n && i < 32; i++) {
        c->he_addr[i] = addrs[i];
        c->he_addrs[i] = (char *)&c->he_addr[i];
    }
    c->he_addrs[n < 32 ? n : 32] = NULL;
    c->he.h_name = c->he_name;
    c->he.h_aliases = c->he_aliases;
    c->he.h_addrtype = AF_INET;
    c->he.h_length = 4;
    c->he.h_addr_list = (__BYTE **)c->he_addrs;
    return &c->he;
}

static int resolve(struct Ctx *c, const char *name, uint32 *addrs, int max, char **canon)
{
    uint32 a;
    if (aton(name, &a)) {
        addrs[0] = a;
        *canon = (char *)name;
        return 1;
    }
    args(c, (uint32)name, (uint32)c->resolve, sizeof c->resolve, 0, 0, 0);
    blockcall(c, CN_OP_RESOLVE); /* the host looks it up without stopping the machine */
    int32 n = (int32)c->rq[CN_RQ_RESULT];
    if (n <= 0) {
        return 0;
    }
    for (int i = 0; i < n && i < max; i++) {
        memcpy(&addrs[i], c->resolve + 4 * i, 4);
    }
    *canon = (char *)c->resolve + 4 * n;
    return n < max ? n : max;
}

static struct hostent *APICALL _Socket_gethostbyname(struct SocketIFace *Self, STRPTR name)
{
    CTX(NULL);
    uint32 addrs[32];
    char *canon;
    int n = resolve(c, name, addrs, 32, &canon);
    if (n == 0) {
        setherr(c, HOST_NOT_FOUND);
        return NULL;
    }
    return fillhost(c, canon, addrs, n);
}

static struct hostent *APICALL _Socket_gethostbyaddr(struct SocketIFace *Self, STRPTR addr, int32 len, int32 type)
{
    CTX(NULL);
    uint32 a;
    if (type != AF_INET || len != 4) {
        setherr(c, HOST_NOT_FOUND);
        return NULL;
    }
    memcpy(&a, addr, 4);
    args(c, a, (uint32)c->resolve, sizeof c->resolve, 0, 0, 0);
    blockcall(c, CN_OP_REVERSE);
    if ((int32)c->rq[CN_RQ_RESULT] < 0) {
        setherr(c, HOST_NOT_FOUND);
        return NULL;
    }
    char name[256];
    scopy(name, (char *)c->resolve, sizeof name);
    return fillhost(c, name, &a, 1);
}

static int32 APICALL _Socket_gethostname(struct SocketIFace *Self, STRPTR name, int32 len)
{
    CTX(-1);
    args(c, (uint32)name, len, 0, 0, 0, 0);
    call(c, CN_OP_HOSTNAME);
    return result(c);
}

static in_addr_t APICALL _Socket_gethostid(struct SocketIFace *Self) { return 0x7f000001; }

static const struct { const char *name; uint16 port; uint8 udp; } services[] = {
    { "ftp-data", 20, 0 }, { "ftp", 21, 0 }, { "ssh", 22, 0 }, { "telnet", 23, 0 }, { "smtp", 25, 0 },
    { "domain", 53, 0 }, { "domain", 53, 1 }, { "http", 80, 0 }, { "www", 80, 0 }, { "pop3", 110, 0 },
    { "nntp", 119, 0 }, { "ntp", 123, 1 }, { "imap", 143, 0 }, { "https", 443, 0 }, { "submission", 587, 0 },
    { "imaps", 993, 0 }, { "pop3s", 995, 0 }, { NULL, 0, 0 } };

static struct servent *servent(struct Ctx *c, int i, const char *proto)
{
    c->se_aliases[0] = NULL;
    c->se.s_name = (STRPTR)services[i].name;
    c->se.s_aliases = c->se_aliases;
    c->se.s_port = services[i].port;
    c->se.s_proto = (STRPTR)(services[i].udp ? "udp" : "tcp");
    return &c->se;
}

static struct servent *APICALL _Socket_getservbyname(struct SocketIFace *Self, STRPTR name, STRPTR proto)
{
    CTX(NULL);
    for (int i = 0; services[i].name; i++) {
        if (seq(services[i].name, name) && (!proto || seq(proto, services[i].udp ? "udp" : "tcp"))) {
            return servent(c, i, proto);
        }
    }
    return NULL;
}

static struct servent *APICALL _Socket_getservbyport(struct SocketIFace *Self, int32 port, STRPTR proto)
{
    CTX(NULL);
    for (int i = 0; services[i].name; i++) {
        if (services[i].port == port && (!proto || seq(proto, services[i].udp ? "udp" : "tcp"))) {
            return servent(c, i, proto);
        }
    }
    return NULL;
}

static const struct { const char *name; int32 num; } protos[] = {
    { "ip", 0 }, { "icmp", 1 }, { "tcp", 6 }, { "udp", 17 }, { NULL, 0 } };

static struct protoent *protoent(struct Ctx *c, int i)
{
    c->pe_aliases[0] = NULL;
    c->pe.p_name = (STRPTR)protos[i].name;
    c->pe.p_aliases = c->pe_aliases;
    c->pe.p_proto = protos[i].num;
    return &c->pe;
}

static struct protoent *APICALL _Socket_getprotobyname(struct SocketIFace *Self, STRPTR name)
{
    CTX(NULL);
    for (int i = 0; protos[i].name; i++) {
        if (seq(protos[i].name, name)) {
            return protoent(c, i);
        }
    }
    return NULL;
}

static struct protoent *APICALL _Socket_getprotobynumber(struct SocketIFace *Self, int32 num)
{
    CTX(NULL);
    for (int i = 0; protos[i].name; i++) {
        if (protos[i].num == num) {
            return protoent(c, i);
        }
    }
    return NULL;
}

static int parseport(const char *serv, int udp, uint16 *port)
{
    uint32 v = 0;
    const char *p = serv;
    if (!serv) {
        *port = 0;
        return 1;
    }
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (*p++ - '0');
    }
    if (*p == 0 && p != serv && v < 65536) {
        *port = v;
        return 1;
    }
    for (int i = 0; services[i].name; i++) {
        if (seq(services[i].name, serv) && services[i].udp == udp) {
            *port = services[i].port;
            return 1;
        }
    }
    return 0;
}

struct AiBlock {
    struct addrinfo ai;
    struct sockaddr_in sa;
    char canon[256];
};

static void APICALL _Socket_freeaddrinfo(struct SocketIFace *Self, struct addrinfo *ai)
{
    while (ai) {
        struct addrinfo *next = ai->ai_next;
        IExec->FreeVec(ai);
        ai = next;
    }
}

static int32 APICALL _Socket_getaddrinfo(struct SocketIFace *Self, STRPTR host, STRPTR serv,
                                         struct addrinfo *hints, struct addrinfo **res)
{
    CTX(EAI_MEMORY);
    int family = hints ? hints->ai_family : 0, flags = hints ? hints->ai_flags : 0;
    int socktype = hints && hints->ai_socktype ? hints->ai_socktype : SOCK_STREAM;
    int protocol = hints && hints->ai_protocol ? hints->ai_protocol : (socktype == SOCK_DGRAM ? 17 : 6);
    uint32 addrs[32];
    char *canon = host;
    int n;
    uint16 port;
    *res = NULL;
    if (family != 0 && family != AF_INET) {
        return EAI_FAMILY;
    }
    if (!host && !serv) {
        return EAI_NONAME;
    }
    if (!parseport(serv, socktype == SOCK_DGRAM, &port)) {
        return EAI_SERVICE;
    }
    if (!host) {
        addrs[0] = flags & AI_PASSIVE ? INADDR_ANY : INADDR_LOOPBACK;
        n = 1;
        canon = (char *)"localhost";
    } else if (flags & AI_NUMERICHOST) {
        n = aton(host, &addrs[0]);
        if (!n) {
            return EAI_NONAME;
        }
    } else {
        n = resolve(c, host, addrs, 32, &canon);
        if (!n) {
            return EAI_NONAME;
        }
    }
    struct addrinfo *first = NULL, **link = &first;
    for (int i = 0; i < n; i++) {
        struct AiBlock *b = IExec->AllocVecTags(sizeof *b, AVT_ClearWithValue, 0, TAG_DONE);
        if (!b) {
            _Socket_freeaddrinfo(Self, first);
            return EAI_MEMORY;
        }
        b->sa.sin_len = sizeof b->sa;
        b->sa.sin_family = AF_INET;
        b->sa.sin_port = port;
        b->sa.sin_addr.s_addr = addrs[i];
        b->ai.ai_family = AF_INET;
        b->ai.ai_socktype = socktype;
        b->ai.ai_protocol = protocol;
        b->ai.ai_addrlen = sizeof b->sa;
        b->ai.ai_addr = (struct sockaddr *)&b->sa;
        if (i == 0 && (flags & AI_CANONNAME)) {
            scopy(b->canon, canon, sizeof b->canon);
            b->ai.ai_canonname = b->canon;
        }
        *link = &b->ai;
        link = &b->ai.ai_next;
    }
    *res = first;
    return 0;
}

static STRPTR APICALL _Socket_gai_strerror(struct SocketIFace *Self, int32 e)
{
    switch (e) {
    case 0: return (STRPTR) "Success";
    case EAI_NONAME: return (STRPTR) "Name or service not known";
    case EAI_AGAIN: return (STRPTR) "Temporary failure in name resolution";
    case EAI_FAIL: return (STRPTR) "Non-recoverable failure in name resolution";
    case EAI_FAMILY: return (STRPTR) "Address family not supported";
    case EAI_SOCKTYPE: return (STRPTR) "Socket type not supported";
    case EAI_SERVICE: return (STRPTR) "Service not supported for socket type";
    case EAI_MEMORY: return (STRPTR) "Out of memory";
    default: return (STRPTR) "Unknown error";
    }
}

static int32 APICALL _Socket_getnameinfo(struct SocketIFace *Self, struct sockaddr *sa, uint32 salen, STRPTR host,
                                         uint32 hostlen, STRPTR serv, uint32 servlen, uint32 flags)
{
    CTX(EAI_MEMORY);
    struct sockaddr_in *in = (struct sockaddr_in *)sa;
    if (!sa || sa->sa_family != AF_INET) {
        return EAI_FAMILY;
    }
    if (host && hostlen) {
        int done = 0;
        if (!(flags & NI_NUMERICHOST)) {
            args(c, in->sin_addr.s_addr, (uint32)c->resolve, sizeof c->resolve, 0, 0, 0);
            blockcall(c, CN_OP_REVERSE);
            if ((int32)c->rq[CN_RQ_RESULT] >= 0) {
                scopy(host, (char *)c->resolve, hostlen);
                done = 1;
            } else if (flags & NI_NAMEREQD) {
                return EAI_NONAME;
            }
        }
        if (!done) {
            char t[16];
            ntoa(in->sin_addr.s_addr, t);
            scopy(host, t, hostlen);
        }
    }
    if (serv && servlen) {
        char t[8];
        *utoa(in->sin_port, t) = 0;
        scopy(serv, t, servlen);
    }
    return 0;
}

/* ---- SocketBaseTags ------------------------------------------------------------- */

static int32 APICALL _Socket_SocketBaseTagList(struct SocketIFace *Self, struct TagItem *tags)
{
    CTX(-1);
    int32 index = 0;
    for (struct TagItem *t = tags; t; t++, index++) {
        if (t->ti_Tag == TAG_DONE) {
            break;
        }
        if (t->ti_Tag == TAG_IGNORE) {
            continue;
        }
        if (t->ti_Tag == TAG_MORE) {
            t = (struct TagItem *)t->ti_Data - 1;
            continue;
        }
        if (t->ti_Tag == TAG_SKIP) {
            t += t->ti_Data;
            continue;
        }
        uint32 code = SBTM_CODE(t->ti_Tag), set = t->ti_Tag & SBTF_SET, ref = t->ti_Tag & SBTF_REF;
        uint32 *where = ref ? (uint32 *)t->ti_Data : (uint32 *)&t->ti_Data;
        uint32 v = *where;
        switch (code) {
        case SBTC_BREAKMASK:
            if (set) basectx(c)->breakmask = v; else *where = brkmask(c);
            break;
        case SBTC_SIGIOMASK:
        case SBTC_SIGURGMASK:
        case SBTC_SIGEVENTMASK:
        case SBTC_SIG_ADDRESS_CHANGE_MASK:
            if (!set) *where = 0;
            break;
        case SBTC_ERRNO:
            if (set) seterr(c, v); else *where = errctx(c)->err;
            break;
        case SBTC_HERRNO:
            if (set) setherr(c, v); else *where = errctx(c)->herr;
            break;
        case SBTC_DTABLESIZE:
            if (!set) *where = CN_MAX_FD;
            break;
        case SBTC_ERRNOBYTEPTR:
        case SBTC_ERRNOWORDPTR:
        case SBTC_ERRNOLONGPTR:
            if (set) {
                struct Ctx *b = basectx(c);
                b->errptr = (APTR)v;
                b->errsize = code == SBTC_ERRNOBYTEPTR ? 1 : code == SBTC_ERRNOWORDPTR ? 2 : 4;
                b->inh_mask &= ~INH_ERR; /* its own now */
            } else {
                *where = (uint32)errctx(c)->errptr;
            }
            break;
        case SBTC_HERRNOLONGPTR:
            if (set) {
                basectx(c)->herrptr = (int32 *)v;
                basectx(c)->inh_mask &= ~INH_HERR;
            } else {
                *where = (uint32)errctx(c)->herrptr;
            }
            break;
        case SBTC_LOGTAGPTR:
        case SBTC_LOGFACILITY:
        case SBTC_LOGMASK:
        case SBTC_LOGSTAT:
            if (!set) *where = 0;
            break;
        case SBTC_ERROR_HOOK:
            if (set) {
                basectx(c)->errhook = (struct Hook *)v;
                basectx(c)->inh_mask &= ~INH_HOOK;
            } else {
                *where = (uint32)errctx(c)->errhook;
            }
            break;
        case SBTC_CAN_SHARE_LIBRARY_BASES:
            if (!set) *where = TRUE;
            break;
        case SBTC_HAVE_DNS_API: /* ObtainDomainNameServerList (the host's servers) */
            if (set) return index + 1;
            *where = TRUE;
            break;
        case SBTC_HAVE_ROUTING_API:
        case SBTC_HAVE_INTERFACE_API:
        case SBTC_HAVE_MONITORING_API:
        case SBTC_HAVE_STATUS_API:
        case SBTC_HAVE_LOCAL_DATABASE_API:
        case SBTC_HAVE_KERNEL_MEMORY_API:
        case SBTC_HAVE_SERVER_API:
        case SBTC_HAVE_ROADSHOWDATA_API:
        case SBTC_HAVE_GETHOSTADDR_R_API:
            if (set) return index + 1;
            *where = FALSE;
            break;
        case SBTC_HAVE_ADDRESS_CONVERSION_API:
            if (set) return index + 1;
            *where = TRUE;
            break;
        case SBTC_ERRNOSTRPTR:
        case SBTC_HERRNOSTRPTR:
            if (set) return index + 1;
            *where = (uint32) "Error";
            break;
        default:
            return index + 1; /* unknown code: tell which tag */
        }
    }
    return 0;
}

static int32 VARARGS68K APICALL _Socket_SocketBaseTags(struct SocketIFace *Self, ...)
{
    va_list ap;
    va_startlinear(ap, Self);
    struct TagItem *tags = (struct TagItem *)__builtin_getlinearva(ap); /* va_getlinearva, without the type error gcc 15 gives */
    int32 r = _Socket_SocketBaseTagList(Self, tags);
    va_end(ap);
    return r;
}

/* ---- DNS API -------------------------------------------------------------------- */

/* The list ObtainDomainNameServerList() hands out: one allocation, freed
   by ReleaseDomainNameServerList(). */
struct DnsBlock {
    struct List list;
    struct DomainNameServerNode node[16];
    char addr[16][16];
};

/* The host's DNS servers (the device reads them from the host's own
   configuration). clib4's resolver asks for this list when
   DEVS:Internet/name_resolution names no server; Roadshow fills it from
   DHCP. The guest's sockets are the host's, so these servers, even a
   host-only one such as 127.0.0.53, are the ones that answer. */
static struct List *APICALL _Socket_ObtainDomainNameServerList(struct SocketIFace *Self)
{
    CTX(NULL);
    uint32 ns[16];
    struct DnsBlock *b = IExec->AllocVecTags(sizeof *b, AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_DONE);
    if (b == NULL) {
        seterr(c, E_NOMEM);
        return NULL;
    }
    IExec->NewList(&b->list);
    args(c, (uint32)ns, sizeof ns, 0, 0, 0, 0);
    call(c, CN_OP_DNSSERVERS);
    int32 n = result(c);
    if (n < 0) {
        IExec->FreeVec(b); /* the host could not say: no list (errno set) */
        return NULL;
    }
    for (int32 i = 0; i < n && i < 16; i++) {
        struct DomainNameServerNode *d = &b->node[i];
        ntoa(ns[i], b->addr[i]);
        d->dnsn_Size = sizeof *d;
        d->dnsn_Address = (STRPTR)b->addr[i];
        d->dnsn_UseCount = 1; /* "dynamic", as servers from DHCP */
        IExec->AddTail(&b->list, (struct Node *)&d->dnsn_MinNode);
    }
    return &b->list;
}

/* the servers are the host's: one a DHCP client or prefs program adds or
   removes is accepted and not used */
static int32 APICALL _Socket_AddDomainNameServer(struct SocketIFace *Self, STRPTR address)
{
    return 0;
}

static int32 APICALL _Socket_RemoveDomainNameServer(struct SocketIFace *Self, STRPTR address)
{
    return 0;
}

static void APICALL _Socket_ReleaseDomainNameServerList(struct SocketIFace *Self, struct List *list)
{
    if (list) {
        IExec->FreeVec(list); /* the list is the start of its DnsBlock */
    }
}

static int32 APICALL _Socket_GetSocketEvents(struct SocketIFace *Self, uint32 *events)
{
    return -1; /* no socket events are sent (SO_EVENTMASK is not supported yet) */
}

#include "vectors.h"

/* ---- the library ---------------------------------------------------------------- */

static uint32 APICALL lm_Obtain(struct LibraryManagerInterface *Self) { return ++Self->Data.RefCount; }
static uint32 APICALL lm_Release(struct LibraryManagerInterface *Self) { return --Self->Data.RefCount; }

static const CONST_APTR openInterfaces[];


static struct Library *APICALL lm_Open(struct LibraryManagerInterface *Self, uint32 version)
{
    struct Library *lib = Self->Data.LibBase;
    struct Task *me = IExec->FindTask(NULL);
    struct Ctx *c = findctx(me);
    if (c == NULL && (c = newctx(me)) == NULL) {
        return NULL;
    }
    /* a base of its own for this opener (as Roadshow's): the sockets that
       calls through it use are the opener's, whichever task makes them */
    /* a closed base is used again rather than freed: a program may still
       touch its interface after CloseLibrary, or exec may, in another task */
    struct OpenBase *ob = NULL;
    IExec->Disable();
    struct MinNode *n = base->closed.mlh_Head;
    if (n->mln_Succ) {
        IExec->Remove((struct Node *)n);
        ob = OB_OF(n);
    }
    IExec->Enable();
    if (ob == NULL) {
        ob = (struct OpenBase *)IExec->CreateLibraryTags(CLT_DataSize, sizeof(struct OpenBase), CLT_Interfaces,
                                                         openInterfaces, CLT_NoLegacyIFace, TRUE, TAG_DONE);
    }
    if (ob != NULL) {
        ob->lib.lib_Node.ln_Type = NT_LIBRARY;
        ob->lib.lib_Node.ln_Name = lib->lib_Node.ln_Name;
        ob->lib.lib_Flags = lib->lib_Flags;
        ob->lib.lib_Version = lib->lib_Version;
        ob->lib.lib_Revision = lib->lib_Revision;
        ob->lib.lib_IdString = lib->lib_IdString;
        ob->lib.lib_OpenCnt = 1;
        ob->owner = c;
        IExec->Disable();
        IExec->AddTail((struct List *)&base->opens, (struct Node *)&ob->node);
        IExec->Enable();
    }
    c->opens++;
    lib->lib_OpenCnt++;
    return ob != NULL ? &ob->lib : lib; /* without memory: the shared base, as before */
}

static BPTR APICALL lm_Close(struct LibraryManagerInterface *Self)
{
    struct Library *lb = Self->Data.LibBase;
    struct Library *lib = &base->lib;
    struct Ctx *c;
    BOOL last = FALSE;
    IExec->Forbid(); /* the owner's context may be going in another task (reap) */
    if (lb != lib) {
        /* the opener's own base: its context is the one to release, even
           when another task closes it (none when it has gone already) */
        struct OpenBase *ob = (struct OpenBase *)lb;
        c = ob->owner;
        IExec->Remove((struct Node *)&ob->node);
        ob->owner = NULL;
        IExec->AddTail((struct List *)&base->closed, (struct Node *)&ob->node);
    } else {
        c = findctx(IExec->FindTask(NULL));
    }
    if (c && --c->opens <= 0) {
        last = TRUE;
    }
    IExec->Permit();
    if (last) {
        freectx(c);
    }
    lib->lib_OpenCnt--;
    /* the contexts of tasks that have gone; a living subtask that uses
       its parent's base without opening keeps its own (its sockets, and
       its signal bit, which only it can free) */
    reap();
    return 0;
}

/* Never unloaded: the device keeps the sockets of every task. */
static BPTR APICALL lm_Expunge(struct LibraryManagerInterface *Self) { return 0; }

static const APTR lib_manager_vectors[] = { (APTR)lm_Obtain, (APTR)lm_Release, NULL, NULL, (APTR)lm_Open,
                                            (APTR)lm_Close, (APTR)lm_Expunge, NULL, (APTR)-1 };

static const struct TagItem lib_managerTags[] = { { MIT_Name, (Tag) "__library" },
                                                  { MIT_VectorTable, (Tag)lib_manager_vectors },
                                                  { MIT_Version, 1 },
                                                  { TAG_DONE, 0 } };
static const struct TagItem main_Tags[] = { { MIT_Name, (Tag) "main" },
                                            { MIT_VectorTable, (Tag)main_vectors },
                                            { MIT_Version, 1 },
                                            { TAG_DONE, 0 } };
static const CONST_APTR libInterfaces[] = { lib_managerTags, main_Tags, NULL };
static const CONST_APTR openInterfaces[] = { lib_managerTags, main_Tags, NULL };

static int startDevice(void)
{
    struct PCIDevice *dev = IPCI->FindDeviceTags(FDT_VendorID, CN_VENDOR_ID, FDT_DeviceID, CN_DEVICE_ID, TAG_DONE);
    if (dev == NULL) {
        IExec->DebugPrintF("[celeritas bsdsocket] no Celeritas socket device\n");
        return 0;
    }
    if (!dev->Lock(PCI_LOCK_EXCLUSIVE)) {
        IExec->DebugPrintF("[celeritas bsdsocket] the device is in use\n");
        IPCI->FreeDevice(dev);
        return 0;
    }
    base->pci = dev;
    uint16 cmd = dev->ReadConfigWord(PCI_COMMAND);
    dev->WriteConfigWord(PCI_COMMAND, cmd | PCI_COMMAND_MEMORY | 0x0400 /* INTx off */);
    uint32 phys = dev->ReadConfigLong(PCI_BASE_ADDRESS_0) & PCI_BASE_ADDRESS_MEM_MASK;
    struct PCIResourceRange *rr = dev->GetResourceRange(0);
    uint32 virt = 0;
    if (rr) {
        if (rr->Physical == phys) {
            virt = rr->BaseAddress;
        }
        dev->FreeResourceRange(rr);
    }
    if (!virt) {
        IExec->DebugPrintF("[celeritas bsdsocket] no mapping for BAR0 at 0x%08lx\n", phys);
        return 0;
    }
    base->regs = (volatile uint32 *)virt;
    if (base->regs[CN_REG_MAGIC / 4] != CN_MAGIC || base->regs[CN_REG_VERSION / 4] != CN_VERSION) {
        IExec->DebugPrintF("[celeritas bsdsocket] unknown device version\n");
        return 0;
    }
    base->regs[CN_REG_RESET / 4] = 1; /* sockets left from before a reboot */
    base->irqnum = dev->MapInterrupt();
    base->irq.is_Node.ln_Type = NT_INTERRUPT;
    base->irq.is_Node.ln_Pri = 0;
    base->irq.is_Node.ln_Name = (STRPTR)LIBNAME;
    base->irq.is_Data = base;
    base->irq.is_Code = (VOID(*)())irqHandler;
    base->irqAdded = IExec->AddIntServer(base->irqnum, &base->irq);
    if (!base->irqAdded) {
        IExec->DebugPrintF("[celeritas bsdsocket] no interrupt server\n");
        return 0;
    }
    dev->WriteConfigWord(PCI_COMMAND, dev->ReadConfigWord(PCI_COMMAND) & ~0x0400 /* INTx on */);
    IExec->DebugPrintF("[celeritas bsdsocket] %s: device at 0x%08lx, interrupt %lu\n", VSTRING, phys,
                       base->irqnum);
    return 1;
}

static struct Library *libInit(struct Library *lib, BPTR seglist, struct ExecIFace *iexec)
{
    IExec = iexec;
    base = (struct SockBase *)lib;
    lib->lib_Node.ln_Type = NT_LIBRARY;
    lib->lib_Node.ln_Pri = 0;
    lib->lib_Node.ln_Name = (STRPTR)LIBNAME;
    lib->lib_Flags = LIBF_SUMUSED | LIBF_CHANGED;
    lib->lib_Version = VERSION;
    lib->lib_Revision = REVISION;
    lib->lib_IdString = (STRPTR)VSTRING;
    base->seglist = seglist;
    base->idos = NULL;
    base->reap_pass = 0;
    IExec->NewMinList(&base->ctxs);
    IExec->NewMinList(&base->opens);
    IExec->NewMinList(&base->closed);
    base->noshare = FALSE;
    ExpansionBase = IExec->OpenLibrary("expansion.library", 50);
    IPCI = ExpansionBase ? (struct PCIIFace *)IExec->GetInterface(ExpansionBase, "pci", 1, NULL) : NULL;
    if (IPCI == NULL || !startDevice()) {
        /* no device (stock QEMU): not installed, so Roadshow is used */
        if (base->irqAdded) {
            IExec->RemIntServer(base->irqnum, &base->irq);
        }
        if (base->pci) {
            base->pci->Unlock();
            IPCI->FreeDevice(base->pci);
        }
        if (IPCI) IExec->DropInterface((struct Interface *)IPCI);
        if (ExpansionBase) IExec->CloseLibrary(ExpansionBase);
        return NULL;
    }
    return lib;
}

static const struct TagItem libCreateTags[] = { { CLT_DataSize, sizeof(struct SockBase) },
                                                { CLT_InitFunc, (Tag)libInit },
                                                { CLT_Interfaces, (Tag)libInterfaces },
                                                { TAG_DONE, 0 } };

static const struct Resident lib_res __attribute__((used)) = {
    RTC_MATCHWORD, (struct Resident *)&lib_res, (APTR)(&lib_res + 1), RTF_NATIVE | RTF_AUTOINIT, VERSION,
    NT_LIBRARY,    0, (STRPTR)LIBNAME, (STRPTR)VSTRING, (APTR)libCreateTags };

int32 _start(void) { return RETURN_FAIL; }
