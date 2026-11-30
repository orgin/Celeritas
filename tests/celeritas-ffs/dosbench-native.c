/*
 * The host counterpart of amigaos/guest/dosbench.c: the same calls with
 * POSIX functions, for the native column of comparison tables.
 *   dosbench-native DIR [N]
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void report(const char *test, double s, long n)
{
    printf("DOSBENCH native %s us=%.2f\n", test, s * 1e6 / n);
}

int main(int argc, char **argv)
{
    char base[512], file[600], dname[600], p[700];
    static char buf[4096];
    long n = argc > 2 ? atol(argv[2]) : 20000;
    snprintf(base, sizeof base, "%s/dosbench", argv[1]);
    snprintf(file, sizeof file, "%s/file", base);
    snprintf(dname, sizeof dname, "%s/dir", base);
    mkdir(base, 0755);
    mkdir(dname, 0755);
    memset(buf, 'x', sizeof buf);
    int fd = open(file, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    write(fd, buf, sizeof buf);
    close(fd);
    for (int i = 0; i < 100; i++) {
        snprintf(p, sizeof p, "%s/entry%03d", dname, i);
        fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0644);
        write(fd, buf, 100);
        close(fd);
    }
    double a, b;
    struct stat st;
    a = now();
    for (long i = 0; i < n; i++) {
        getppid();
    }
    b = now();
    report("nullpacket", b - a, n);
    a = now();
    for (long i = 0; i < n; i++) {
        close(open(file, O_PATH));
    }
    b = now();
    report("lock+unlock", b - a, n);
    a = now();
    for (long i = 0; i < n; i++) {
        stat(file, &st);
    }
    b = now();
    report("examine", b - a, n);
    a = now();
    for (long i = 0; i < n; i++) {
        close(open(file, O_RDONLY));
    }
    b = now();
    report("open+close", b - a, n);
    a = now();
    for (long i = 0; i < n; i++) {
        fd = open(file, O_RDONLY);
        read(fd, buf, sizeof buf);
        close(fd);
    }
    b = now();
    report("open+read4k+close", b - a, n);
    fd = open(file, O_RDONLY);
    a = now();
    for (long i = 0; i < n; i++) {
        lseek(fd, 0, SEEK_SET);
    }
    b = now();
    report("seek", b - a, n);
    a = now();
    for (long i = 0; i < n; i++) {
        lseek(fd, 0, SEEK_SET);
        read(fd, buf, 16);
    }
    b = now();
    report("seek+read16", b - a, n);
    close(fd);
    long entries = 0;
    a = now();
    for (long i = 0; i < n / 20 + 1; i++) {
        DIR *d = opendir(dname);
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] != '.') {
                snprintf(p, sizeof p, "%s/%s", dname, e->d_name);
                stat(p, &st);
                entries++;
            }
        }
        closedir(d);
    }
    b = now();
    report("examinedir-entry", b - a, entries);
    a = now();
    for (long i = 0; i < n / 4; i++) {
        snprintf(p, sizeof p, "%s/new", base);
        fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0644);
        write(fd, buf, 100);
        close(fd);
        unlink(p);
    }
    b = now();
    report("create+write+delete", b - a, n / 4);
    for (int i = 0; i < 100; i++) {
        snprintf(p, sizeof p, "%s/entry%03d", dname, i);
        unlink(p);
    }
    rmdir(dname);
    unlink(file);
    rmdir(base);
    return 0;
}
