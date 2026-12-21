/*
 * Celeritas socket device: the guest's socket calls run as the host's own
 * socket calls. The guest's bsdsocket.library hands each call over in a
 * request block; see include/hw/misc/celeritas_net.h for the interface.
 *
 * The guest behaves like any other program on the host: it has the host's
 * addresses, binds the host's ports and shares its loopback.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "system/tcg.h"
#include "exec/tb-flush.h"
#include "migration/blocker.h"
#include "qemu/range.h"
#include "qemu/main-loop.h"
#include "qemu/thread.h"
#include "qemu/cutils.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "hw/misc/celeritas_guestmem.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/cpu.h"
#include "exec/target_page.h"
#include "system/memory.h"
#include "hw/misc/celeritas_net.h"

#ifndef _WIN32
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <fcntl.h>
#include <limits.h>
#include <ifaddrs.h>
#include <net/if.h>
#else
#include <iphlpapi.h>
#endif

#define TYPE_CELERITAS_NET "celeritas-net"
OBJECT_DECLARE_SIMPLE_TYPE(CNState, CELERITAS_NET)

/* Amiga (Roadshow, BSD) numbers */
#define A_SOL_SOCKET 0xffff
#define A_EINTR 4
#define A_EBADF 9
#define A_ENOMEM 12
#define A_EFAULT 14
#define A_EINVAL 22
#define A_EMFILE 24
#define A_EWOULDBLOCK 35
#define A_EINPROGRESS 36
#define A_EALREADY 37
#define A_ENOPROTOOPT 42
#define A_EAFNOSUPPORT 47
#define A_EACCES 13
#define A_EPROTONOSUPPORT 43
#define A_ESOCKTNOSUPPORT 44
#define A_ENOSYS 78

#define A_MSG_OOB 0x1
#define A_MSG_PEEK 0x2
#define A_MSG_DONTROUTE 0x4
#define A_MSG_EOR 0x8
#define A_MSG_TRUNC 0x10
#define A_MSG_CTRUNC 0x20
#define A_MSG_WAITALL 0x40
#define A_MSG_DONTWAIT 0x80

#define A_FIONBIO 0x8004667e
#define A_FIONREAD 0x4004667f
#define A_FIOASYNC 0x8004667d

typedef struct CNSock {
    int hfd;          /* host fd, -1 = free */
    bool nonblock;    /* the guest's FIONBIO */
    bool connecting;  /* a blocking connect() in progress */
} CNSock;

/* a name lookup running on a worker thread (getaddrinfo can take seconds:
   never with the global lock held) */
typedef struct CNDns {
    struct CNCtx *c;  /* NULL when the context went away meanwhile */
    bool reverse, done;
    int rc;
    char name[256];   /* the name looked up, or (reverse) the result */
    uint32_t addr;    /* (reverse) the address looked up */
    struct addrinfo *ai;
} CNDns;

typedef struct CNCtx {
    struct CNState *s;
    CNDns *dns;
    int id;
    bool used;
    bool queued;      /* in the ready queue */
    bool timedout;    /* the WaitSelect timeout ran out */
    CNSock fd[CN_MAX_FD];
    int fdowner;            /* CN_OP_SHARE: the context whose sockets this one
                               uses (a task calling through another task's
                               library base), or -1 for its own */
    int armed[CN_MAX_FD];   /* host fds with a watch */
    short armev[CN_MAX_FD]; /* their poll events */
    bool committed;         /* the watches are set in the main loop */
    int narmed;
    QEMUTimer *timer;
#ifdef _WIN32
    QEMUTimer *wtimer;      /* see ctx_recheck */
#endif
} CNCtx;

typedef struct CNReleased {
    int hfd;          /* -1 = free */
    uint32_t id;
    bool nonblock;
} CNReleased;

struct CNState {
    PCIDevice parent_obj;
    bool host_loopback; /* guest may reach the host's own services (host_own_addr) */
    char *hostname; /* name gethostname() gives the guest; NULL = the host's, up to its first dot */
    Error *migration_blocker; /* host state that cannot be saved */
    CNReleased released[CN_MAX_RELEASED];
    uint32_t next_id;
    MemoryRegion mmio;
    CNCtx ctx[CN_MAX_CTX];
    uint32_t queue[CN_MAX_CTX + 1];
    int qhead, qtail;
    QEMUTimer *quiet_timer; /* see cn_update_irq */
    bool quiet;             /* the line held low: nobody took the queue */
};

/* ---- errors and flags ---------------------------------------------------- */

#ifdef _WIN32
/*
 * Winsock reports errors through WSAGetLastError() (also in SO_ERROR), as
 * WSABASEERR plus the BSD error number, which is also the Amiga's. QEMU's
 * socket wrappers (include/system/os-win32.h) set errno as well, but map
 * many codes to EIO, so the Winsock code is used.
 */
#define HOST_ERRNO() WSAGetLastError()
#define HOST_EAGAIN WSAEWOULDBLOCK

static int amiga_errno(int e)
{
    if (e > WSABASEERR && e <= WSABASEERR + 71) {
        return e - WSABASEERR;
    }
    switch (e) {
    case WSA_NOT_ENOUGH_MEMORY: return A_ENOMEM;
    case WSA_INVALID_HANDLE: return A_EBADF;
    default: return A_EINVAL;
    }
}
#else
#define HOST_ERRNO() errno
#define HOST_EAGAIN EAGAIN

static int amiga_errno(int e)
{
    switch (e) {
    case EAGAIN: return A_EWOULDBLOCK;
    case EDEADLK: return 11;
    case EINPROGRESS: return A_EINPROGRESS;
    case EALREADY: return A_EALREADY;
    case ENOTSOCK: return 38;
    case EDESTADDRREQ: return 39;
    case EMSGSIZE: return 40;
    case EPROTOTYPE: return 41;
    case ENOPROTOOPT: return A_ENOPROTOOPT;
    case EPROTONOSUPPORT: return 43;
    case ESOCKTNOSUPPORT: return 44;
    case EOPNOTSUPP: return 45;
    case EPFNOSUPPORT: return 46;
    case EAFNOSUPPORT: return A_EAFNOSUPPORT;
    case EADDRINUSE: return 48;
    case EADDRNOTAVAIL: return 49;
    case ENETDOWN: return 50;
    case ENETUNREACH: return 51;
    case ENETRESET: return 52;
    case ECONNABORTED: return 53;
    case ECONNRESET: return 54;
    case ENOBUFS: return 55;
    case EISCONN: return 56;
    case ENOTCONN: return 57;
    case ESHUTDOWN: return 58;
    case ETOOMANYREFS: return 59;
    case ETIMEDOUT: return 60;
    case ECONNREFUSED: return 61;
    case ELOOP: return 62;
    case ENAMETOOLONG: return 63;
    case EHOSTDOWN: return 64;
    case EHOSTUNREACH: return 65;
    case ENOTEMPTY: return 66;
    case ENOSYS: return A_ENOSYS;
    default:
        return e > 0 && e <= 34 ? e : A_EINVAL; /* 1..34 are the same */
    }
}
#endif

static int host_msgflags(uint32_t f)
{
#ifdef _WIN32
    int h = 0; /* no SIGPIPE; the sockets are non-blocking (cn_wrap) */
#else
    int h = MSG_NOSIGNAL | MSG_DONTWAIT;
#endif
    if (f & A_MSG_OOB) h |= MSG_OOB;
    if (f & A_MSG_PEEK) h |= MSG_PEEK;
    if (f & A_MSG_DONTROUTE) h |= MSG_DONTROUTE;
#ifdef MSG_EOR
    if (f & A_MSG_EOR) h |= MSG_EOR;
#endif
    return h; /* WAITALL is done by the guest library; DONTWAIT: see callers */
}

static uint32_t amiga_msgflags(int h)
{
    uint32_t f = 0;
#ifndef _WIN32 /* Winsock has no MSG_TRUNC, MSG_CTRUNC or MSG_EOR */
    if (h & MSG_TRUNC) f |= A_MSG_TRUNC;
    if (h & MSG_CTRUNC) f |= A_MSG_CTRUNC;
    if (h & MSG_EOR) f |= A_MSG_EOR;
#endif
    if (h & MSG_OOB) f |= A_MSG_OOB;
    return f;
}

/* ---- guest memory -------------------------------------------------------- */

static int gread(CPUState *cpu, uint32_t va, void *p, size_t n)
{
    return va && celeritas_guest_can_access(cpu, va, n, false) && cpu_memory_rw_debug(cpu, va, p, n, false) == 0
        ? 0 : -1;
}

static int gwrite(CPUState *cpu, uint32_t va, const void *p, size_t n);

/* a name into ROOM bytes of the guest, cut to fit and always ended with a
   NUL (nothing for no room) */
static int gwrite_name(CPUState *cpu, uint32_t va, const char *name, uint32_t room)
{
    char buf[256];
    if (!room) {
        return 0;
    }
    size_t n = MIN(strlen(name), MIN(room, sizeof buf) - 1);
    memcpy(buf, name, n);
    buf[n] = 0;
    return gwrite(cpu, va, buf, n + 1);
}

static int gwrite(CPUState *cpu, uint32_t va, const void *p, size_t n)
{
    return va && celeritas_guest_can_access(cpu, va, n, true) &&
        cpu_memory_rw_debug(cpu, va, (void *)p, n, true) == 0 ? 0 : -1;
}

static int gread32(CPUState *cpu, uint32_t va, uint32_t *v)
{
    uint32_t be;
    if (gread(cpu, va, &be, 4)) {
        return -1;
    }
    *v = be32_to_cpu(be);
    return 0;
}

static int gwrite32(CPUState *cpu, uint32_t va, uint32_t v)
{
    uint32_t be = cpu_to_be32(v);
    return gwrite(cpu, va, &be, 4);
}

/* a NUL-terminated guest string, read up to page ends only */
static int gstr(CPUState *cpu, uint32_t va, char *p, size_t max)
{
    size_t page = qemu_target_page_size(), n = 0;
    while (n < max - 1) {
        size_t l = MIN(max - 1 - n, page - ((va + n) & (page - 1)));
        if (gread(cpu, va + n, p + n, l)) {
            return -1;
        }
        char *z = memchr(p + n, 0, l);
        if (z) {
            return 0;
        }
        n += l;
    }
    p[max - 1] = 0;
    return 0;
}

#define MAX_IOV (CN_MAX_IO / 4096 + 2)

/*
 * The name the guest sees as its own: the hostname= property, else the
 * host's name up to its first dot. A long fully qualified name breaks guest
 * programs with short name fields (smbfs: NetBIOS names are 15 characters).
 */
static void cn_guest_hostname(CNState *s, char *buf, size_t size)
{
    if (s->hostname && *s->hostname) {
        pstrcpy(buf, size, s->hostname);
        return;
    }
    buf[0] = 0;
    gethostname(buf, size - 1);
    buf[size - 1] = 0;
    char *dot = strchr(buf, '.');
    if (dot && dot != buf) {
        *dot = 0;
    }
}

typedef struct GMap {
    struct iovec iov[MAX_IOV];
    int n;
    bool is_write;
    AddressSpace *as;
} GMap;

/* Maps a guest virtual buffer into host pointers, page by page, so that
   recvmsg/sendmsg read and write guest memory directly. */
static int gmap(CPUState *cpu, uint32_t va, size_t len, bool is_write, GMap *m)
{
    size_t page = qemu_target_page_size();
    m->n = 0;
    m->is_write = is_write;
    m->as = cpu->as;
    while (len > 0) {
        size_t off = va & (page - 1);
        size_t l = MIN(len, page - off);
        if (!celeritas_guest_can_access(cpu, va, l, is_write)) {
            goto fail;
        }
        TranslateForDebugResult tr;
        if (!cpu_translate_for_debug(cpu, va - off, &tr)) {
            goto fail;
        }
        hwaddr pa = tr.physaddr;
        hwaddr ml = l;
        void *p = address_space_map(cpu->as, pa + off, &ml, is_write, MEMTXATTRS_UNSPECIFIED);
        if (p == NULL || ml < l) {
            if (p) {
                address_space_unmap(cpu->as, p, ml, is_write, 0);
            }
            goto fail;
        }
        if (m->n > 0 && (char *)m->iov[m->n - 1].iov_base + m->iov[m->n - 1].iov_len == p) {
            /* contiguous on the host: one entry; still one unmap per map below */
            m->iov[m->n - 1].iov_len += l;
            address_space_unmap(cpu->as, p, l, is_write, 0); /* RAM: nothing kept */
        } else {
            if (m->n == MAX_IOV) {
                address_space_unmap(cpu->as, p, l, is_write, 0);
                break; /* the rest goes in the next call */
            }
            m->iov[m->n].iov_base = p;
            m->iov[m->n].iov_len = l;
            m->n++;
        }
        va += l;
        len -= l;
    }
    return 0;
fail:
    for (int i = 0; i < m->n; i++) {
        address_space_unmap(m->as, m->iov[i].iov_base, m->iov[i].iov_len, is_write, 0);
    }
    m->n = 0;
    return -1;
}

/* Releases the mapping; 'done' bytes were written (marks them dirty, so
   translated code over them is thrown away). */
static void gunmap(GMap *m, size_t done)
{
    for (int i = 0; i < m->n; i++) {
        size_t l = m->iov[i].iov_len;
        size_t d = m->is_write ? MIN(done, l) : l;
        if (m->is_write) {
            /* address_space_unmap only marks access_len bytes from the start */
            address_space_unmap(m->as, m->iov[i].iov_base, l, true, d);
            done -= d;
        } else {
            address_space_unmap(m->as, m->iov[i].iov_base, l, false, l);
        }
    }
    m->n = 0;
}

/* ---- host sockets ---------------------------------------------------------- */

/*
 * The calls that differ between hosts. Host sockets are file descriptors
 * on every host: on Windows, CRT descriptors of Winsock sockets, as QEMU's
 * socket wrappers (accept, close, getsockopt, ioctlsocket, ... in
 * include/system/os-win32.h) and qemu_set_fd_handler() take them. Plain
 * Winsock calls take the SOCKET, from _get_osfhandle().
 */
#ifdef _WIN32

/* makes a new socket descriptor non-blocking; -1 and the Winsock error on
   failure (the descriptor is closed) */
static int cn_nonblock(int fd)
{
    /* accept() gives the socket the listening socket's WSAEventSelect */
    WSAEventSelect((SOCKET)_get_osfhandle(fd), NULL, 0);
    if (!qemu_set_blocking(fd, false, NULL)) {
        int e = WSAGetLastError();
        close(fd);
        WSASetLastError(e);
        return -1;
    }
    return fd;
}

/* a new Winsock socket as a descriptor, non-blocking */
static int cn_wrap(SOCKET h)
{
    int fd = _open_osfhandle(h, _O_BINARY);
    if (fd < 0) {
        closesocket(h);
        WSASetLastError(WSAEMFILE);
        return -1;
    }
    return cn_nonblock(fd);
}

static int cn_socket(int domain, int type, int protocol)
{
    /* not inherited by child processes, as SOCK_CLOEXEC */
    SOCKET h = WSASocketW(domain, type, protocol, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    return h == INVALID_SOCKET ? -1 : cn_wrap(h);
}

static int cn_accept(int fd, struct sockaddr *sa, socklen_t *sl)
{
    int h = accept(fd, sa, sl); /* QEMU's wrapper: a descriptor */
    return h < 0 ? -1 : cn_nonblock(h);
}

/*
 * A second descriptor for the same socket. Note: Winsock keeps one
 * WSAEventSelect per socket, not per descriptor, so two contexts cannot
 * both wait for the same socket in the main loop.
 */
static int cn_dup(int fd)
{
    WSAPROTOCOL_INFOW pi;
    if (WSADuplicateSocketW((SOCKET)_get_osfhandle(fd), GetCurrentProcessId(), &pi)) {
        return -1;
    }
    SOCKET h = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &pi, 0,
                          WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    return h == INVALID_SOCKET ? -1 : cn_wrap(h);
}

static int cn_nread(int fd, int *n)
{
    u_long v = 0;
    if (ioctlsocket(fd, FIONREAD, &v)) { /* QEMU's wrapper: a descriptor */
        return -1;
    }
    *n = v;
    return 0;
}

/* a set for select() with room for CN_MAX_FD sockets: Winsock's fd_set is
   a count and an array, and select() takes any count */
typedef struct CNFdSet {
    u_int fd_count;
    SOCKET fd_array[CN_MAX_FD];
} CNFdSet;

static void fdset_add(CNFdSet *set, SOCKET h)
{
    for (u_int i = 0; i < set->fd_count; i++) {
        if (set->fd_array[i] == h) {
            return;
        }
    }
    if (set->fd_count < CN_MAX_FD) {
        set->fd_array[set->fd_count++] = h;
    }
}

/*
 * poll() on Winsock, with select(): unlike WSAPoll it reports a connect that
 * failed (in the except set: POLLERR for a socket waiting to write), takes
 * out-of-band data (POLLPRI, which WSAPoll refuses) and a timeout in
 * microseconds. Out-of-band data on a socket waiting to write also shows as
 * POLLERR. Returns the number of entries with events, or -1.
 */
static int cn_poll(struct pollfd *pf, int n, int64_t timeout_ns)
{
    /* on the stack: cn_call runs this with the BQL released while the main
       loop may run it too (ctx_recheck) */
    CNFdSet r, w, x;
    r.fd_count = w.fd_count = x.fd_count = 0;
    for (int i = 0; i < n; i++) {
        SOCKET h = (SOCKET)_get_osfhandle((int)pf[i].fd);
        pf[i].revents = 0;
        if (pf[i].events & POLLIN) {
            fdset_add(&r, h);
        }
        if (pf[i].events & POLLOUT) {
            fdset_add(&w, h);
        }
        if (pf[i].events & (POLLOUT | POLLPRI)) {
            fdset_add(&x, h);
        }
    }
    if (r.fd_count + w.fd_count + x.fd_count == 0) {
        return 0; /* select() refuses empty sets */
    }
    struct timeval tv = { .tv_sec = timeout_ns / 1000000000, .tv_usec = timeout_ns % 1000000000 / 1000 };
    if (select(0, (fd_set *)&r, (fd_set *)&w, (fd_set *)&x, &tv) == SOCKET_ERROR) {
        return -1;
    }
    int count = 0;
    for (int i = 0; i < n; i++) {
        SOCKET h = (SOCKET)_get_osfhandle((int)pf[i].fd);
        if ((pf[i].events & POLLIN) && FD_ISSET(h, (fd_set *)&r)) {
            pf[i].revents |= POLLIN;
        }
        if ((pf[i].events & POLLOUT) && FD_ISSET(h, (fd_set *)&w)) {
            pf[i].revents |= POLLOUT;
        }
        if (FD_ISSET(h, (fd_set *)&x)) {
            pf[i].revents |= (pf[i].events & POLLOUT ? POLLERR : 0) | (pf[i].events & POLLPRI);
        }
        count += pf[i].revents != 0;
    }
    return count;
}

/* recvmsg / sendmsg: n bytes, or -1 and the Winsock error */
static ssize_t cn_xfer(int fd, bool rx, struct iovec *iov, int n, struct sockaddr *name, socklen_t *namelen,
                       int flags)
{
    SOCKET h = (SOCKET)_get_osfhandle(fd);
    WSABUF b[MAX_IOV];
    char none;
    DWORD done = 0, fl = flags, total = 0;
    int r;
    for (int i = 0; i < n; i++) {
        b[i].buf = iov[i].iov_base;
        b[i].len = iov[i].iov_len;
        total += b[i].len;
    }
    if (n == 0) {
        b[0].buf = &none;
        b[0].len = 0;
        n = 1;
    }
    if (rx) {
        INT nl = name ? *namelen : 0;
        if (name) {
            memset(name, 0, *namelen);
        }
        r = WSARecvFrom(h, b, n, &done, &fl, name, name ? &nl : NULL, NULL, NULL);
        if (r == SOCKET_ERROR && WSAGetLastError() == WSAEMSGSIZE) {
            /* a datagram larger than the buffer: it is filled, as by recvmsg() */
            done = total;
            r = 0;
        }
        if (name) {
            *namelen = nl;
        }
    } else {
        r = WSASendTo(h, b, n, &done, fl, name, name ? *namelen : 0, NULL, NULL);
    }
    return r == SOCKET_ERROR ? -1 : (ssize_t)done;
}

#else /* POSIX */

#if defined(__linux__)
static int cn_socket(int domain, int type, int protocol)
{
    return socket(domain, type | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol);
}

static int cn_accept(int fd, struct sockaddr *sa, socklen_t *sl)
{
    return accept4(fd, sa, sl, SOCK_NONBLOCK | SOCK_CLOEXEC);
}
#elif defined(__APPLE__)
/* macOS has no SOCK_NONBLOCK/accept4: set the flags after the call */
static int cn_flags(int fd)
{
    if (fd < 0) {
        return fd;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int one = 1; /* no MSG_NOSIGNAL here */
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    return fd;
}

static int cn_socket(int domain, int type, int protocol)
{
    return cn_flags(socket(domain, type, protocol));
}

static int cn_accept(int fd, struct sockaddr *sa, socklen_t *sl)
{
    return cn_flags(accept(fd, sa, sl));
}
#else
#error "celeritas-net: no socket shims for this host (Linux and macOS only)"
#endif

static int cn_dup(int fd)
{
    return dup(fd);
}

static int cn_nread(int fd, int *n)
{
    return ioctl(fd, FIONREAD, n);
}

static int cn_poll(struct pollfd *pf, int n, int64_t timeout_ns)
{
#ifdef __linux__
    struct timespec ts = { .tv_sec = timeout_ns / 1000000000, .tv_nsec = timeout_ns % 1000000000 };
    return ppoll(pf, n, &ts, NULL);
#else
    /* poll() takes milliseconds: round up so a short wait does not spin */
    int64_t ms = MIN((timeout_ns + 999999) / 1000000, INT_MAX);
    return poll(pf, n, ms);
#endif
}

static ssize_t cn_xfer(int fd, bool rx, struct iovec *iov, int n, struct sockaddr *name, socklen_t *namelen,
                       int flags)
{
    struct msghdr mh = { 0 };
    mh.msg_iov = iov;
    mh.msg_iovlen = n;
    if (name) {
        mh.msg_name = name;
        mh.msg_namelen = *namelen;
    }
    ssize_t r = rx ? recvmsg(fd, &mh, flags) : sendmsg(fd, &mh, flags);
    if (name) {
        *namelen = mh.msg_namelen;
    }
    return r;
}

#endif

/* Amiga sockaddr (sin_len, sin_family bytes) <-> host sockaddr */
static int read_sockaddr(CPUState *cpu, uint32_t va, uint32_t len, struct sockaddr_in *sa)
{
    uint8_t g[16];
    if (len < 8 || gread(cpu, va, g, MIN(len, sizeof g))) {
        return -A_EFAULT;
    }
    if (g[1] != AF_INET) {
        return -A_EAFNOSUPPORT;
    }
    memset(sa, 0, sizeof *sa);
    sa->sin_family = AF_INET;
    memcpy(&sa->sin_port, g + 2, 2);
    memcpy(&sa->sin_addr, g + 4, 4);
    return 0;
}

static int write_sockaddr(CPUState *cpu, uint32_t va, uint32_t lenva, const struct sockaddr *hsa,
                          socklen_t hlen)
{
    uint8_t g[16] = { 16, 0 };
    uint32_t glen;
    if (!va) {
        return 0;
    }
    if (gread32(cpu, lenva, &glen)) {
        return -A_EFAULT;
    }
    if (hsa->sa_family == AF_INET && hlen >= sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *in = (const struct sockaddr_in *)hsa;
        g[1] = AF_INET;
        memcpy(g + 2, &in->sin_port, 2);
        memcpy(g + 4, &in->sin_addr, 4);
    } else {
        g[1] = hsa->sa_family;
    }
    if (gwrite(cpu, va, g, MIN(glen, sizeof g)) || gwrite32(cpu, lenva, MIN(glen, sizeof g))) {
        return -A_EFAULT;
    }
    return 0;
}

/* ---- waiting --------------------------------------------------------------- */

/*
 * The interrupt line is high while the ready queue is not empty. AmigaOS's
 * warm reboot (ColdReboot) does not reset the PCI devices, and its early
 * kernel drains the 8259s until nothing is pending, long before the new
 * boot touches this device (cn_config_write): a line still raised for the
 * old boot's sockets kept it there for ever (12-21, every warm reboot with
 * celeritas-net). A running guest takes the queue at once (its interrupt
 * server reads CN_REG_NEXTREADY), so a line that stays high for
 * CN_QUIET_MS of guest time without any access to the device is lowered;
 * the guest's next access raises it again if the queue still holds work.
 */
#define CN_QUIET_MS 1000

static void cn_update_irq(CNState *s)
{
    bool want = s->qhead != s->qtail;

    if (!want) {
        s->quiet = false;
        timer_del(s->quiet_timer);
    } else if (!s->quiet && !timer_pending(s->quiet_timer)) {
        timer_mod(s->quiet_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + CN_QUIET_MS);
    }
    pci_set_irq(PCI_DEVICE(s), want && !s->quiet);
}

static void cn_quiet(void *opaque)
{
    CNState *s = opaque;

    if (s->qhead != s->qtail && !s->quiet) {
        s->quiet = true;
        pci_set_irq(PCI_DEVICE(s), 0);
        warn_report_once("celeritas-net: interrupt not taken for %d ms (a guest reboot?): "
                         "line lowered until the guest uses the device again", CN_QUIET_MS);
    }
}

/* any guest access to the registers: the guest is alive and serves the line */
static void cn_guest_touch(CNState *s)
{
    s->quiet = false;
    if (timer_pending(s->quiet_timer)) {
        timer_mod(s->quiet_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + CN_QUIET_MS);
    }
    cn_update_irq(s);
}

static void ctx_disarm(CNCtx *c)
{
    if (c->committed) {
        for (int i = 0; i < c->narmed; i++) {
            qemu_set_fd_handler(c->armed[i], NULL, NULL, NULL);
        }
    }
    c->committed = false;
    c->narmed = 0;
    timer_del(c->timer);
#ifdef _WIN32
    timer_del(c->wtimer);
#endif
}

static void ctx_wake(CNCtx *c)
{
    CNState *s = c->s;
    ctx_disarm(c);
    if (!c->queued) {
        c->queued = true;
        s->queue[s->qtail] = c->id;
        s->qtail = (s->qtail + 1) % (CN_MAX_CTX + 1);
        cn_update_irq(s);
    }
}

static void ctx_ready(void *opaque)
{
    ctx_wake(opaque);
}

static void ctx_timeout(void *opaque)
{
    CNCtx *c = opaque;
    c->timedout = true;
    ctx_wake(c);
}

/* Notes a watch; ctx_commit sets it in the main loop (after the short wait
   in cn_call, which usually makes it unnecessary). */
static void ctx_arm(CNCtx *c, int hfd, bool rd, bool wr)
{
    if (c->narmed < CN_MAX_FD) {
        c->armev[c->narmed] = (rd ? POLLIN | POLLPRI : 0) | (wr ? POLLOUT : 0);
        c->armed[c->narmed++] = hfd;
    }
}

#ifdef _WIN32
#define CN_RECHECK_MS 10

/*
 * QEMU's Windows main loop (util/aio-win32.c) runs a handler when select()
 * puts the socket in the read or write set. A connect that fails shows only
 * in the except set, so while a context waits to write it also looks itself,
 * every CN_RECHECK_MS.
 */
static void ctx_recheck(void *opaque)
{
    CNCtx *c = opaque;
    struct pollfd pf[CN_MAX_FD];
    int n = 0;
    for (int i = 0; i < c->narmed; i++) {
        if (c->armev[i] & POLLOUT) {
            pf[n].fd = c->armed[i];
            pf[n++].events = POLLOUT;
        }
    }
    if (n == 0) {
        return;
    }
    if (cn_poll(pf, n, 0) != 0) {
        ctx_wake(c);
    } else {
        timer_mod(c->wtimer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + CN_RECHECK_MS);
    }
}
#endif

static void ctx_commit(CNCtx *c)
{
    for (int i = 0; i < c->narmed; i++) {
        bool rd = c->armev[i] & (POLLIN | POLLPRI), wr = c->armev[i] & POLLOUT;
        qemu_set_fd_handler(c->armed[i], rd ? ctx_ready : NULL, wr ? ctx_ready : NULL, c);
#ifdef _WIN32
        if (wr) {
            timer_mod(c->wtimer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + CN_RECHECK_MS);
        }
#endif
    }
    c->committed = true;
}

/* ---- sockets --------------------------------------------------------------- */

/* the context whose socket table c uses: its own, or (CN_OP_SHARE) the
   owner's own table. Waits, watches and the ready queue stay per context. */
static CNCtx *fdc(CNCtx *c)
{
    return c->fdowner >= 0 ? &c->s->ctx[c->fdowner] : c;
}

static CNSock *get_sock(CNCtx *c, uint32_t fd)
{
    c = fdc(c);
    return fd < CN_MAX_FD && c->fd[fd].hfd >= 0 ? &c->fd[fd] : NULL;
}

static int new_fd(CNCtx *c, int hfd, int want)
{
    c = fdc(c);
    int i = want >= 0 ? want : 0;
    for (; i < CN_MAX_FD; i++) {
        if (c->fd[i].hfd < 0) {
            c->fd[i].hfd = hfd;
            c->fd[i].nonblock = false;
            c->fd[i].connecting = false;
            return i;
        }
        if (want >= 0) {
            break;
        }
    }
    return -A_EMFILE;
}

/* the context stops watching host fd hfd (and forgets it: the fd may go
   to another context) */
static bool unwatch(CNCtx *c, int hfd)
{
    for (int i = 0; i < c->narmed; i++) {
        if (c->armed[i] == hfd) {
            if (c->committed) {
                qemu_set_fd_handler(hfd, NULL, NULL, NULL);
            }
            c->narmed--;
            c->armed[i] = c->armed[c->narmed];
            c->armev[i] = c->armev[c->narmed];
            return true;
        }
    }
    return false;
}

/* no context watches host fd hfd any more (it is closed or leaves: with
   shared tables any context may have a watch on it) */
static void unwatch_all(CNState *s, int hfd)
{
    for (int i = 0; i < CN_MAX_CTX; i++) {
        if (s->ctx[i].used && s->ctx[i].narmed && unwatch(&s->ctx[i], hfd)) {
            /* another task waits on it: it calls again and sees EBADF */
            ctx_wake(&s->ctx[i]);
        }
    }
}

static void close_sock(CNCtx *c, CNSock *k)
{
    unwatch_all(c->s, k->hfd);
    close(k->hfd);
    k->hfd = -1;
}

/* takes context id out of the ready queue (it is being closed: a new
   owner of the slot must not get its wake-up, nor be queued twice) */
static void queue_remove(CNState *s, uint32_t id)
{
    int n = 0;
    uint32_t keep[CN_MAX_CTX + 1];
    for (int i = s->qhead; i != s->qtail; i = (i + 1) % (CN_MAX_CTX + 1)) {
        if (s->queue[i] != id) {
            keep[n++] = s->queue[i];
        }
    }
    for (int i = 0; i < n; i++) {
        s->queue[i] = keep[i];
    }
    s->qhead = 0;
    s->qtail = n;
    s->ctx[id].queued = false;
    cn_update_irq(s);
}

static void dns_detach(CNCtx *c);

static void ctx_close(CNCtx *c)
{
    ctx_disarm(c);
    dns_detach(c);
    for (int i = 0; i < CN_MAX_FD; i++) {
        if (c->fd[i].hfd >= 0) {
            unwatch_all(c->s, c->fd[i].hfd);
            close(c->fd[i].hfd);
            c->fd[i].hfd = -1;
        }
    }
    /* contexts that used this one's sockets now have none (a new owner of
       the slot must not hand them its sockets) */
    for (int i = 0; i < CN_MAX_CTX; i++) {
        if (c->s->ctx[i].fdowner == c->id) {
            c->s->ctx[i].fdowner = -1;
        }
    }
    c->fdowner = -1;
    c->used = false;
    c->timedout = false;
    if (c->queued) {
        queue_remove(c->s, c->id);
    }
}

/* socket options: Amiga level/name -> host; 0 = unknown */
static int map_sockopt(uint32_t level, uint32_t name, int *hl, int *hn)
{
    if (level == A_SOL_SOCKET) {
        *hl = SOL_SOCKET;
        switch (name) {
        case 0x0001: *hn = SO_DEBUG; return 1;
        case 0x0002: *hn = SO_ACCEPTCONN; return 1;
#ifdef _WIN32
        /* on Windows SO_REUSEADDR lets a socket take a port in use; fast
           reuse is the default there (as QEMU's socket_set_fast_reuse) */
        case 0x0004: return 3;
#else
        case 0x0004: *hn = SO_REUSEADDR; return 1;
#endif
        case 0x0008: *hn = SO_KEEPALIVE; return 1;
        case 0x0010: *hn = SO_DONTROUTE; return 1;
        case 0x0020: *hn = SO_BROADCAST; return 1;
        case 0x0080: *hn = SO_LINGER; return 2;     /* struct linger */
        case 0x0100: *hn = SO_OOBINLINE; return 1;
#ifdef SO_REUSEPORT
        case 0x0200: *hn = SO_REUSEPORT; return 1;
#else
        case 0x0200: return 3;                       /* no SO_REUSEPORT on the host */
#endif
        case 0x1001: *hn = SO_SNDBUF; return 1;
        case 0x1002: *hn = SO_RCVBUF; return 1;
        case 0x1003: *hn = SO_SNDLOWAT; return 1;
        case 0x1004: *hn = SO_RCVLOWAT; return 1;
        case 0x1005: case 0x1006: return 3;          /* timeouts: accepted, not used */
        case 0x1007: *hn = SO_ERROR; return 1;
        case 0x1008: *hn = SO_TYPE; return 1;
        case 0x2001: return 3;                       /* SO_EVENTMASK: not supported yet */
        }
        return 0;
    }
    if (level == IPPROTO_TCP) {
        *hl = IPPROTO_TCP;
        *hn = name == 1 ? TCP_NODELAY : TCP_MAXSEG; /* Amiga: 1, 2 */
        return name == 1 || name == 2 ? 1 : 0;
    }
    if (level == IPPROTO_IP) {
        *hl = IPPROTO_IP;
        switch (name) {
        case 2: *hn = IP_HDRINCL; return 1;
        case 3: *hn = IP_TOS; return 1;
        case 4: *hn = IP_TTL; return 1;
        }
    }
    return 0;
}

/* New TCP sockets get TCP_NODELAY (environment CELERITAS_NET_NODELAY=0:
   not). A guest program that writes a reply in several small sends would
   otherwise wait for the peer's delayed ACK (about 40 ms on Linux) between
   them: Roadshow in an emulated guest is too slow for that to show, the
   host's stack is not. The guest can still switch it off with setsockopt. */
static int nodelay = -1;

static void set_nodelay(int h)
{
    if (nodelay < 0) {
        const char *e = getenv("CELERITAS_NET_NODELAY");
        nodelay = e ? atoi(e) != 0 : 1;
    }
    if (nodelay) {
        int one = 1;
        setsockopt(h, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    }
}

/* ---- the calls ------------------------------------------------------------- */

/* ---- the host's DNS servers ------------------------------------------------ */

/* Adds an IPv4 address (network order) to out unless it is there already. */
static int dns_add(uint32_t *out, int n, int max, uint32_t a)
{
    if (a == 0 || n >= max) {
        return n;
    }
    for (int i = 0; i < n; i++) {
        if (out[i] == a) {
            return n;
        }
    }
    out[n] = a;
    return n + 1;
}

/*
 * The host's IPv4 DNS servers, as the host's own programs use them (the
 * guest's sockets are the host's, so a host-only resolver such as
 * systemd-resolved's 127.0.0.53 works for the guest too). Windows: the
 * adapters' DNS servers (GetNetworkParams); elsewhere the nameserver lines
 * of /etc/resolv.conf (Linux, the BSDs and macOS, where the file is kept up
 * to date by the system). Returns how many it found; 0 when there are none.
 */
static int host_dns_servers(uint32_t *out, int max)
{
    int n = 0;
#ifdef _WIN32
    ULONG len = 0;
    if (GetNetworkParams(NULL, &len) != ERROR_BUFFER_OVERFLOW || len == 0) {
        return 0;
    }
    FIXED_INFO *fi = g_malloc0(len);
    if (GetNetworkParams(fi, &len) == NO_ERROR) {
        for (IP_ADDR_STRING *p = &fi->DnsServerList; p; p = p->Next) {
            struct in_addr ia;
            if (inet_pton(AF_INET, p->IpAddress.String, &ia) == 1) {
                n = dns_add(out, n, max, ia.s_addr);
            }
        }
    }
    g_free(fi);
#else
    FILE *f = fopen("/etc/resolv.conf", "r");
    char line[256];
    if (f == NULL) {
        return 0;
    }
    while (fgets(line, sizeof line, f)) {
        char *p = line, *q;
        struct in_addr ia;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (strncmp(p, "nameserver", 10) != 0 || (p[10] != ' ' && p[10] != '\t')) {
            continue;
        }
        for (p += 10; *p == ' ' || *p == '\t'; p++) {
        }
        for (q = p; *q && *q != ' ' && *q != '\t' && *q != '\n' && *q != '\r' && *q != '#' &&
                    *q != '%'; q++) {
        }
        *q = 0;
        if (inet_pton(AF_INET, p, &ia) == 1) { /* IPv6 servers: the guest has no IPv6 */
            n = dns_add(out, n, max, ia.s_addr);
        }
    }
    fclose(f);
#endif
    return n;
}

/* ---- tracing ---------------------------------------------------------------- */

/*
 * CELERITAS_NET_TRACE=<file> (environment, read once): every call the
 * guest makes is written to <file>, one line each: the context, the call,
 * its first six arguments, and what it answered (result, Amiga errno,
 * PENDING). For finding which call a program sees differently from
 * Roadshow. Off by default (the environment is read on the first call).
 */
static FILE *trace_file;
static int trace_state = -1; /* -1: not read yet, 0: off, 1: on */

static const char *const cn_op_names[] = {
    [CN_OP_OPEN] = "open", [CN_OP_CLOSECTX] = "closectx", [CN_OP_SOCKET] = "socket",
    [CN_OP_BIND] = "bind", [CN_OP_LISTEN] = "listen", [CN_OP_ACCEPT] = "accept",
    [CN_OP_CONNECT] = "connect", [CN_OP_SEND] = "send", [CN_OP_RECV] = "recv",
    [CN_OP_SHUTDOWN] = "shutdown", [CN_OP_SETSOCKOPT] = "setsockopt",
    [CN_OP_GETSOCKOPT] = "getsockopt", [CN_OP_GETSOCKNAME] = "getsockname",
    [CN_OP_GETPEERNAME] = "getpeername", [CN_OP_CLOSE] = "close", [CN_OP_IOCTL] = "ioctl",
    [CN_OP_SELECT] = "select", [CN_OP_CANCEL] = "cancel", [CN_OP_NONBLOCK] = "nonblock",
    [CN_OP_RESOLVE] = "resolve", [CN_OP_REVERSE] = "reverse", [CN_OP_HOSTNAME] = "hostname",
    [CN_OP_DUP] = "dup", [CN_OP_RELEASE] = "release", [CN_OP_OBTAIN] = "obtain",
    [CN_OP_DNSSERVERS] = "dnsservers", [CN_OP_SHARE] = "share",
};

static bool trace_on(void)
{
    if (trace_state < 0) {
        const char *e = getenv("CELERITAS_NET_TRACE");
        trace_file = e && *e ? fopen(e, "a") : NULL;
        trace_state = trace_file != NULL;
    }
    return trace_state > 0;
}

static void trace_call(uint32_t ctx, uint32_t op, const uint32_t *a, int32_t result, int err,
                       bool pending)
{
    const char *name = op < ARRAY_SIZE(cn_op_names) && cn_op_names[op] ? cn_op_names[op] : "?";
    fprintf(trace_file, "%" PRId64 " ctx %u %s(%#x, %#x, %#x, %#x, %#x, %#x) = %d",
            qemu_clock_get_us(QEMU_CLOCK_REALTIME), ctx, name, a[0], a[1], a[2], a[3], a[4],
            a[5], result);
    if (err) {
        fprintf(trace_file, " errno %d", err);
    }
    fprintf(trace_file, "%s\n", pending ? " PENDING" : "");
    fflush(trace_file);
}

/*
 * The host's own IPv4 addresses and the broadcast addresses of its
 * interfaces (a broadcast reaches the host's services as well), read again
 * at most once a second: asking the host costs a netlink dump (Linux) or
 * milliseconds (Windows) per datagram otherwise. The BQL protects it.
 */
#define OWN_ADDRS_MAX 256
static struct {
    int64_t at;
    int n;
    uint32_t a[OWN_ADDRS_MAX];
} own_addrs;

static void own_add(uint32_t be)
{
    if (own_addrs.n < OWN_ADDRS_MAX) {
        own_addrs.a[own_addrs.n++] = be;
    }
}

static void own_addrs_read(void)
{
    own_addrs.n = 0;
#ifndef _WIN32
    struct ifaddrs *ifs, *i;
    if (getifaddrs(&ifs) == 0) {
        for (i = ifs; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) {
                continue;
            }
            own_add(((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr);
            if ((i->ifa_flags & IFF_BROADCAST) && i->ifa_broadaddr &&
                i->ifa_broadaddr->sa_family == AF_INET) {
                own_add(((struct sockaddr_in *)i->ifa_broadaddr)->sin_addr.s_addr);
            }
        }
        freeifaddrs(ifs);
    }
#else
    ULONG len = 16 << 10;
    for (int tries = 0; tries < 3; tries++) { /* again when the list grew meanwhile */
        IP_ADAPTER_ADDRESSES *aa = g_malloc(len), *x;
        ULONG r = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                       GAA_FLAG_SKIP_DNS_SERVER, NULL, aa, &len);
        if (r == NO_ERROR) {
            for (x = aa; x; x = x->Next) {
                for (IP_ADAPTER_UNICAST_ADDRESS *u = x->FirstUnicastAddress; u; u = u->Next) {
                    SOCKADDR *sa = u->Address.lpSockaddr;
                    if (!sa || sa->sa_family != AF_INET) {
                        continue;
                    }
                    uint32_t be = ((struct sockaddr_in *)sa)->sin_addr.s_addr;
                    unsigned bits = u->OnLinkPrefixLength;
                    own_add(be);
                    if (bits > 0 && bits < 31) {
                        own_add(htonl(ntohl(be) | (0xffffffffu >> bits)));
                    }
                }
            }
        }
        g_free(aa);
        if (r != ERROR_BUFFER_OVERFLOW) {
            break;
        }
    }
#endif
}

/*
 * host-loopback=off: may the guest not reach this IPv4 address (network
 * order)? The host itself answers on 127.0.0.0/8, on 0.0.0.0/8 (Linux and
 * macOS treat a connect or send to 0.0.0.0 as one to the local host, so
 * it reaches services bound only to 127.0.0.1), on each of its own
 * interface addresses and on broadcasts (own_addrs). Multicast loops back
 * too: on Windows (where IP_MULTICAST_LOOP is the receiver's choice) it is
 * refused, elsewhere the guest's sockets do not loop it (cn_no_mcast_loop).
 */
static bool host_own_addr(uint32_t be)
{
    uint32_t a = ntohl(be);
    if ((a >> 24) == 127 || (a >> 24) == 0 || a == 0xffffffffu) {
        return true;
    }
#ifdef _WIN32
    if ((a >> 28) == 0xe) {
        return true;
    }
#endif
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    if (!own_addrs.at || now - own_addrs.at >= 1000 || now < own_addrs.at) {
        own_addrs_read();
        own_addrs.at = now;
    }
    for (int i = 0; i < own_addrs.n; i++) {
        if (own_addrs.a[i] == be) {
            return true;
        }
    }
    return false;
}

/* host-loopback=off: the guest's multicast is not delivered on the host */
static void cn_no_mcast_loop(int h)
{
#ifndef _WIN32
    unsigned char off = 0;
    setsockopt(h, IPPROTO_IP, IP_MULTICAST_LOOP, &off, sizeof off);
#endif
}

#define FAIL(e) do { err = (e); goto out; } while (0)
#define HFAIL() FAIL(amiga_errno(HOST_ERRNO()))

/*
 * Name lookups run on detached host threads, one per context at most; a
 * lookup left behind (a break, another name) runs to its end on its own.
 * A guest that keeps starting and abandoning lookups against a slow
 * resolver would pile up threads until thread creation fails, which
 * aborts QEMU: at most DNS_MAX_THREADS run at once, and a lookup asked
 * for beyond that fails at once (EAI_AGAIN; the guest's library reports
 * every failed lookup as HOST_NOT_FOUND).
 * dns_threads and every CNDns are protected by the BQL.
 */
#define DNS_MAX_THREADS 16
static int dns_threads;

static void dns_free(CNDns *d)
{
    if (d->ai) {
        freeaddrinfo(d->ai);
    }
    g_free(d);
}

/* the context's lookup leaves it: a running one frees itself when done */
static void dns_detach(CNCtx *c)
{
    CNDns *d = c->dns;
    if (!d) {
        return;
    }
    c->dns = NULL;
    if (d->done) {
        dns_free(d);
    } else {
        d->c = NULL;
    }
}

static void *dns_thread(void *opaque)
{
    CNDns *d = opaque;
    if (d->reverse) {
        struct sockaddr_in sa = { .sin_family = AF_INET };
        uint32_t be = cpu_to_be32(d->addr);
        char host[256];
        memcpy(&sa.sin_addr, &be, 4);
        d->rc = getnameinfo((struct sockaddr *)&sa, sizeof sa, host, sizeof host, NULL, 0, NI_NAMEREQD);
        if (!d->rc) {
            pstrcpy(d->name, sizeof d->name, host);
        }
    } else {
        struct addrinfo hints = { .ai_family = AF_INET, .ai_flags = AI_CANONNAME };
        d->rc = getaddrinfo(d->name, NULL, &hints, &d->ai);
    }
    bql_lock();
    d->done = true;
    dns_threads--;
    if (d->c) {
        ctx_wake(d->c);
    } else {
        dns_free(d);
    }
    bql_unlock();
    return NULL;
}

/* the lookup for this request: its result when it is done (taken from the
   context), NULL and *pending while it runs */
static CNDns *dns_lookup(CNCtx *c, bool reverse, const char *name, uint32_t addr, bool *pending)
{
    CNDns *d = c->dns;
    *pending = false;
    if (d && d->reverse == reverse && (reverse ? d->addr == addr : strcmp(d->name, name) == 0)) {
        if (!d->done) {
            *pending = true;
            return NULL;
        }
        c->dns = NULL;
        return d;
    }
    /* another lookup was left behind (a break): drop it */
    dns_detach(c);
    d = g_new0(CNDns, 1);
    if (dns_threads >= DNS_MAX_THREADS) {
        d->done = true;
        d->rc = EAI_AGAIN;
        return d;
    }
    d->c = c;
    d->reverse = reverse;
    d->addr = addr;
    if (!reverse) {
        pstrcpy(d->name, sizeof d->name, name);
    }
    c->dns = d;
    dns_threads++;
    QemuThread t;
    qemu_thread_create(&t, "celeritas-dns", dns_thread, d, QEMU_THREAD_DETACHED);
    *pending = true;
    return NULL;
}

static CNCtx *cn_call1(CNState *s, CPUState *cpu, uint32_t rqva)
{
    uint32_t w[CN_RQ_WORDS];
    if (gread(cpu, rqva, w, sizeof w)) {
        return NULL;
    }
    for (int i = 0; i < CN_RQ_WORDS; i++) {
        w[i] = be32_to_cpu(w[i]);
    }
    uint32_t op = w[CN_RQ_OP], *a = &w[CN_RQ_ARG];
    int32_t result = -1;
    int err = 0;
    bool pending = false;
    CNCtx *c = NULL;
    CNSock *k = NULL;

    if (op != CN_OP_OPEN) {
        if (w[CN_RQ_CTX] >= CN_MAX_CTX || !s->ctx[w[CN_RQ_CTX]].used) {
            FAIL(A_EINVAL);
        }
        c = &s->ctx[w[CN_RQ_CTX]];
        switch (op) {
        case CN_OP_CLOSECTX: case CN_OP_SOCKET: case CN_OP_SELECT: case CN_OP_CANCEL:
        case CN_OP_RESOLVE: case CN_OP_REVERSE: case CN_OP_HOSTNAME: case CN_OP_OBTAIN:
        case CN_OP_DNSSERVERS: case CN_OP_SHARE:
            break;
        default:
            if ((k = get_sock(c, a[0])) == NULL) {
                FAIL(A_EBADF);
            }
        }
    }

    switch (op) {
    case CN_OP_OPEN:
        for (int i = 0; i < CN_MAX_CTX; i++) {
            if (!s->ctx[i].used) {
                s->ctx[i].used = true;
                s->ctx[i].queued = false;
                s->ctx[i].timedout = false;
                s->ctx[i].fdowner = -1;
                result = i;
                break;
            }
        }
        if (result < 0) {
            FAIL(A_ENOMEM);
        }
        break;

    case CN_OP_CLOSECTX:
        ctx_close(c);
        result = 0;
        break;

    case CN_OP_SOCKET: {
        /* only what the guest's network stack would have: IPv4 TCP and
           UDP (and unprivileged ICMP echo). Anything else would reach the
           host's kernel (netlink, packet sockets, vsock, ...) */
        if (a[0] != AF_INET) {
            FAIL(A_EAFNOSUPPORT);
        }
        if (a[1] != SOCK_STREAM && a[1] != SOCK_DGRAM) {
            FAIL(A_ESOCKTNOSUPPORT);
        }
        if (!(a[2] == 0 || (a[1] == SOCK_STREAM && a[2] == IPPROTO_TCP) ||
              (a[1] == SOCK_DGRAM && (a[2] == IPPROTO_UDP || a[2] == IPPROTO_ICMP)))) {
            FAIL(A_EPROTONOSUPPORT);
        }
        int h = cn_socket(a[0], a[1], a[2]);
        if (h < 0) {
            HFAIL();
        }
        if (a[1] == SOCK_STREAM) {
            set_nodelay(h);
        } else if (!c->s->host_loopback) {
            cn_no_mcast_loop(h);
        }
        result = new_fd(c, h, -1);
        if (result < 0) {
            close(h);
            FAIL(-result);
        }
        break;
    }

    case CN_OP_BIND: case CN_OP_CONNECT: {
        struct sockaddr_in sa;
        if (op == CN_OP_CONNECT && k->connecting) {
            /* the guest is back after a wait: has the connection come up? */
            struct pollfd p = { .fd = k->hfd, .events = POLLOUT };
            if (cn_poll(&p, 1, 0) == 0) {
                if (k->nonblock) {
                    FAIL(A_EALREADY);
                }
                ctx_arm(c, k->hfd, false, true);
                pending = true;
                break;
            }
            int e = 0;
            socklen_t el = sizeof e;
            getsockopt(k->hfd, SOL_SOCKET, SO_ERROR, &e, &el);
            k->connecting = false;
            if (e) {
                FAIL(amiga_errno(e));
            }
            result = 0;
            break;
        }
        int r = read_sockaddr(cpu, a[1], a[2], &sa);
        if (r < 0) {
            FAIL(-r);
        }
        if (op == CN_OP_CONNECT && !c->s->host_loopback && host_own_addr(sa.sin_addr.s_addr)) {
            FAIL(A_EACCES); /* the host's own services are off limits */
        }
        if (op == CN_OP_BIND) {
            if (bind(k->hfd, (struct sockaddr *)&sa, sizeof sa) < 0) {
                HFAIL();
            }
        } else if (connect(k->hfd, (struct sockaddr *)&sa, sizeof sa) < 0) {
            if (errno != EINPROGRESS) {
                HFAIL();
            }
            k->connecting = true;
            if (k->nonblock) {
                FAIL(A_EINPROGRESS);
            }
            ctx_arm(c, k->hfd, false, true);
            pending = true;
            break;
        }
        result = 0;
        break;
    }

    case CN_OP_LISTEN:
        if (listen(k->hfd, (int)a[1]) < 0) {
            HFAIL();
        }
        result = 0;
        break;

    case CN_OP_ACCEPT: {
        struct sockaddr_storage ss;
        socklen_t sl = sizeof ss;
        int h = cn_accept(k->hfd, (struct sockaddr *)&ss, &sl);
        if (h >= 0) {
            set_nodelay(h);
        }
        if (h < 0) {
            if (HOST_ERRNO() == HOST_EAGAIN && !k->nonblock) {
                ctx_arm(c, k->hfd, true, false);
                pending = true;
                break;
            }
            HFAIL();
        }
        result = new_fd(c, h, -1);
        if (result < 0) {
            close(h);
            FAIL(-result);
        }
        if (a[1]) {
            write_sockaddr(cpu, a[1], a[2], (struct sockaddr *)&ss, sl);
        }
        break;
    }

    case CN_OP_SEND: case CN_OP_RECV: {
        GMap m;
        bool rx = op == CN_OP_RECV;
        size_t len = MIN(a[2], CN_MAX_IO);
        struct sockaddr_in sa;
        struct sockaddr_storage from;
        struct sockaddr *name = NULL;
        socklen_t namelen = 0;
        if (len && gmap(cpu, a[1], len, rx, &m)) {
            FAIL(A_EFAULT);
        }
        if (!len) {
            m.n = 0;
        }
        if (!rx && a[4]) {
            int r = read_sockaddr(cpu, a[4], a[5], &sa);
            if (r < 0) {
                gunmap(&m, 0);
                FAIL(-r);
            }
            if (!c->s->host_loopback && host_own_addr(sa.sin_addr.s_addr)) {
                gunmap(&m, 0);
                FAIL(A_EACCES);
            }
            name = (struct sockaddr *)&sa;
            namelen = sizeof sa;
        }
        if (rx && a[4]) {
            name = (struct sockaddr *)&from;
            namelen = sizeof from;
        }
        ssize_t n = cn_xfer(k->hfd, rx, m.iov, m.n, name, &namelen, host_msgflags(a[3]));
        int e = HOST_ERRNO();
        gunmap(&m, n > 0 ? n : 0);
        if (n < 0) {
            if (e == HOST_EAGAIN && !k->nonblock && !(a[3] & A_MSG_DONTWAIT)) {
                ctx_arm(c, k->hfd, rx, !rx);
                pending = true;
                break;
            }
            FAIL(amiga_errno(e));
        }
        if (rx && a[4]) {
            write_sockaddr(cpu, a[4], a[5], (struct sockaddr *)&from, namelen);
        }
        result = n;
        (void)amiga_msgflags;
        break;
    }

    case CN_OP_SHUTDOWN:
        if (shutdown(k->hfd, a[1]) < 0) {
            HFAIL();
        }
        result = 0;
        break;

    case CN_OP_SETSOCKOPT: case CN_OP_GETSOCKOPT: {
        int hl, hn, kind = map_sockopt(a[1], a[2], &hl, &hn);
        if (kind == 0) {
            FAIL(A_ENOPROTOOPT);
        }
        if (op == CN_OP_SETSOCKOPT) {
            uint32_t v[2] = { 0, 0 };
            if (kind == 3) {
                result = 0;
                break;
            }
            if (gread(cpu, a[3], v, MIN(a[4], sizeof v))) {
                FAIL(A_EFAULT);
            }
            int hv[2] = { be32_to_cpu(v[0]), be32_to_cpu(v[1]) };
            if (kind == 2) {
                struct linger lg = { hv[0], hv[1] };
                if (setsockopt(k->hfd, hl, hn, &lg, sizeof lg) < 0) {
                    HFAIL();
                }
            } else if (setsockopt(k->hfd, hl, hn, &hv[0], sizeof hv[0]) < 0) {
                HFAIL();
            }
        } else {
            uint32_t glen;
            int hv[2] = { 0, 0 };
            socklen_t hlen = sizeof hv;
            if (gread32(cpu, a[4], &glen)) {
                FAIL(A_EFAULT);
            }
            if (kind == 2) {
                /* struct linger: two ints on POSIX hosts, two u_shorts on Windows */
                struct linger lg = { 0 };
                socklen_t ll = sizeof lg;
                if (getsockopt(k->hfd, hl, hn, &lg, &ll) < 0) {
                    HFAIL();
                }
                hv[0] = lg.l_onoff;
                hv[1] = lg.l_linger;
            } else if (kind != 3 && getsockopt(k->hfd, hl, hn, hv, &hlen) < 0) {
                HFAIL();
            }
            if (kind == 1 && hn == SO_ERROR && hv[0]) {
                hv[0] = amiga_errno(hv[0]);
            }
            uint32_t v[2] = { cpu_to_be32(hv[0]), cpu_to_be32(hv[1]) };
            uint32_t n = MIN(glen, kind == 2 ? 8u : 4u);
            if (gwrite(cpu, a[3], v, n) || gwrite32(cpu, a[4], n)) {
                FAIL(A_EFAULT);
            }
        }
        result = 0;
        break;
    }

    case CN_OP_GETSOCKNAME: case CN_OP_GETPEERNAME: {
        struct sockaddr_storage ss;
        socklen_t sl = sizeof ss;
        int r = op == CN_OP_GETSOCKNAME ? getsockname(k->hfd, (struct sockaddr *)&ss, &sl)
                                        : getpeername(k->hfd, (struct sockaddr *)&ss, &sl);
        if (r < 0) {
            HFAIL();
        }
        r = write_sockaddr(cpu, a[1], a[2], (struct sockaddr *)&ss, sl);
        if (r < 0) {
            FAIL(-r);
        }
        result = 0;
        break;
    }

    case CN_OP_CLOSE:
        close_sock(c, k);
        result = 0;
        break;

    case CN_OP_IOCTL: {
        uint32_t v;
        switch (a[1]) {
        case A_FIONBIO:
            if (gread32(cpu, a[2], &v)) {
                FAIL(A_EFAULT);
            }
            k->nonblock = v != 0;
            break;
        case A_FIOASYNC:
            break;
        case A_FIONREAD: {
            int n = 0;
            if (cn_nread(k->hfd, &n) < 0) {
                HFAIL();
            }
            if (gwrite32(cpu, a[2], n)) {
                FAIL(A_EFAULT);
            }
            break;
        }
        default:
            FAIL(A_EINVAL);
        }
        result = 0;
        break;
    }

    case CN_OP_NONBLOCK:
        result = k->nonblock;
        break;

    case CN_OP_SELECT: {
        /* nfds, read, write, except, timeval, again */
        uint32_t nfds = MIN(a[0], (uint32_t)CN_MAX_FD), nw = (nfds + 31) / 32;
        uint32_t set[3][CN_MAX_FD / 32] = { { 0 } };
        uint32_t outset[3][CN_MAX_FD / 32] = { { 0 } };
        struct pollfd pf[CN_MAX_FD];
        int fdof[CN_MAX_FD], np = 0, count = 0;
        for (int t = 0; t < 3; t++) {
            if (a[1 + t] && gread(cpu, a[1 + t], set[t], nw * 4)) {
                FAIL(A_EFAULT);
            }
            for (uint32_t i = 0; i < nw; i++) {
                set[t][i] = be32_to_cpu(set[t][i]);
            }
        }
        for (uint32_t f = 0; f < nfds; f++) {
            uint32_t bit = 1u << (f % 32);
            short ev = 0;
            if (set[0][f / 32] & bit) ev |= POLLIN;
            if (set[1][f / 32] & bit) ev |= POLLOUT;
            if (set[2][f / 32] & bit) ev |= POLLPRI;
            if (!ev) {
                continue;
            }
            CNSock *sk = get_sock(c, f);
            if (!sk) {
                FAIL(A_EBADF);
            }
            pf[np].fd = sk->hfd;
            pf[np].events = ev;
            pf[np].revents = 0;
            fdof[np++] = f;
        }
        if (cn_poll(pf, np, 0) < 0) {
            HFAIL();
        }
        for (int i = 0; i < np; i++) {
            int f = fdof[i];
            uint32_t bit = 1u << (f % 32);
            short r = pf[i].revents;
            if ((pf[i].events & POLLIN) && (r & (POLLIN | POLLHUP | POLLERR))) {
                outset[0][f / 32] |= bit, count++;
            }
            if ((pf[i].events & POLLOUT) && (r & (POLLOUT | POLLHUP | POLLERR))) {
                outset[1][f / 32] |= bit, count++;
            }
            if ((pf[i].events & POLLPRI) && (r & POLLPRI)) {
                outset[2][f / 32] |= bit, count++;
            }
        }
        bool zero_timeout = false;
        uint32_t tv[2] = { 0, 0 };
        if (a[4]) {
            if (gread(cpu, a[4], tv, 8)) {
                FAIL(A_EFAULT);
            }
            tv[0] = be32_to_cpu(tv[0]);
            tv[1] = be32_to_cpu(tv[1]);
            zero_timeout = tv[0] == 0 && tv[1] == 0;
        }
        if (count == 0 && !zero_timeout && !(a[5] && c->timedout)) {
            ctx_disarm(c);
            for (int i = 0; i < np; i++) {
                ctx_arm(c, pf[i].fd, pf[i].events & (POLLIN | POLLPRI), pf[i].events & POLLOUT);
            }
            if (a[4] && !a[5]) {
                c->timedout = false;
                timer_mod(c->timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
                          (int64_t)tv[0] * 1000 + tv[1] / 1000);
            } else if (a[4] && a[5]) {
                /* waiting again after a wake-up: the first deadline stays */
                if (!timer_pending(c->timer)) {
                    c->timedout = true;
                    ctx_disarm(c);
                    goto select_done;
                }
            }
            pending = true;
            break;
        }
    select_done:
        ctx_disarm(c);
        c->timedout = false;
        for (int t = 0; t < 3; t++) {
            if (a[1 + t]) {
                for (uint32_t i = 0; i < nw; i++) {
                    outset[t][i] = cpu_to_be32(outset[t][i]);
                }
                if (gwrite(cpu, a[1 + t], outset[t], nw * 4)) {
                    FAIL(A_EFAULT);
                }
            }
        }
        result = count;
        break;
    }

    case CN_OP_CANCEL:
        ctx_disarm(c);
        c->timedout = false;
        /* a lookup still running must not wake whatever this context waits
           for next (its completion would disarm that wait) */
        dns_detach(c);
        result = 0;
        break;

    case CN_OP_RESOLVE: {
        char name[256];
        uint8_t out[512];
        struct addrinfo hints = { .ai_family = AF_INET, .ai_flags = AI_CANONNAME }, *ai, *p;
        size_t max = MIN(a[2], sizeof out), n = 0;
        int count = 0;
        if (max < 1) {
            FAIL(A_EINVAL); /* not even room for the name's NUL */
        }
        if (gstr(cpu, a[0], name, sizeof name)) {
            FAIL(A_EFAULT);
        }
        char own[256];
        cn_guest_hostname(c->s, own, sizeof own);
        if (own[0] && !g_ascii_strcasecmp(name, own)) {
            /* the guest's own name is the host's: look up the host's real name */
            name[0] = 0;
            gethostname(name, sizeof name - 1);
            name[sizeof name - 1] = 0;
        }
        (void)hints;
        bool wait;
        CNDns *d = dns_lookup(c, false, name, 0, &wait);
        if (wait) {
            pending = true;
            break;
        }
        if (d->rc != 0) {
            dns_free(d);
            FAIL(2); /* the library turns this into h_errno HOST_NOT_FOUND */
        }
        ai = d->ai;
        d->ai = NULL;
        dns_free(d);
        for (p = ai; p && n + 4 + 1 <= max && count < 32; p = p->ai_next) {
            struct sockaddr_in *in = (struct sockaddr_in *)p->ai_addr;
            bool dup = false;
            for (int i = 0; i < count; i++) {
                dup |= memcmp(out + 4 * i, &in->sin_addr, 4) == 0;
            }
            if (!dup) {
                memcpy(out + n, &in->sin_addr, 4);
                n += 4;
                count++;
            }
        }
        const char *cn = ai->ai_canonname ? ai->ai_canonname : name;
        size_t cl = MIN(strlen(cn), max - n - 1);
        memcpy(out + n, cn, cl);
        out[n + cl] = 0;
        freeaddrinfo(ai);
        if (gwrite(cpu, a[1], out, n + cl + 1)) {
            FAIL(A_EFAULT);
        }
        result = count;
        break;
    }

    case CN_OP_REVERSE: {
        char host[256];
        bool wait;
        CNDns *d = dns_lookup(c, true, NULL, a[0], &wait);
        if (wait) {
            pending = true;
            break;
        }
        int rrc = d->rc;
        pstrcpy(host, sizeof host, d->name);
        dns_free(d);
        if (rrc) {
            FAIL(1);
        }
        if (gwrite_name(cpu, a[1], host, a[2])) {
            FAIL(A_EFAULT);
        }
        result = 0;
        break;
    }

    case CN_OP_DNSSERVERS: {
        uint32_t ns[16];
        int n = host_dns_servers(ns, MIN(a[1] / 4, ARRAY_SIZE(ns)));
        if (!c->s->host_loopback) { /* the guest cannot reach the host's own resolvers then */
            int m = 0;
            for (int i = 0; i < n; i++) {
                if (!host_own_addr(ns[i])) {
                    ns[m++] = ns[i];
                }
            }
            n = m;
        }
        if (n > 0 && gwrite(cpu, a[0], ns, 4 * n)) {
            FAIL(A_EFAULT);
        }
        result = n;
        break;
    }

    case CN_OP_HOSTNAME: {
        char host[256];
        cn_guest_hostname(c->s, host, sizeof host);
        if (gwrite_name(cpu, a[0], host, a[1])) {
            FAIL(A_EFAULT);
        }
        result = 0;
        break;
    }

    case CN_OP_DUP: {
        int h = cn_dup(k->hfd);
        if (h < 0) {
            HFAIL();
        }
        int want = (int32_t)a[1];
        if (want >= 0 && want < CN_MAX_FD && fdc(c)->fd[want].hfd >= 0) {
            close_sock(c, &fdc(c)->fd[want]);
        }
        result = new_fd(c, h, want);
        if (result < 0) {
            close(h);
            FAIL(-result);
        }
        break;
    }

    case CN_OP_RELEASE: {
        /* ReleaseSocket / ReleaseCopyOfSocket: the socket waits under an id
           until a task takes it with ObtainSocket */
        int slot = -1;
        uint32_t id = a[1];
        for (int i = 0; i < CN_MAX_RELEASED && slot < 0; i++) {
            if (s->released[i].hfd < 0) {
                slot = i;
            }
        }
        if (slot < 0) {
            FAIL(A_ENOMEM);
        }
        if ((int32_t)id == -1) {
            /* a new id, not one a task gave explicitly (ObtainSocket
               would take the wrong socket) */
            bool taken;
            do {
                id = 0x10000 + (s->next_id++ & 0xffff);
                taken = false;
                for (int i = 0; i < CN_MAX_RELEASED; i++) {
                    taken |= s->released[i].hfd >= 0 && s->released[i].id == id;
                }
            } while (taken);
        } else {
            for (int i = 0; i < CN_MAX_RELEASED; i++) {
                if (s->released[i].hfd >= 0 && s->released[i].id == id) {
                    FAIL(A_EINVAL); /* the id is taken */
                }
            }
        }
        int h = a[2] ? cn_dup(k->hfd) : k->hfd;
        if (h < 0) {
            HFAIL();
        }
        s->released[slot].hfd = h;
        s->released[slot].id = id;
        s->released[slot].nonblock = k->nonblock;
        if (!a[2]) {
            /* the socket leaves this context without being closed */
            unwatch_all(s, k->hfd);
            k->hfd = -1;
        }
        result = id;
        break;
    }

    case CN_OP_OBTAIN: {
        int slot = -1;
        for (int i = 0; i < CN_MAX_RELEASED; i++) {
            if (s->released[i].hfd >= 0 && s->released[i].id == a[0]) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            FAIL(A_EINVAL);
        }
        result = new_fd(c, s->released[slot].hfd, -1);
        if (result < 0) {
            FAIL(-result);
        }
        fdc(c)->fd[result].nonblock = s->released[slot].nonblock;
        s->released[slot].hfd = -1;
        break;
    }

    case CN_OP_SHARE: {
        /* a[0]: the context whose sockets this one uses from now on, or
           CN_NONE for its own again */
        if (a[0] == CN_NONE || a[0] == (uint32_t)c->id) {
            c->fdowner = -1;
        } else if (a[0] < CN_MAX_CTX && s->ctx[a[0]].used) {
            /* the owner's own table (fdc looks one level only), not the
               one it happens to use for its current call */
            c->fdowner = a[0];
        } else {
            FAIL(A_EINVAL);
        }
        result = 0;
        break;
    }

    default:
        FAIL(A_ENOSYS);
    }

out:
    if (err) {
        result = -1;
    }
    {
        uint32_t o[3] = { cpu_to_be32(pending ? CN_PENDING : CN_DONE), cpu_to_be32(result),
                          cpu_to_be32(err) };
        gwrite(cpu, rqva + 4 * CN_RQ_STATUS, o, sizeof o);
    }
    if (trace_on()) {
        trace_call(w[CN_RQ_CTX], op, a, result, err, pending);
    }
    return pending ? c : NULL;
}

/* How long a call that would block waits on the host before it answers
   CN_PENDING (environment CELERITAS_NET_SPIN_US, default 200 us). A reply
   that comes that fast (loopback, a LAN) then needs no interrupt and no
   task switch in the guest. The CPU lock is released while waiting. */
static int64_t spin_ns = -1;

static void cn_call(CNState *s, CPUState *cpu, uint32_t rqva)
{
    CNCtx *c = cn_call1(s, cpu, rqva);
    if (c == NULL) {
        return;
    }
    if (spin_ns < 0) {
        const char *e = getenv("CELERITAS_NET_SPIN_US");
        spin_ns = (e ? atoll(e) : 200) * 1000;
    }
    if (spin_ns > 0 && c->narmed > 0) {
        struct pollfd pf[CN_MAX_FD];
        int n = c->narmed;
        for (int i = 0; i < n; i++) {
            pf[i].fd = c->armed[i];
            pf[i].events = c->armev[i];
            pf[i].revents = 0;
        }
        int64_t left = spin_ns;
        if (timer_pending(c->timer)) {
            /* WaitSelect: never past its timeout */
            int64_t t = timer_expire_time_ns(c->timer) - qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            left = MIN(left, MAX(t, 0));
        }
        /* nothing of this context is in the main loop yet, so it cannot
           change while the lock is released */
        bql_unlock();
        int r = cn_poll(pf, n, left);
        bql_lock();
        if (r > 0 && c->used) {
            /* ready: make the call again, this time it finishes */
            ctx_disarm(c);
            c = cn_call1(s, cpu, rqva);
            if (c == NULL) {
                return;
            }
        }
    }
    if (c->used && c->narmed > 0) {
        ctx_commit(c);
    }
}

/* ---- registers ------------------------------------------------------------- */

static uint64_t cn_read(void *opaque, hwaddr addr, unsigned size)
{
    CNState *s = opaque;
    cn_guest_touch(s);
    switch (addr) {
    case CN_REG_MAGIC:
        return CN_MAGIC;
    case CN_REG_VERSION:
        return CN_VERSION;
    case CN_REG_NEXTREADY:
        if (s->qhead == s->qtail) {
            return CN_NONE;
        } else {
            uint32_t id = s->queue[s->qhead];
            s->qhead = (s->qhead + 1) % (CN_MAX_CTX + 1);
            s->ctx[id].queued = false;
            cn_update_irq(s);
            return id;
        }
    }
    return 0;
}

static void cn_reset_all(CNState *s)
{
    for (int i = 0; i < CN_MAX_RELEASED; i++) {
        if (s->released[i].hfd >= 0) {
            close(s->released[i].hfd);
            s->released[i].hfd = -1;
        }
    }
    for (int i = 0; i < CN_MAX_CTX; i++) {
        if (s->ctx[i].used) {
            ctx_close(&s->ctx[i]);
        }
        s->ctx[i].queued = false;
    }
    s->qhead = s->qtail = 0;
    s->quiet = false;
    cn_update_irq(s);
}

static void cn_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    CNState *s = opaque;
    cn_guest_touch(s);
    switch (addr) {
    case CN_REG_CALL:
        if (current_cpu) {
            cn_call(s, current_cpu, val);
        }
        break;
    case CN_REG_RESET:
        cn_reset_all(s);
        break;
    }
}

static const MemoryRegionOps cn_ops = {
    .read = cn_read,
    .write = cn_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void cn_realize(PCIDevice *dev, Error **errp)
{
    CNState *ms = CELERITAS_NET(dev);
    error_setg(&ms->migration_blocker,
               "celeritas-net: guest sockets are host sockets and cannot be saved or migrated");
    if (migrate_add_blocker(&ms->migration_blocker, errp) < 0) {
        return;
    }
    CNState *s = CELERITAS_NET(dev);
    dev->config[PCI_INTERRUPT_PIN] = 1;
    memory_region_init_io(&s->mmio, OBJECT(s), &cn_ops, s, "celeritas-net", 0x1000);
    pci_register_bar(dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->mmio);
    s->quiet_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, cn_quiet, s);
    for (int i = 0; i < CN_MAX_RELEASED; i++) {
        s->released[i].hfd = -1;
    }
    for (int i = 0; i < CN_MAX_CTX; i++) {
        CNCtx *c = &s->ctx[i];
        c->s = s;
        c->id = i;
        for (int f = 0; f < CN_MAX_FD; f++) {
            c->fd[f].hfd = -1;
        }
        c->fdowner = -1;
        c->timer = timer_new_ms(QEMU_CLOCK_REALTIME, ctx_timeout, c);
#ifdef _WIN32
        c->wtimer = timer_new_ms(QEMU_CLOCK_REALTIME, ctx_recheck, c);
#endif
    }
}

static void cn_exit(PCIDevice *dev)
{
    migrate_del_blocker(&CELERITAS_NET(dev)->migration_blocker);
    CNState *s = CELERITAS_NET(dev);
    cn_reset_all(s);
    timer_free(s->quiet_timer);
    for (int i = 0; i < CN_MAX_CTX; i++) {
        timer_free(s->ctx[i].timer);
#ifdef _WIN32
        timer_free(s->ctx[i].wtimer);
#endif
    }
}

/*
 * A guest reboot on this machine does not reset the PCI devices, and the
 * new boot's drivers come much later than the shared interrupt line is
 * enabled: an old context still raising it would hang the boot. Every
 * boot sets the BARs up again, so a write to the BAR (or memory decoding
 * turned off) is taken as a reset.
 */
static void cn_config_write(PCIDevice *dev, uint32_t addr, uint32_t val, int len)
{
    pci_default_write_config(dev, addr, val, len);
    if (ranges_overlap(addr, len, PCI_BASE_ADDRESS_0, 4) ||
        (ranges_overlap(addr, len, PCI_COMMAND, 2) && !(dev->config[PCI_COMMAND] & PCI_COMMAND_MEMORY))) {
        cn_reset_all(CELERITAS_NET(dev));
        /* a new boot: translations of the old one go (the kernel's MSR
           helper is recognised at translation time, see translate.c) */
        if (tcg_enabled() && current_cpu) {
            queue_tb_flush(current_cpu);
        }
    }
}

static void cn_reset(DeviceState *d)
{
    cn_reset_all(CELERITAS_NET(d));
}

static const Property cn_props[] = {
    DEFINE_PROP_BOOL("host-loopback", CNState, host_loopback, true),
    DEFINE_PROP_STRING("hostname", CNState, hostname),
};

static void cn_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    k->realize = cn_realize;
    k->exit = cn_exit;
    k->config_write = cn_config_write;
    k->vendor_id = CN_VENDOR_ID;
    k->device_id = CN_DEVICE_ID;
    k->revision = 1;
    k->class_id = PCI_CLASS_OTHERS;
    device_class_set_legacy_reset(dc, cn_reset);
    device_class_set_props(dc, cn_props);
    dc->desc = "Celeritas socket device (guest sockets are host sockets)";
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo cn_info = {
    .name = TYPE_CELERITAS_NET,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(CNState),
    .class_init = cn_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void cn_register_types(void)
{
    type_register_static(&cn_info);
}

type_init(cn_register_types)
