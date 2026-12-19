/*
 * Celeritas socket device: the interface between QEMU and the guest's
 * bsdsocket.library. Shared by both sides; plain C, no QEMU types.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: MIT
 *
 * The device is a PCI function with one 4 KB memory BAR (BAR0). Registers
 * are 32 bits wide and big-endian (the guest's own byte order):
 *
 *   CN_REG_MAGIC      R   CN_MAGIC
 *   CN_REG_VERSION    R   CN_VERSION
 *   CN_REG_CALL       W   guest virtual address of a struct CNRequest:
 *                         the call runs before the write returns
 *   CN_REG_NEXTREADY  R   the next context whose wait is over, or
 *                         CN_NONE; the interrupt (INTA) stays raised
 *                         while contexts are waiting to be read
 *   CN_REG_RESET      W   closes every socket of every context
 *
 * All addresses the guest passes (the request, buffers, socket addresses,
 * fd sets) are guest virtual addresses; the device translates them with the
 * guest CPU's own MMU at the time of the call.
 *
 * Calls never block the guest CPU. When a blocking call cannot finish yet,
 * the device answers CN_PENDING and watches the host socket; when it is
 * ready (or a WaitSelect timeout runs out) the context is queued for
 * CN_REG_NEXTREADY and the interrupt is raised. The guest then makes the
 * same call again.
 */
#ifndef CELERITAS_NET_H
#define CELERITAS_NET_H

#define CN_VENDOR_ID      0x1b36
#define CN_DEVICE_ID      0x00ce

#define CN_MAGIC          0x43454c4e /* "CELN" */
#define CN_VERSION        1

#define CN_REG_MAGIC      0x00
#define CN_REG_VERSION    0x04
#define CN_REG_CALL       0x08
#define CN_REG_NEXTREADY  0x0c
#define CN_REG_RESET      0x10

#define CN_NONE           0xffffffffu

#define CN_MAX_CTX        64
#define CN_MAX_FD         128   /* per context (getdtablesize) */
#define CN_MAX_IO         (256 * 1024)  /* bytes per send/recv call */
#define CN_MAX_RELEASED   64    /* sockets handed between tasks (ReleaseSocket) */

/* struct CNRequest: 32-bit big-endian words */
#define CN_RQ_OP          0
#define CN_RQ_CTX         1
#define CN_RQ_STATUS      2     /* out: CN_DONE or CN_PENDING */
#define CN_RQ_RESULT      3     /* out */
#define CN_RQ_ERRNO       4     /* out: Amiga (BSD) errno when result < 0 */
#define CN_RQ_ARG         5     /* 8 argument words */
#define CN_RQ_WORDS       13

#define CN_DONE           0
#define CN_PENDING        1

enum {
    CN_OP_OPEN = 1,      /* -> context number */
    CN_OP_CLOSECTX,      /* closes all the context's sockets */
    CN_OP_SOCKET,        /* domain, type, protocol -> fd */
    CN_OP_BIND,          /* fd, addr, addrlen */
    CN_OP_LISTEN,        /* fd, backlog */
    CN_OP_ACCEPT,        /* fd, addr, addrlen ptr -> fd */
    CN_OP_CONNECT,       /* fd, addr, addrlen */
    CN_OP_SEND,          /* fd, buf, len, flags, to, tolen */
    CN_OP_RECV,          /* fd, buf, len, flags, from, fromlen ptr */
    CN_OP_SHUTDOWN,      /* fd, how */
    CN_OP_SETSOCKOPT,    /* fd, level, name, value, len */
    CN_OP_GETSOCKOPT,    /* fd, level, name, value, len ptr */
    CN_OP_GETSOCKNAME,   /* fd, addr, addrlen ptr */
    CN_OP_GETPEERNAME,   /* fd, addr, addrlen ptr */
    CN_OP_CLOSE,         /* fd */
    CN_OP_IOCTL,         /* fd, request, arg ptr */
    CN_OP_SELECT,        /* nfds, read, write, except, timeval ptr, again */
    CN_OP_CANCEL,        /* ends the context's wait */
    CN_OP_NONBLOCK,      /* fd -> 1 when the fd is non-blocking */
    CN_OP_RESOLVE,       /* name, out, outlen -> number of IPv4 addresses */
    CN_OP_REVERSE,       /* address (network order), out, outlen */
    CN_OP_HOSTNAME,      /* out, outlen */
    CN_OP_DUP,           /* fd, wanted fd (-1: lowest free) -> fd */
    CN_OP_RELEASE,       /* fd, id (-1: a new one), keep a copy -> id */
    CN_OP_OBTAIN,        /* id -> fd (the socket moves to this context) */
    CN_OP_DNSSERVERS,    /* out, outlen -> number of IPv4 name servers */
    CN_OP_SHARE,         /* owner context (CN_NONE: own) -> 0; this context
                            uses the owner's sockets (a shared library base) */
};

/* CN_OP_DNSSERVERS output: the host's DNS servers, 4 bytes each (network
   order), at most outlen / 4 of them. The guest's sockets are the host's,
   so a host-only resolver such as 127.0.0.53 is reachable too. */

/* CN_OP_RESOLVE output: count IPv4 addresses (4 bytes each, network
   order), then the official name, NUL-terminated. */

#endif
