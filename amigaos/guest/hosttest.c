/*
 * hosttest - Celeritas bsdsocket.library: gethostname() gives the guest's
 * host name (celeritas-net hostname=, else the host's name up to its first
 * dot), and gethostbyname() of that name finds an address.
 * Prints "HOSTTEST name=<name> len=<n> addr=<a.b.c.d>" and "HOSTTEST ok",
 * or a FAIL line. With an argument, the name must be that argument.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <proto/exec.h>
#include <proto/bsdsocket.h>
#include <netdb.h>
#include <string.h>
#include <stdio.h>

struct Library *SocketBase;
struct SocketIFace *ISocket;

int main(int argc, char **argv)
{
    SocketBase = IExec->OpenLibrary("bsdsocket.library", 4);
    ISocket = SocketBase ? (struct SocketIFace *)IExec->GetInterface(SocketBase, "main", 1, NULL) : NULL;
    if (!ISocket) {
        printf("HOSTTEST FAIL no bsdsocket.library\n");
        return 20;
    }
    char name[256];
    memset(name, 0, sizeof name);
    int rc = 5;
    if (ISocket->gethostname(name, sizeof name) != 0) {
        printf("HOSTTEST FAIL gethostname\n");
    } else if (!name[0] || (strchr(name, '.') && argc < 2)) {
        printf("HOSTTEST FAIL name '%s' (empty, or a dot without hostname=)\n", name);
    } else if (argc >= 2 && strcmp(name, argv[1]) != 0) {
        printf("HOSTTEST FAIL name '%s', expected '%s'\n", name, argv[1]);
    } else {
        struct hostent *h = ISocket->gethostbyname(name);
        if (!h || !h->h_addr_list[0]) {
            printf("HOSTTEST FAIL no address for '%s'\n", name);
        } else {
            const unsigned char *a = (const unsigned char *)h->h_addr_list[0];
            printf("HOSTTEST name=%s len=%d addr=%d.%d.%d.%d\n", name, (int)strlen(name), a[0], a[1], a[2], a[3]);
            printf("HOSTTEST ok\n");
            rc = 0;
        }
    }
    IExec->DropInterface((struct Interface *)ISocket);
    IExec->CloseLibrary(SocketBase);
    return rc;
}
