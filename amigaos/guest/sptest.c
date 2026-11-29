/* sptest: clib4 socketpair() and pipe(), as libcurl's resolver uses them.
   SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
int main(void)
{
    int sv[2] = { -1, -1 }, p[2] = { -1, -1 };
    int r = socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    printf("socketpair(AF_UNIX): %d errno %d (%s) fds %d %d\n", r, r ? errno : 0, r ? strerror(errno) : "", sv[0], sv[1]);
    if (r == 0) {
        char c = 'x', d = 0;
        printf("  write %d read %d -> %c\n", (int)write(sv[0], &c, 1), (int)read(sv[1], &d, 1), d ? d : '?');
    }
    r = socketpair(AF_INET, SOCK_STREAM, 0, sv);
    printf("socketpair(AF_INET): %d errno %d (%s)\n", r, r ? errno : 0, r ? strerror(errno) : "");
    r = pipe(p);
    printf("pipe: %d errno %d (%s)\n", r, r ? errno : 0, r ? strerror(errno) : "");
    return 0;
}
