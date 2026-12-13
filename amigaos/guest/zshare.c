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

/* the interface is shared: other tasks' calls go straight through, only
   zshare's own are timed and counted */
static struct Task *me;
static volatile uint32 inside; /* calls of any task inside a wrapper */

static int32 APICALL wInflate(struct ZIFace *s, z_stream *z, int32 f)
{
    if (IExec->FindTask(NULL) != me) {
        inside++;
        int32 r = oInflate(s, z, f);
        inside--;
        return r;
    }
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
    if (IExec->FindTask(NULL) != me) {
        inside++;
        int32 r = oUncompress(s, d, dl, src, sl);
        inside--;
        return r;
    }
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
    if (IExec->FindTask(NULL) != me) {
        inside++;
        int32 r = oUncompress2(s, d, dl, src, sl);
        inside--;
        return r;
    }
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
    if (IExec->FindTask(NULL) != me) {
        inside++;
        uint32 r = oCRC32(s, c, b, l);
        inside--;
        return r;
    }
    double t0 = eclock_now();
    uint32 r = oCRC32(s, c, b, l);
    t_crc += eclock_now() - t0;
    n_crc++;
    return r;
}

static uint32 APICALL wAdler32(struct ZIFace *s, uint32 c, const uint8 *b, uint32 l)
{
    if (IExec->FindTask(NULL) != me) {
        inside++;
        uint32 r = oAdler32(s, c, b, l);
        inside--;
        return r;
    }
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

/* SetMethod back to the original, if the method is still ours; 1 if not */
static int restore(struct ZIFace *IZ, uint32 off, APTR ours, APTR orig)
{
    APTR now = IExec->SetMethod((struct Interface *)IZ, off, orig);
    if (now != ours) {
        IExec->SetMethod((struct Interface *)IZ, off, now); /* someone else's: left */
        return 1;
    }
    return 0;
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
    if (rounds < 1) {
        rounds = 1;
    }
    me = IExec->FindTask(NULL);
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
        if (IExec->SetSignal(0, SIGBREAKF_CTRL_C) & SIGBREAKF_CTRL_C) {
            printf("ZSHARE ***Break\n");
            rounds = r > 1 ? r - 1 : 0;
            break;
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
    /* the originals back, unless another program patched over ours since:
       its patch is left as it is, and as it may still call our wrapper
       (gone when zshare ends), zshare says to reboot */
    int lost = 0;
    IExec->Forbid();
    lost += restore(IZ, offsetof(struct ZIFace, Inflate), (APTR)wInflate, (APTR)oInflate);
    lost += restore(IZ, offsetof(struct ZIFace, Uncompress), (APTR)wUncompress, (APTR)oUncompress);
    lost += restore(IZ, offsetof(struct ZIFace, Uncompress2), (APTR)wUncompress2, (APTR)oUncompress2);
    lost += restore(IZ, offsetof(struct ZIFace, CRC32), (APTR)wCRC32, (APTR)oCRC32);
    lost += restore(IZ, offsetof(struct ZIFace, Adler32), (APTR)wAdler32, (APTR)oAdler32);
    IExec->Permit();
    /* another task may still be inside a wrapper: its code must stay */
    for (int i = 0; inside && i < 250; i++) {
        IDOS->Delay(1);
    }
    if (lost) {
        printf("ZSHARE %d z.library functions were patched again while zshare ran: reboot before the next run\n",
               lost);
    }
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
