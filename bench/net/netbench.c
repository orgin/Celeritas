/*
 * netbench: TCP speed test client. Builds as an AmigaOS 4 program (any
 * bsdsocket.library) and as a Linux program, from this one source.
 *
 *   netbench HOST[,HOST...] PORT [MB]
 *
 * Tries the hosts in order and uses the first one that accepts a connection.
 * Talks to netserv: download, upload, 1-byte round trips, connects per second.
 * Every result line starts with "NETBENCH"; on AmigaOS 4 the lines also go to
 * the debug output (serial).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <sys/time.h>
#include <unistd.h>

#ifdef __amigaos4__
#include "../../amigaos/guest/eclock.h" /* before __USE_INLINE__: it calls IExec-> itself */
#define __USE_INLINE__
#include <proto/exec.h>
#include <proto/bsdsocket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
struct Library *SocketBase;
struct SocketIFace *ISocket;
#define CLOSESOCK(s) CloseSocket(s)
#define NETERR() Errno()
#else
#include <unistd.h>
#include <errno.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#define CLOSESOCK(s) close(s)
#define NETERR() errno
#endif

#define BUFSZ (64 * 1024)
static char *buf;

static void out(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    printf("%s", line);
    fflush(stdout);
#ifdef __amigaos4__
    IExec->DebugPrintF("%s", line);
#endif
}

#ifdef __amigaos4__
static double now(void)
{
    return eclock_now();
}
#else
static double now(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec / 1e6;
}
#endif

static int check;          /* "check": every byte is verified */
static unsigned long bad;  /* bytes that were wrong */
static unsigned long hostaddr;
static unsigned short hostport;

static int dial(void)
{
    struct sockaddr_in sa;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        return -1;
    }
    memset(&sa, 0, sizeof sa);
#ifdef __amigaos4__
    sa.sin_len = sizeof sa;
#endif
    sa.sin_family = AF_INET;
    sa.sin_port = htons(hostport);
    sa.sin_addr.s_addr = hostaddr;
    if (connect(s, (struct sockaddr *)&sa, sizeof sa) < 0) {
        CLOSESOCK(s);
        return -1;
    }
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return s;
}

static int sendall(int s, const char *p, long n)
{
    while (n > 0) {
        long k = send(s, (void *)p, n > BUFSZ ? BUFSZ : n, 0);
        if (k <= 0) {
            return -1;
        }
        p += k;
        n -= k;
    }
    return 0;
}

static int recvall(int s, char *p, long n)
{
    while (n > 0) {
        long k = recv(s, p, n, 0);
        if (k <= 0) {
            return -1;
        }
        p += k;
        n -= k;
    }
    return 0;
}

static int command(int s, char op, unsigned long arg)
{
    char cmd[32];
    snprintf(cmd, sizeof cmd, "%c %lu\n", op, arg);
    return sendall(s, cmd, strlen(cmd));
}

static void download(unsigned long bytes)
{
    int s = dial();
    if (s < 0 || command(s, 'D', bytes) < 0) {
        out("NETBENCH download FAILED errno %d\n", NETERR());
        return;
    }
    double t0 = now();
    unsigned long got = 0;
    while (got < bytes) {
        long k = recv(s, buf, BUFSZ, 0);
        if (k <= 0) {
            break;
        }
        if (check) {
            for (long i = 0; i < k; i++) {
                bad += buf[i] != (char)('a' + (got + i) % 26);
            }
        }
        got += k;
    }
    double t = now() - t0;
    CLOSESOCK(s);
    out("NETBENCH download %lu bytes %.3f s %.1f MB/s%s\n", got, t, got / t / 1e6,
        check ? (bad ? " DATA WRONG" : " data checked") : "");
}

static void upload(unsigned long bytes)
{
    int s = dial();
    if (s < 0 || command(s, check ? 'C' : 'U', bytes) < 0) {
        out("NETBENCH upload FAILED errno %d\n", NETERR());
        return;
    }
    /* chunks of 65520 bytes (a multiple of 26): one filled buffer carries
       the server's a..z pattern for every chunk */
    const long chunk = 65520;
    for (long i = 0; i < chunk; i++) {
        buf[i] = 'a' + i % 26;
    }
    double t0 = now();
    unsigned long sent = 0;
    while (sent < bytes) {
        long n = bytes - sent > (unsigned long)chunk ? chunk : bytes - sent;
        if (sendall(s, buf, n) < 0) {
            break;
        }
        sent += n;
    }
    char ok[3];
    int done = recvall(s, ok, 3) == 0; /* "OK\n" (or "BAD") once the server has it all */
    double t = now() - t0;
    CLOSESOCK(s);
    out("NETBENCH upload %lu bytes %.3f s %.1f MB/s%s%s\n", sent, t, sent / t / 1e6, done ? "" : " (no reply)",
        !check ? "" : done && ok[0] == 'O' ? " data checked" : " DATA WRONG");
}

static void pingpong(unsigned long count)
{
    int s = dial();
    if (s < 0 || command(s, 'P', count) < 0) {
        out("NETBENCH latency FAILED errno %d\n", NETERR());
        return;
    }
    double t0 = now();
    unsigned long i;
    char c = 'p';
    for (i = 0; i < count; i++) {
        if (send(s, &c, 1, 0) != 1 || recvall(s, &c, 1) < 0) {
            break;
        }
    }
    double t = now() - t0;
    CLOSESOCK(s);
    out("NETBENCH latency %lu round trips %.3f s %.1f us each\n", i, t, t / (i ? i : 1) * 1e6);
}

static void connects(unsigned long count)
{
    double t0 = now();
    unsigned long i;
    for (i = 0; i < count; i++) {
        int s = dial();
        if (s < 0) {
            break;
        }
        CLOSESOCK(s);
    }
    double t = now() - t0;
    out("NETBENCH connect %lu connections %.3f s %.1f per s\n", i, t, i / t);
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        printf("usage: netbench HOST[,HOST...] PORT [MB [check]]\n");
        return 20;
    }
#ifdef __amigaos4__
    SocketBase = IExec->OpenLibrary("bsdsocket.library", 4);
    ISocket = SocketBase ? (struct SocketIFace *)IExec->GetInterface(SocketBase, "main", 1, NULL) : NULL;
    if (!ISocket) {
        out("NETBENCH no bsdsocket.library\n");
        return 20;
    }
    out("NETBENCH using %s\n", SocketBase->lib_IdString ? SocketBase->lib_IdString : "?");
#endif
    unsigned long mb = argc > 3 ? strtoul(argv[3], NULL, 10) : 256;
    check = argc > 4 && strcmp(argv[4], "check") == 0;
    hostport = (unsigned short)atoi(argv[2]);
    buf = malloc(BUFSZ);
    char hosts[256];
    strncpy(hosts, argv[1], sizeof hosts - 1);
    hosts[sizeof hosts - 1] = 0;
    int s = -1;
    /* up to 60 tries a second apart: the network may still be starting (DHCP) */
    for (int tries = 0; s < 0 && tries < 60; tries++) {
        char list[256];
        strcpy(list, hosts);
        for (char *h = strtok(list, ","); h; h = strtok(NULL, ",")) {
            hostaddr = inet_addr(h);
            s = dial();
            if (s >= 0) {
                out("NETBENCH server %s port %u\n", h, hostport);
                break;
            }
        }
        if (s < 0) {
            sleep(1);
        }
    }
    if (s < 0) {
        out("NETBENCH no server reachable (errno %d)\n", NETERR());
        return 20;
    }
    CLOSESOCK(s);
    download(mb * 1000000UL);
    upload(mb * 1000000UL);
    pingpong(2000);
    connects(200);
    out("NETBENCH DONE\n");
#ifdef __amigaos4__
    IExec->DropInterface((struct Interface *)ISocket);
    IExec->CloseLibrary(SocketBase);
#endif
    return 0;
}
