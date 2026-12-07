/*
 * avbench exact: every AltiVec instruction of the G4 (7450 family) over
 * edge-case inputs, one hash per instruction.
 *
 * Inputs: a pool of vectors built from 32-bit specials (float zeros,
 * denormals, smallest normals, ones, the largest finite values,
 * infinities, quiet and signalling NaNs with payloads, the int32/uint32
 * conversion limits, integer saturation limits, shift counts) splatted to
 * all lanes and mixed across lanes, plus pseudo-random vectors.
 * Two-operand instructions run over all pairs, three-operand ones over a
 * fixed set of triples, immediate forms with several immediates.
 * Each run uses three VSCR settings: NJ=0, NJ=1, NJ=1 with SAT preset.
 * Every result is hashed with the VSCR read back afterwards (SAT) and, for
 * the record forms, CR6. Loads and stores run at all 16 alignments.
 * A context check runs two tasks doing vector work at once (each task's
 * first AltiVec instruction traps into the kernel, which enables the unit
 * for it) and compares with the results of running them one at a time.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <string.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include "avbench.h"

typedef uint32_t (*opfn)(vu32 *r, const vu32 *a, const vu32 *b, const vu32 *c);

#define OP3(id) \
static uint32_t op_##id(vu32 *r, const vu32 *a, const vu32 *b, const vu32 *c) \
{ vu32 t; (void)c; __asm__ volatile(#id " %0,%1,%2" : "=v"(t) : "v"(*a), "v"(*b)); *r = t; return 0; }
#define OP2(id) \
static uint32_t op_##id(vu32 *r, const vu32 *a, const vu32 *b, const vu32 *c) \
{ vu32 t; (void)a; (void)c; __asm__ volatile(#id " %0,%1" : "=v"(t) : "v"(*b)); *r = t; return 0; }
#define OP4(id) \
static uint32_t op_##id(vu32 *r, const vu32 *a, const vu32 *b, const vu32 *c) \
{ vu32 t; __asm__ volatile(#id " %0,%1,%2,%3" : "=v"(t) : "v"(*a), "v"(*b), "v"(*c)); *r = t; return 0; }
/* vmaddfp/vnmsubfp take vD,vA,vC,vB: the add operand last */
#define OPR(id, mn) \
static uint32_t op_##id(vu32 *r, const vu32 *a, const vu32 *b, const vu32 *c) \
{ vu32 t; uint32_t cr; (void)c; \
  __asm__ volatile(mn " %0,%2,%3\n\tmfcr %1" : "=v"(t), "=r"(cr) : "v"(*a), "v"(*b) : "cr6"); \
  *r = t; return (cr >> 4) & 15; }
#define OPI(id, mn, imm) \
static uint32_t op_##id##_##imm(vu32 *r, const vu32 *a, const vu32 *b, const vu32 *c) \
{ vu32 t; (void)a; (void)c; __asm__ volatile(mn " %0,%1,%2" : "=v"(t) : "v"(*b), "i"(imm)); *r = t; return 0; }
#define OPS(imm) \
static uint32_t op_vsldoi_##imm(vu32 *r, const vu32 *a, const vu32 *b, const vu32 *c) \
{ vu32 t; (void)c; __asm__ volatile("vsldoi %0,%1,%2,%3" : "=v"(t) : "v"(*a), "v"(*b), "i"(imm)); *r = t; return 0; }

/* integer arithmetic */
OP3(vaddubm) OP3(vadduhm) OP3(vadduwm) OP3(vaddcuw) OP3(vaddubs) OP3(vadduhs) OP3(vadduws)
OP3(vaddsbs) OP3(vaddshs) OP3(vaddsws)
OP3(vsububm) OP3(vsubuhm) OP3(vsubuwm) OP3(vsubcuw) OP3(vsububs) OP3(vsubuhs) OP3(vsubuws)
OP3(vsubsbs) OP3(vsubshs) OP3(vsubsws)
OP3(vmaxub) OP3(vmaxuh) OP3(vmaxuw) OP3(vmaxsb) OP3(vmaxsh) OP3(vmaxsw)
OP3(vminub) OP3(vminuh) OP3(vminuw) OP3(vminsb) OP3(vminsh) OP3(vminsw)
OP3(vavgub) OP3(vavguh) OP3(vavguw) OP3(vavgsb) OP3(vavgsh) OP3(vavgsw)
OP3(vmuleub) OP3(vmulesb) OP3(vmuleuh) OP3(vmulesh) OP3(vmuloub) OP3(vmulosb) OP3(vmulouh) OP3(vmulosh)
OP3(vsum4ubs) OP3(vsum4sbs) OP3(vsum4shs) OP3(vsum2sws) OP3(vsumsws)
/* logic, shifts, rotates */
OP3(vand) OP3(vandc) OP3(vor) OP3(vnor) OP3(vxor)
OP3(vrlb) OP3(vrlh) OP3(vrlw) OP3(vslb) OP3(vslh) OP3(vslw) OP3(vsrb) OP3(vsrh) OP3(vsrw)
OP3(vsrab) OP3(vsrah) OP3(vsraw) OP3(vsl) OP3(vsr) OP3(vslo) OP3(vsro)
/* merge, pack, unpack */
OP3(vmrghb) OP3(vmrghh) OP3(vmrghw) OP3(vmrglb) OP3(vmrglh) OP3(vmrglw)
OP3(vpkuhum) OP3(vpkuwum) OP3(vpkuhus) OP3(vpkuwus) OP3(vpkshus) OP3(vpkswus) OP3(vpkshss) OP3(vpkswss) OP3(vpkpx)
OP2(vupkhsb) OP2(vupkhsh) OP2(vupklsb) OP2(vupklsh) OP2(vupkhpx) OP2(vupklpx)
/* compares */
OP3(vcmpequb) OP3(vcmpequh) OP3(vcmpequw) OP3(vcmpgtub) OP3(vcmpgtuh) OP3(vcmpgtuw)
OP3(vcmpgtsb) OP3(vcmpgtsh) OP3(vcmpgtsw) OP3(vcmpeqfp) OP3(vcmpgefp) OP3(vcmpgtfp) OP3(vcmpbfp)
OPR(vcmpequb_, "vcmpequb.") OPR(vcmpequh_, "vcmpequh.") OPR(vcmpequw_, "vcmpequw.")
OPR(vcmpgtub_, "vcmpgtub.") OPR(vcmpgtuh_, "vcmpgtuh.") OPR(vcmpgtuw_, "vcmpgtuw.")
OPR(vcmpgtsb_, "vcmpgtsb.") OPR(vcmpgtsh_, "vcmpgtsh.") OPR(vcmpgtsw_, "vcmpgtsw.")
OPR(vcmpeqfp_, "vcmpeqfp.") OPR(vcmpgefp_, "vcmpgefp.") OPR(vcmpgtfp_, "vcmpgtfp.") OPR(vcmpbfp_, "vcmpbfp.")
/* float */
OP3(vaddfp) OP3(vsubfp) OP3(vmaxfp) OP3(vminfp)
OP2(vrefp) OP2(vrsqrtefp) OP2(vexptefp) OP2(vlogefp) OP2(vrfin) OP2(vrfiz) OP2(vrfip) OP2(vrfim)
/* four operands */
OP4(vmaddfp) OP4(vnmsubfp) OP4(vmhaddshs) OP4(vmhraddshs) OP4(vmladduhm)
OP4(vmsumubm) OP4(vmsummbm) OP4(vmsumuhm) OP4(vmsumuhs) OP4(vmsumshm) OP4(vmsumshs)
OP4(vsel) OP4(vperm)
/* immediates */
OPI(vcfux, "vcfux", 0) OPI(vcfux, "vcfux", 1) OPI(vcfux, "vcfux", 7) OPI(vcfux, "vcfux", 16) OPI(vcfux, "vcfux", 31)
OPI(vcfsx, "vcfsx", 0) OPI(vcfsx, "vcfsx", 1) OPI(vcfsx, "vcfsx", 7) OPI(vcfsx, "vcfsx", 16) OPI(vcfsx, "vcfsx", 31)
OPI(vctuxs, "vctuxs", 0) OPI(vctuxs, "vctuxs", 1) OPI(vctuxs, "vctuxs", 7) OPI(vctuxs, "vctuxs", 16) OPI(vctuxs, "vctuxs", 31)
OPI(vctsxs, "vctsxs", 0) OPI(vctsxs, "vctsxs", 1) OPI(vctsxs, "vctsxs", 7) OPI(vctsxs, "vctsxs", 16) OPI(vctsxs, "vctsxs", 31)
OPI(vspltb, "vspltb", 0) OPI(vspltb, "vspltb", 5) OPI(vspltb, "vspltb", 10) OPI(vspltb, "vspltb", 15)
OPI(vsplth, "vsplth", 0) OPI(vsplth, "vsplth", 3) OPI(vsplth, "vsplth", 7)
OPI(vspltw, "vspltw", 0) OPI(vspltw, "vspltw", 1) OPI(vspltw, "vspltw", 2) OPI(vspltw, "vspltw", 3)
OPS(0) OPS(1) OPS(2) OPS(3) OPS(4) OPS(5) OPS(6) OPS(7) OPS(8) OPS(9) OPS(10) OPS(11) OPS(12) OPS(13) OPS(14) OPS(15)

enum { K2, K1, K3 }; /* inputs: a and b, b only, a b and c */

struct op {
    const char *name;
    opfn fn;
    int kind;
};

#define E3(id) { #id, op_##id, K2 },
#define E2(id) { #id, op_##id, K1 },
#define E4(id) { #id, op_##id, K3 },
#define ER(id, mn) { mn, op_##id, K2 },
#define EI(id, imm) { #id "," #imm, op_##id##_##imm, K1 },
#define ES(imm) { "vsldoi," #imm, op_vsldoi_##imm, K2 },

static const struct op ops[] = {
    E3(vaddubm) E3(vadduhm) E3(vadduwm) E3(vaddcuw) E3(vaddubs) E3(vadduhs) E3(vadduws)
    E3(vaddsbs) E3(vaddshs) E3(vaddsws)
    E3(vsububm) E3(vsubuhm) E3(vsubuwm) E3(vsubcuw) E3(vsububs) E3(vsubuhs) E3(vsubuws)
    E3(vsubsbs) E3(vsubshs) E3(vsubsws)
    E3(vmaxub) E3(vmaxuh) E3(vmaxuw) E3(vmaxsb) E3(vmaxsh) E3(vmaxsw)
    E3(vminub) E3(vminuh) E3(vminuw) E3(vminsb) E3(vminsh) E3(vminsw)
    E3(vavgub) E3(vavguh) E3(vavguw) E3(vavgsb) E3(vavgsh) E3(vavgsw)
    E3(vmuleub) E3(vmulesb) E3(vmuleuh) E3(vmulesh) E3(vmuloub) E3(vmulosb) E3(vmulouh) E3(vmulosh)
    E3(vsum4ubs) E3(vsum4sbs) E3(vsum4shs) E3(vsum2sws) E3(vsumsws)
    E3(vand) E3(vandc) E3(vor) E3(vnor) E3(vxor)
    E3(vrlb) E3(vrlh) E3(vrlw) E3(vslb) E3(vslh) E3(vslw) E3(vsrb) E3(vsrh) E3(vsrw)
    E3(vsrab) E3(vsrah) E3(vsraw) E3(vsl) E3(vsr) E3(vslo) E3(vsro)
    E3(vmrghb) E3(vmrghh) E3(vmrghw) E3(vmrglb) E3(vmrglh) E3(vmrglw)
    E3(vpkuhum) E3(vpkuwum) E3(vpkuhus) E3(vpkuwus) E3(vpkshus) E3(vpkswus) E3(vpkshss) E3(vpkswss) E3(vpkpx)
    E2(vupkhsb) E2(vupkhsh) E2(vupklsb) E2(vupklsh) E2(vupkhpx) E2(vupklpx)
    E3(vcmpequb) E3(vcmpequh) E3(vcmpequw) E3(vcmpgtub) E3(vcmpgtuh) E3(vcmpgtuw)
    E3(vcmpgtsb) E3(vcmpgtsh) E3(vcmpgtsw) E3(vcmpeqfp) E3(vcmpgefp) E3(vcmpgtfp) E3(vcmpbfp)
    ER(vcmpequb_, "vcmpequb.") ER(vcmpequh_, "vcmpequh.") ER(vcmpequw_, "vcmpequw.")
    ER(vcmpgtub_, "vcmpgtub.") ER(vcmpgtuh_, "vcmpgtuh.") ER(vcmpgtuw_, "vcmpgtuw.")
    ER(vcmpgtsb_, "vcmpgtsb.") ER(vcmpgtsh_, "vcmpgtsh.") ER(vcmpgtsw_, "vcmpgtsw.")
    ER(vcmpeqfp_, "vcmpeqfp.") ER(vcmpgefp_, "vcmpgefp.") ER(vcmpgtfp_, "vcmpgtfp.") ER(vcmpbfp_, "vcmpbfp.")
    E3(vaddfp) E3(vsubfp) E3(vmaxfp) E3(vminfp)
    E2(vrefp) E2(vrsqrtefp) E2(vexptefp) E2(vlogefp) E2(vrfin) E2(vrfiz) E2(vrfip) E2(vrfim)
    E4(vmaddfp) E4(vnmsubfp) E4(vmhaddshs) E4(vmhraddshs) E4(vmladduhm)
    E4(vmsumubm) E4(vmsummbm) E4(vmsumuhm) E4(vmsumuhs) E4(vmsumshm) E4(vmsumshs)
    E4(vsel) E4(vperm)
    EI(vcfux, 0) EI(vcfux, 1) EI(vcfux, 7) EI(vcfux, 16) EI(vcfux, 31)
    EI(vcfsx, 0) EI(vcfsx, 1) EI(vcfsx, 7) EI(vcfsx, 16) EI(vcfsx, 31)
    EI(vctuxs, 0) EI(vctuxs, 1) EI(vctuxs, 7) EI(vctuxs, 16) EI(vctuxs, 31)
    EI(vctsxs, 0) EI(vctsxs, 1) EI(vctsxs, 7) EI(vctsxs, 16) EI(vctsxs, 31)
    EI(vspltb, 0) EI(vspltb, 5) EI(vspltb, 10) EI(vspltb, 15)
    EI(vsplth, 0) EI(vsplth, 3) EI(vsplth, 7)
    EI(vspltw, 0) EI(vspltw, 1) EI(vspltw, 2) EI(vspltw, 3)
    ES(0) ES(1) ES(2) ES(3) ES(4) ES(5) ES(6) ES(7) ES(8) ES(9) ES(10) ES(11) ES(12) ES(13) ES(14) ES(15)
};
#define NOPS (sizeof(ops) / sizeof(ops[0]))

static const uint32_t specials[] = {
    /* float: zeros, denormals, normals near the limits */
    0x00000000, 0x80000000, 0x00000001, 0x80000001, 0x007fffff, 0x807fffff, 0x00400000, 0x80400001,
    0x00800000, 0x80800000, 0x00800001, 0x00ffffff, 0x01000000, 0x0c000000, 0x1f800000, 0x5f800000,
    0x3f800000, 0xbf800000, 0x3fc00000, 0x3f000000, 0xbf000000, 0x3f7fffff, 0x3f800001, 0x3eaaaaab,
    0x40490fdb, 0xc0490fdb, 0x7f7fffff, 0xff7fffff, 0x7effffff, 0x7f000000,
    /* infinities and NaNs (quiet, signalling, payloads, signs) */
    0x7f800000, 0xff800000, 0x7fc00000, 0xffc00000, 0x7fa00000, 0xffa00001, 0x7fc12345, 0x7f800001,
    0xffbfffff,
    /* conversion limits and integers as floats */
    0x4f000000, 0xcf000000, 0x4f800000, 0x4effffff, 0xcf000001, 0x4f7fffff, 0x4b000000, 0x4b7fffff,
    0x42fe0000, 0xc3000000, 0x477fff00, 0x3effffff, 0xbf400000, 0x40400000, 0x41200000, 0xc2c80000,
    0x43000000, 0x42c80000,
    /* integer saturation limits, masks, shift counts */
    0x7fffffff, 0xffffffff, 0x7f7f7f7f, 0x80808080, 0x00ff00ff, 0xff00ff00, 0x7fff8000, 0x80007fff,
    0x01020304, 0xfffefdfc, 0x0000ffff, 0xffff0000, 0x00007fff, 0x00008000, 0xffff8000, 0x7f807f80,
    0x12345678, 0xdeadbeef, 0x0000001f, 0x00000020, 0x0000003f, 0x07070707, 0x0f0f0f0f, 0x10101010,
    0x1f1f1f1f, 0x00000010, 0x00000078, 0x81818181, 0x01010101, 0xfefefefe,
};
#define NSPEC (sizeof(specials) / sizeof(specials[0]))
#define NMIX 48
#define NRAND 12
#define NPOOL (NSPEC + NMIX + NRAND)

static vu32 *pool;

static void make_pool(void)
{
    uint32_t *p;
    int n = 0;
    pool = av_alloc(NPOOL * 16);
    p = (uint32_t *)pool;
    for (unsigned i = 0; i < NSPEC; i++, n++) {
        p[n * 4] = p[n * 4 + 1] = p[n * 4 + 2] = p[n * 4 + 3] = specials[i];
    }
    for (int k = 0; k < NMIX; k++, n++) {
        for (int l = 0; l < 4; l++) {
            p[n * 4 + l] = specials[(k * 7 + l * 13 + (k >> 3) * l) % NSPEC];
        }
    }
    av_srand(0xa17ec0de);
    for (int k = 0; k < NRAND; k++, n++) {
        for (int l = 0; l < 4; l++) {
            p[n * 4 + l] = av_rand();
        }
    }
}

static const uint32_t modes[3] = { 0, VSCR_NJ, VSCR_NJ | VSCR_SAT };

static inline uint64_t hash_res(uint64_t h, const vu32 *r, uint32_t vscr, uint32_t cr)
{
    const uint32_t *w = (const uint32_t *)r;
    h = fnv_word(h, w[0]);
    h = fnv_word(h, w[1]);
    h = fnv_word(h, w[2]);
    h = fnv_word(h, w[3]);
    return fnv_word(h, vscr ^ (cr << 28));
}

static uint64_t run_op(const struct op *o)
{
    uint64_t h = FNV_INIT;
    vu32 r;
    for (int m = 0; m < 3; m++) {
        uint32_t mode = modes[m];
        if (o->kind == K1) {
            for (unsigned i = 0; i < NPOOL; i++) {
                vscr_set(mode);
                uint32_t cr = o->fn(&r, &pool[0], &pool[i], &pool[0]);
                h = hash_res(h, &r, vscr_get(), cr);
            }
        } else {
            for (unsigned i = 0; i < NPOOL; i++) {
                for (unsigned j = 0; j < NPOOL; j++) {
                    unsigned k = (i * 31 + j * 17 + 3) % NPOOL;
                    vscr_set(mode);
                    uint32_t cr = o->fn(&r, &pool[i], &pool[j], &pool[k]);
                    h = hash_res(h, &r, vscr_get(), cr);
                }
            }
            if (o->kind == K3) {
                /* all c for a smaller set of (a, b) */
                for (unsigned i = 0; i < NPOOL; i += 5) {
                    for (unsigned j = 1; j < NPOOL; j += 7) {
                        for (unsigned k = 0; k < NPOOL; k++) {
                            vscr_set(mode);
                            uint32_t cr = o->fn(&r, &pool[i], &pool[j], &pool[k]);
                            h = hash_res(h, &r, vscr_get(), cr);
                        }
                    }
                }
            }
        }
    }
    vscr_set(VSCR_NJ);
    return h;
}

/* vspltis[bhw]: all 32 immediates */
#define SPLTI(mn, v) __asm__ volatile(mn " %0,%1" : "=v"(r) : "i"(v)); h = hash_res(h, &r, 0, 0);
#define SPLTI_ALL(mn) \
    SPLTI(mn, -16) SPLTI(mn, -15) SPLTI(mn, -14) SPLTI(mn, -13) SPLTI(mn, -12) SPLTI(mn, -11) \
    SPLTI(mn, -10) SPLTI(mn, -9) SPLTI(mn, -8) SPLTI(mn, -7) SPLTI(mn, -6) SPLTI(mn, -5) \
    SPLTI(mn, -4) SPLTI(mn, -3) SPLTI(mn, -2) SPLTI(mn, -1) SPLTI(mn, 0) SPLTI(mn, 1) \
    SPLTI(mn, 2) SPLTI(mn, 3) SPLTI(mn, 4) SPLTI(mn, 5) SPLTI(mn, 6) SPLTI(mn, 7) \
    SPLTI(mn, 8) SPLTI(mn, 9) SPLTI(mn, 10) SPLTI(mn, 11) SPLTI(mn, 12) SPLTI(mn, 13) \
    SPLTI(mn, 14) SPLTI(mn, 15)
static uint64_t run_spltis(void)
{
    uint64_t h = FNV_INIT;
    vu32 r;
    SPLTI_ALL("vspltisb")
    SPLTI_ALL("vspltish")
    SPLTI_ALL("vspltisw")
    return h;
}

/* loads and stores at every alignment, both address registers */
static uint8_t *mem;
#define LD(mn) \
static void ld_##mn(vu32 *r, uint8_t *base, uint32_t idx) \
{ vu32 t = *r; __asm__ volatile(#mn " %0,%1,%2" : "+v"(t) : "b"(base), "r"(idx) : "memory"); *r = t; }
#define ST(mn) \
static void st_##mn(const vu32 *v, uint8_t *base, uint32_t idx) \
{ __asm__ volatile(#mn " %0,%1,%2" : : "v"(*v), "b"(base), "r"(idx) : "memory"); }
LD(lvx) LD(lvxl) LD(lvebx) LD(lvehx) LD(lvewx) LD(lvsl) LD(lvsr)
ST(stvx) ST(stvxl) ST(stvebx) ST(stvehx) ST(stvewx)

static uint64_t run_loads(void (*fn)(vu32 *, uint8_t *, uint32_t))
{
    uint64_t h = FNV_INIT;
    for (int i = 0; i < 64; i++) {
        mem[i] = i * 37 + 11;
    }
    for (unsigned p = 0; p < NPOOL; p += 3) {
        for (uint32_t off = 0; off < 32; off++) {
            vu32 r = pool[p];
            fn(&r, mem + 16, off);
            h = hash_res(h, &r, 0, 0);
            r = pool[p];
            fn(&r, mem + 16 + off, 0);
            h = hash_res(h, &r, 0, 0);
        }
    }
    return h;
}

static uint64_t run_stores(void (*fn)(const vu32 *, uint8_t *, uint32_t))
{
    uint64_t h = FNV_INIT;
    for (unsigned p = 0; p < NPOOL; p += 3) {
        for (uint32_t off = 0; off < 32; off++) {
            memset(mem, 0xa5, 64);
            fn(&pool[p], mem + 16, off);
            h = fnv_buf(h, mem, 64);
            memset(mem, 0x5a, 64);
            fn(&pool[p], mem + 16 + off, 0);
            h = fnv_buf(h, mem, 64);
        }
    }
    return h;
}

/* VSCR: every bit pattern of the defined bits read back, plus noise bits */
static uint64_t run_vscr(void)
{
    uint64_t h = FNV_INIT;
    static const uint32_t v[] = { 0, 1, 0x10000, 0x10001, 0xffffffff, 0xfffefffe, 0x00020002, 0x80000000 };
    for (unsigned i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        vscr_set(v[i]);
        vu32 t;
        __asm__ volatile("mfvscr %0" : "=v"(t));
        h = hash_res(h, &t, 0, 0);
    }
    vscr_set(VSCR_NJ);
    return h;
}

/* data stream touch instructions: no visible effect, must not fault */
static uint64_t run_dst(void)
{
    uint32_t ctl = (2 << 24) | (4 << 16) | 64; /* size 2 blocks, count 4, stride 64 */
    __asm__ volatile("dst %0,%1,0" : : "b"(mem), "r"(ctl));
    __asm__ volatile("dstt %0,%1,1" : : "b"(mem), "r"(ctl));
    __asm__ volatile("dstst %0,%1,2" : : "b"(mem), "r"(ctl));
    __asm__ volatile("dststt %0,%1,3" : : "b"(mem), "r"(ctl));
    __asm__ volatile("dss 0\n\tdss 1\n\tdssall" ::: "memory");
    return FNV_INIT ^ 1;
}

/* two tasks with vector state at once */
static vu32 ctx_work(uint32_t seed)
{
    vu32 x = (vu32){seed, seed ^ 0x9e3779b9, seed * 3, ~seed};
    vu16 m = (vu16){12345, 777, 31337, 4242, 65521, 3, 10007, 2};
    vu16 c = (vu16){1, 3, 5, 7, 11, 13, 17, 19};
    vu32 rot = vec_splat_u32(7);
    vf f = vec_ctf(x, 31);
    vf g = (vf){1.0001f, 0.9999f, 1.5f, 0.75f};
    for (int i = 0; i < 40; i++) {
        for (int j = 0; j < 20000; j++) {
            x = (vu32)vec_mladd((vu16)x, m, c);
            x = vec_rl(x, rot);
            f = vec_madd(f, g, vec_ctf(vec_and(x, vec_splat_u32(15)), 4));
            f = vec_min(f, vec_ctf(vec_splat_u32(8), 0));
        }
        if ((i & 3) == 3) {
            IDOS->Delay(1); /* let the other task run with its own vector state */
        }
    }
    return vec_xor(x, (vu32)f);
}

static volatile vu32 ctx_child_res;
static struct Task *ctx_parent;

static void ctx_child(void)
{
    vu32 r = ctx_work(0x51ed2701);
    ctx_child_res = r;
    IExec->Forbid();
    IExec->Signal(ctx_parent, SIGBREAKF_CTRL_F);
}

static int run_ctx(uint64_t *hash)
{
    vu32 a = ctx_work(0x0badf00d), b = ctx_work(0x51ed2701);
    ctx_parent = IExec->FindTask(NULL);
    IExec->SetSignal(0, SIGBREAKF_CTRL_F);
    struct Process *p = IDOS->CreateNewProcTags(NP_Entry, ctx_child, NP_Name, "avbench ctx",
                                                NP_Priority, ctx_parent->tc_Node.ln_Pri, NP_Child, FALSE,
                                                NP_Output, 0, NP_CloseOutput, FALSE, TAG_DONE);
    if (!p) {
        return -1;
    }
    vu32 a2 = ctx_work(0x0badf00d);
    IExec->Wait(SIGBREAKF_CTRL_F);
    vu32 b2 = ctx_child_res;
    *hash = hash_res(hash_res(FNV_INIT, &a, 0, 0), &b, 0, 0);
    return vec_all_eq(a, a2) && vec_all_eq(b, b2);
}

int run_exact(const char *only, int verbose)
{
    uint64_t total = FNV_INIT, h;
    int n = 0, fails = 0;
    make_pool();
    mem = av_alloc(64);
    printf("exact: %u pool vectors, VSCR modes NJ=0, NJ=1, NJ=1+SAT\n", (unsigned)NPOOL);
#define REPORT(name, val) do { h = (val); total = fnv_word(fnv_word(total, h >> 32), h); n++; \
        printf("%-12s %08lx%08lx\n", name, (unsigned long)(h >> 32), (unsigned long)h); } while (0)
    for (unsigned i = 0; i < NOPS; i++) {
        if (only && strcmp(only, ops[i].name)) {
            continue;
        }
        REPORT(ops[i].name, run_op(&ops[i]));
    }
    if (!only) {
        REPORT("vspltis", run_spltis());
        REPORT("lvx", run_loads(ld_lvx));
        REPORT("lvxl", run_loads(ld_lvxl));
        REPORT("lvebx", run_loads(ld_lvebx));
        REPORT("lvehx", run_loads(ld_lvehx));
        REPORT("lvewx", run_loads(ld_lvewx));
        REPORT("lvsl", run_loads(ld_lvsl));
        REPORT("lvsr", run_loads(ld_lvsr));
        REPORT("stvx", run_stores(st_stvx));
        REPORT("stvxl", run_stores(st_stvxl));
        REPORT("stvebx", run_stores(st_stvebx));
        REPORT("stvehx", run_stores(st_stvehx));
        REPORT("stvewx", run_stores(st_stvewx));
        REPORT("vscr", run_vscr());
        REPORT("dst", run_dst());
        uint64_t ch = 0;
        int ok = run_ctx(&ch);
        REPORT("ctx", ch);
        if (ok != 1) {
            printf("ctx: FAIL (%s)\n", ok < 0 ? "no process" : "results differ when two tasks run at once");
            fails++;
        }
    }
    (void)verbose;
    printf("EXACT total %08lx%08lx (%d hashes)\n", (unsigned long)(total >> 32), (unsigned long)total, n);
    return fails ? 10 : 0;
}
