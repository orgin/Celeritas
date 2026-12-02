/*
 * zcheck: z.library's Uncompress() and Uncompress2() against data of known
 * content: round trips at every compression level and size, and the error
 * cases (truncated or damaged streams, too little room), printing every
 * return code and output hash, so runs with and without host zlib compare.
 *
 *   zcheck            prints "ZCHECK ..." lines and a final hash
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/z.h>

static uint32 seed = 1;
static uint32 rnd(void) { seed = seed * 1103515245u + 12345u; return seed >> 8; }
static uint32 all = 2166136261u;
static uint32 fnv(const uint8 *p, uint32 n)
{
    uint32 h = 2166136261u;
    for (uint32 i = 0; i < n; i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}
static void note(const char *what, uint32 size, int32 rc, uint32 dl, uint32 sl, uint32 h)
{
    printf("ZCHECK %-12s %7lu rc %3ld out %7lu used %7lu hash %08lx\n", what, size, rc, dl, sl, h);
    all = (all ^ (uint32)rc) * 16777619u;
    all = (all ^ dl) * 16777619u;
    all = (all ^ sl) * 16777619u;
    all = (all ^ h) * 16777619u;
}

int main(void)
{
    struct Library *ZBase = IExec->OpenLibrary("z.library", 53);
    struct ZIFace *IZ = ZBase ? (struct ZIFace *)IExec->GetInterface(ZBase, "main", 1, NULL) : NULL;
    if (!IZ) {
        printf("ZCHECK no z.library\n");
        return 10;
    }
    static uint8 src[1 << 20], comp[(1 << 20) + 4096], out[(1 << 20) + 64];
    static const uint32 sizes[] = { 0, 1, 100, 300, 4096, 32768, 100000, 1 << 20 };
    int fails = 0;
    for (int kind = 0; kind < 3; kind++) {
        for (int si = 0; si < 8; si++) {
            uint32 n = sizes[si];
            for (uint32 i = 0; i < n; i++) {
                src[i] = kind == 0 ? rnd() : kind == 1 ? "the quick brown fox "[i % 20] : (i / 64) & 255;
            }
            for (int level = 0; level <= 9; level += 3) {
                uint32 cl = sizeof comp;
                if (IZ->Compress2(comp, &cl, src, n, level) != 0) {
                    printf("ZCHECK compress failed\n");
                    continue;
                }
                uint32 dl = sizeof out;
                int32 rc = IZ->Uncompress(out, &dl, comp, cl);
                char what[16];
                snprintf(what, sizeof what, "k%d l%d", kind, level);
                note(what, n, rc, dl, cl, fnv(out, dl));
                if (rc != 0 || dl != n || memcmp(out, src, n)) {
                    fails++;
                }
                /* Uncompress2 with trailing bytes after the stream */
                comp[cl] = 0x55;
                uint32 sl = cl + 1;
                dl = sizeof out;
                rc = IZ->Uncompress2(out, &dl, comp, &sl);
                note("u2 trailing", n, rc, dl, sl, fnv(out, dl));
                if (n >= 300) {
                    /* the error cases: z.library's own results must come back */
                    dl = sizeof out;
                    sl = cl / 2;
                    rc = IZ->Uncompress2(out, &dl, comp, &sl);
                    note("truncated", n, rc, dl, sl, fnv(out, dl));
                    dl = n / 2;
                    rc = IZ->Uncompress(out, &dl, comp, cl);
                    note("small room", n, rc, dl, cl, fnv(out, dl));
                    comp[cl / 2] ^= 0x5a;
                    dl = sizeof out;
                    rc = IZ->Uncompress(out, &dl, comp, cl);
                    note("damaged", n, rc, dl, cl, fnv(out, dl));
                }
            }
        }
    }
    printf("ZCHECK round trips failed: %d; all results hash %08lx\n", fails, all);
    IExec->DropInterface((struct Interface *)IZ);
    IExec->CloseLibrary(ZBase);
    return fails ? 10 : 0;
}
