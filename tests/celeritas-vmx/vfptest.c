/*
 * vfptest: host test for Celeritas's AltiVec vector float on the host FPU
 * (target/ppc/vmx_hostfp.c.inc).
 *
 * Every helper with a host path runs on the same random and edge-case
 * operands twice, with the host path on (CELERITAS_VFLOAT on) and off (the
 * standard softfloat helper); the result vector, VSCR[SAT] and CR6 must be
 * equal. Operands mix the specials (zeros, denormals, the smallest and
 * largest normals, infinities, NaNs, conversion limits), random bit
 * patterns, values near the bottom and top of the exponent range and
 * operand pairs that cancel (tiny sums, tiny fused results). VSCR[NJ] is
 * random per vector. A summary shows how often the host path was taken.
 *
 * It links the objects of a QEMU build, so it tests the code as compiled:
 *   sh tests/celeritas-vmx/build.sh BUILD_DIR && ./vfptest [millions] [seed]
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "internal.h"

/* util/qemu-print.c (QEMU 11.2) casts the current monitor; there is none here */
Object *object_dynamic_cast(Object *obj, const char *typename)
{
    return NULL;
}
#include "fpu/softfloat.h"

extern int celeritas_vfp_mode;

/* not called (mtvscr/mfvscr are in int_helper.c, their bodies in cpu.c) */
void ppc_store_vscr(CPUPPCState *env, uint32_t vscr)
{
    abort();
}
uint32_t ppc_get_vscr(CPUPPCState *env)
{
    abort();
}
extern uint64_t celeritas_vfp_stat_fast[], celeritas_vfp_stat_slow[];

static uint64_t rs;
static uint64_t rnd(void)
{
    rs ^= rs >> 12;
    rs ^= rs << 25;
    rs ^= rs >> 27;
    return rs * 0x2545F4914F6CDD1DULL;
}
static uint32_t rr(uint32_t n) { return rnd() % n; }

static const uint32_t specials[] = {
    0x00000000, 0x80000000, 0x00000001, 0x80000001, 0x007fffff, 0x807fffff,
    0x00400000, 0x00800000, 0x80800000, 0x00800001, 0x00ffffff, 0x01000000,
    0x3f800000, 0xbf800000, 0x3f000000, 0x3fc00000, 0x7f7fffff, 0xff7fffff,
    0x7f000000, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00000, 0x7fa00000,
    0xffa00001, 0x7f800001, 0x4f000000, 0xcf000000, 0x4f800000, 0x4effffff,
    0xcf000001, 0x4f7fffff, 0x5f000000, 0xdf000000, 0x4b000000, 0x3effffff,
    0x3f7fffff, 0x3f800001, 0x1f800000, 0x5f800000, 0x00000003, 0x80000002,
};
#define NSPEC (sizeof(specials) / sizeof(specials[0]))

static uint32_t gen(void)
{
    uint32_t s = (uint32_t)rr(2) << 31;
    switch (rr(10)) {
    case 0: case 1: case 2:
        return specials[rr(NSPEC)];
    case 3: case 4:
        return rnd();
    case 5: /* bottom of the range: denormals and the lowest normals */
        return s | (rr(4) << 23) | (rnd() & 0x7fffff);
    case 6: /* top of the range */
        return s | ((252 + rr(3)) << 23) | (rnd() & 0x7fffff);
    case 7: /* small integers and halves (conversions, rounding) */
        {
            float f = (float)((int)rr(200001) - 100000) / (rr(2) ? 1.0f : 2.0f);
            uint32_t x;
            memcpy(&x, &f, 4);
            return x;
        }
    default: /* moderate normals */
        return s | ((90 + rr(75)) << 23) | (rnd() & 0x7fffff);
    }
}

static float ff(uint32_t x) { float f; memcpy(&f, &x, 4); return f; }
static uint32_t uu(float f) { uint32_t x; memcpy(&x, &f, 4); return x; }

/* b near -a: tiny or zero sums */
static uint32_t cancel(uint32_t a)
{
    switch (rr(3)) {
    case 0:
        return a ^ 0x80000000;
    case 1:
        return (a ^ 0x80000000) + (int)rr(5) - 2;
    default:
        return uu(-ff(a) * (1.0f + ((int)rr(9) - 4) * 1e-7f));
    }
}

static void gen_vec(ppc_avr_t *v)
{
    for (int i = 0; i < 4; i++) {
        v->u32[i] = gen();
    }
}

static CPUPPCState env0;

static void set_nj(CPUPPCState *env, bool nj)
{
    set_flush_to_zero(nj, &env->vec_status);
    set_flush_inputs_to_zero(nj, &env->vec_status);
}

typedef struct {
    ppc_avr_t r;
    uint64_t sat;
    uint32_t cr6;
} Out;

enum { T2, T3, T1, TU, TC2 };
typedef struct {
    const char *name;
    int kind;
    void (*f2)(CPUPPCState *, ppc_avr_t *, ppc_avr_t *, ppc_avr_t *);
    void (*f3)(CPUPPCState *, ppc_avr_t *, ppc_avr_t *, ppc_avr_t *, ppc_avr_t *);
    void (*f1)(CPUPPCState *, ppc_avr_t *, ppc_avr_t *);
    void (*fu)(CPUPPCState *, ppc_avr_t *, ppc_avr_t *, uint32_t);
} Op;

static const Op ops[] = {
    { "vaddfp", T2, HELPER(vaddfp) },
    { "vsubfp", T2, HELPER(vsubfp) },
    { "vminfp", T2, HELPER(vminfp) },
    { "vmaxfp", T2, HELPER(vmaxfp) },
    { "vmaddfp", T3, NULL, HELPER(vmaddfp) },
    { "vnmsubfp", T3, NULL, HELPER(vnmsubfp) },
    { "vrefp", T1, NULL, NULL, HELPER(vrefp) },
    { "vrsqrtefp", T1, NULL, NULL, HELPER(vrsqrtefp) },
    { "vrfin", T1, NULL, NULL, HELPER(vrfin) },
    { "vrfiz", T1, NULL, NULL, HELPER(vrfiz) },
    { "vrfip", T1, NULL, NULL, HELPER(vrfip) },
    { "vrfim", T1, NULL, NULL, HELPER(vrfim) },
    { "vctsxs", TU, NULL, NULL, NULL, HELPER(vctsxs) },
    { "vctuxs", TU, NULL, NULL, NULL, HELPER(vctuxs) },
    { "vcfsx", TU, NULL, NULL, NULL, HELPER(vcfsx) },
    { "vcfux", TU, NULL, NULL, NULL, HELPER(vcfux) },
    { "vcmpeqfp", T2, HELPER(vcmpeqfp) },
    { "vcmpgefp", T2, HELPER(vcmpgefp) },
    { "vcmpgtfp", T2, HELPER(vcmpgtfp) },
    { "vcmpbfp", T2, HELPER(vcmpbfp) },
    { "vcmpeqfp.", T2, HELPER(vcmpeqfp_dot) },
    { "vcmpgefp.", T2, HELPER(vcmpgefp_dot) },
    { "vcmpgtfp.", T2, HELPER(vcmpgtfp_dot) },
    { "vcmpbfp.", T2, HELPER(vcmpbfp_dot) },
};
#define NOPS (sizeof(ops) / sizeof(ops[0]))

static void run(const Op *o, int mode, bool nj, uint64_t sat0, const ppc_avr_t *a,
                const ppc_avr_t *b, const ppc_avr_t *c, uint32_t uim, Out *out)
{
    CPUPPCState *env = &env0;
    ppc_avr_t ra = *a, rb = *b, rc = *c, r;

    celeritas_vfp_mode = mode;
    set_nj(env, nj);
    env->vscr_sat.u64[0] = sat0;
    env->vscr_sat.u64[1] = 0;
    env->crf[6] = 5;
    memset(&r, 0x55, sizeof(r));
    switch (o->kind) {
    case T2:
        o->f2(env, &r, &ra, &rb);
        break;
    case T3:
        o->f3(env, &r, &ra, &rb, &rc);
        break;
    case T1:
        o->f1(env, &r, &rb);
        break;
    default:
        o->fu(env, &r, &rb, uim);
        break;
    }
    out->r = r;
    out->sat = env->vscr_sat.u64[0] | env->vscr_sat.u64[1];
    out->cr6 = env->crf[6];
}

int main(int argc, char **argv)
{
    uint64_t millions = argc > 1 ? strtoull(argv[1], NULL, 0) : 10;
    rs = argc > 2 ? strtoull(argv[2], NULL, 0) : 0x9e3779b97f4a7c15ULL;
    uint64_t n = millions * 1000000, diffs = 0;
    uint64_t fast[NOPS] = { 0 }, total[NOPS] = { 0 };
    CPUPPCState *env = &env0;

    set_float_rounding_mode(float_round_nearest_even, &env->vec_status);
    set_float_2nan_prop_rule(float_2nan_prop_ab, &env->vec_status);
    set_float_3nan_prop_rule(float_3nan_prop_acb, &env->vec_status);
    set_float_infzeronan_rule(float_infzeronan_dnan_never, &env->vec_status);
    set_float_default_nan_pattern(0b01000000, &env->vec_status);
    celeritas_vfp_mode = -1;
    celeritas_vfloat_mode(); /* host features */

    for (uint64_t k = 0; k < n; k++) {
        const Op *o = &ops[k % NOPS];
        ppc_avr_t a, b, c;
        bool nj = rr(2);
        uint64_t sat0 = rr(4) == 0;
        uint32_t uim = rr(4) ? rr(32) : (rr(2) ? 0 : 31);
        Out o1, o0;

        gen_vec(&a);
        gen_vec(&b);
        gen_vec(&c);
        if (rr(4) == 0) {
            for (int i = 0; i < 4; i++) {
                b.u32[i] = cancel(a.u32[i]); /* a + b tiny */
                if (o->kind == T3) {
                    /* a * c close to -b */
                    float p = ff(a.u32[i]) * ff(c.u32[i]);
                    b.u32[i] = rr(2) ? cancel(uu(p)) : uu(p);
                }
            }
        }
        run(o, 1, nj, sat0, &a, &b, &c, uim, &o1);
        run(o, 0, nj, sat0, &a, &b, &c, uim, &o0);
        total[k % NOPS]++;
        if (memcmp(&o1, &o0, sizeof(o1))) {
            if (diffs++ < 20) {
                printf("DIFF %s NJ %d uim %u sat0 %d\n", o->name, nj, uim, (int)sat0);
                for (int i = 0; i < 4; i++) {
                    printf("  [%d] a %08x b %08x c %08x: host %08x soft %08x\n", i, a.u32[i],
                           b.u32[i], c.u32[i], o1.r.u32[i], o0.r.u32[i]);
                }
                printf("  sat %d/%d cr6 %x/%x\n", (int)o1.sat, (int)o0.sat, o1.cr6, o0.cr6);
            }
        }
    }
    /* how often the host path applies: check mode counts */
    memset(celeritas_vfp_stat_fast, 0, 8 * 20);
    memset(celeritas_vfp_stat_slow, 0, 8 * 20);
    for (uint64_t k = 0; k < 2000000; k++) {
        const Op *o = &ops[k % NOPS];
        ppc_avr_t a, b, c;
        Out o2;
        gen_vec(&a);
        gen_vec(&b);
        gen_vec(&c);
        run(o, 2, rr(2), 0, &a, &b, &c, rr(32), &o2);
    }
    (void)fast;
    printf("vfptest: %" PRIu64 " vectors (%" PRIu64 " per op), %" PRIu64 " differences, fma %s\n",
           n, total[0], diffs, celeritas_vfp_mode >= 0 ? "checked" : "");
    for (int i = 0; i < 20; i++) {
        uint64_t t = celeritas_vfp_stat_fast[i] + celeritas_vfp_stat_slow[i];
        if (t) {
            printf("  op %2d: host path %5.1f%% of edge-heavy random vectors\n", i,
                   100.0 * celeritas_vfp_stat_fast[i] / t);
        }
    }
    return diffs ? 1 : 0;
}
