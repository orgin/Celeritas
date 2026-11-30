/*
 * dostrace: runs a command and counts the dos.library calls made while it
 * runs (directory contexts with their tags, DOS objects by type), split
 * into calls from programs and calls made inside dos.library itself.
 *
 *   dostrace "COMMAND"
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/utility.h>

enum { F_ADO, F_FDO, F_ODC, F_EXD, F_RDC, F_EXO, F_LOCK, F_UNLOCK, F_OPEN, F_CLOSE, F_MF, F_MN, F_N };
static const char *fname[F_N] = {"AllocDosObject", "FreeDosObject", "ObtainDirContext", "ExamineDir",
                                 "ReleaseDirContext", "ExamineObject", "Lock", "UnLock", "Open", "Close",
                                 "MatchFirst", "MatchNext"};
static uint32 cnt[F_N][2];          /* [function][0 program, 1 inside dos] */
static uint32 ado_type[16][2], fdo_type[16][2];
static uint32 odc_tags[64];          /* by tag mask (bits: tag - EX_Dummy) */
static uint32 odc_masks[64], odc_nmask, odc_null;
static uint32 rst_null, rst_same, rst_other, lk_dir, lk_file, lk_bad;
static struct Task *me;
static struct { struct Task *t; int depth; } tk[16];
static uint32 other_task_calls;

static int *depth_of(struct Task *t)
{
    for (int i = 0; i < 16; i++) {
        if (tk[i].t == t) return &tk[i].depth;
    }
    for (int i = 0; i < 16; i++) {
        if (!tk[i].t) { tk[i].t = t; return &tk[i].depth; }
    }
    return NULL;
}

static APTR (*o_ado)(struct DOSIFace *, uint32, const struct TagItem *);
static APTR (*o_adot)(struct DOSIFace *, uint32, ...);
static void (*o_fdo)(struct DOSIFace *, uint32, APTR);
static APTR (*o_odc)(struct DOSIFace *, const struct TagItem *);
static APTR (*o_odct)(struct DOSIFace *, ...);
static struct ExamineData *(*o_exd)(struct DOSIFace *, APTR);
static void (*o_rdc)(struct DOSIFace *, APTR);
static struct ExamineData *(*o_exo)(struct DOSIFace *, const struct TagItem *);
static struct ExamineData *(*o_exot)(struct DOSIFace *, ...);
static BPTR (*o_lock)(struct DOSIFace *, CONST_STRPTR, int32);
static int32 (*o_unlock)(struct DOSIFace *, BPTR);
static BPTR (*o_open)(struct DOSIFace *, CONST_STRPTR, int32);
static int32 (*o_close)(struct DOSIFace *, BPTR);
static int32 (*o_mf)(struct DOSIFace *, CONST_STRPTR, struct AnchorPath *);
static int32 (*o_mn)(struct DOSIFace *, struct AnchorPath *);

/* counts the call; TRUE when it is the outermost one (from a program) */
static int enter(int f)
{
    struct Task *t = IExec->FindTask(NULL);
    if (t == me) {
        return -1;
    }
    if (t->tc_Node.ln_Type != NT_PROCESS || !((struct Process *)t)->pr_CLI) {
        other_task_calls++; /* handlers and the like */
        return -1;
    }
    IExec->Forbid();
    int *d = depth_of(t);
    IExec->Permit();
    if (!d) return -1;
    int in = *d > 0;
    cnt[f][in]++;
    (*d)++;
    return in;
}
#define LEAVE do { IExec->Forbid(); (*depth_of(IExec->FindTask(NULL)))--; IExec->Permit(); } while (0)

static void odc_note(const struct TagItem *tags)
{
    uint32 m = 0;
    for (const struct TagItem *t = tags; t;) {
        if (t->ti_Tag == TAG_DONE) break;
        if (t->ti_Tag == TAG_MORE) { t = (const struct TagItem *)t->ti_Data; continue; }
        if (t->ti_Tag > EX_Dummy && t->ti_Tag < EX_Dummy + 32) m |= 1u << (t->ti_Tag - EX_Dummy);
        else m |= 1u << 31;
        t++;
    }
    for (uint32 i = 0; i < odc_nmask; i++) {
        if (odc_masks[i] == m) { odc_tags[i]++; return; }
    }
    if (odc_nmask < 64) { odc_masks[odc_nmask] = m; odc_tags[odc_nmask++] = 1; }
}

static APTR APICALL h_ado(struct DOSIFace *s, uint32 type, const struct TagItem *tags)
{
    int in = enter(F_ADO);
    if (in >= 0 && type < 16) ado_type[type][in]++;
    APTR r = o_ado(s, type, tags);
    if (in >= 0) LEAVE;
    return r;
}
static APTR APICALL VARARGS68K h_adot(struct DOSIFace *s, uint32 type, ...)
{
    va_list ap;
    va_startlinear(ap, type);
    APTR r = h_ado(s, type, (const struct TagItem *)__builtin_getlinearva(ap));
    va_end(ap);
    return r;
}
static void APICALL h_fdo(struct DOSIFace *s, uint32 type, APTR p)
{
    int in = enter(F_FDO);
    if (in >= 0 && type < 16) fdo_type[type][in]++;
    o_fdo(s, type, p);
    if (in >= 0) LEAVE;
}
static APTR APICALL h_odc(struct DOSIFace *s, const struct TagItem *tags)
{
    int in = enter(F_ODC);
    APTR rst = NULL;
    if (in >= 0) {
        odc_note(tags);
        rst = (APTR)IUtility->GetTagData(EX_ResetContext, 0, tags);
        BPTR l = (BPTR)IUtility->GetTagData(EX_LockInput, 0, tags);
        if (l) {
            struct TagItem et[] = {{EX_LockInput, (uint32)l}, {TAG_DONE, 0}};
            struct ExamineData *d = o_exo(s, et);
            if (!d) lk_bad++;
            else if (EXD_IS_DIRECTORY(d)) lk_dir++;
            else lk_file++;
            if (d) o_fdo(s, DOS_EXAMINEDATA, d);
        }
    }
    APTR r = o_odc(s, tags);
    if (in >= 0) {
        if (!r) odc_null++;
        if (!rst) rst_null++;
        else if (rst == r) rst_same++;
        else rst_other++;
    }
    if (in >= 0) LEAVE;
    return r;
}
static APTR APICALL VARARGS68K h_odct(struct DOSIFace *s, ...)
{
    va_list ap;
    va_startlinear(ap, s);
    APTR r = h_odc(s, (const struct TagItem *)__builtin_getlinearva(ap));
    va_end(ap);
    return r;
}
#define SIMPLE(name, F, R, call, ...) \
static R APICALL name(struct DOSIFace *s, __VA_ARGS__) { int in = enter(F); R r = call; if (in >= 0) LEAVE; return r; }
SIMPLE(h_exd, F_EXD, struct ExamineData *, o_exd(s, c), APTR c)
SIMPLE(h_exo, F_EXO, struct ExamineData *, o_exo(s, t), const struct TagItem *t)
SIMPLE(h_lock, F_LOCK, BPTR, o_lock(s, n, m), CONST_STRPTR n, int32 m)
SIMPLE(h_unlock, F_UNLOCK, int32, o_unlock(s, l), BPTR l)
SIMPLE(h_open, F_OPEN, BPTR, o_open(s, n, m), CONST_STRPTR n, int32 m)
SIMPLE(h_close, F_CLOSE, int32, o_close(s, f), BPTR f)
SIMPLE(h_mf, F_MF, int32, o_mf(s, n, a), CONST_STRPTR n, struct AnchorPath *a)
SIMPLE(h_mn, F_MN, int32, o_mn(s, a), struct AnchorPath *a)
static void APICALL h_rdc(struct DOSIFace *s, APTR c)
{
    int in = enter(F_RDC);
    o_rdc(s, c);
    if (in >= 0) LEAVE;
}
static struct ExamineData *APICALL VARARGS68K h_exot(struct DOSIFace *s, ...)
{
    va_list ap;
    va_startlinear(ap, s);
    struct ExamineData *r = h_exo(s, (const struct TagItem *)__builtin_getlinearva(ap));
    va_end(ap);
    return r;
}

/* every other function counted alike: up to six word arguments, a word result */
#define NGEN 36
static const char *gname[NGEN] = {"DateToStr","NameFromLock","DupLock","ParentDir","VFPrintf","FPuts","FWrite","Write","FFlush","IoErr","SetIoErr","Info","IsInteractive","CheckSignal","MatchPattern","MatchPatternNoCase","ParsePattern","ParsePatternNoCase","SameLock","SetCurrentDir","GetCurrentDir","AddPart","FilePart","PathPart","Fault","DupLockFromFH","Read","FGetC","FPutC","DevNameFromLock","CopyStringBSTRToC","MatchEnd","Output","Input","SelectOutput","ReadArgs"};
static uint32 gcnt[NGEN][2];
static APTR gorig[NGEN];
static int genter(int n)
{
    int in = enter(F_ADO);
    if (in >= 0) {
        cnt[F_ADO][in]--; /* enter() counted it as AllocDosObject */
        gcnt[n][in]++;
    }
    return in;
}
typedef uint32 (*gfn)(struct DOSIFace *, uint32, uint32, uint32, uint32, uint32, uint32);
#define GEN(n) static uint32 APICALL g##n(struct DOSIFace *s, uint32 a, uint32 b, uint32 c, uint32 d, uint32 e, uint32 f) \
{ int in = genter(n); uint32 r = ((gfn)gorig[n])(s, a, b, c, d, e, f); if (in >= 0) LEAVE; return r; }
GEN(0)
GEN(1)
GEN(2)
GEN(3)
GEN(4)
GEN(5)
GEN(6)
GEN(7)
GEN(8)
GEN(9)
GEN(10)
GEN(11)
GEN(12)
GEN(13)
GEN(14)
GEN(15)
GEN(16)
GEN(17)
GEN(18)
GEN(19)
GEN(20)
GEN(21)
GEN(22)
GEN(23)
GEN(24)
GEN(25)
GEN(26)
GEN(27)
GEN(28)
GEN(29)
GEN(30)
GEN(31)
GEN(32)
GEN(33)
GEN(34)
GEN(35)
static APTR gfun[NGEN] = {(APTR)g0,(APTR)g1,(APTR)g2,(APTR)g3,(APTR)g4,(APTR)g5,(APTR)g6,(APTR)g7,(APTR)g8,(APTR)g9,(APTR)g10,(APTR)g11,(APTR)g12,(APTR)g13,(APTR)g14,(APTR)g15,(APTR)g16,(APTR)g17,(APTR)g18,(APTR)g19,(APTR)g20,(APTR)g21,(APTR)g22,(APTR)g23,(APTR)g24,(APTR)g25,(APTR)g26,(APTR)g27,(APTR)g28,(APTR)g29,(APTR)g30,(APTR)g31,(APTR)g32,(APTR)g33,(APTR)g34,(APTR)g35};
static uint32 goff[NGEN] = {offsetof(struct DOSIFace, DateToStr),offsetof(struct DOSIFace, NameFromLock),offsetof(struct DOSIFace, DupLock),offsetof(struct DOSIFace, ParentDir),offsetof(struct DOSIFace, VFPrintf),offsetof(struct DOSIFace, FPuts),offsetof(struct DOSIFace, FWrite),offsetof(struct DOSIFace, Write),offsetof(struct DOSIFace, FFlush),offsetof(struct DOSIFace, IoErr),offsetof(struct DOSIFace, SetIoErr),offsetof(struct DOSIFace, Info),offsetof(struct DOSIFace, IsInteractive),offsetof(struct DOSIFace, CheckSignal),offsetof(struct DOSIFace, MatchPattern),offsetof(struct DOSIFace, MatchPatternNoCase),offsetof(struct DOSIFace, ParsePattern),offsetof(struct DOSIFace, ParsePatternNoCase),offsetof(struct DOSIFace, SameLock),offsetof(struct DOSIFace, SetCurrentDir),offsetof(struct DOSIFace, GetCurrentDir),offsetof(struct DOSIFace, AddPart),offsetof(struct DOSIFace, FilePart),offsetof(struct DOSIFace, PathPart),offsetof(struct DOSIFace, Fault),offsetof(struct DOSIFace, DupLockFromFH),offsetof(struct DOSIFace, Read),offsetof(struct DOSIFace, FGetC),offsetof(struct DOSIFace, FPutC),offsetof(struct DOSIFace, DevNameFromLock),offsetof(struct DOSIFace, CopyStringBSTRToC),offsetof(struct DOSIFace, MatchEnd),offsetof(struct DOSIFace, Output),offsetof(struct DOSIFace, Input),offsetof(struct DOSIFace, SelectOutput),offsetof(struct DOSIFace, ReadArgs)};

#define SET(o, field, h) o = IExec->SetMethod(i, offsetof(struct DOSIFace, field), (APTR)h)
#define PUT(field, o) IExec->SetMethod(i, offsetof(struct DOSIFace, field), (APTR)o)

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: dostrace \"COMMAND\"\n");
        return 20;
    }
    me = IExec->FindTask(NULL);
    BPTR nil = IDOS->Open("NIL:", MODE_NEWFILE), nilin = IDOS->Open("NIL:", MODE_OLDFILE);
    struct Interface *i = (struct Interface *)IDOS;
    IExec->Forbid();
    SET(o_ado, AllocDosObject, h_ado); SET(o_adot, AllocDosObjectTags, h_adot);
    SET(o_fdo, FreeDosObject, h_fdo);
    SET(o_odc, ObtainDirContext, h_odc); SET(o_odct, ObtainDirContextTags, h_odct);
    SET(o_exd, ExamineDir, h_exd); SET(o_rdc, ReleaseDirContext, h_rdc);
    SET(o_exo, ExamineObject, h_exo); SET(o_exot, ExamineObjectTags, h_exot);
    SET(o_lock, Lock, h_lock); SET(o_unlock, UnLock, h_unlock);
    SET(o_open, Open, h_open); SET(o_close, Close, h_close);
    SET(o_mf, MatchFirst, h_mf); SET(o_mn, MatchNext, h_mn);
    for (int g = 0; g < NGEN; g++) {
        gorig[g] = IExec->SetMethod(i, goff[g], gfun[g]);
    }
    IExec->Permit();
    int32 rc = IDOS->SystemTags(argv[1], SYS_Output, nil, SYS_Input, nilin, NP_Name, "dostrace child", TAG_END);
    if (rc == -1) {
        nilin = 0;
        IDOS->Close(nil);
        nil = 0;
    }
    IExec->Forbid();
    PUT(AllocDosObject, o_ado); PUT(AllocDosObjectTags, o_adot); PUT(FreeDosObject, o_fdo);
    PUT(ObtainDirContext, o_odc); PUT(ObtainDirContextTags, o_odct);
    PUT(ExamineDir, o_exd); PUT(ReleaseDirContext, o_rdc);
    PUT(ExamineObject, o_exo); PUT(ExamineObjectTags, o_exot);
    PUT(Lock, o_lock); PUT(UnLock, o_unlock); PUT(Open, o_open); PUT(Close, o_close);
    PUT(MatchFirst, o_mf); PUT(MatchNext, o_mn);
    for (int g = 0; g < NGEN; g++) {
        IExec->SetMethod(i, goff[g], gorig[g]);
    }
    IExec->Permit();
    if (rc == -1) {
        printf("SystemTags failed, IoErr %ld\n", (long)IDOS->IoErr());
    }
    printf("rc %ld\ncall: from programs / inside dos.library\n", (long)rc);
    for (int f = 0; f < F_N; f++) {
        printf("%-18s %7lu %7lu\n", fname[f], (unsigned long)cnt[f][0], (unsigned long)cnt[f][1]);
    }
    for (int g = 0; g < NGEN; g++) {
        if (gcnt[g][0] | gcnt[g][1]) {
            printf("%-18s %7lu %7lu\n", gname[g], (unsigned long)gcnt[g][0], (unsigned long)gcnt[g][1]);
        }
    }
    for (int t = 0; t < 16; t++) {
        if (ado_type[t][0] | ado_type[t][1] | fdo_type[t][0] | fdo_type[t][1]) {
            printf("object type %2d: alloc %lu / %lu  free %lu / %lu\n", t, (unsigned long)ado_type[t][0],
                   (unsigned long)ado_type[t][1], (unsigned long)fdo_type[t][0], (unsigned long)fdo_type[t][1]);
        }
    }
    for (uint32 k = 0; k < odc_nmask; k++) {
        printf("ObtainDirContext tags (bit = tag - EX_Dummy) %08lx: %lu\n", (unsigned long)odc_masks[k],
               (unsigned long)odc_tags[k]);
    }
    printf("calls from processes without a CLI (not counted): %lu\n", (unsigned long)other_task_calls);
    printf("ResetContext: none %lu, same result %lu, other result %lu; lock: dir %lu file %lu bad %lu\n",
           (unsigned long)rst_null, (unsigned long)rst_same, (unsigned long)rst_other, (unsigned long)lk_dir,
           (unsigned long)lk_file, (unsigned long)lk_bad);
    printf("ObtainDirContext that failed: %lu\n", (unsigned long)odc_null);
    return 0;
}
