/*
 * netserv: the Linux server for netbench. One connection at a time.
 *
 *   netserv PORT
 *
 * A connection starts with one line "<op> <n>\n":
 *   D n  server sends n bytes (the pattern a..z, repeating)
 *   U n  server reads n bytes, then answers "OK\n"
 *   C n  the same, and checks the a..z pattern ("BAD" if wrong)
 *   P n  n round trips: read 1 byte, send it back
 * A connection without a command (netbench's connect test) is just closed.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

static char buf[1 << 20];

static int readline(int s, char *line, int max)
{
    int n = 0;
    while (n < max - 1) {
        if (recv(s, line + n, 1, 0) != 1) {
            return -1;
        }
        if (line[n++] == '\n') {
            break;
        }
    }
    line[n] = 0;
    return n;
}

static void serve(int s)
{
    char line[64], op;
    unsigned long n;
    if (readline(s, line, sizeof line) < 0 || sscanf(line, "%c %lu", &op, &n) != 2) {
        return;
    }
    if (op == 'D') {
        /* the pattern is a..z repeating from the first byte; buf holds 26 extra
           bytes so any offset into it can be sent */
        unsigned long off = 0;
        while (n > 0) {
            size_t chunk = sizeof buf - 26;
            ssize_t k = send(s, buf + off % 26, n > chunk ? chunk : n, MSG_NOSIGNAL);
            if (k <= 0) {
                return;
            }
            n -= k;
            off += k;
        }
    } else if (op == 'U' || op == 'C') {
        static char in[1 << 20];
        unsigned long off = 0, bad = 0;
        while (n > 0) {
            ssize_t k = recv(s, in, n > sizeof in ? sizeof in : n, 0);
            if (k <= 0) {
                return;
            }
            for (ssize_t i = 0; op == 'C' && i < k; i++) {
                bad += in[i] != 'a' + (off + i) % 26;
            }
            n -= k;
            off += k;
        }
        send(s, bad ? "BAD" : "OK\n", 3, MSG_NOSIGNAL);
    } else if (op == 'P') {
        char c;
        while (n-- > 0) {
            if (recv(s, &c, 1, MSG_WAITALL) != 1 || send(s, &c, 1, MSG_NOSIGNAL) != 1) {
                return;
            }
        }
    }
}

int main(int argc, char **argv)
{
    int port = argc > 1 ? atoi(argv[1]) : 5201;
    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY)};
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(ls, (struct sockaddr *)&sa, sizeof sa) < 0 || listen(ls, 64) < 0) {
        perror("netserv");
        return 1;
    }
    for (size_t i = 0; i < sizeof buf; i++) {
        buf[i] = 'a' + i % 26;
    }
    for (;;) {
        int s = accept(ls, NULL, NULL);
        if (s < 0) {
            continue;
        }
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        serve(s);
        close(s);
    }
}
