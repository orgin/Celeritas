/*
 * Celeritas: AltiVec integer helpers with host vector code.
 *
 * The instructions below are out-of-line helpers in standard QEMU (scalar
 * loops over the elements); they are common in AltiVec code: multiply-high
 * with saturation (vmhaddshs, vmhraddshs: audio, IDCT), multiply-low-add
 * (vmladduhm), even/odd multiplies (vmule*, vmulo*: blending, filters),
 * merges and packs (format conversion), averages (motion compensation)
 * and vmsumshm (dot products). Here they are written once with the
 * compiler's generic vector types, which become SSE on x86-64 and NEON on
 * AArch64; the results are the same integers (modulo or saturating
 * arithmetic, VSCR[SAT] set when any element saturated).
 *
 * Element order: QEMU keeps a vector in host byte order, so on a
 * little-endian host big-endian element i is host element n-1-i. The even
 * byte of a big-endian halfword is its host high byte, the high half of a
 * big-endian vector (merge-high) is the host's upper half, and a pack puts
 * the second operand into the host's lower half. Big-endian hosts use the
 * standard helpers. The code uses baseline instructions only (SSE2 on
 * x86-64). CELERITAS_VMX_INLINE=0 runs the standard helpers;
 * CELERITAS_VMX_INLINE=check runs both and aborts on a difference.
 *
 * tests/celeritas-vmx/vinttest.c compares every helper with the standard
 * one on many millions of vectors.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#if !HOST_BIG_ENDIAN && (defined(__x86_64__) || defined(__aarch64__)) && !defined(CELERITAS_NO_VINT_HOST) && \
    (defined(__clang__) || __GNUC__ >= 12)
#define VINT_HOST 1
#endif

#ifdef VINT_HOST

/*
 * Baseline instructions only (SSE2 on x86-64): the functions inline into
 * the helpers, and no run-time check is needed.
 */
#define VINT_TARGET inline __attribute__((always_inline))

typedef int8_t vi_s8 __attribute__((vector_size(16)));
typedef uint8_t vi_u8 __attribute__((vector_size(16)));
typedef int16_t vi_s16 __attribute__((vector_size(16)));
typedef uint16_t vi_u16 __attribute__((vector_size(16)));
typedef int32_t vi_s32 __attribute__((vector_size(16)));
typedef uint32_t vi_u32 __attribute__((vector_size(16)));
typedef uint8_t vi_u8x8 __attribute__((vector_size(8)));
typedef int8_t vi_s8x8 __attribute__((vector_size(8)));
typedef uint16_t vi_u16x4 __attribute__((vector_size(8)));
typedef int16_t vi_s16x4 __attribute__((vector_size(8)));

#define VI_LD(type, p) ({ type v_; memcpy(&v_, (p), 16); v_; })
#define VI_ST(p, v) memcpy((p), &(v), 16)

/* 0 off, 1 on, 2 check; -1 not decided */
int celeritas_vint_mode = -1;
#define vint_mode celeritas_vint_mode

static int vint_init_mode(void)
{
    {
        const char *e = getenv("CELERITAS_VMX_INLINE");
        int m = 1;

        if (e && *e == '0') {
            m = 0;
        } else if (e && !strcmp(e, "check")) {
            m = 2;
        }
        vint_mode = m;
    }
    return vint_mode;
}

static inline int vint_get_mode(void)
{
    return likely(vint_mode >= 0) ? vint_mode : vint_init_mode();
}

/*
 * Only 128-bit vectors: wider generic vectors are split by the compiler,
 * and their compares end up as scalar code without AVX2.
 */
static inline bool vint_any(vi_s32 m)
{
    uint64_t w[2];
    memcpy(w, &m, 16);
    return (w[0] | w[1]) != 0;
}

/* the low (n = 0) or high (n = 1) four int16 lanes as int32 */
#define VI_WIDEN16(v, n) __builtin_convertvector(__builtin_shufflevector((v), (v), \
                             4 * (n), 4 * (n) + 1, 4 * (n) + 2, 4 * (n) + 3), vi_s32)

/* saturate two vectors of int32 to eight int16 (lo first), reporting saturation */
static VINT_TARGET vi_s16 vint_sat16(vi_s32 lo, vi_s32 hi, bool *sat)
{
    vi_s32 max = { 32767, 32767, 32767, 32767 }, min = { -32768, -32768, -32768, -32768 };
    vi_s32 lh = lo > max, ll = lo < min, hh = hi > max, hl = hi < min;
    *sat = vint_any(lh | ll | hh | hl);
    lo = (lo & ~lh) | (max & lh);
    lo = (lo & ~ll) | (min & ll);
    hi = (hi & ~hh) | (max & hh);
    hi = (hi & ~hl) | (min & hl);
    vi_s16x4 nl = __builtin_convertvector(lo, vi_s16x4);
    vi_s16x4 nh = __builtin_convertvector(hi, vi_s16x4);
    return __builtin_shufflevector(nl, nh, 0, 1, 2, 3, 4, 5, 6, 7);
}

/* ---- the host versions */

static VINT_TARGET bool vint_mhadd(ppc_avr_t *r, const ppc_avr_t *a,
                                   const ppc_avr_t *b, const ppc_avr_t *c,
                                   bool round)
{
    vi_s16 x = VI_LD(vi_s16, a), y = VI_LD(vi_s16, b), z = VI_LD(vi_s16, c);
    vi_s32 pl = VI_WIDEN16(x, 0) * VI_WIDEN16(y, 0);
    vi_s32 ph = VI_WIDEN16(x, 1) * VI_WIDEN16(y, 1);
    bool sat;

    if (round) {
        pl += 0x4000;
        ph += 0x4000;
    }
    vi_s16 v = vint_sat16(VI_WIDEN16(z, 0) + (pl >> 15), VI_WIDEN16(z, 1) + (ph >> 15), &sat);
    VI_ST(r, v);
    return sat;
}

static VINT_TARGET void vint_mladduhm(ppc_avr_t *r, const ppc_avr_t *a,
                                      const ppc_avr_t *b, const ppc_avr_t *c)
{
    vi_u16 v = VI_LD(vi_u16, a) * VI_LD(vi_u16, b) + VI_LD(vi_u16, c);
    VI_ST(r, v);
}

static VINT_TARGET void vint_msumshm(ppc_avr_t *r, const ppc_avr_t *a,
                                     const ppc_avr_t *b, const ppc_avr_t *c)
{
    vi_s16 x = VI_LD(vi_s16, a), y = VI_LD(vi_s16, b);
    vi_s32 pl = VI_WIDEN16(x, 0) * VI_WIDEN16(y, 0);
    vi_s32 ph = VI_WIDEN16(x, 1) * VI_WIDEN16(y, 1);
    vi_s32 v = __builtin_shufflevector(pl, ph, 0, 2, 4, 6) +
               __builtin_shufflevector(pl, ph, 1, 3, 5, 7) + VI_LD(vi_s32, c);
    VI_ST(r, v);
}

enum { VMUL_EUB, VMUL_OUB, VMUL_ESB, VMUL_OSB, VMUL_EUH, VMUL_OUH, VMUL_ESH, VMUL_OSH };

static VINT_TARGET void vint_mul(int op, ppc_avr_t *r, const ppc_avr_t *a,
                                 const ppc_avr_t *b)
{
    switch (op) {
    case VMUL_EUB: {
        vi_u16 v = (VI_LD(vi_u16, a) >> 8) * (VI_LD(vi_u16, b) >> 8);
        VI_ST(r, v);
        break;
    }
    case VMUL_OUB: {
        vi_u16 v = (VI_LD(vi_u16, a) & 0xff) * (VI_LD(vi_u16, b) & 0xff);
        VI_ST(r, v);
        break;
    }
    case VMUL_ESB: {
        vi_s16 v = (VI_LD(vi_s16, a) >> 8) * (VI_LD(vi_s16, b) >> 8);
        VI_ST(r, v);
        break;
    }
    case VMUL_OSB: {
        vi_s16 v = ((vi_s16)(VI_LD(vi_u16, a) << 8) >> 8) *
                   ((vi_s16)(VI_LD(vi_u16, b) << 8) >> 8);
        VI_ST(r, v);
        break;
    }
    case VMUL_EUH: {
        vi_u32 v = (VI_LD(vi_u32, a) >> 16) * (VI_LD(vi_u32, b) >> 16);
        VI_ST(r, v);
        break;
    }
    case VMUL_OUH: {
        vi_u32 v = (VI_LD(vi_u32, a) & 0xffff) * (VI_LD(vi_u32, b) & 0xffff);
        VI_ST(r, v);
        break;
    }
    case VMUL_ESH: {
        vi_s32 v = (VI_LD(vi_s32, a) >> 16) * (VI_LD(vi_s32, b) >> 16);
        VI_ST(r, v);
        break;
    }
    default: { /* VMUL_OSH */
        vi_s32 v = ((vi_s32)(VI_LD(vi_u32, a) << 16) >> 16) *
                   ((vi_s32)(VI_LD(vi_u32, b) << 16) >> 16);
        VI_ST(r, v);
        break;
    }
    }
}

enum { VMRG_HB, VMRG_LB, VMRG_HH, VMRG_LH, VMRG_HW, VMRG_LW };

static VINT_TARGET void vint_mrg(int op, ppc_avr_t *r, const ppc_avr_t *a,
                                 const ppc_avr_t *b)
{
    switch (op) {
    case VMRG_HB: {
        vi_u8 x = VI_LD(vi_u8, b), y = VI_LD(vi_u8, a);
        vi_u8 v = __builtin_shufflevector(x, y, 8, 24, 9, 25, 10, 26, 11, 27,
                                          12, 28, 13, 29, 14, 30, 15, 31);
        VI_ST(r, v);
        break;
    }
    case VMRG_LB: {
        vi_u8 x = VI_LD(vi_u8, b), y = VI_LD(vi_u8, a);
        vi_u8 v = __builtin_shufflevector(x, y, 0, 16, 1, 17, 2, 18, 3, 19,
                                          4, 20, 5, 21, 6, 22, 7, 23);
        VI_ST(r, v);
        break;
    }
    case VMRG_HH: {
        vi_u16 x = VI_LD(vi_u16, b), y = VI_LD(vi_u16, a);
        vi_u16 v = __builtin_shufflevector(x, y, 4, 12, 5, 13, 6, 14, 7, 15);
        VI_ST(r, v);
        break;
    }
    case VMRG_LH: {
        vi_u16 x = VI_LD(vi_u16, b), y = VI_LD(vi_u16, a);
        vi_u16 v = __builtin_shufflevector(x, y, 0, 8, 1, 9, 2, 10, 3, 11);
        VI_ST(r, v);
        break;
    }
    case VMRG_HW: {
        vi_u32 x = VI_LD(vi_u32, b), y = VI_LD(vi_u32, a);
        vi_u32 v = __builtin_shufflevector(x, y, 2, 6, 3, 7);
        VI_ST(r, v);
        break;
    }
    default: { /* VMRG_LW */
        vi_u32 x = VI_LD(vi_u32, b), y = VI_LD(vi_u32, a);
        vi_u32 v = __builtin_shufflevector(x, y, 0, 4, 1, 5);
        VI_ST(r, v);
        break;
    }
    }
}

enum { VPK_SHSS, VPK_SHUS, VPK_UHUS, VPK_UHUM, VPK_SWSS, VPK_SWUS, VPK_UWUS, VPK_UWUM };

/* packs: the host's lower half from b, the upper half from a */
static VINT_TARGET bool vint_pk(int op, ppc_avr_t *r, const ppc_avr_t *a,
                                const ppc_avr_t *b)
{
    bool sat = false;

    if (op <= VPK_UHUM) {
        /* 16 -> 8 bits: both operands as 16 int32 lanes would be 64 bytes;
         * clamp in 16-bit lanes instead */
        vi_s16 x = VI_LD(vi_s16, b), y = VI_LD(vi_s16, a), lo, hi, mx, my;
        switch (op) {
        case VPK_SHSS:
            lo = (vi_s16){ -128, -128, -128, -128, -128, -128, -128, -128 };
            hi = (vi_s16){ 127, 127, 127, 127, 127, 127, 127, 127 };
            break;
        case VPK_SHUS:
            lo = (vi_s16){ 0 };
            hi = (vi_s16){ 255, 255, 255, 255, 255, 255, 255, 255 };
            break;
        default:
            break;
        }
        if (op == VPK_UHUS) {
            vi_u16 ux = (vi_u16)x, uy = (vi_u16)y;
            vi_s16 cx = (vi_s16)(ux > 255), cy = (vi_s16)(uy > 255);
            sat = vint_any((vi_s32)(cx | cy));
            x = (x & ~cx) | (255 & cx);
            y = (y & ~cy) | (255 & cy);
        } else if (op != VPK_UHUM) {
            mx = (x < lo) | (x > hi);
            my = (y < lo) | (y > hi);
            sat = vint_any((vi_s32)(mx | my));
            x = (vi_s16)((x & ~(x < lo)) | (lo & (x < lo)));
            x = (vi_s16)((x & ~(x > hi)) | (hi & (x > hi)));
            y = (vi_s16)((y & ~(y < lo)) | (lo & (y < lo)));
            y = (vi_s16)((y & ~(y > hi)) | (hi & (y > hi)));
        }
        vi_u8x8 nx = __builtin_convertvector((vi_u16)x, vi_u8x8);
        vi_u8x8 ny = __builtin_convertvector((vi_u16)y, vi_u8x8);
        vi_u8 v = __builtin_shufflevector(nx, ny, 0, 1, 2, 3, 4, 5, 6, 7,
                                          8, 9, 10, 11, 12, 13, 14, 15);
        VI_ST(r, v);
    } else {
        vi_s32 x = VI_LD(vi_s32, b), y = VI_LD(vi_s32, a), lo = { 0 }, hi = { 0 };
        switch (op) {
        case VPK_SWSS:
            lo = (vi_s32){ -32768, -32768, -32768, -32768 };
            hi = (vi_s32){ 32767, 32767, 32767, 32767 };
            break;
        case VPK_SWUS:
            hi = (vi_s32){ 65535, 65535, 65535, 65535 };
            break;
        default:
            break;
        }
        if (op == VPK_UWUS) {
            vi_u32 ux = (vi_u32)x, uy = (vi_u32)y;
            vi_s32 cx = (vi_s32)(ux > 65535), cy = (vi_s32)(uy > 65535);
            vi_s32 m = cx | cy;
            uint64_t w[2];
            memcpy(w, &m, 16);
            sat = (w[0] | w[1]) != 0;
            x = (x & ~cx) | (65535 & cx);
            y = (y & ~cy) | (65535 & cy);
        } else if (op != VPK_UWUM) {
            vi_s32 m = (x < lo) | (x > hi) | (y < lo) | (y > hi);
            uint64_t w[2];
            memcpy(w, &m, 16);
            sat = (w[0] | w[1]) != 0;
            x = (x & ~(x < lo)) | (lo & (x < lo));
            x = (x & ~(x > hi)) | (hi & (x > hi));
            y = (y & ~(y < lo)) | (lo & (y < lo));
            y = (y & ~(y > hi)) | (hi & (y > hi));
        }
        vi_u16x4 nx = __builtin_convertvector((vi_u32)x, vi_u16x4);
        vi_u16x4 ny = __builtin_convertvector((vi_u32)y, vi_u16x4);
        vi_u16 v = __builtin_shufflevector(nx, ny, 0, 1, 2, 3, 4, 5, 6, 7);
        VI_ST(r, v);
    }
    return sat;
}

static VINT_TARGET void vint_pkpx(ppc_avr_t *r, const ppc_avr_t *a,
                                  const ppc_avr_t *b)
{
    vi_u32 x = VI_LD(vi_u32, b), y = VI_LD(vi_u32, a);
    x = ((x >> 9) & 0xfc00) | ((x >> 6) & 0x3e0) | ((x >> 3) & 0x1f);
    y = ((y >> 9) & 0xfc00) | ((y >> 6) & 0x3e0) | ((y >> 3) & 0x1f);
    vi_u16x4 nx = __builtin_convertvector(x, vi_u16x4);
    vi_u16x4 ny = __builtin_convertvector(y, vi_u16x4);
    vi_u16 v = __builtin_shufflevector(nx, ny, 0, 1, 2, 3, 4, 5, 6, 7);
    VI_ST(r, v);
}

enum { VAVG_UB, VAVG_SB, VAVG_UH, VAVG_SH };

/* (a + b + 1) >> 1 without widening: (a | b) - ((a ^ b) >> 1) */
static VINT_TARGET void vint_avg(int op, ppc_avr_t *r, const ppc_avr_t *a,
                                 const ppc_avr_t *b)
{
    switch (op) {
    case VAVG_UB: {
        vi_u8 x = VI_LD(vi_u8, a), y = VI_LD(vi_u8, b), v = (x | y) - ((x ^ y) >> 1);
        VI_ST(r, v);
        break;
    }
    case VAVG_SB: {
        vi_s8 x = VI_LD(vi_s8, a), y = VI_LD(vi_s8, b), v = (x | y) - ((x ^ y) >> 1);
        VI_ST(r, v);
        break;
    }
    case VAVG_UH: {
        vi_u16 x = VI_LD(vi_u16, a), y = VI_LD(vi_u16, b), v = (x | y) - ((x ^ y) >> 1);
        VI_ST(r, v);
        break;
    }
    default: { /* VAVG_SH */
        vi_s16 x = VI_LD(vi_s16, a), y = VI_LD(vi_s16, b), v = (x | y) - ((x ^ y) >> 1);
        VI_ST(r, v);
        break;
    }
    }
}

static G_NORETURN void vint_mismatch(const char *name, const ppc_avr_t *a,
                                     const ppc_avr_t *b, const ppc_avr_t *c,
                                     const ppc_avr_t *fast, const ppc_avr_t *soft,
                                     int sat_fast, int sat_soft)
{
    fprintf(stderr, "celeritas vmx check: %s differs\n", name);
    for (int i = 0; i < 4; i++) {
        fprintf(stderr, "  [%d] a %08x b %08x c %08x: host %08x standard %08x\n", i,
                a->u32[i], b->u32[i], c ? c->u32[i] : 0, fast->u32[i], soft->u32[i]);
    }
    fprintf(stderr, "  SAT host %d standard %d\n", sat_fast, sat_soft);
    abort();
}

#define VINT_MODE() vint_get_mode()

#else /* !VINT_HOST */

#define VINT_MODE() 0
#define vint_mhadd(r, a, b, c, round) false
#define vint_mladduhm(r, a, b, c) do { } while (0)
#define vint_msumshm(r, a, b, c) do { } while (0)
#define vint_mul(op, r, a, b) do { } while (0)
#define vint_mrg(op, r, a, b) do { } while (0)
#define vint_pk(op, r, a, b) false
#define vint_pkpx(r, a, b) do { } while (0)
#define vint_avg(op, r, a, b) do { } while (0)
static G_NORETURN void vint_mismatch(const char *name, const ppc_avr_t *a,
                                     const ppc_avr_t *b, const ppc_avr_t *c,
                                     const ppc_avr_t *fast, const ppc_avr_t *soft,
                                     int sat_fast, int sat_soft)
{
    abort(); /* not reached: VINT_MODE() is 0 */
}

#endif /* VINT_HOST */

/* ---- the helpers */

/* no-SAT helpers with two inputs: CALL computes t from a and b */
/*
 * The host versions load all inputs before they store, so they may write
 * r directly even when it is a or b; check mode writes a temporary.
 */
#define VINT_HELPER2(name, soft, fn, ...)                                      \
void HELPER(name)(ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b)                   \
{                                                                              \
    int m = VINT_MODE();                                                       \
    if (likely(m == 1)) {                                                      \
        fn(__VA_ARGS__ r, a, b);                                               \
        return;                                                                \
    }                                                                          \
    if (m == 2) {                                                              \
        ppc_avr_t t, a0 = *a, b0 = *b;                                         \
        fn(__VA_ARGS__ &t, a, b);                                              \
        soft(r, a, b);                                                         \
        if (memcmp(&t, r, 16)) {                                               \
            vint_mismatch(#name, &a0, &b0, NULL, &t, r, 0, 0);                 \
        }                                                                      \
        return;                                                                \
    }                                                                          \
    soft(r, a, b);                                                             \
}
VINT_HELPER2(VMULEUB, vsoft_VMULEUB, vint_mul, VMUL_EUB,)
VINT_HELPER2(VMULOUB, vsoft_VMULOUB, vint_mul, VMUL_OUB,)
VINT_HELPER2(VMULESB, vsoft_VMULESB, vint_mul, VMUL_ESB,)
VINT_HELPER2(VMULOSB, vsoft_VMULOSB, vint_mul, VMUL_OSB,)
VINT_HELPER2(VMULEUH, vsoft_VMULEUH, vint_mul, VMUL_EUH,)
VINT_HELPER2(VMULOUH, vsoft_VMULOUH, vint_mul, VMUL_OUH,)
VINT_HELPER2(VMULESH, vsoft_VMULESH, vint_mul, VMUL_ESH,)
VINT_HELPER2(VMULOSH, vsoft_VMULOSH, vint_mul, VMUL_OSH,)
VINT_HELPER2(VMRGHB, vsoft_vMRGHB, vint_mrg, VMRG_HB,)
VINT_HELPER2(VMRGLB, vsoft_vMRGLB, vint_mrg, VMRG_LB,)
VINT_HELPER2(VMRGHH, vsoft_vMRGHH, vint_mrg, VMRG_HH,)
VINT_HELPER2(VMRGLH, vsoft_vMRGLH, vint_mrg, VMRG_LH,)
VINT_HELPER2(VMRGHW, vsoft_vMRGHW, vint_mrg, VMRG_HW,)
VINT_HELPER2(VMRGLW, vsoft_vMRGLW, vint_mrg, VMRG_LW,)
VINT_HELPER2(VPKPX, vsoft_vpkpx, vint_pkpx)

/* not changed: the doubleword multiplies of later ISAs */
void HELPER(VMULESW)(ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b) { vsoft_VMULESW(r, a, b); }
void HELPER(VMULOSW)(ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b) { vsoft_VMULOSW(r, a, b); }
void HELPER(VMULEUW)(ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b) { vsoft_VMULEUW(r, a, b); }
void HELPER(VMULOUW)(ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b) { vsoft_VMULOUW(r, a, b); }

/* gvec out-of-line helpers (desc unused) */
#define VINT_HELPER_AVG(name, op)                                              \
void HELPER(name)(ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b, uint32_t v)       \
{                                                                              \
    int m = VINT_MODE();                                                       \
    if (likely(m == 1)) {                                                      \
        vint_avg(op, r, a, b);                                                 \
        return;                                                                \
    }                                                                          \
    if (m == 2) {                                                              \
        ppc_avr_t t, a0 = *a, b0 = *b;                                         \
        vint_avg(op, &t, a, b);                                                \
        vsoft_##name(r, a, b, v);                                              \
        if (memcmp(&t, r, 16)) {                                               \
            vint_mismatch(#name, &a0, &b0, NULL, &t, r, 0, 0);                 \
        }                                                                      \
        return;                                                                \
    }                                                                          \
    vsoft_##name(r, a, b, v);                                                  \
}
VINT_HELPER_AVG(VAVGUB, VAVG_UB)
VINT_HELPER_AVG(VAVGSB, VAVG_SB)
VINT_HELPER_AVG(VAVGUH, VAVG_UH)
VINT_HELPER_AVG(VAVGSH, VAVG_SH)
void HELPER(VAVGUW)(ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b, uint32_t v) { vsoft_VAVGUW(r, a, b, v); }
void HELPER(VAVGSW)(ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b, uint32_t v) { vsoft_VAVGSW(r, a, b, v); }

/* packs with saturation into VSCR[SAT] */
#define VINT_HELPER_PK(name, op)                                               \
void HELPER(name)(CPUPPCState *env, ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b) \
{                                                                              \
    int m = VINT_MODE();                                                       \
    if (likely(m == 1)) {                                                      \
        if (vint_pk(op, r, a, b)) {                                            \
            set_vscr_sat(env);                                                 \
        }                                                                      \
        return;                                                                \
    }                                                                          \
    if (m == 2) {                                                              \
        ppc_avr_t t, a0 = *a, b0 = *b, save;                                   \
        bool sat = vint_pk(op, &t, a, b);                                      \
        vfp_sat_begin(env, &save);                                             \
        vsoft_##name(env, r, a, b);                                            \
        bool want = vfp_sat_end(env, &save);                                   \
        if (memcmp(&t, r, 16) || sat != want) {                                \
            vint_mismatch(#name, &a0, &b0, NULL, &t, r, sat, want);            \
        }                                                                      \
        return;                                                                \
    }                                                                          \
    vsoft_##name(env, r, a, b);                                                \
}
VINT_HELPER_PK(VPKSHSS, VPK_SHSS)
VINT_HELPER_PK(VPKSHUS, VPK_SHUS)
VINT_HELPER_PK(VPKUHUS, VPK_UHUS)
VINT_HELPER_PK(VPKUHUM, VPK_UHUM)
VINT_HELPER_PK(VPKSWSS, VPK_SWSS)
VINT_HELPER_PK(VPKSWUS, VPK_SWUS)
VINT_HELPER_PK(VPKUWUS, VPK_UWUS)
VINT_HELPER_PK(VPKUWUM, VPK_UWUM)
void HELPER(VPKSDSS)(CPUPPCState *env, ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b) { vsoft_VPKSDSS(env, r, a, b); }
void HELPER(VPKSDUS)(CPUPPCState *env, ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b) { vsoft_VPKSDUS(env, r, a, b); }
void HELPER(VPKUDUS)(CPUPPCState *env, ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b) { vsoft_VPKUDUS(env, r, a, b); }
void HELPER(VPKUDUM)(CPUPPCState *env, ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b) { vsoft_VPKUDUM(env, r, a, b); }

#define VINT_HELPER_MHADD(name, round)                                         \
void HELPER(name)(CPUPPCState *env, ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b, \
                   ppc_avr_t *c)                                               \
{                                                                              \
    int m = VINT_MODE();                                                       \
    if (likely(m == 1)) {                                                      \
        if (vint_mhadd(r, a, b, c, round)) {                                   \
            set_vscr_sat(env);                                                 \
        }                                                                      \
        return;                                                                \
    }                                                                          \
    if (m == 2) {                                                              \
        ppc_avr_t t, a0 = *a, b0 = *b, c0 = *c, save;                          \
        bool sat = vint_mhadd(&t, a, b, c, round);                             \
        vfp_sat_begin(env, &save);                                             \
        vsoft_##name(env, r, a, b, c);                                         \
        bool want = vfp_sat_end(env, &save);                                   \
        if (memcmp(&t, r, 16) || sat != want) {                                \
            vint_mismatch(#name, &a0, &b0, &c0, &t, r, sat, want);             \
        }                                                                      \
        return;                                                                \
    }                                                                          \
    vsoft_##name(env, r, a, b, c);                                             \
}
VINT_HELPER_MHADD(VMHADDSHS, false)
VINT_HELPER_MHADD(VMHRADDSHS, true)

void HELPER(VMLADDUHM)(ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b, ppc_avr_t *c,
                      uint32_t v)
{
    int m = VINT_MODE();
    if (likely(m == 1)) {
        vint_mladduhm(r, a, b, c);
        return;
    }
    if (m == 2) {
        ppc_avr_t t, a0 = *a, b0 = *b, c0 = *c;
        vint_mladduhm(&t, a, b, c);
        vsoft_VMLADDUHM(r, a, b, c, v);
        if (memcmp(&t, r, 16)) {
            vint_mismatch("VMLADDUHM", &a0, &b0, &c0, &t, r, 0, 0);
        }
        return;
    }
    vsoft_VMLADDUHM(r, a, b, c, v);
}

void HELPER(VMSUMSHM)(ppc_avr_t *r, ppc_avr_t *a, ppc_avr_t *b, ppc_avr_t *c)
{
    int m = VINT_MODE();
    if (likely(m == 1)) {
        vint_msumshm(r, a, b, c);
        return;
    }
    if (m == 2) {
        ppc_avr_t t, a0 = *a, b0 = *b, c0 = *c;
        vint_msumshm(&t, a, b, c);
        vsoft_VMSUMSHM(r, a, b, c);
        if (memcmp(&t, r, 16)) {
            vint_mismatch("VMSUMSHM", &a0, &b0, &c0, &t, r, 0, 0);
        }
        return;
    }
    vsoft_VMSUMSHM(r, a, b, c);
}
