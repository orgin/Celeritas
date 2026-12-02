/*
 * zshare: how much of loading icons (as Workbench does when a drawer opens)
 * is z.library's work. Wraps z.library's Inflate, Uncompress, Uncompress2,
 * CRC32 and Adler32 with timers for the run, loads every icon in the given
 * drawers through icon.library (image data included), and prints the
 * total time and z.library's part of it.
 *
 *   zshare DRAWER... [ROUNDS=n]
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/icon.h>
#include <proto/z.h>
#include <workbench/icon.h>
#include <stddef.h>
#include "eclock.h"

static double t_inflate, t_uncompress, t_crc, t_adler;
static uint32 n_inflate, n_uncompress, n_crc, n_adler;
static uint64 bytes_out;
static uint32 out_hash = 2166136261u; /* FNV-1a over every inflated output, in call order */

static void hash_out(const uint8 *p, uint32 n)
{
    uint32 h = out_hash;
    for (uint32 i = 0; i < n; i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    out_hash = h;
}

typedef int32 APICALL (*InflateFn)(struct ZIFace *, z_stream *, int32);
typedef int32 APICALL (*UncompressFn)(struct ZIFace *, APTR, uint32 *, CONST_APTR, uint32);
typedef int32 APICALL (*Uncompress2Fn)(struct ZIFace *, APTR, uint32 *, CONST_APTR, uint32 *);
typedef uint32 APICALL (*SumFn)(struct ZIFace *, uint32, const uint8 *, uint32);
static InflateFn oInflate;
static UncompressFn oUncompress;
static Uncompress2Fn oUncompress2;
static SumFn oCRC32, oAdler32;

/* the timers are for this test only: one program at a time uses icons here */
static int32 APICALL wInflate(struct ZIFace *s, z_stream *z, int32 f)
{
    uint32 before = z->total_out;
    double t0 = eclock_now();
    int32 r = oInflate(s, z, f);
    t_inflate += eclock_now() - t0;
    n_inflate++;
    bytes_out += z->total_out - before;
    return r;
}

static int32 APICALL wUncompress(struct ZIFace *s, APTR d, uint32 *dl, CONST_APTR src, uint32 sl)
{
    double t0 = eclock_now();
    int32 r = oUncompress(s, d, dl, src, sl);
    t_uncompress += eclock_now() - t0;
    n_uncompress++;
    bytes_out += *dl;
    hash_out(d, *dl);
    hash_out((const uint8 *)&r, 4);
    return r;
}

static int32 APICALL wUncompress2(struct ZIFace *s, APTR d, uint32 *dl, CONST_APTR src, uint32 *sl)
{
    double t0 = eclock_now();
    int32 r = oUncompress2(s, d, dl, src, sl);
    t_uncompress += eclock_now() - t0;
    n_uncompress++;
    bytes_out += *dl;
    hash_out(d, *dl);
    hash_out((const uint8 *)&r, 4);
    return r;
}

static uint32 APICALL wCRC32(struct ZIFace *s, uint32 c, const uint8 *b, uint32 l)
{
    double t0 = eclock_now();
    uint32 r = oCRC32(s, c, b, l);
    t_crc += eclock_now() - t0;
    n_crc++;
    return r;
}

static uint32 APICALL wAdler32(struct ZIFace *s, uint32 c, const uint8 *b, uint32 l)
{
    double t0 = eclock_now();
    uint32 r = oAdler32(s, c, b, l);
    t_adler += eclock_now() - t0;
    n_adler++;
    return r;
}

static uint32 icons;

static void load_drawer(const char *dir)
{
    APTR ctx = IDOS->ObtainDirContextTags(EX_StringNameInput, dir, EX_DataFields, EXF_NAME | EXF_TYPE, TAG_DONE);
    if (!ctx) {
        printf("ZSHARE cannot read %s\n", dir);
        return;
    }
    struct ExamineData *d;
    char path[512];
    while ((d = IDOS->ExamineDir(ctx))) {
        size_t l = strlen(d->Name);
        if (l > 5 && !strcasecmp(d->Name + l - 5, ".info")) {
            snprintf(path, sizeof path, "%s/%.*s", dir, (int)(l - 5), d->Name);
            /* as Workbench: the icon with its images, ready to be drawn */
            struct DiskObject *o = IIcon->GetIconTags(path, ICONGETA_FailIfUnavailable, TRUE,
                                                      ICONGETA_GenerateImageMasks, TRUE, TAG_DONE);
            if (o) {
                icons++;
                IIcon->FreeDiskObject(o);
            }
        }
    }
    IDOS->ReleaseDirContext(ctx);
}

int main(int argc, char **argv)
{
    struct Library *ZBase = IExec->OpenLibrary("z.library", 53);
    struct ZIFace *IZ = ZBase ? (struct ZIFace *)IExec->GetInterface(ZBase, "main", 1, NULL) : NULL;
    if (!IZ) {
        printf("ZSHARE no z.library\n");
        return 10;
    }
    printf("ZSHARE z.library %d.%d, zlib %s\n", ZBase->lib_Version, ZBase->lib_Revision, IZ->ZlibVersion());
    int rounds = 3;
    for (int i = 1; i < argc; i++) {
        if (!strncasecmp(argv[i], "ROUNDS=", 7)) {
            rounds = atoi(argv[i] + 7);
        }
    }
    eclock_now();
    IExec->Forbid();
    oInflate = (InflateFn)IExec->SetMethod((struct Interface *)IZ, offsetof(struct ZIFace, Inflate), (APTR)wInflate);
    oUncompress = (UncompressFn)IExec->SetMethod((struct Interface *)IZ, offsetof(struct ZIFace, Uncompress),
                                                 (APTR)wUncompress);
    oUncompress2 = (Uncompress2Fn)IExec->SetMethod((struct Interface *)IZ, offsetof(struct ZIFace, Uncompress2),
                                                   (APTR)wUncompress2);
    oCRC32 = (SumFn)IExec->SetMethod((struct Interface *)IZ, offsetof(struct ZIFace, CRC32), (APTR)wCRC32);
    oAdler32 = (SumFn)IExec->SetMethod((struct Interface *)IZ, offsetof(struct ZIFace, Adler32), (APTR)wAdler32);
    IExec->Permit();
    /* round 1 also fills caches; the following ones are timed */
    double total = 0;
    for (int r = 0; r <= rounds; r++) {
        if (r == 1) {
            t_inflate = t_uncompress = t_crc = t_adler = 0;
            out_hash = 2166136261u;
            n_inflate = n_uncompress = n_crc = n_adler = 0;
            bytes_out = 0;
            icons = 0;
        }
        double t0 = eclock_now();
        for (int i = 1; i < argc; i++) {
            if (strncasecmp(argv[i], "ROUNDS=", 7)) {
                load_drawer(argv[i]);
            }
        }
        if (r >= 1) {
            total += eclock_now() - t0;
        }
    }
    IExec->Forbid();
    IExec->SetMethod((struct Interface *)IZ, offsetof(struct ZIFace, Inflate), (APTR)oInflate);
    IExec->SetMethod((struct Interface *)IZ, offsetof(struct ZIFace, Uncompress), (APTR)oUncompress);
    IExec->SetMethod((struct Interface *)IZ, offsetof(struct ZIFace, Uncompress2), (APTR)oUncompress2);
    IExec->SetMethod((struct Interface *)IZ, offsetof(struct ZIFace, CRC32), (APTR)oCRC32);
    IExec->SetMethod((struct Interface *)IZ, offsetof(struct ZIFace, Adler32), (APTR)oAdler32);
    IExec->Permit();
    double z = t_inflate + t_uncompress + t_crc + t_adler;
    printf("ZSHARE %lu icons in %d rounds: %.1f ms per round, %.2f ms per icon, output hash %08lx\n", icons, rounds,
           total * 1000 / rounds, icons ? total * 1000 / icons : 0, out_hash);
    printf("ZSHARE z.library %.1f%% of it: Inflate %lu calls %.1f ms, Uncompress %lu %.1f ms, CRC32 %lu %.1f ms, "
           "Adler32 %lu %.1f ms; %.1f KB inflated per round\n",
           total > 0 ? z / total * 100 : 0, n_inflate, t_inflate * 1000, n_uncompress, t_uncompress * 1000, n_crc,
           t_crc * 1000, n_adler, t_adler * 1000, bytes_out / 1024.0 / rounds);
    IExec->DropInterface((struct Interface *)IZ);
    IExec->CloseLibrary(ZBase);
    eclock_close();
    return 0;
}
