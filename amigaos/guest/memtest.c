/*
 * memtest: checks exec's CopyMem/CopyMemQuick and the C library's memcpy,
 * memmove and bcopy against a plain byte loop (sizes, alignments; overlaps
 * both ways: for CopyMem only from 320 bytes (celaccel's threshold), exec's own routine leaves
 * overlaps undefined), then times CopyMem. Built for newlib (memtest) and
 * clib4 (memtest4): the C functions are the library's, not gcc builtins.
 * Also checks memset, bzero and the exec allocations that clear (MEMF_CLEAR,
 * AVT_ClearWithValue) against byte loops, and times fills and clearing
 * allocations (celaccel 1.2 hands large ones to the host).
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
    /* fills: memset and bzero against a byte loop */
    int fbad = 0, ftests = 0;
    for (int f = 0; f < 2; f++) {
        for (unsigned si = 0; si < sizeof sizes / sizeof sizes[0]; si++) {
            unsigned long n = sizes[si], d = rnd() % 64;
            int v = f ? 0 : (int)(rnd() & 0xff) | 0x100; /* memset takes an int: only its low byte counts */
            for (unsigned long i = 0; i < d + n + 64 && i < N; i++) {
                a[i] = ref[i] = rnd();
            }
            for (unsigned long i = 0; i < n; i++) {
                ref[d + i] = (unsigned char)v;
            }
            void *r = a + d;
            if (f) {
                bzero(a + d, n);
            } else {
                r = memset(a + d, v, n);
            }
            ftests++;
            if (r != a + d || memcmp(a, ref, d + n + 64 < N ? d + n + 64 : N) != 0) {
                fbad++;
                out("MEMTEST WRONG: %s size %lu dest+%lu\n", f ? "bzero" : "memset", n, d);
            }
        }
    }
    /* allocations that clear: the memory is dirtied first, freed and asked for again */
    static const unsigned long asz[] = { 1, 100, 511, 512, 513, 4096, 65536 + 3, 1048576 + 7 };
    for (int k = 0; k < 3; k++) {
        for (unsigned si = 0; si < sizeof asz / sizeof asz[0]; si++) {
            unsigned long n = asz[si];
            unsigned char *p = IExec->AllocVecTags(n, AVT_Type, MEMF_SHARED, TAG_DONE), want = k == 2 ? 0x5a : 0;
            if (p) {
                memset(p, 0xa5, n);
                IExec->FreeVec(p);
            }
            p = k == 0 ? IExec->AllocVec(n, MEMF_SHARED | MEMF_CLEAR)
              : k == 1 ? IExec->AllocMem(n, MEMF_SHARED | MEMF_CLEAR)
                       : IExec->AllocVecTags(n, AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0x5a, TAG_DONE);
            ftests++;
            unsigned long i = 0;
            while (p && i < n && p[i] == want) {
                i++;
            }
            if (!p || i < n) {
                fbad++;
                out("MEMTEST WRONG: %s size %lu (byte %lu)\n", k == 0 ? "AllocVec MEMF_CLEAR" : k == 1 ? "AllocMem MEMF_CLEAR" : "AllocVecTags AVT_ClearWithValue", n, i);
            }
            if (p) {
                if (k == 1) {
                    IExec->FreeMem(p, n);
                } else {
                    IExec->FreeVec(p);
                }
            }
        }
    }
    out("MEMTEST fills: %d checks, %d wrong\n", ftests, fbad);
    bad += fbad;
    unsigned long fblocks[] = { 512, 4096, 65536, 1048576 };
    for (int b = 0; b < 4; b++) {
        unsigned long bs = fblocks[b], total = 64UL * 1024 * 1024;
        double t0 = now();
        for (unsigned long done = 0; done < total; done += bs) {
            memset(a, (int)done, bs);
        }
        double t = now() - t0;
        out("MEMTEST speed: memset %lu-byte blocks, 64 MB in %.3f s = %.0f MB/s\n", bs, t, total / t / 1e6);
    }
    for (int b = 1; b < 4; b++) {
        unsigned long bs = fblocks[b], total = 64UL * 1024 * 1024, cnt = 0;
        double t0 = now();
        for (unsigned long done = 0; done < total; done += bs, cnt++) {
            void *p = IExec->AllocVecTags(bs, AVT_Type, MEMF_SHARED, AVT_ClearWithValue, 0, TAG_DONE);
            IExec->FreeVec(p);
        }
        double t = now() - t0;
        out("MEMTEST speed: AllocVecTags+clear %lu bytes: %.1f us each\n", bs, t * 1e6 / cnt);
    }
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
