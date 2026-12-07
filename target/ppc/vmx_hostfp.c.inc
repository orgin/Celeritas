/*
 * Celeritas: AltiVec vector floating point on the host FPU.
 *
 * Standard QEMU runs every AltiVec float instruction as a helper that loops
 * over the four elements with softfloat (env->vec_status). Here the helper
 * first tries the four elements with host float arithmetic and uses the
 * result when it is exactly what softfloat gives, else it runs the
 * unchanged softfloat loop for the whole vector.
 *
 * Why the host result is exact: AltiVec arithmetic always rounds to
 * nearest-even (vec_status is never changed; checked anyway), host float
 * arithmetic is IEEE with the same rounding (QEMU never changes the host
 * rounding mode or turns on flush-to-zero), and nothing reads the softfloat
 * exception flags of vec_status (VSCR has no exception bits), so only the
 * result matters. What differs is handled so:
 *  - NaNs: any NaN input or result (invalid operations: inf - inf, 0 * inf,
 *    sqrt of a negative number) goes to softfloat, which knows the PowerPC
 *    NaN rules (propagation order, quieting, default NaN). Compares need no
 *    fallback: a NaN is unordered on the host too.
 *  - VSCR[NJ] = 1 (flush denormals; vec_status flush_to_zero and
 *    flush_inputs_to_zero): inputs that are denormal are replaced by a zero
 *    of the same sign, as softfloat does; results that are denormal or in
 *    the lowest binade of the normals (|r| < 2^-125, not zero) go to
 *    softfloat, because softfloat decides tininess after rounding and
 *    flushes them. A result that is exactly zero is the same on both (the
 *    sign of a rounded or flushed tiny result is the sign of the exact
 *    result). With NJ = 0 denormal inputs and results are plain IEEE on both.
 *  - min/max: softfloat orders -0 below +0; the host compare does not, so
 *    equal operands give a | b (min) or a & b (max), which is the same for
 *    equal non-zero values and picks the right zero.
 *  - vmaddfp/vnmsubfp: one fused multiply-add on the host (only when the
 *    host has the instruction: x86 FMA or AArch64), vnmsubfp as the negated
 *    fused a * c - b, which is softfloat's negate_c | negate_result
 *    (including the sign of zero results).
 *  - vrefp/vrsqrtefp: standard QEMU computes these exactly (1/b, 1/sqrt(b)
 *    with two roundings), not with a hardware estimate table; the host does
 *    the same divisions and square root.
 *  - vctsxs/vctuxs, vcfsx/vcfux: integer arithmetic on doubles that are
 *    exact (a float times 2^uim always fits a double; an int32 converted to
 *    float and scaled by 2^-uim, uim <= 31, never reaches the denormals).
 *  - vrfin/vrfiz/vrfip/vrfim: rintf/truncf/ceilf/floorf.
 * vexptefp and vlogefp stay softfloat (its own exp2/log2 algorithms).
 *
 * CELERITAS_VFLOAT=0 runs the standard helpers only; CELERITAS_VFLOAT=check
 * runs both, aborts with the operands on any difference (result, VSCR[SAT],
 * CR6) and prints at exit how often the host path was taken.
 * tests/celeritas-vmx/vfptest.c compares both paths on many millions of
 * operands.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <math.h>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

#if defined(__x86_64__) || defined(__i386__)
#define VFP_FMA_TARGET __attribute__((target("fma")))
#define VFP_OPAQUE4(v) __asm__("" : "+x"(v))
#elif defined(__aarch64__)
#define VFP_FMA_TARGET
#define VFP_OPAQUE4(v) __asm__("" : "+w"(v))
#else
#define VFP_FMA_TARGET
#define VFP_OPAQUE4(v) do { volatile vfp_u4 vfp_v_ = (v); (v) = vfp_v_; } while (0)
#endif

int celeritas_vfp_mode = -1; /* 0 off, 1 on, 2 check */
static bool vfp_have_fma;

enum {
    VFP_ADD, VFP_SUB, VFP_MIN, VFP_MAX, VFP_MADD, VFP_NMSUB, VFP_RE,
    VFP_RSQRTE, VFP_CMPEQ, VFP_CMPGE, VFP_CMPGT, VFP_CMPB, VFP_CTSXS,
    VFP_CTUXS, VFP_CFSX, VFP_CFUX, VFP_RFIN, VFP_RFIZ, VFP_RFIP, VFP_RFIM,
    VFP_OP_COUNT
};
uint64_t celeritas_vfp_stat_fast[VFP_OP_COUNT];
uint64_t celeritas_vfp_stat_slow[VFP_OP_COUNT];
static const char *const vfp_op_names[VFP_OP_COUNT] = {
    "vaddfp", "vsubfp", "vminfp", "vmaxfp", "vmaddfp", "vnmsubfp", "vrefp",
    "vrsqrtefp", "vcmpeqfp", "vcmpgefp", "vcmpgtfp", "vcmpbfp", "vctsxs",
    "vctuxs", "vcfsx", "vcfux", "vrfin", "vrfiz", "vrfip", "vrfim",
};

static void vfp_print_stats(void)
{
    fprintf(stderr, "celeritas vector float check: no differences\n");
    for (int i = 0; i < VFP_OP_COUNT; i++) {
        uint64_t n = celeritas_vfp_stat_fast[i] + celeritas_vfp_stat_slow[i];
        if (n) {
            fprintf(stderr, "  %-10s %12" PRIu64 " ops, %6.2f%% host\n",
                    vfp_op_names[i], n, 100.0 * celeritas_vfp_stat_fast[i] / n);
        }
    }
}

static int vfp_init_mode(void)
{
    {
        const char *e = getenv("CELERITAS_VFLOAT");
        int m = 1;

        if (e && *e == '0') {
            m = 0;
        } else if (e && !strcmp(e, "check")) {
            m = 2;
        }
#if defined(__x86_64__) || defined(__i386__)
        __builtin_cpu_init();
        vfp_have_fma = __builtin_cpu_supports("fma");
#elif defined(__aarch64__)
        vfp_have_fma = true;
#endif
        if (m == 2) {
            atexit(vfp_print_stats);
        }
        celeritas_vfp_mode = m;
    }
    return celeritas_vfp_mode;
}

int celeritas_vfloat_mode(void)
{
    return likely(celeritas_vfp_mode >= 0) ? celeritas_vfp_mode : vfp_init_mode();
}

static inline int vfp_mode(void)
{
    return likely(celeritas_vfp_mode >= 0) ? celeritas_vfp_mode : vfp_init_mode();
}

/*
 * CELERITAS_VMX_INLINE=0: the integer AltiVec instructions Celeritas
 * translates inline (vsldoi) or runs with host vector code (vmx_hostint)
 * go back to the standard helpers.
 */
bool celeritas_vmx_inline(void)
{
    static int mode = -1;

    if (unlikely(mode < 0)) {
        const char *e = getenv("CELERITAS_VMX_INLINE");
        mode = !(e && *e == '0');
    }
    return mode;
}

static inline float vfp_f(uint32_t x)
{
    float f;
    memcpy(&f, &x, 4);
    return f;
}

static inline uint32_t vfp_u(float f)
{
    uint32_t x;
    memcpy(&x, &f, 4);
    return x;
}

static inline bool vfp_is_nan(uint32_t x)
{
    return (x & 0x7fffffff) > 0x7f800000;
}

/* the input as softfloat sees it: denormals flushed to a signed zero when nj */
static inline uint32_t vfp_in(uint32_t x, bool nj)
{
    if (nj && !(x & 0x7f800000)) {
        x &= 0x80000000;
    }
    return x;
}

/* a host result softfloat gives the same way: not NaN, and with nj not tiny */
static inline bool vfp_out_ok(uint32_t r, bool nj)
{
    uint32_t m = r & 0x7fffffff;

    if (m > 0x7f800000) {
        return false;
    }
    return !nj || m == 0 || m >= 0x01000000;
}

/* the host path applies: nearest-even (always for AltiVec) */
static inline bool vfp_env_ok(CPUPPCState *env)
{
    return get_float_rounding_mode(&env->vec_status) == float_round_nearest_even;
}

static inline bool vfp_nj(CPUPPCState *env)
{
    return get_flush_to_zero(&env->vec_status);
}

/*
 * ---- the host versions: false = leave it to softfloat (t is then garbage)
 *
 * Written with 128-bit generic vectors (SSE on x86-64, NEON on AArch64):
 * one load per operand, the checks for all four elements at once, one
 * 16-byte store. (Element by element, the moves between integer and float
 * registers and four 4-byte stores read back as one 16-byte value cost more
 * than the arithmetic.) The operations are element-wise, so the host's
 * element order does not matter.
 */
typedef float vfp_f4 __attribute__((vector_size(16)));
typedef uint32_t vfp_u4 __attribute__((vector_size(16)));
typedef int32_t vfp_i4 __attribute__((vector_size(16)));

#define VFP_LD(p) ({ vfp_u4 v_; memcpy(&v_, (p), 16); v_; })
#define VFP_ST(p, v) do { vfp_u4 s_ = (v); memcpy((p), &s_, 16); } while (0)

static inline bool vfp_any(vfp_i4 m)
{
    uint64_t w[2];
    memcpy(w, &m, 16);
    return (w[0] | w[1]) != 0;
}

/* NaN lanes (all ones) */
static inline vfp_i4 vfp_nan4(vfp_u4 x)
{
    return (vfp_i4)(x & 0x7fffffff) > 0x7f800000;
}

/* denormals flushed to a signed zero when nj */
static inline vfp_u4 vfp_in4(vfp_u4 x, bool nj)
{
    if (nj) {
        vfp_i4 den = (vfp_i4)((x & 0x7f800000) == 0);
        x &= ~(vfp_u4)den | 0x80000000;
    }
    return x;
}

/* lanes softfloat would give differently: NaN, and with nj tiny non-zero */
static inline vfp_i4 vfp_bad4(vfp_u4 r, bool nj)
{
    vfp_i4 m = (vfp_i4)(r & 0x7fffffff);
    vfp_i4 bad = m > 0x7f800000;
    if (nj) {
        bad |= (m != 0) & (m < 0x01000000);
    }
    return bad;
}

static inline vfp_u4 vfp_sqrt4(vfp_u4 x)
{
#if defined(__x86_64__) || defined(__i386__)
    return (vfp_u4)_mm_sqrt_ps((__m128)x);
#else
    vfp_f4 f = (vfp_f4)x;
    for (int i = 0; i < 4; i++) {
        f[i] = sqrtf(f[i]);
    }
    return (vfp_u4)f;
#endif
}

static inline bool vfp_arith2(CPUPPCState *env, int op, ppc_avr_t *t,
                              const ppc_avr_t *a, const ppc_avr_t *b)
{
    bool nj = vfp_nj(env);
    vfp_u4 x = VFP_LD(a), y = VFP_LD(b), r;

    if (!vfp_env_ok(env) || vfp_any(vfp_nan4(x) | vfp_nan4(y))) {
        return false;
    }
    x = vfp_in4(x, nj);
    y = vfp_in4(y, nj);
    switch (op) {
    case VFP_ADD:
        r = (vfp_u4)((vfp_f4)x + (vfp_f4)y);
        break;
    case VFP_SUB:
        r = (vfp_u4)((vfp_f4)x - (vfp_f4)y);
        break;
    case VFP_MIN: {
        /* the result is an input: never NaN, never a new denormal */
        vfp_i4 eq = (vfp_f4)x == (vfp_f4)y, lt = (vfp_f4)x < (vfp_f4)y;
        r = ((x | y) & (vfp_u4)eq) | (x & (vfp_u4)(lt & ~eq)) | (y & (vfp_u4)~(lt | eq));
        VFP_ST(t, r);
        return true;
    }
    default: { /* VFP_MAX */
        vfp_i4 eq = (vfp_f4)x == (vfp_f4)y, gt = (vfp_f4)x > (vfp_f4)y;
        r = ((x & y) & (vfp_u4)eq) | (x & (vfp_u4)(gt & ~eq)) | (y & (vfp_u4)~(gt | eq));
        VFP_ST(t, r);
        return true;
    }
    }
    if (vfp_any(vfp_bad4(r, nj))) {
        return false;
    }
    VFP_ST(t, r);
    return true;
}

/* r = a * c + b, or -(a * c - b) */
#if defined(__x86_64__) || defined(__i386__)
static VFP_FMA_TARGET vfp_u4 vfp_fma4(vfp_u4 x, vfp_u4 z, vfp_u4 y)
{
    return (vfp_u4)_mm_fmadd_ps((__m128)x, (__m128)z, (__m128)y);
}
#else
static vfp_u4 vfp_fma4(vfp_u4 x, vfp_u4 z, vfp_u4 y)
{
    vfp_f4 r;
    for (int i = 0; i < 4; i++) {
        r[i] = fmaf(((vfp_f4)x)[i], ((vfp_f4)z)[i], ((vfp_f4)y)[i]);
    }
    return (vfp_u4)r;
}
#endif

static inline bool vfp_fma(CPUPPCState *env, bool nmsub, ppc_avr_t *t,
                           const ppc_avr_t *a, const ppc_avr_t *b,
                           const ppc_avr_t *c)
{
    bool nj = vfp_nj(env);
    vfp_u4 x = VFP_LD(a), y = VFP_LD(b), z = VFP_LD(c), r;

    if (!vfp_have_fma || !vfp_env_ok(env) ||
        vfp_any(vfp_nan4(x) | vfp_nan4(y) | vfp_nan4(z))) {
        return false;
    }
    x = vfp_in4(x, nj);
    y = vfp_in4(y, nj);
    z = vfp_in4(z, nj);
    if (nmsub) {
        /*
         * -(a * c - b), negated after rounding: the compiler may turn
         * -fma(a, c, -b) into fnmadd (-(a * c) + b), which differs in the
         * sign of an exact zero, so the fused result goes through an opaque
         * register and its sign bits are flipped as integers.
         */
        r = vfp_fma4(x, z, y ^ 0x80000000);
        VFP_OPAQUE4(r);
        r ^= 0x80000000;
    } else {
        r = vfp_fma4(x, z, y);
    }
    if (vfp_any(vfp_bad4(r, nj))) {
        return false;
    }
    VFP_ST(t, r);
    return true;
}

static inline bool vfp_recip(CPUPPCState *env, bool rsqrt, ppc_avr_t *t,
                             const ppc_avr_t *b)
{
    bool nj = vfp_nj(env);
    vfp_u4 y = VFP_LD(b), r;
    vfp_f4 one = { 1.0f, 1.0f, 1.0f, 1.0f };

    if (!vfp_env_ok(env) || vfp_any(vfp_nan4(y))) {
        return false;
    }
    y = vfp_in4(y, nj);
    if (rsqrt) {
        /* sqrt of a negative number: NaN; sqrt(-0) = -0, then 1/-0 = -inf */
        if (vfp_any(((vfp_i4)y < 0) & ((vfp_i4)(y & 0x7fffffff) != 0))) {
            return false;
        }
        y = vfp_sqrt4(y);
    }
    r = (vfp_u4)(one / (vfp_f4)y);
    if (vfp_any(vfp_bad4(r, nj))) {
        return false;
    }
    VFP_ST(t, r);
    return true;
}

/* compares: never fall back; returns the CR6 value of the record form */
static inline uint32_t vfp_cmp(CPUPPCState *env, int op, ppc_avr_t *t,
                               const ppc_avr_t *a, const ppc_avr_t *b)
{
    bool nj = vfp_nj(env);
    vfp_u4 x = VFP_LD(a), y = VFP_LD(b), r;
    vfp_i4 unord = vfp_nan4(x) | vfp_nan4(y);
    vfp_f4 fx = (vfp_f4)vfp_in4(x, nj), fy = (vfp_f4)vfp_in4(y, nj);
    uint64_t w[2];

    /* NaN compares false on the host too */
    switch (op) {
    case VFP_CMPEQ:
        r = (vfp_u4)(fx == fy);
        break;
    case VFP_CMPGE:
        r = (vfp_u4)(fx >= fy);
        break;
    case VFP_CMPGT:
        r = (vfp_u4)(fx > fy);
        break;
    default: /* VFP_CMPB: out of [-b, b]; unordered: both bits */
        r = ((vfp_u4)(fx <= fy) ^ 0xffffffff) & 0x80000000;
        r |= ((vfp_u4)(fx >= -fy) ^ 0xffffffff) & 0x40000000;
        r = (r & ~(vfp_u4)unord) | ((vfp_u4)unord & 0xc0000000);
        VFP_ST(t, r);
        return !vfp_any((vfp_i4)r) << 1;
    }
    VFP_ST(t, r);
    memcpy(w, &r, 16);
    return ((w[0] == ~0ull && w[1] == ~0ull) << 3) | (((w[0] | w[1]) == 0) << 1);
}

/* vctsxs/vctuxs: never fall back; returns whether an element saturated */
static bool vfp_ct(bool sign, ppc_avr_t *t, const ppc_avr_t *b, uint32_t uim)
{
    bool sat = false;
    double scale = (double)(1ull << uim);

    for (int i = 0; i < 4; i++) {
        uint32_t y = b->u32[i];

        if (vfp_is_nan(y)) {
            t->u32[i] = 0;
            continue;
        }
        /* exact: a float times 2^uim (a denormal truncates to 0 either way) */
        double d = (double)vfp_f(y) * scale;
        if (sign) {
            if (d >= 2147483648.0) {
                t->s32[i] = INT32_MAX;
                sat = true;
            } else if (d <= -2147483649.0) {
                t->s32[i] = INT32_MIN;
                sat = true;
            } else {
                t->s32[i] = (int32_t)d;
            }
        } else {
            if (d >= 4294967296.0) {
                t->u32[i] = UINT32_MAX;
                sat = true;
            } else if (d <= -1.0) {
                t->u32[i] = 0;
                sat = true;
            } else {
                t->u32[i] = (uint32_t)d;
            }
        }
    }
    return sat;
}

/* vcfsx/vcfux: never fall back */
static void vfp_cf(bool sign, ppc_avr_t *t, const ppc_avr_t *b, uint32_t uim)
{
    float scale = vfp_f((uint32_t)(127 - uim) << 23); /* 2^-uim, uim <= 31 */

    for (int i = 0; i < 4; i++) {
        float f = sign ? (float)b->s32[i] : (float)b->u32[i];
        t->u32[i] = vfp_u(f * scale);
    }
}

static bool vfp_rfi(CPUPPCState *env, int op, ppc_avr_t *t, const ppc_avr_t *b)
{
    bool nj = vfp_nj(env);

    for (int i = 0; i < 4; i++) {
        uint32_t y = b->u32[i];
        float f;

        if (vfp_is_nan(y)) {
            return false;
        }
        f = vfp_f(vfp_in(y, nj));
        switch (op) {
        case VFP_RFIN:
            f = rintf(f); /* the host rounds to nearest-even */
            break;
        case VFP_RFIZ:
            f = truncf(f);
            break;
        case VFP_RFIP:
            f = ceilf(f);
            break;
        default:
            f = floorf(f);
            break;
        }
        t->u32[i] = vfp_u(f);
    }
    return true;
}

/* ---- check mode */

static G_NORETURN void vfp_mismatch(CPUPPCState *env, int op, const ppc_avr_t *a,
                                    const ppc_avr_t *b, const ppc_avr_t *c,
                                    const ppc_avr_t *fast, const ppc_avr_t *soft,
                                    uint32_t extra_fast, uint32_t extra_soft)
{
    fprintf(stderr, "celeritas vector float check: %s differs (NJ %d)\n",
            vfp_op_names[op], vfp_nj(env));
    for (int i = 0; i < 4; i++) {
        fprintf(stderr, "  [%d] a %08x b %08x c %08x: host %08x softfloat %08x\n",
                i, a ? a->u32[i] : 0, b ? b->u32[i] : 0, c ? c->u32[i] : 0,
                fast->u32[i], soft->u32[i]);
    }
    fprintf(stderr, "  extra (SAT or CR6): host %x softfloat %x\n", extra_fast,
            extra_soft);
    abort();
}

static inline void vfp_count(int op, bool fast)
{
    if (fast) {
        qatomic_inc(&celeritas_vfp_stat_fast[op]);
    } else {
        qatomic_inc(&celeritas_vfp_stat_slow[op]);
    }
}

static inline void vfp_check(CPUPPCState *env, int op, bool ok, const ppc_avr_t *t,
                             const ppc_avr_t *r, const ppc_avr_t *a,
                             const ppc_avr_t *b, const ppc_avr_t *c)
{
    vfp_count(op, ok);
    if (ok && memcmp(t, r, sizeof(*t))) {
        vfp_mismatch(env, op, a, b, c, t, r, 0, 0);
    }
}

/* SAT the softfloat helper sets, keeping the sticky bit */
static inline bool vfp_sat_begin(CPUPPCState *env, ppc_avr_t *save)
{
    *save = env->vscr_sat;
    env->vscr_sat.u64[0] = env->vscr_sat.u64[1] = 0;
    return true;
}
static inline bool vfp_sat_end(CPUPPCState *env, const ppc_avr_t *save)
{
    bool set = (env->vscr_sat.u64[0] | env->vscr_sat.u64[1]) != 0;
    env->vscr_sat.u64[0] |= save->u64[0];
    env->vscr_sat.u64[1] |= save->u64[1];
    return set;
}

/* ---- the helpers: host path, else the standard softfloat helper */

#define VFP_HELPER2(name, op)                                                 \
void helper_##name(CPUPPCState *env, ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b) \
{                                                                             \
    int m = vfp_mode();                                          \
    if (likely(m)) {                                                          \
        ppc_avr_t t, a0, b0;                                                  \
        bool ok = vfp_arith2(env, op, &t, a, b);                              \
        if (likely(ok) && m == 1) {                                           \
            *r = t;                                                           \
            return;                                                           \
        }                                                                     \
        if (m == 2) {                                                         \
            a0 = *a; b0 = *b;                                                 \
            vsoft_##name(env, r, a, b);                                       \
            vfp_check(env, op, ok, &t, r, &a0, &b0, NULL);                    \
            return;                                                           \
        }                                                                     \
    }                                                                         \
    vsoft_##name(env, r, a, b);                                               \
}
VFP_HELPER2(vaddfp, VFP_ADD)
VFP_HELPER2(vsubfp, VFP_SUB)
VFP_HELPER2(vminfp, VFP_MIN)
VFP_HELPER2(vmaxfp, VFP_MAX)

#define VFP_HELPER_FMA(name, op, nmsub)                                       \
void helper_##name(CPUPPCState *env, ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b, \
                   ppc_avr_t *c)                                              \
{                                                                             \
    int m = vfp_mode();                                          \
    if (likely(m)) {                                                          \
        ppc_avr_t t, a0, b0, c0;                                              \
        bool ok = vfp_fma(env, nmsub, &t, a, b, c);                           \
        if (likely(ok) && m == 1) {                                           \
            *r = t;                                                           \
            return;                                                           \
        }                                                                     \
        if (m == 2) {                                                         \
            a0 = *a; b0 = *b; c0 = *c;                                        \
            vsoft_##name(env, r, a, b, c);                                    \
            vfp_check(env, op, ok, &t, r, &a0, &b0, &c0);                     \
            return;                                                           \
        }                                                                     \
    }                                                                         \
    vsoft_##name(env, r, a, b, c);                                            \
}
VFP_HELPER_FMA(vmaddfp, VFP_MADD, false)
VFP_HELPER_FMA(vnmsubfp, VFP_NMSUB, true)

#define VFP_HELPER1(name, op, call)                                           \
void helper_##name(CPUPPCState *env, ppc_avr_t *r, ppc_avr_t *b)              \
{                                                                             \
    int m = vfp_mode();                                          \
    if (likely(m)) {                                                          \
        ppc_avr_t t, b0;                                                      \
        bool ok = call;                                                       \
        if (likely(ok) && m == 1) {                                           \
            *r = t;                                                           \
            return;                                                           \
        }                                                                     \
        if (m == 2) {                                                         \
            b0 = *b;                                                          \
            vsoft_##name(env, r, b);                                          \
            vfp_check(env, op, ok, &t, r, NULL, &b0, NULL);                   \
            return;                                                           \
        }                                                                     \
    }                                                                         \
    vsoft_##name(env, r, b);                                                  \
}
VFP_HELPER1(vrefp, VFP_RE, vfp_recip(env, false, &t, b))
VFP_HELPER1(vrsqrtefp, VFP_RSQRTE, vfp_recip(env, true, &t, b))
VFP_HELPER1(vrfin, VFP_RFIN, vfp_rfi(env, VFP_RFIN, &t, b))
VFP_HELPER1(vrfiz, VFP_RFIZ, vfp_rfi(env, VFP_RFIZ, &t, b))
VFP_HELPER1(vrfip, VFP_RFIP, vfp_rfi(env, VFP_RFIP, &t, b))
VFP_HELPER1(vrfim, VFP_RFIM, vfp_rfi(env, VFP_RFIM, &t, b))

#define VFP_HELPER_CMP(name, op, record)                                      \
void helper_##name(CPUPPCState *env, ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b) \
{                                                                             \
    int m = vfp_mode();                                          \
    if (likely(m)) {                                                          \
        ppc_avr_t t, a0, b0;                                                  \
        uint32_t cr6 = vfp_cmp(env, op, &t, a, b);                            \
        if (m == 2) {                                                         \
            a0 = *a; b0 = *b;                                                 \
            uint32_t cr_before = env->crf[6];                                 \
            vsoft_##name(env, r, a, b);                                       \
            uint32_t want = record ? env->crf[6] : cr_before;                 \
            vfp_count(op, true);                                              \
            if (memcmp(&t, r, sizeof(t)) || (record && cr6 != want)) {        \
                vfp_mismatch(env, op, &a0, &b0, NULL, &t, r, cr6, want);      \
            }                                                                 \
            return;                                                           \
        }                                                                     \
        *r = t;                                                               \
        if (record) {                                                         \
            env->crf[6] = cr6;                                                \
        }                                                                     \
        return;                                                               \
    }                                                                         \
    vsoft_##name(env, r, a, b);                                               \
}
VFP_HELPER_CMP(vcmpeqfp, VFP_CMPEQ, 0)
VFP_HELPER_CMP(vcmpgefp, VFP_CMPGE, 0)
VFP_HELPER_CMP(vcmpgtfp, VFP_CMPGT, 0)
VFP_HELPER_CMP(vcmpbfp, VFP_CMPB, 0)
VFP_HELPER_CMP(vcmpeqfp_dot, VFP_CMPEQ, 1)
VFP_HELPER_CMP(vcmpgefp_dot, VFP_CMPGE, 1)
VFP_HELPER_CMP(vcmpgtfp_dot, VFP_CMPGT, 1)
VFP_HELPER_CMP(vcmpbfp_dot, VFP_CMPB, 1)

#define VFP_HELPER_CT(name, op, sign)                                         \
void helper_##name(CPUPPCState *env, ppc_avr_t *r, ppc_avr_t *b, uint32_t uim) \
{                                                                             \
    int m = vfp_mode();                                          \
    if (likely(m)) {                                                          \
        ppc_avr_t t, b0, save;                                                \
        bool sat = vfp_ct(sign, &t, b, uim);                                  \
        if (m == 2) {                                                         \
            b0 = *b;                                                          \
            vfp_sat_begin(env, &save);                                        \
            vsoft_##name(env, r, b, uim);                                     \
            bool want = vfp_sat_end(env, &save);                              \
            vfp_count(op, true);                                              \
            if (memcmp(&t, r, sizeof(t)) || sat != want) {                    \
                vfp_mismatch(env, op, NULL, &b0, NULL, &t, r, sat, want);     \
            }                                                                 \
            return;                                                           \
        }                                                                     \
        *r = t;                                                               \
        if (sat) {                                                            \
            set_vscr_sat(env);                                                \
        }                                                                     \
        return;                                                               \
    }                                                                         \
    vsoft_##name(env, r, b, uim);                                             \
}
VFP_HELPER_CT(vctsxs, VFP_CTSXS, true)
VFP_HELPER_CT(vctuxs, VFP_CTUXS, false)

#define VFP_HELPER_CF(name, op, sign)                                         \
void helper_##name(CPUPPCState *env, ppc_avr_t *r, ppc_avr_t *b, uint32_t uim) \
{                                                                             \
    int m = vfp_mode();                                          \
    if (likely(m)) {                                                          \
        ppc_avr_t t, b0;                                                      \
        vfp_cf(sign, &t, b, uim);                                             \
        if (m == 2) {                                                         \
            b0 = *b;                                                          \
            vsoft_##name(env, r, b, uim);                                     \
            vfp_check(env, op, true, &t, r, NULL, &b0, NULL);                 \
            return;                                                           \
        }                                                                     \
        *r = t;                                                               \
        return;                                                               \
    }                                                                         \
    vsoft_##name(env, r, b, uim);                                             \
}
VFP_HELPER_CF(vcfsx, VFP_CFSX, true)
VFP_HELPER_CF(vcfux, VFP_CFUX, false)
