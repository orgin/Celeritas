/*
 * Celeritas: PowerPC floating point on the host FPU ("hardfloat").
 *
 * Standard QEMU translates an FP arithmetic instruction into four helper
 * calls (reset the softfloat flags, the operation, FPRF, the FPSCR status
 * update) and every operation runs in softfloat. Upstream's own hardfloat
 * path (fpu/softfloat.c, can_use_fpu) never applies to PowerPC: it needs the
 * inexact flag already set, and PowerPC clears the flags before every
 * instruction because FPSCR[FI] must say whether this instruction was
 * inexact.
 *
 * Here each common instruction is one helper (helper_HF_*). It runs the
 * operation on the host FPU when that gives exactly the softfloat result,
 * and otherwise the unchanged softfloat sequence. The fast path is taken
 * only when
 *  - no FP exception is enabled in FPSCR (VE OE UE ZE XE), the rounding
 *    mode is round-to-nearest and no program exception is pending;
 *  - every input is zero or normal with an exponent in [-480, 480]
 *    (fctiw, fctiwz, frsp, fcmpu have their own, wider limits); denormals,
 *    infinities, NaNs and huge or tiny values go to softfloat;
 *  - the result is zero (exactly) or normal and not near the denormal
 *    range (no underflow before rounding) and not infinite;
 *  - for division the divisor is not zero.
 * Inexact is found exactly with error-free transformations: the rounding
 * error of a sum (TwoSum), of a product (fma(a, b, -p)), the remainder of a
 * division (fma(-q, b, a)) and of a fused multiply-add (Boldo-Muller style:
 * r - (a*b + c) as two exact pairs). The input limits make these
 * transformations exact (no overflow, the error terms are representable).
 * Reading the host's sticky flags instead costs more than the operation.
 * Single-precision results are first rounded to double: that double
 * rounding is wrong only when the double lies exactly halfway between two
 * singles after an inexact first rounding, which falls back.
 *
 * FPSCR is updated as the softfloat sequence does: FPRF from the result
 * (not for fctiw/fctiwz, FPCC for fcmpu), FI = inexact, XX and FX set when
 * inexact, FR left alone; the softfloat flags hold inexact or nothing.
 *
 * CELERITAS_HARDFLOAT=0 translates the instructions as standard QEMU does;
 * CELERITAS_HARDFLOAT=check runs both paths and aborts on any difference
 * (and prints at exit how often the fast path was taken).
 * tests/celeritas-fpu/hftest.c compares both paths on many millions of
 * operands.
 */

#include <math.h>
#include "exec/translation-block.h"
#include "qemu/log.h"

#if defined(__x86_64__) || defined(__i386__)
#define HF_TARGET __attribute__((target("fma")))
#define HF_OPAQUE(v) __asm__("" : "+x"(v))
#elif defined(__aarch64__)
#define HF_TARGET
#define HF_OPAQUE(v) __asm__("" : "+w"(v))
#else
#define HF_TARGET
#define HF_OPAQUE(v) do { volatile double hf_v_ = (v); (v) = hf_v_; } while (0)
#endif

int celeritas_hf_mode = -1; /* 0 off, 1 on, 2 check */
int celeritas_hf_lazy = 1;  /* lazy FI/FPRF (CELERITAS_HF_LAZY=0: off) */
int celeritas_hf_inline = 1; /* inline lazy path (CELERITAS_HF_INLINE) */
int celeritas_hf_ool = 1; /* out-of-line slow paths, FPR globals (CELERITAS_HF_OOL=0: off) */
int celeritas_hf_fused = 1; /* host subtract and fused negate forms (CELERITAS_HF_FUSED=0: off) */
int celeritas_hf_tbcheck = 1; /* inline entry test once per TB (CELERITAS_HF_TBCHECK=0: per op) */

/* check mode: operations done on the fast path and in softfloat */
uint64_t celeritas_hf_stat_fast[HF_OP_COUNT];
uint64_t celeritas_hf_stat_slow[HF_OP_COUNT];
uint64_t celeritas_hf_stat_lazy[HF_OP_COUNT];
#define hf_stat_fast celeritas_hf_stat_fast
#define hf_stat_slow celeritas_hf_stat_slow
#define hf_stat_lazy celeritas_hf_stat_lazy
static const char *const hf_op_names[HF_OP_COUNT] = {
    "fadd", "fadds", "fsub", "fsubs", "fmul", "fmuls", "fdiv", "fdivs",
    "fmadd", "fmadds", "fmsub", "fmsubs", "fnmadd", "fnmadds", "fnmsub",
    "fnmsubs", "frsp", "fctiw", "fctiwz", "fcmpu",
};

static void hf_print_stats(void)
{
    int i;

    fprintf(stderr, "celeritas hardfloat check: no differences\n");
    for (i = 0; i < HF_OP_COUNT; i++) {
        uint64_t n = hf_stat_fast[i] + hf_stat_slow[i];
        if (n) {
            fprintf(stderr, "  %-8s %12" PRIu64 " ops, %6.2f%% fast, "
                    "%6.2f%% lazy\n", hf_op_names[i], n,
                    100.0 * hf_stat_fast[i] / n, 100.0 * hf_stat_lazy[i] / n);
        }
    }
}

static void hf_print_istats(void);

int celeritas_hardfloat_mode(void)
{
    if (celeritas_hf_mode < 0) {
        const char *e = getenv("CELERITAS_HARDFLOAT");
        int m = 1;

        if (e && *e == '0') {
            m = 0;
        } else if (e && !strcmp(e, "check")) {
            m = 2;
        }
#if defined(__x86_64__) || defined(__i386__)
        /* fma() must be the instruction, not a software fallback */
        if (!__builtin_cpu_supports("fma")) {
            m = 0;
        }
#elif !defined(__aarch64__)
        m = 0;
#endif
        if (m == 2) {
            atexit(hf_print_stats);
        }
        e = getenv("CELERITAS_HF_LAZY");
        celeritas_hf_lazy = !(e && *e == '0');
        /*
         * The translator emits the lazy path as host FP TCG ops where the
         * TCG backend has them (translate/fp-impl.c.inc): 0 off, 1 on,
         * check: every inline operation is checked by helper_HF_ICHK.
         */
        e = getenv("CELERITAS_HF_INLINE");
        celeritas_hf_inline = e && *e == '0' ? 0 :
                              e && !strcmp(e, "check") ? 2 : 1;
        if (m != 1 || !celeritas_hf_lazy) {
            celeritas_hf_inline = 0;
        }
        e = getenv("CELERITAS_HF_TBCHECK");
        celeritas_hf_tbcheck = !(e && *e == '0');
        e = getenv("CELERITAS_HF_FUSED");
        celeritas_hf_fused = !(e && *e == '0');
        e = getenv("CELERITAS_HF_OOL");
        celeritas_hf_ool = !(e && *e == '0') && celeritas_hf_inline;
        if (celeritas_hf_ool && e && !strcmp(e, "debug")) {
            celeritas_hf_ool = 2;
        }
        if (celeritas_hf_inline == 2) {
            atexit(hf_print_istats);
        }
        celeritas_hf_mode = m;
    }
    return celeritas_hf_mode;
}

static inline double hf_d(uint64_t x)
{
    double d;
    memcpy(&d, &x, 8);
    return d;
}

static inline uint64_t hf_u(double d)
{
    uint64_t x;
    memcpy(&x, &d, 8);
    return x;
}

/* zero, or normal with an unbiased exponent in [-480, 480] */
static inline bool hf_band(uint64_t x)
{
    uint64_t e = (x >> 52) & 0x7ff;
    return e - (1023 - 480) <= 960 || !(x << 1);
}

static inline bool hf_env_ok(CPUPPCState *env)
{
    return !(env->fpscr & (FP_ENABLES | FP_RN)) &&
           env->fp_status.float_rounding_mode == float_round_nearest_even &&
           !env->fp_status.flush_to_zero &&
           !env->fp_status.flush_inputs_to_zero &&
           env_cpu(env)->exception_index != POWERPC_EXCP_PROGRAM;
}

static inline void hf_two_sum(double a, double b, double *s, double *e)
{
    double x = a + b;
    double bb = x - a;
    *e = (a - (x - bb)) + (b - bb);
    *s = x;
}

/* double result r of inexactness ix: true if it is the softfloat result */
static inline bool hf_fin64(double r, bool ix)
{
    uint64_t u = hf_u(r);
    uint64_t e = (u >> 52) & 0x7ff;

    if (e == 0) {
        /* zero only when exact; denormals to softfloat */
        return !(u << 1) && !ix;
    }
    /* smallest binade (tininess before rounding) and Inf/NaN */
    return e != 1 && e != 0x7ff;
}

/*
 * Round the double r (inexact: *ix) to single precision as softfloat's
 * float64r32 does; false when that cannot be done exactly here.
 */
static inline bool hf_fin32(double r, bool *ix, uint64_t *res)
{
    uint64_t u = hf_u(r);
    uint64_t e = (u >> 52) & 0x7ff;
    double d;

    if (!(u << 1)) {
        *res = u;
        return !*ix;
    }
    /* 2^-125 <= |r| < 2^127: no tininess, no overflow as a single */
    if (e - (1023 - 125) > 251) {
        return false;
    }
    /* double rounding can be wrong only from a halfway double */
    if (*ix && (u & 0x1fffffff) == 0x10000000) {
        return false;
    }
    d = (float)r;
    *ix = *ix || d != r;
    *res = hf_u(d);
    return true;
}

HF_TARGET static inline bool hf_add(uint64_t a, uint64_t b, bool single,
                                    uint64_t *res, bool *ix)
{
    double x, y, r, e;

    if (!hf_band(a) || !hf_band(b)) {
        return false;
    }
    x = hf_d(a);
    y = hf_d(b);
    hf_two_sum(x, y, &r, &e);
    *ix = e != 0;
    if (single) {
        return hf_fin32(r, ix, res);
    }
    *res = hf_u(r);
    return hf_fin64(r, *ix);
}

HF_TARGET static inline bool hf_mul(uint64_t a, uint64_t b, bool single,
                                    uint64_t *res, bool *ix)
{
    double x, y, r;

    if (!hf_band(a) || !hf_band(b)) {
        return false;
    }
    x = hf_d(a);
    y = hf_d(b);
    r = x * y;
    HF_OPAQUE(r);
    *ix = __builtin_fma(x, y, -r) != 0;
    if (single) {
        return hf_fin32(r, ix, res);
    }
    *res = hf_u(r);
    return hf_fin64(r, *ix);
}

HF_TARGET static inline bool hf_div(uint64_t a, uint64_t b, bool single,
                                    uint64_t *res, bool *ix)
{
    double x, y, q;

    if (!hf_band(a) || !hf_band(b) || !(b << 1)) {
        return false;
    }
    x = hf_d(a);
    y = hf_d(b);
    q = x / y;
    HF_OPAQUE(q);
    *ix = __builtin_fma(-q, y, x) != 0;
    if (single) {
        return hf_fin32(q, ix, res);
    }
    *res = hf_u(q);
    return hf_fin64(q, *ix);
}

/* a * b + c (c already negated for fmsub), result negated for fnm* */
HF_TARGET static inline bool hf_madd(uint64_t a, uint64_t b, uint64_t c,
                                     bool negr, bool single,
                                     uint64_t *res, bool *ix)
{
    double x, y, z, r, ph, pl, s, se, d, de, q, qe;

    if (!hf_band(a) || !hf_band(b) || !hf_band(c)) {
        return false;
    }
    x = hf_d(a);
    y = hf_d(b);
    z = hf_d(c);
    r = __builtin_fma(x, y, z);
    /* exact: x*y = ph + pl, ph + z = s + se, r - s = d + de, se + pl = q + qe */
    ph = x * y;
    HF_OPAQUE(ph);
    pl = __builtin_fma(x, y, -ph);
    hf_two_sum(ph, z, &s, &se);
    hf_two_sum(r, -s, &d, &de);
    hf_two_sum(se, pl, &q, &qe);
    /* r == x*y + z  <=>  r - s == se + pl; both pairs are (RN(v), v - RN(v)) */
    *ix = !(d == q && de == qe);
    if (negr) {
        r = -r;
    }
    if (single) {
        return hf_fin32(r, ix, res);
    }
    *res = hf_u(r);
    return hf_fin64(r, *ix);
}

static inline uint64_t hf_fprf(uint64_t res)
{
    bool neg = res >> 63;

    if (!(res << 1)) {
        return (uint64_t)(neg ? 0x12 : 0x02) << FPSCR_FPRF;
    }
    return (uint64_t)(neg ? 0x08 : 0x04) << FPSCR_FPRF;
}

/* FPSCR and softfloat flags after a fast operation */
static inline uint64_t hf_fpscr(uint64_t fpscr, uint64_t res, bool ix,
                                bool fprf)
{
    if (fprf) {
        fpscr = (fpscr & ~FP_FPRF) | hf_fprf(res);
    }
    fpscr &= ~FP_FI;
    if (ix) {
        fpscr |= FP_XX | FP_FX | FP_FI;
    }
    return fpscr;
}

/*
 * Lazy FPSCR. Once FPSCR[XX] and FPSCR[FX] are set (they are sticky), a fast
 * arithmetic operation changes only FPRF, FI and the softfloat inexact flag,
 * and those depend only on its own operands and result. The fast path then
 * skips finding inexactness (the error-free transformations above, most of
 * the cost) and records the operation in env (hf_lz_*); FPRF, FI and the
 * flag are computed exactly from the record when something can see them:
 * celeritas_fpscr_sync() runs before every softfloat sequence
 * (helper_reset_fpstatus), every FPSCR write or bit operation, mcrfs, the
 * slow paths here and migration; gdbstub and the register dump read
 * celeritas_fpscr_read(). Record forms read only FX, FEX, VX and OX, which a
 * lazy operation never changes. A lazy operation is taken only when its
 * result is normal and not zero (no overflow, underflow, invalid operation
 * or division by zero to report, and the sign needs no rule), and not when
 * it is an inexact double exactly halfway between two singles. Its operands
 * may be anything: the record is replayed on the eager fast path when that
 * takes it, else on softfloat (hf_lz_soft), and gives the same result.
 */
static inline bool hf_lz_ok(CPUPPCState *env)
{
    return (env->fpscr & (FP_ENABLES | FP_RN | FP_XX | FP_FX)) ==
           (FP_XX | FP_FX) &&
           env->fp_status.float_rounding_mode == float_round_nearest_even &&
           !env->fp_status.flush_to_zero &&
           !env->fp_status.flush_inputs_to_zero &&
           env_cpu(env)->exception_index != POWERPC_EXCP_PROGRAM;
}

/* exactness of the double operation, asked only for a halfway double */
enum { HF_LZ_NONE, HF_LZ_ADD, HF_LZ_MUL, HF_LZ_DIV };

HF_TARGET static inline bool hf_lz_exact(int kind, double x, double y,
                                         double r)
{
    double e;

    /* the error-free transformations need no overflow or underflow */
    if (!hf_band(hf_u(x)) || !hf_band(hf_u(y))) {
        return false;
    }
    switch (kind) {
    case HF_LZ_ADD:
        hf_two_sum(x, y, &r, &e);
        return e == 0;
    case HF_LZ_MUL:
        HF_OPAQUE(r);
        return __builtin_fma(x, y, -r) == 0;
    case HF_LZ_DIV:
        HF_OPAQUE(r);
        return __builtin_fma(-r, y, x) == 0;
    }
    return false;
}

/*
 * The result r of x op y as the eager path gives it, without knowing
 * inexactness. A single-precision result that is a double exactly halfway
 * between two singles is right only if r itself is exact: that is checked
 * here (a sum or product of singles often lands there), else eager.
 */
HF_TARGET static inline bool hf_lz_fin(double r, bool single, uint64_t *res,
                                       int kind, double x, double y)
{
    uint64_t u = hf_u(r);
    uint64_t e = (u >> 52) & 0x7ff;

    /*
     * A zero sum of doubles is exact (round to nearest never rounds a
     * non-zero sum of doubles to zero), with the IEEE sign, as PowerPC has.
     */
    if (kind == HF_LZ_ADD && !(u << 1)) {
        *res = u;
        return true;
    }
    if (single) {
        /* 2^-125 <= |r| < 2^127 (no zero) */
        if (e - (1023 - 125) > 251) {
            return false;
        }
        if ((u & 0x1fffffff) == 0x10000000 && !hf_lz_exact(kind, x, y, r)) {
            return false;
        }
        *res = hf_u((float)r);
        return true;
    }
    /* normal, not in the smallest binade, finite */
    if (e - 2 > 0x7fe - 2) {
        return false;
    }
    *res = u;
    return true;
}

HF_TARGET static inline bool hf_lz_add(uint64_t a, uint64_t b, bool single,
                                       uint64_t *res)
{
    return hf_lz_fin(hf_d(a) + hf_d(b), single, res, HF_LZ_ADD, hf_d(a),
                     hf_d(b));
}

HF_TARGET static inline bool hf_lz_mul(uint64_t a, uint64_t b, bool single,
                                       uint64_t *res)
{
    double r = hf_d(a) * hf_d(b);

    /* a zero product with a zero factor is exact, with the IEEE sign */
    if (!(hf_u(r) << 1) && (!(a << 1) || !(b << 1))) {
        *res = hf_u(r);
        return true;
    }
    return hf_lz_fin(r, single, res, HF_LZ_MUL, hf_d(a), hf_d(b));
}

HF_TARGET static inline bool hf_lz_div(uint64_t a, uint64_t b, bool single,
                                       uint64_t *res)
{
    return hf_lz_fin(hf_d(a) / hf_d(b), single, res, HF_LZ_DIV, hf_d(a),
                     hf_d(b));
}

HF_TARGET static inline bool hf_lz_madd(uint64_t a, uint64_t b, uint64_t c,
                                        bool negr, bool single, uint64_t *res)
{
    double r = __builtin_fma(hf_d(a), hf_d(b), hf_d(c));

    /* zero product and zero addend: exact, with the IEEE sign */
    if (!(hf_u(r) << 1) && (!(a << 1) || !(b << 1))) {
        *res = hf_u(negr ? -r : r);
        return true;
    }
    return hf_lz_fin(negr ? -r : r, single, res, HF_LZ_NONE, 0, 0);
}

/* the eager fast path of a recorded operation (same operand order) */
HF_TARGET static bool hf_eager(int op, const uint64_t *in, uint64_t *res,
                               bool *ix)
{
    uint64_t a = in[0], b = in[1], c = in[2];
    bool s = op & 1; /* the single-precision forms have odd numbers */

    switch (op) {
    case HF_FADD: case HF_FADDS:
        return hf_add(a, b, s, res, ix);
    case HF_FSUB: case HF_FSUBS:
        return hf_add(a, b ^ (1ull << 63), s, res, ix);
    case HF_FMUL: case HF_FMULS:
        return hf_mul(a, b, s, res, ix);
    case HF_FDIV: case HF_FDIVS:
        return hf_div(a, b, s, res, ix);
    case HF_FMADD: case HF_FMADDS:
        return hf_madd(a, b, c, false, s, res, ix);
    case HF_FMSUB: case HF_FMSUBS:
        return hf_madd(a, b, c ^ (1ull << 63), false, s, res, ix);
    case HF_FNMADD: case HF_FNMADDS:
        return hf_madd(a, b, c, true, s, res, ix);
    case HF_FNMSUB: case HF_FNMSUBS:
        return hf_madd(a, b, c ^ (1ull << 63), true, s, res, ix);
    }
    return false;
}

/*
 * A record whose inputs are outside the band of the eager path (a lazy
 * operation needs only its result in range): its inexactness from softfloat,
 * the operation of the standard helper on a copy of fp_status. The record's
 * conditions leave inexact as the only exception it can raise; the flags are
 * those the standard helper leaves in fp_status.
 */
static bool hf_lz_soft(float_status *env_fp, int op, const uint64_t *in,
                       uint64_t *res, int *flags)
{
    float_status st = *env_fp;
    uint64_t a = in[0], b = in[1], c = in[2];
    bool s = op & 1;

    set_float_exception_flags(0, &st);
    switch (op & ~1) {
    case HF_FADD:
        *res = s ? float64r32_add(a, b, &st) : float64_add(a, b, &st);
        break;
    case HF_FSUB:
        *res = s ? float64r32_sub(a, b, &st) : float64_sub(a, b, &st);
        break;
    case HF_FMUL:
        *res = s ? float64r32_mul(a, b, &st) : float64_mul(a, b, &st);
        break;
    case HF_FDIV:
        *res = s ? float64r32_div(a, b, &st) : float64_div(a, b, &st);
        break;
    default: {
        static const int flg[4] = {
            0, float_muladd_negate_c, float_muladd_negate_result,
            float_muladd_negate_c | float_muladd_negate_result
        };
        int f = flg[((op & ~1) - HF_FMADD) / 2];

        *res = s ? float64r32_muladd(a, b, c, f, &st)
                 : float64_muladd(a, b, c, f, &st);
        break;
    }
    }
    if (get_float_exception_flags(&st) &
        (float_flag_invalid | float_flag_overflow | float_flag_underflow |
         float_flag_divbyzero)) {
        return false;
    }
    /* (with float_flag_input_denormal_used, as softfloat leaves it) */
    *flags = get_float_exception_flags(&st);
    return true;
}

/* FPSCR and inexactness after the recorded operation op (0-based) */
static uint64_t hf_lz_eval(float_status *env_fp, uint64_t fpscr, int op,
                           const uint64_t *in, uint64_t res, int *flags)
{
    uint64_t r;
    bool ix;

    *flags = 0;
    if (hf_eager(op, in, &r, &ix)) {
        *flags = ix ? float_flag_inexact : 0;
    } else if (!hf_lz_soft(env_fp, op, in, &r, flags)) {
        r = ~res;
    }
    if (r != res) {
        fprintf(stderr, "celeritas lazy fpscr: %s record does not replay: "
                "%016" PRIx64 " %016" PRIx64 " %016" PRIx64 " -> %016"
                PRIx64 "\n", hf_op_names[op], in[0], in[1], in[2], res);
        abort();
    }
    return hf_fpscr(fpscr, res, *flags & float_flag_inexact, true);
}

void celeritas_fpscr_sync(CPUPPCState *env)
{
    int flags;

    if (env->hf_lz_op) {
        env->fpscr = hf_lz_eval(&env->fp_status, env->fpscr,
                                env->hf_lz_op - 1,
                                env->hf_lz_in, env->hf_lz_res, &flags);
        set_float_exception_flags(flags, &env->fp_status);
        env->hf_lz_op = 0;
    }
}

target_ulong celeritas_fpscr_read(CPUPPCState *env)
{
    int flags;

    if (env->hf_lz_op) {
        return hf_lz_eval(&env->fp_status, env->fpscr, env->hf_lz_op - 1,
                          env->hf_lz_in,
                          env->hf_lz_res, &flags);
    }
    return env->fpscr;
}

/*
 * Before an eager fast operation, which sets FI and the inexact flag itself
 * and leaves XX/FX set: only FPRF of the recorded result may remain visible
 * (fctiw* keep FPRF, fcmpu keeps its C bit).
 */
static inline void hf_lz_resolve(CPUPPCState *env)
{
    if (unlikely(env->hf_lz_op)) {
        env->fpscr = (env->fpscr & ~FP_FPRF) | hf_fprf(env->hf_lz_res);
        env->hf_lz_op = 0;
    }
}

void helper_HF_SYNC(CPUPPCState *env)
{
    celeritas_fpscr_sync(env);
}


static void hf_mismatch(CPUPPCState *env, int op, const uint64_t *in, int n,
                        uint64_t fres, uint64_t ffpscr, int fflags,
                        uint64_t sres, uint64_t sfpscr, int sflags)
{
    int i;

    fprintf(stderr, "celeritas hardfloat check: %s differs at %08x\n",
            hf_op_names[op], (unsigned)env->nip);
    for (i = 0; i < n; i++) {
        fprintf(stderr, "  in%d %016" PRIx64 "\n", i, in[i]);
    }
    fprintf(stderr, "  fast %016" PRIx64 " fpscr %08" PRIx64 " flags %04x\n"
            "  soft %016" PRIx64 " fpscr %08" PRIx64 " flags %04x\n",
            fres, ffpscr, fflags, sres, sfpscr, sflags);
    abort();
}

/* the softfloat sequence of standard QEMU, for an arithmetic instruction */
#define HF_SLOW_BODY(expr)                                                 \
    set_float_exception_flags(0, &env->fp_status);                         \
    res = (expr);                                                          \
    *cpu_fpr_ptr(env, frt) = res;                                          \
    helper_compute_fprf_float64(env, res);                                 \
    do_float_check_status(env, true, ra)

/*
 * One helper per instruction. FAST computes (res, ix) and is false when
 * softfloat must do it; SLOW is the standard softfloat operation.
 */
#define HF_ARITH(NAME, OPN, PARAMS, ARGS, INS, NIN, LAZY, FAST, SLOW)      \
HF_TARGET static void __attribute__((noinline))                            \
hf_full_##NAME(CPUPPCState *env, PARAMS, uint32_t frt, uintptr_t ra)       \
{                                                                          \
    uint64_t res, fres = 0, lres = 0;                                      \
    bool ix = false, fast = false, lazy = false;                           \
                                                                           \
    if (hf_env_ok(env) && (FAST)) {                                        \
        if (likely(celeritas_hf_mode == 1)) {                              \
            hf_lz_resolve(env);                                            \
            *cpu_fpr_ptr(env, frt) = fres;                                 \
            env->fpscr = hf_fpscr(env->fpscr, fres, ix, true);             \
            set_float_exception_flags(ix ? float_flag_inexact : 0,         \
                                      &env->fp_status);                    \
            return;                                                        \
        }                                                                  \
        fast = true;                                                       \
    }                                                                      \
    celeritas_fpscr_sync(env);                                             \
    if (unlikely(celeritas_hf_mode == 2)) {                                \
        uint64_t in[3] = INS;                                              \
        uint64_t ffpscr = hf_fpscr(env->fpscr, fres, ix, true);            \
        uint64_t lfpscr = 0;                                               \
        int lflg = 0;                                                      \
        int sflags;                                                        \
        if (celeritas_hf_lazy && hf_lz_ok(env) && (LAZY)) {                \
            /* what a later sync would make of this record */              \
            lfpscr = hf_lz_eval(&env->fp_status, env->fpscr, OPN, in,    \
                                lres, &lflg);                              \
            lazy = true;                                                   \
            hf_stat_lazy[OPN]++;                                           \
        }                                                                  \
        if (!fast) {                                                       \
            hf_stat_slow[OPN]++;                                           \
        } else {                                                           \
            hf_stat_fast[OPN]++;                                           \
        }                                                                  \
        HF_SLOW_BODY(SLOW);                                                \
        sflags = get_float_exception_flags(&env->fp_status);               \
        if (lazy && (res != lres || env->fpscr != lfpscr ||                \
                     sflags != lflg)) {                                    \
            hf_mismatch(env, OPN, in, NIN, lres, lfpscr,                   \
                        lflg,                                              \
                        res, env->fpscr, sflags);                          \
        }                                                                  \
        if (fast && (res != fres || env->fpscr != ffpscr ||                \
                     sflags != (ix ? float_flag_inexact : 0))) {           \
            hf_mismatch(env, OPN, in, NIN, fres, ffpscr,                   \
                        ix ? float_flag_inexact : 0,                       \
                        res, env->fpscr, sflags);                          \
        }                                                                  \
        return;                                                            \
    }                                                                      \
    HF_SLOW_BODY(SLOW);                                                    \
}                                                                          \
                                                                           \
/* the lazy fast path alone, so it needs few registers and no frame */     \
HF_TARGET void helper_HF_##NAME(CPUPPCState *env, PARAMS, uint32_t frt)    \
{                                                                          \
    uint64_t lres;                                                         \
                                                                           \
    if (likely(celeritas_hf_mode == 1) && celeritas_hf_lazy &&             \
        hf_lz_ok(env) && (LAZY)) {                                         \
        *cpu_fpr_ptr(env, frt) = lres;                                     \
        HF_LZ_STORE(env, OPN, INS);                                        \
        env->hf_lz_res = lres;                                             \
        return;                                                            \
    }                                                                      \
    hf_full_##NAME(env, ARGS, frt, GETPC());                               \
}

#define HF_P2 uint64_t a, uint64_t b
#define HF_P3 uint64_t a, uint64_t b, uint64_t c
#define HF_A2 a, b
#define HF_A3 a, b, c
#define HF_I2 { a, b, 0 }
#define HF_I3 { a, b, c }
/* the record, as separate stores (a copy of an array costs a stall) */
#define HF_LZ_STORE(env, OPN, ...) do {                                    \
    uint64_t in_[3] = __VA_ARGS__;                                         \
    (env)->hf_lz_op = (OPN) + 1;                                           \
    (env)->hf_lz_in[0] = in_[0];                                           \
    (env)->hf_lz_in[1] = in_[1];                                           \
    (env)->hf_lz_in[2] = in_[2];                                           \
} while (0)
#define HF_NEG(x) ((x) ^ (1ull << 63))

HF_ARITH(FADD, HF_FADD, HF_P2, HF_A2, HF_I2, 2, hf_lz_add(a, b, false, &lres),
         hf_add(a, b, false, &fres, &ix), do_FADD(env, a, b, ra))
HF_ARITH(FADDS, HF_FADDS, HF_P2, HF_A2, HF_I2, 2, hf_lz_add(a, b, true, &lres),
         hf_add(a, b, true, &fres, &ix), do_FADDS(env, a, b, ra))
HF_ARITH(FSUB, HF_FSUB, HF_P2, HF_A2, HF_I2, 2,
         hf_lz_add(a, HF_NEG(b), false, &lres),
         hf_add(a, HF_NEG(b), false, &fres, &ix), do_FSUB(env, a, b, ra))
HF_ARITH(FSUBS, HF_FSUBS, HF_P2, HF_A2, HF_I2, 2,
         hf_lz_add(a, HF_NEG(b), true, &lres),
         hf_add(a, HF_NEG(b), true, &fres, &ix), do_FSUBS(env, a, b, ra))
HF_ARITH(FMUL, HF_FMUL, HF_P2, HF_A2, HF_I2, 2, hf_lz_mul(a, b, false, &lres),
         hf_mul(a, b, false, &fres, &ix), do_FMUL(env, a, b, ra))
HF_ARITH(FMULS, HF_FMULS, HF_P2, HF_A2, HF_I2, 2, hf_lz_mul(a, b, true, &lres),
         hf_mul(a, b, true, &fres, &ix), do_FMULS(env, a, b, ra))
HF_ARITH(FDIV, HF_FDIV, HF_P2, HF_A2, HF_I2, 2, hf_lz_div(a, b, false, &lres),
         hf_div(a, b, false, &fres, &ix), do_FDIV(env, a, b, ra))
HF_ARITH(FDIVS, HF_FDIVS, HF_P2, HF_A2, HF_I2, 2, hf_lz_div(a, b, true, &lres),
         hf_div(a, b, true, &fres, &ix), do_FDIVS(env, a, b, ra))

#define HF_MADD(NAME, OPN, NEGC, NEGR, FLGS)                               \
HF_ARITH(NAME, OPN, HF_P3, HF_A3, HF_I3, 3,                                       \
         hf_lz_madd(a, b, NEGC ? HF_NEG(c) : c, NEGR, false, &lres),       \
         hf_madd(a, b, NEGC ? HF_NEG(c) : c, NEGR, false, &fres, &ix),     \
         do_fmadd(env, a, b, c, FLGS, ra))                                 \
HF_ARITH(NAME##S, OPN##S, HF_P3, HF_A3, HF_I3, 3,                                 \
         hf_lz_madd(a, b, NEGC ? HF_NEG(c) : c, NEGR, true, &lres),        \
         hf_madd(a, b, NEGC ? HF_NEG(c) : c, NEGR, true, &fres, &ix),      \
         do_fmadds(env, a, b, c, FLGS, ra))

HF_MADD(FMADD, HF_FMADD, 0, 0, MADD_FLGS)
HF_MADD(FMSUB, HF_FMSUB, 1, 0, MSUB_FLGS)
HF_MADD(FNMADD, HF_FNMADD, 0, 1, NMADD_FLGS)
HF_MADD(FNMSUB, HF_FNMSUB, 1, 1, NMSUB_FLGS)

/* frsp: round to single */
HF_TARGET static inline bool hf_frsp(uint64_t a, uint64_t *res, bool *ix)
{
    *ix = false;
    return hf_fin32(hf_d(a), ix, res);
}

/* fctiw (round to nearest) and fctiwz (toward zero), |a| < 2^30 / 2^31 */
HF_TARGET static inline bool hf_fctiw(uint64_t a, bool trunc, uint64_t *res,
                                      bool *ix)
{
    uint64_t e = (a >> 52) & 0x7ff;
    double x = hf_d(a), y;
    int32_t t;

    if (!(a << 1)) {
        *res = 0;
        *ix = false;
        return true;
    }
    if (e == 0 || e >= 1023 + (trunc ? 31 : 30)) {
        return false;
    }
    if (trunc) {
        t = (int32_t)x;
        y = t;
    } else {
        /* round to an integer in the current (nearest) mode */
        const double magic = 6755399441055744.0; /* 1.5 * 2^52 */
        y = x + magic;
        HF_OPAQUE(y);
        y = y - magic;
        t = (int32_t)y;
    }
    *ix = y != x;
    *res = (uint64_t)(int64_t)t;
    return true;
}

#define HF_CONVERT(NAME, OPN, FAST, SLOW, FPRF)                            \
HF_TARGET void helper_HF_##NAME(CPUPPCState *env, uint64_t a,             \
                                uint32_t frt)                              \
{                                                                          \
    uintptr_t ra = GETPC();                                                \
    uint64_t res, fres = 0;                                                \
    bool ix = false, fast = false;                                                 \
                                                                           \
    if (hf_env_ok(env) && (FAST)) {                                        \
        if (likely(celeritas_hf_mode == 1)) {                              \
            hf_lz_resolve(env);                                            \
            *cpu_fpr_ptr(env, frt) = fres;                                 \
            env->fpscr = hf_fpscr(env->fpscr, fres, ix, FPRF);             \
            set_float_exception_flags(ix ? float_flag_inexact : 0,         \
                                      &env->fp_status);                    \
            return;                                                        \
        }                                                                  \
        fast = true;                                                       \
    }                                                                      \
    celeritas_fpscr_sync(env);                                             \
    if (fast) {                                                            \
        hf_stat_fast[OPN]++;                                               \
    } else if (celeritas_hf_mode == 2) {                                   \
        hf_stat_slow[OPN]++;                                               \
    }                                                                      \
    {                                                                      \
        uint64_t ffpscr = hf_fpscr(env->fpscr, fres, ix, FPRF);            \
        int sflags;                                                        \
        set_float_exception_flags(0, &env->fp_status);                     \
        res = (SLOW);                                                      \
        *cpu_fpr_ptr(env, frt) = res;                                      \
        if (FPRF) {                                                        \
            helper_compute_fprf_float64(env, res);                         \
        }                                                                  \
        do_float_check_status(env, true, ra);                              \
        sflags = get_float_exception_flags(&env->fp_status);               \
        if (fast && (res != fres || env->fpscr != ffpscr ||                \
                     sflags != (ix ? float_flag_inexact : 0))) {           \
            uint64_t in[1] = { a };                                        \
            hf_mismatch(env, OPN, in, 1, fres, ffpscr,                     \
                        ix ? float_flag_inexact : 0,                       \
                        res, env->fpscr, sflags);                          \
        }                                                                  \
    }                                                                      \
}

HF_CONVERT(FRSP, HF_FRSP, hf_frsp(a, &fres, &ix), do_frsp(env, a, ra), true)
HF_CONVERT(FCTIW, HF_FCTIW, hf_fctiw(a, false, &fres, &ix),
           do_FCTIW(env, a, ra), false)
HF_CONVERT(FCTIWZ, HF_FCTIWZ, hf_fctiw(a, true, &fres, &ix),
           do_FCTIWZ(env, a, ra), false)

/* fcmpu: neither input NaN or denormal */
static inline bool hf_cmp_ok(uint64_t x)
{
    uint64_t e = (x >> 52) & 0x7ff;
    return e == 0 ? !(x << 1) : e != 0x7ff || !(x << 12);
}

void helper_HF_FCMPU(CPUPPCState *env, uint64_t a, uint64_t b, uint32_t bf)
{
    uintptr_t ra = GETPC();
    uint64_t ffpscr = 0;
    uint32_t fcrf = 0;
    bool fast = false;

    if (hf_env_ok(env) && hf_cmp_ok(a) && hf_cmp_ok(b)) {
        double x = hf_d(a), y = hf_d(b);

        fcrf = x < y ? 0x08 : x > y ? 0x04 : 0x02;
        ffpscr = (env->fpscr & ~(FP_FPCC | FP_FI)) |
                 ((uint64_t)fcrf << FPSCR_FPCC);
        if (likely(celeritas_hf_mode == 1)) {
            if (unlikely(env->hf_lz_op)) {
                hf_lz_resolve(env);
                ffpscr = (env->fpscr & ~(FP_FPCC | FP_FI)) |
                         ((uint64_t)fcrf << FPSCR_FPCC);
            }
            env->fpscr = ffpscr;
            env->crf[bf] = fcrf;
            set_float_exception_flags(0, &env->fp_status);
            return;
        }
        fast = true;
    }
    celeritas_fpscr_sync(env);
    if (fast) {
        hf_stat_fast[HF_FCMPU]++;
    } else if (celeritas_hf_mode == 2) {
        hf_stat_slow[HF_FCMPU]++;
    }
    set_float_exception_flags(0, &env->fp_status);
    do_fcmpu(env, a, b, bf, ra);
    do_float_check_status(env, true, ra);
    if (fast && (env->crf[bf] != fcrf || env->fpscr != ffpscr ||
                 get_float_exception_flags(&env->fp_status))) {
        uint64_t in[2] = { a, b };
        hf_mismatch(env, HF_FCMPU, in, 2, fcrf, ffpscr, 0, env->crf[bf],
                    env->fpscr, get_float_exception_flags(&env->fp_status));
    }
}

/* CELERITAS_FPCONV=check: inline lfs/stfs conversion against the helper */
void helper_fpconv_check(uint64_t got, uint64_t ref, uint32_t store,
                         uint32_t unused)
{
    static uint64_t n;

    if (got != ref) {
        fprintf(stderr, "celeritas fpconv check: %s differs: inline %016"
                PRIx64 " helper %016" PRIx64 "\n",
                store ? "stfs" : "lfs", got, ref);
        abort();
    }
    if (!(++n & ((1u << 28) - 1))) {
        fprintf(stderr, "celeritas fpconv check: %" PRIu64 " M ok\n",
                n >> 20);
    }
}

/* the double result of opn is exactly halfway between two singles */
HF_TARGET static bool hf_lz_halfway(int opn, uint64_t a, uint64_t b,
                                    uint64_t c)
{
    double x = hf_d(a), y = hf_d(b), r;

    switch (opn & ~1) {
    case HF_FADD:
        r = x + y;
        break;
    case HF_FSUB:
        r = x - y;
        break;
    case HF_FMUL:
        r = x * y;
        break;
    case HF_FDIV:
        r = x / y;
        break;
    case HF_FMSUB:
    case HF_FNMSUB:
        r = __builtin_fma(x, y, -hf_d(c));
        break;
    default:
        r = __builtin_fma(x, y, hf_d(c));
        break;
    }
    return (hf_u(r) & 0x1fffffff) == 0x10000000;
}

/* the lazy path of operation opn, as the helper takes it */
HF_TARGET static bool hf_lz_by_op(int opn, uint64_t a, uint64_t b,
                                  uint64_t c, uint64_t *res)
{
    bool s = opn & 1;

    switch (opn & ~1) {
    case HF_FADD:
        return hf_lz_add(a, b, s, res);
    case HF_FSUB:
        return hf_lz_add(a, HF_NEG(b), s, res);
    case HF_FMUL:
        return hf_lz_mul(a, b, s, res);
    case HF_FDIV:
        return hf_lz_div(a, b, s, res);
    case HF_FMADD:
        return hf_lz_madd(a, b, c, false, s, res);
    case HF_FMSUB:
        return hf_lz_madd(a, b, HF_NEG(c), false, s, res);
    case HF_FNMADD:
        return hf_lz_madd(a, b, c, true, s, res);
    case HF_FNMSUB:
        return hf_lz_madd(a, b, HF_NEG(c), true, s, res);
    }
    g_assert_not_reached();
}

/*
 * CELERITAS_HF_INLINE=check: called by the inline path before its stores
 * (taken, with its result) or at the start of its slow path. An inline
 * operation must be one the helper takes lazily with the same result; an
 * operation the inline path leaves to the helper may be lazy there only
 * for a zero input or a halfway single (both left out of the inline path).
 */
static uint64_t hf_istat_taken[HF_OP_COUNT], hf_istat_zero[HF_OP_COUNT],
    hf_istat_half[HF_OP_COUNT], hf_istat_other[HF_OP_COUNT],
    hf_istat_eager[HF_OP_COUNT], hf_istat_bad;

static void hf_print_istats(void)
{
    int i;

    fprintf(stderr, "celeritas hardfloat inline check: %s\n",
            hf_istat_bad ? "DIFFERENCES" : "no differences");
    for (i = 0; i < HF_OP_COUNT; i++) {
        uint64_t n = hf_istat_taken[i] + hf_istat_zero[i] +
                     hf_istat_half[i] + hf_istat_other[i] + hf_istat_eager[i];
        if (n) {
            fprintf(stderr, "  %-8s %11" PRIu64 " inline, helper lazy: "
                    "%" PRIu64 " zero, %" PRIu64 " halfway, %" PRIu64
                    " other; %" PRIu64 " eager\n", hf_op_names[i],
                    hf_istat_taken[i], hf_istat_zero[i], hf_istat_half[i],
                    hf_istat_other[i], hf_istat_eager[i]);
        }
    }
}

HF_TARGET void helper_HF_ICHK(CPUPPCState *env, uint32_t op, uint64_t a,
                              uint64_t b, uint64_t c, uint64_t res)
{
    int opn = op & 0xff;
    bool taken = op >> 8;
    uint64_t lres = 0;
    bool lazy = hf_lz_ok(env) && hf_lz_by_op(opn, a, b, c, &lres);

    if (taken) {
        hf_istat_taken[opn]++;
        if (!lazy || lres != res) {
            hf_istat_bad++;
            fprintf(stderr, "celeritas inline %s: a %016" PRIx64 " b %016"
                    PRIx64 " c %016" PRIx64 " inline %016" PRIx64
                    " helper %s %016" PRIx64 " fpscr %08x\n",
                    hf_op_names[opn], a, b, c, res, lazy ? "lazy" : "eager",
                    lres, (unsigned)env->fpscr);
        }
    } else if (!lazy) {
        hf_istat_eager[opn]++;
    } else if (!(a << 1) || !(b << 1) || (opn >= HF_FMADD && !(c << 1))) {
        hf_istat_zero[opn]++;
    } else if ((opn & 1) && hf_lz_halfway(opn, a, b, c)) {
        hf_istat_half[opn]++;
    } else {
        hf_istat_other[opn]++;
    }
}

/*
 * Celeritas: bit 1 of a block's cs_base (ppc_get_tb_cpu_state). Set, the
 * block is translated with out-of-line slow paths and the FPRs as TCG
 * globals (translate/fp-impl.c.inc, gen_hf_ool_paths): every inline
 * operation may then take the lazy path, and no helper an inline
 * operation's slow path calls can raise an exception (no exception is
 * enabled). Instructions that write the FPSCR end their block, so the
 * bit holds for the whole block.
 */
bool celeritas_hf_ool_state(CPUPPCState *env)
{
    return celeritas_hardfloat_mode() == 1 && celeritas_hf_ool &&
           !(env->insns_flags2 & PPC2_VSX) && hf_lz_ok(env);
}

/*
 * Celeritas: an out-of-line slow path that may fault (stfs of a value that
 * needs the conversion helper) runs its instruction again as a one
 * instruction block, which has the usual inline slow paths. NIP is set.
 */
void helper_HF_STEP(CPUPPCState *env)
{
    CPUState *cs = env_cpu(env);

    cs->cflags_next_tb = (cs->tcg_cflags & ~CF_COUNT_MASK) | 1;
    cpu_loop_exit(cs);
}

/* CELERITAS_HF_OOL=debug: a block with cs_base bit 1 entered in another state */
void helper_HF_OOLCHK(CPUPPCState *env, uint32_t pc)
{
    static int n;

    if (!hf_lz_ok(env) && n++ < 20) {
        fprintf(stderr, "celeritas ool: block %08x entered with fpscr %08x "
                "exception_index %d nip %08x\n", pc, (uint32_t)env->fpscr,
                env_cpu(env)->exception_index, (uint32_t)env->nip);
        qemu_log("celeritas ool: block %08x entered with fpscr %08x\n", pc,
                 (uint32_t)env->fpscr);
    }
}
