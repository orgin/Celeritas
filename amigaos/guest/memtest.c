/*
 * memtest: checks exec's CopyMem/CopyMemQuick and the C library's memcpy,
 * memmove and bcopy against a plain byte loop (sizes, alignments; overlaps
 * both ways: for CopyMem only from 320 bytes (celaccel's threshold), exec's own routine leaves
 * overlaps undefined), then times CopyMem. Built for newlib (memtest) and
 * clib4 (memtest4): the C functions are the library's, not gcc builtins.
 * Prints "MEMTEST ..." lines to the console and the debug output.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <sys/time.h>
#include <proto/exec.h>

static void out(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    printf("%s", line);
    IExec->DebugPrintF("%s", line);
}

static double now(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec / 1e6;
}

/* the reference: a byte loop, like memmove */
static void refmove(unsigned char *d, const unsigned char *s, unsigned long n)
{
    if (d < s) {
        for (unsigned long i = 0; i < n; i++) d[i] = s[i];
    } else {
        for (unsigned long i = n; i > 0; i--) d[i - 1] = s[i - 1];
    }
}

static unsigned long seed = 12345;
static unsigned rnd(void)
{
    seed = seed * 1103515245 + 12345;
    return (seed >> 8) & 0xffffff;
}

int main(void)
{
    const unsigned long N = 3 * 1024 * 1024;
    unsigned char *a = IExec->AllocVecTags(N, AVT_Type, MEMF_SHARED, TAG_DONE);
    unsigned char *ref = IExec->AllocVecTags(N, AVT_Type, MEMF_SHARED, TAG_DONE);
    if (!a || !ref) {
        out("MEMTEST no memory\n");
        return 20;
    }
    static const unsigned long sizes[] = { 0, 1, 3, 31, 255, 256, 257, 319, 320, 321, 511, 512, 513, 1000, 1023, 1024, 1025, 2047, 2048,
                                           2049, 4095, 4096, 4097, 8191, 65536, 65539, 1048576 + 7 };
    static const char *fn[] = { "CopyMem", "CopyMemQuick", "memcpy", "memmove", "bcopy" };
    int bad = 0, tests = 0;
    for (int quick = 0; quick < 5; quick++) { /* 0 CopyMem 1 CopyMemQuick 2 memcpy 3 memmove 4 bcopy */
        for (unsigned si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
            for (int kind = 0; kind < 3; kind++) { /* 0 apart, 1 overlap dest>src, 2 overlap dest<src */
                unsigned long n = sizes[si];
                for (unsigned long i = 0; i < N; i++) {
                    a[i] = ref[i] = rnd();
                }
                unsigned long s = rnd() % 64, d;
                if (kind == 0) {
                    d = N / 2 + rnd() % 64;
                } else if (kind == 1) {
                    d = s + 1 + rnd() % (n ? n : 1);
                } else {
                    s += 2 + rnd() % 100;
                    d = s - 1 - rnd() % (s);
                }
                if (quick == 1 && (kind != 0 || (s & 3) || (d & 3) || (n & 3))) {
                    continue; /* CopyMemQuick: long-aligned, no overlap */
                }
                if (quick == 2 && kind != 0) {
                    continue; /* memcpy: no overlap */
                }
                if (s + n > N || d + n > N) {
                    continue;
                }
                if (quick == 0 && kind != 0 && n < 320) {
                    continue; /* overlaps: exec's own CopyMem leaves them undefined (dcbz) */
                }
                refmove(ref + d, ref + s, n);
                void *r = a + d;
                switch (quick) {
                case 0: IExec->CopyMem(a + s, a + d, n); break;
                case 1: IExec->CopyMemQuick(a + s, a + d, n); break;
                case 2: r = memcpy(a + d, a + s, n); break;
                case 3: r = memmove(a + d, a + s, n); break;
                case 4: bcopy(a + s, a + d, n); break;
                }
                if (r != a + d) {
                    bad++;
                    out("MEMTEST WRONG RESULT: %s size %lu\n", fn[quick], n);
                }
                tests++;
                if (memcmp(a, ref, N) != 0) {
                    bad++;
                    out("MEMTEST WRONG: %s size %lu src+%lu dest+%lu (kind %d)\n", fn[quick], n, s, d, kind);
                }
            }
        }
    }
    out("MEMTEST check: %d copies, %d wrong\n", tests, bad);
    unsigned long blocks[] = { 4096, 65536, 1048576 };
    for (int b = 0; b < 3; b++) {
        unsigned long bs = blocks[b], total = 64UL * 1024 * 1024;
        double t0 = now();
        for (unsigned long done = 0; done < total; done += bs) {
            IExec->CopyMem(a, a + N / 2, bs);
        }
        double t = now() - t0;
        out("MEMTEST speed: CopyMem %lu-byte blocks, 64 MB in %.3f s = %.0f MB/s\n", bs, t, total / t / 1e6);
    }
    IExec->FreeVec(a);
    IExec->FreeVec(ref);
    return bad ? 10 : 0;
}
