/*
 * avbench: AltiVec benchmark and exactness suite for AmigaOS 4 (G4).
 *
 *   avbench [bench|exact|all] [ROUNDS=n] [SCALE=x] [ONLY=name] [LOG=file]
 *           [VEC|SCALAR] [NJ=0|1] [VERBOSE]
 *
 * bench: every kernel exists twice, in scalar C and with AltiVec
 * intrinsics, and both run on the same input. For each kernel and version
 * the best of ROUNDS (default 3) timed runs is printed together with a hash
 * of the result buffer. Integer kernels give the same result in both
 * versions (marked "=" when they do, "DIFF" when not); float kernels
 * differ in rounding (fused multiply-add, estimate instructions), so only
 * the hashes across machines are compared. Result lines
 * "CPUBENCH av-<kernel> secs=S rc=0" (AltiVec version), and the sums
 * "CPUBENCH altivec secs=S rc=0" and "CPUBENCH altivec-scalar secs=S rc=0"
 * go to the console and are appended to LOG (default none).
 * SCALE multiplies the repetitions (default 1). VEC runs only the AltiVec
 * versions, SCALAR only the scalar ones. The benchmark runs with VSCR[NJ]
 * set (non-Java mode, as speed-minded AltiVec code sets it); NJ=0 clears it.
 *
 * exact: every AltiVec instruction of the G4 runs over edge-case inputs
 * (denormals, NaNs, infinities, saturation limits, all shift counts and
 * alignments) with VSCR[NJ] off and on and with VSCR[SAT] preset, and one
 * hash per instruction is printed (result, VSCR and CR6). On emulators the
 * hashes must not change between versions; the reference is standard QEMU.
 *
 * all (default): exact, then bench.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include "../../amigaos/guest/eclock.h"
#include "avbench.h"

static const char version[] __attribute__((used)) = "$VER: avbench 1.0 (05.12.2026)";

/* ---------------------------------------------------------------- tools */

uint64_t fnv_buf(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    size_t i;
    for (i = 0; i + 4 <= n; i += 4) {
        h = fnv_word(h, (uint32_t)b[i] << 24 | (uint32_t)b[i + 1] << 16 | (uint32_t)b[i + 2] << 8 | b[i + 3]);
    }
    for (; i < n; i++) {
        h = fnv_word(h, b[i]);
    }
    return h;
}

void *av_alloc(size_t n)
{
    uint8_t *p = malloc(n + 32);
    if (!p) {
        printf("out of memory\n");
        exit(20);
    }
    p = (uint8_t *)(((uintptr_t)p + 15) & ~(uintptr_t)15);
    memset(p, 0, n);
    return p;
}

static uint32_t rnd_state = 1;
void av_srand(uint32_t s)
{
    rnd_state = s ? s : 1;
}
uint32_t av_rand(void)
{
    /* xorshift32 */
    uint32_t x = rnd_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return rnd_state = x;
}
static float rnd_float(float lo, float hi)
{
    return lo + (hi - lo) * (float)(av_rand() >> 8) * (1.0f / 16777216.0f);
}

/* ---------------------------------------------------------------- inputs */

#define NB 32768            /* bytes */
#define NS 8192             /* s16 samples */
#define NW 8192             /* u32 words */
#define NF 4096             /* floats */
#define NP 4096             /* pixels */
#define NSTR 1024           /* strings */
#define TEXTSZ 65536
#define NBLK 256            /* 8x8 blocks */
#define NV 4096             /* vertices */
#define MM 32               /* matrix size */
#define NGRAN 64            /* synthesis granules (32 samples each) */
#define FIRTAPS 16

static uint8_t *A8, *B8;
static int16_t *S16a, *S16b;
static uint32_t *U32a;
static float *Fa, *Fb, *Fpos, *Fsnd;
static uint8_t *STRBUF;
static uint32_t *OFFS;
static uint32_t *SRCPIX, *DSTPIX;
static uint16_t *PIX565;
static int16_t *BLK;
static int16_t IDCTM[64] __attribute__((aligned(16)));
static float *VERT;
static float XF[16] __attribute__((aligned(16)));
static float *MA, *MB;
static float *SUBB;
static float *SYNW;        /* 512-tap window */
static float *SYNC;        /* 64x32 matrixing table */
static float FIRC[FIRTAPS] __attribute__((aligned(16)));
static float BQ[5] = { 0.2066f, 0.4132f, 0.2066f, -0.3695f, 0.1958f }; /* b0 b1 b2 a1 a2 */
static int16_t FIRS[8] __attribute__((aligned(16))) = { 1200, -2400, 5200, 12000, 12000, 5200, -2400, 1200 };

static void init_inputs(void)
{
    int i, j;
    av_srand(0x12345678);
    A8 = av_alloc(NB + 64);
    B8 = av_alloc(NB + 64);
    for (i = 0; i < NB + 64; i++) {
        A8[i] = av_rand() >> 24;
        B8[i] = av_rand() >> 24;
    }
    S16a = av_alloc((NS + 64) * 2);
    S16b = av_alloc((NS + 64) * 2);
    for (i = 0; i < NS + 64; i++) {
        /* audio-like: mostly moderate, some near the limits */
        int v = (int)(av_rand() % 65536) - 32768;
        if ((i & 7) != 0) {
            v /= 4;
        }
        S16a[i] = v;
        S16b[i] = (int)(av_rand() % 65536) - 32768;
    }
    U32a = av_alloc(NW * 4);
    for (i = 0; i < NW; i++) {
        U32a[i] = av_rand();
    }
    Fa = av_alloc((NF + 64) * 4);
    Fb = av_alloc((NF + 64) * 4);
    Fpos = av_alloc((NF + 64) * 4);
    Fsnd = av_alloc((NF + 64) * 4);
    for (i = 0; i < NF + 64; i++) {
        Fa[i] = rnd_float(-1.5f, 1.5f);
        Fb[i] = rnd_float(-1.0f, 1.0f);
        Fpos[i] = rnd_float(0.01f, 100.0f);
        Fsnd[i] = 0.6f * sinf(i * 0.031f) + 0.3f * sinf(i * 0.47f) + rnd_float(-0.05f, 0.05f);
    }
    STRBUF = av_alloc(TEXTSZ + 32);
    OFFS = av_alloc(NSTR * 4);
    j = 0;
    for (i = 0; i < NSTR; i++) {
        int len = av_rand() % 48;
        if ((i & 15) == 0) {
            len = av_rand() % 200;
        }
        if (j + len + 1 > TEXTSZ) {
            j = 0;
        }
        OFFS[i] = j;
        for (int k = 0; k < len; k++) {
            STRBUF[j + k] = 32 + av_rand() % 95;
        }
        STRBUF[j + len] = 0;
        j += len + 1 + (av_rand() % 3);
    }
    SRCPIX = av_alloc(NP * 4);
    DSTPIX = av_alloc(NP * 4);
    PIX565 = av_alloc(NP * 2);
    for (i = 0; i < NP; i++) {
        SRCPIX[i] = av_rand();
        DSTPIX[i] = av_rand();
        if ((i & 3) == 0) {
            SRCPIX[i] |= 0xff000000;
        } else if ((i & 3) == 1) {
            SRCPIX[i] &= 0x00ffffff;
        }
        PIX565[i] = av_rand() >> 16;
    }
    BLK = av_alloc(NBLK * 64 * 2);
    for (i = 0; i < NBLK * 64; i++) {
        /* DCT coefficients: large DC, small high frequencies */
        int k = i & 63;
        int v = (int)(av_rand() % 2048) - 1024;
        BLK[i] = k == 0 ? v : (k < 10 ? v / 4 : ((av_rand() & 3) ? 0 : v / 16));
    }
    /* IDCT basis in Q15: M[k][n] = c(k) cos((2n+1) k pi / 16) / 2 * 2^15 */
    for (i = 0; i < 8; i++) {
        for (j = 0; j < 8; j++) {
            double c = (i == 0 ? sqrt(0.125) : 0.5) * cos((2 * j + 1) * i * M_PI / 16.0);
            IDCTM[i * 8 + j] = (int16_t)lrint(c * 32767.0);
        }
    }
    VERT = av_alloc(NV * 16);
    for (i = 0; i < NV * 4; i++) {
        VERT[i] = (i & 3) == 3 ? 1.0f : rnd_float(-100.0f, 100.0f);
    }
    for (i = 0; i < 16; i++) {
        XF[i] = rnd_float(-1.0f, 1.0f);
    }
    MA = av_alloc(MM * MM * 4);
    MB = av_alloc(MM * MM * 4);
    for (i = 0; i < MM * MM; i++) {
        MA[i] = rnd_float(-1.0f, 1.0f);
        MB[i] = rnd_float(-1.0f, 1.0f);
    }
    SUBB = av_alloc(NGRAN * 32 * 4);
    for (i = 0; i < NGRAN * 32; i++) {
        SUBB[i] = rnd_float(-0.5f, 0.5f) / (1 + (i & 31));
    }
    SYNW = av_alloc(512 * 4);
    for (i = 0; i < 512; i++) {
        SYNW[i] = 1.2f * sinf((i + 0.5f) * (float)M_PI / 512.0f) * cosf((i - 256) * 0.0123f);
    }
    SYNC = av_alloc(64 * 32 * 4);
    for (i = 0; i < 64; i++) {
        for (j = 0; j < 32; j++) {
            SYNC[i * 32 + j] = cosf((16 + i) * (2 * j + 1) * (float)M_PI / 64.0f);
        }
    }
    for (i = 0; i < FIRTAPS; i++) {
        FIRC[i] = 0.08f * sinf((i + 1) * 0.37f) + (i == 7 ? 0.5f : 0.0f);
    }
}

/* ---------------------------------------------------------------- kernels */

/* memory: copy 32 KB, aligned */
static size_t copy_a_s(uint8_t *out)
{
    const uint32_t *s = (const uint32_t *)A8;
    uint32_t *d = (uint32_t *)out;
    for (int i = 0; i < NB / 4; i += 4) {
        d[i] = s[i];
        d[i + 1] = s[i + 1];
        d[i + 2] = s[i + 2];
        d[i + 3] = s[i + 3];
    }
    return NB;
}
static size_t copy_a_v(uint8_t *out)
{
    for (int i = 0; i < NB; i += 64) {
        vu8 a = vec_ld(i, A8), b = vec_ld(i + 16, A8), c = vec_ld(i + 32, A8), d = vec_ld(i + 48, A8);
        vec_st(a, i, out);
        vec_st(b, i + 16, out);
        vec_st(c, i + 32, out);
        vec_st(d, i + 48, out);
    }
    return NB;
}

/* memory: copy 32 KB from an odd source address (lvsl + vperm) */
static size_t copy_u_s(uint8_t *out)
{
    const uint8_t *s = A8 + 3;
    uint32_t *d = (uint32_t *)out;
    for (int i = 0; i < NB / 4; i++) {
        const uint8_t *p = s + 4 * i;
        d[i] = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    }
    return NB;
}
static size_t copy_u_v(uint8_t *out)
{
    const uint8_t *s = A8 + 3;
    vu8 perm = vec_lvsl(0, s);
    vu8 prev = vec_ld(0, s);
    for (int i = 0; i < NB; i += 32) {
        vu8 n1 = vec_ld(i + 16, s), n2 = vec_ld(i + 32, s);
        vec_st(vec_perm(prev, n1, perm), i, out);
        vec_st(vec_perm(n1, n2, perm), i + 16, out);
        prev = n2;
    }
    return NB;
}

/* memory: unaligned store of 32 KB to an odd address (lvsr, vsel, stvebx edges) */
static size_t store_u_s(uint8_t *out)
{
    uint8_t *d = out + 5;
    const uint32_t *s = (const uint32_t *)B8;
    out[0] = out[1] = out[2] = out[3] = out[4] = 0xee;
    for (int i = 0; i < NB / 4; i++) {
        uint32_t w = s[i];
        d[4 * i] = w >> 24;
        d[4 * i + 1] = w >> 16;
        d[4 * i + 2] = w >> 8;
        d[4 * i + 3] = w;
    }
    for (int i = 0; i < 11; i++) {
        d[NB + i] = 0xee;
    }
    return NB + 16;
}
static size_t store_u_v(uint8_t *out)
{
    uint8_t *d = out + 5;
    vu8 perm = vec_lvsr(0, d);
    vu8 mask = vec_perm(vec_splat_u8(0), (vu8)vec_splat_s8(-1), perm); /* 0 before d, then ff */
    vu8 fill = (vu8)vec_add(vec_splat_s8(-9), vec_splat_s8(-9));                                   /* 0xee */
    vu8 carry = fill;
    for (int i = 0; i < NB; i += 16) {
        vu8 v = vec_ld(i, B8);
        vu8 r = vec_perm(v, v, perm);            /* rotated right by d & 15 */
        vec_st(vec_sel(carry, r, mask), i, out); /* its head from the previous block */
        carry = r;
    }
    vec_st(vec_sel(carry, fill, mask), NB, out);
    return NB + 16;
}

/* memory: fill 32 KB */
static size_t fill_s(uint8_t *out)
{
    uint32_t *d = (uint32_t *)out;
    for (int i = 0; i < NB / 4; i += 4) {
        d[i] = d[i + 1] = d[i + 2] = d[i + 3] = 0x5a5a5a5a;
    }
    return NB;
}
static const uint8_t c5a[16] __attribute__((aligned(16))) = { 0x5a };
static size_t fill_v(uint8_t *out)
{
    vu8 v = vec_splat(vec_ld(0, c5a), 0);
    for (int i = 0; i < NB; i += 64) {
        vec_st(v, i, out);
        vec_st(v, i + 16, out);
        vec_st(v, i + 32, out);
        vec_st(v, i + 48, out);
    }
    return NB;
}

/* strings: lengths of 1024 strings at arbitrary addresses */
static size_t strlen_s(uint8_t *out)
{
    uint32_t *d = (uint32_t *)out;
    for (int i = 0; i < NSTR; i++) {
        const uint8_t *p = STRBUF + OFFS[i];
        const uint8_t *q = p;
        while (*q) {
            q++;
        }
        d[i] = q - p;
    }
    return NSTR * 4;
}
static size_t strlen_v(uint8_t *out)
{
    uint32_t *d = (uint32_t *)out;
    const vu8 zero = vec_splat_u8(0);
    const vu8 ones = (vu8)vec_splat_s8(-1);
    uint8_t tmp[16] __attribute__((aligned(16)));
    for (int i = 0; i < NSTR; i++) {
        const uint8_t *p = STRBUF + OFFS[i];
        const uint8_t *a = (const uint8_t *)((uintptr_t)p & ~(uintptr_t)15);
        vu8 lead = vec_perm(zero, ones, vec_lvsr(0, p));
        vu8 v = vec_ld(0, a);
        vb8 eq = vec_and(vec_cmpeq(v, zero), (vb8)lead);
        while (vec_all_eq((vu8)eq, zero)) {
            a += 16;
            v = vec_ld(0, a);
            eq = vec_cmpeq(v, zero);
        }
        vec_st((vu8)eq, 0, tmp);
        int k = 0;
        while (!tmp[k]) {
            k++;
        }
        d[i] = (a + k) - p;
    }
    return NSTR * 4;
}

/* integer: saturating add and subtract of 32 KB of bytes */
static size_t adds_s(uint8_t *out)
{
    for (int i = 0; i < NB; i++) {
        int s = A8[i] + B8[i];
        int t = A8[i] - B8[i];
        out[i] = s > 255 ? 255 : s;
        out[NB + i] = t < 0 ? 0 : t;
    }
    return 2 * NB;
}
static size_t adds_v(uint8_t *out)
{
    for (int i = 0; i < NB; i += 16) {
        vu8 a = vec_ld(i, A8), b = vec_ld(i, B8);
        vec_st(vec_adds(a, b), i, out);
        vec_st(vec_subs(a, b), NB + i, out);
    }
    return 2 * NB;
}

/* audio: mix two s16 streams, b scaled by a volume: sat(a + (b*vol >> 15)) */
static inline int16_t sat16(int32_t x)
{
    return x > 32767 ? 32767 : (x < -32768 ? -32768 : x);
}
#define MIXVOL 23170
static size_t mix_s(uint8_t *out)
{
    int16_t *d = (int16_t *)out;
    for (int i = 0; i < NS; i++) {
        d[i] = sat16(((S16b[i] * MIXVOL) >> 15) + S16a[i]);
    }
    return NS * 2;
}
static size_t mix_v(uint8_t *out)
{
    vs16 vol = (vs16){MIXVOL, MIXVOL, MIXVOL, MIXVOL, MIXVOL, MIXVOL, MIXVOL, MIXVOL};
    for (int i = 0; i < NS; i += 8) {
        vs16 a = vec_ld(i * 2, S16a), b = vec_ld(i * 2, S16b);
        vec_st(vec_madds(b, vol, a), i * 2, (int16_t *)out);
    }
    return NS * 2;
}

/* integer: pack s16 to u8 with saturation, unpack u8 to s16 and s8 to s16 */
static size_t pack_s(uint8_t *out)
{
    int16_t *w = (int16_t *)(out + NS);
    for (int i = 0; i < NS; i++) {
        int v = S16a[i] >> 4;
        out[i] = v < 0 ? 0 : (v > 255 ? 255 : v);
    }
    for (int i = 0; i < NS; i++) {
        w[i] = A8[i] + (int8_t)B8[i];
    }
    return NS + NS * 2;
}
static size_t pack_v(uint8_t *out)
{
    vu16 four = vec_splat_u16(4);
    for (int i = 0; i < NS; i += 16) {
        vs16 a = vec_sra(vec_ld(i * 2, S16a), four), b = vec_sra(vec_ld(i * 2 + 16, S16a), four);
        vec_st(vec_packsu(a, b), i, out);
    }
    int16_t *w = (int16_t *)(out + NS);
    vu8 zero = vec_splat_u8(0);
    for (int i = 0; i < NS; i += 16) {
        vu8 a = vec_ld(i, A8);
        vs8 b = (vs8)vec_ld(i, B8);
        vs16 ah = (vs16)vec_mergeh(zero, a), al = (vs16)vec_mergel(zero, a);
        vec_st(vec_add(ah, vec_unpackh(b)), i * 2, w);
        vec_st(vec_add(al, vec_unpackl(b)), i * 2 + 16, w);
    }
    return NS + NS * 2;
}

/* integer: compare and select, min/max clamp */
static size_t select_s(uint8_t *out)
{
    int16_t *d = (int16_t *)out;
    for (int i = 0; i < NS; i++) {
        int a = S16a[i], b = S16b[i];
        int r = a > b ? (int16_t)(a - b) : (b >> 1);
        r = r > 20000 ? 20000 : r;
        r = r < -12000 ? -12000 : r;
        d[i] = r;
    }
    return NS * 2;
}
static size_t select_v(uint8_t *out)
{
    vs16 hi = (vs16){20000, 20000, 20000, 20000, 20000, 20000, 20000, 20000};
    vs16 lo = (vs16){-12000, -12000, -12000, -12000, -12000, -12000, -12000, -12000};
    vu16 one = vec_splat_u16(1);
    for (int i = 0; i < NS; i += 8) {
        vs16 a = vec_ld(i * 2, S16a), b = vec_ld(i * 2, S16b);
        vb16 m = vec_cmpgt(a, b);
        vs16 r = vec_sel(vec_sra(b, one), vec_sub(a, b), m);
        r = vec_max(vec_min(r, hi), lo);
        vec_st(r, i * 2, (int16_t *)out);
    }
    return NS * 2;
}

/* integer: hash mixing with splats, rotates and shifts on u32 */
static size_t mixhash_s(uint8_t *out)
{
    uint32_t *d = (uint32_t *)out;
    for (int i = 0; i < NW; i++) {
        uint32_t x = U32a[i];
        for (int r = 0; r < 4; r++) {
            x = (x << 5) | (x >> 27);
            x ^= x >> 3;
            x += 0xfffffff9u; /* -7 */
            x ^= x << 11;
            x = (uint32_t)((int32_t)x >> 2) + (x << 13);
        }
        d[i] = x;
    }
    return NW * 4;
}
static size_t mixhash_v(uint8_t *out)
{
    vu32 c5 = vec_splat_u32(5), c3 = vec_splat_u32(3), c11 = vec_splat_u32(11);
    vu32 c2 = vec_splat_u32(2), c13 = vec_splat_u32(13);
    vu32 m7 = (vu32)vec_splat_s32(-7);
    for (int i = 0; i < NW; i += 4) {
        vu32 x = vec_ld(i * 4, U32a);
        for (int r = 0; r < 4; r++) {
            x = vec_rl(x, c5);
            x = vec_xor(x, vec_sr(x, c3));
            x = vec_add(x, m7);
            x = vec_xor(x, vec_sl(x, c11));
            x = vec_add((vu32)vec_sra((vs32)x, c2), vec_sl(x, c13));
        }
        vec_st(x, i * 4, (uint32_t *)out);
    }
    return NW * 4;
}

/* permute: byte-swap 32 KB of 32-bit words (vperm) */
static size_t bswap_s(uint8_t *out)
{
    const uint32_t *s = (const uint32_t *)A8;
    uint32_t *d = (uint32_t *)out;
    for (int i = 0; i < NB / 4; i++) {
        uint32_t w = s[i];
        d[i] = (w >> 24) | ((w >> 8) & 0xff00) | ((w << 8) & 0xff0000) | (w << 24);
    }
    return NB;
}
static size_t bswap_v(uint8_t *out)
{
    vu8 p = (vu8){3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12};
    for (int i = 0; i < NB; i += 32) {
        vu8 a = vec_ld(i, A8), b = vec_ld(i + 16, A8);
        vec_st(vec_perm(a, a, p), i, out);
        vec_st(vec_perm(b, b, p), i + 16, out);
    }
    return NB;
}

/* audio: 8-tap s16 FIR with rounding Q15 multiplies (vmhraddshs) over vsldoi windows */
static inline int16_t mradds(int16_t a, int16_t b, int16_t c)
{
    return sat16(((a * b + 0x4000) >> 15) + c);
}
static size_t fir16_s(uint8_t *out)
{
    int16_t *d = (int16_t *)out;
    for (int n = 0; n < NS; n++) {
        int16_t acc = 0;
        for (int k = 0; k < 8; k++) {
            acc = mradds(FIRS[k], S16a[n + k], acc);
        }
        d[n] = acc;
    }
    return NS * 2;
}
static size_t fir16_v(uint8_t *out)
{
    vs16 c = vec_ld(0, FIRS);
    vs16 c0 = vec_splat(c, 0), c1 = vec_splat(c, 1), c2 = vec_splat(c, 2), c3 = vec_splat(c, 3);
    vs16 c4 = vec_splat(c, 4), c5 = vec_splat(c, 5), c6 = vec_splat(c, 6), c7 = vec_splat(c, 7);
    vs16 zero = vec_splat_s16(0);
    vs16 x0 = vec_ld(0, S16a);
    for (int n = 0; n < NS; n += 8) {
        vs16 x1 = vec_ld(n * 2 + 16, S16a);
        vs16 acc = vec_mradds(c0, x0, zero);
        acc = vec_mradds(c1, vec_sld(x0, x1, 2), acc);
        acc = vec_mradds(c2, vec_sld(x0, x1, 4), acc);
        acc = vec_mradds(c3, vec_sld(x0, x1, 6), acc);
        acc = vec_mradds(c4, vec_sld(x0, x1, 8), acc);
        acc = vec_mradds(c5, vec_sld(x0, x1, 10), acc);
        acc = vec_mradds(c6, vec_sld(x0, x1, 12), acc);
        acc = vec_mradds(c7, vec_sld(x0, x1, 14), acc);
        vec_st(acc, n * 2, (int16_t *)out);
        x0 = x1;
    }
    return NS * 2;
}

/* float: y = clamp(a*x + y, -1, 1) */
static size_t saxpy_s(uint8_t *out)
{
    float *d = (float *)out;
    for (int i = 0; i < NF; i++) {
        float r = 0.75f * Fa[i] + Fb[i];
        r = r > 1.0f ? 1.0f : r;
        r = r < -1.0f ? -1.0f : r;
        d[i] = r;
    }
    return NF * 4;
}
static size_t saxpy_v(uint8_t *out)
{
    vf a = (vf){0.75f, 0.75f, 0.75f, 0.75f};
    vf one = vec_ctf(vec_splat_s32(1), 0), mone = vec_ctf(vec_splat_s32(-1), 0);
    for (int i = 0; i < NF; i += 4) {
        vf r = vec_madd(a, vec_ld(i * 4, Fa), vec_ld(i * 4, Fb));
        vec_st(vec_max(vec_min(r, one), mone), i * 4, (float *)out);
    }
    return NF * 4;
}

/* float: 1/sqrt(x) and 1/x, estimates refined by one Newton-Raphson step */
static size_t recip_s(uint8_t *out)
{
    float *d = (float *)out;
    for (int i = 0; i < NF; i++) {
        d[i] = 1.0f / sqrtf(Fpos[i]);
        d[NF + i] = 1.0f / Fpos[i];
    }
    return NF * 8;
}
static size_t recip_v(uint8_t *out)
{
    vf half = (vf){0.5f, 0.5f, 0.5f, 0.5f};
    vf one = vec_ctf(vec_splat_u32(1), 0);
    vf zero = (vf)vec_splat_u32(0);
    float *d = (float *)out;
    for (int i = 0; i < NF; i += 4) {
        vf x = vec_ld(i * 4, Fpos);
        vf y = vec_rsqrte(x);
        /* y += 0.5 * y * (1 - x*y*y) */
        vf yy = vec_madd(y, y, zero);
        vf t = vec_nmsub(x, yy, one);
        y = vec_madd(vec_madd(y, half, zero), t, y);
        vec_st(y, i * 4, d);
        vf r = vec_re(x);
        /* r += r * (1 - x*r) */
        r = vec_madd(r, vec_nmsub(x, r, one), r);
        vec_st(r, NF * 4 + i * 4, d);
    }
    return NF * 8;
}

/* float: gamma x^0.4545 through log2/exp2 */
static size_t gamma_s(uint8_t *out)
{
    float *d = (float *)out;
    for (int i = 0; i < NF; i++) {
        d[i] = exp2f(0.4545f * log2f(Fpos[i]));
    }
    return NF * 4;
}
static size_t gamma_v(uint8_t *out)
{
    vf g = (vf){0.4545f, 0.4545f, 0.4545f, 0.4545f};
    vf zero = (vf)vec_splat_u32(0);
    for (int i = 0; i < NF; i += 4) {
        vf x = vec_ld(i * 4, Fpos);
        vec_st(vec_expte(vec_madd(vec_loge(x), g, zero)), i * 4, (float *)out);
    }
    return NF * 4;
}

/* float: float audio to s16 (vctsxs, vpkswss) and back (vcfsx) */
static size_t conv_s(uint8_t *out)
{
    int16_t *w = (int16_t *)out;
    float *f = (float *)(out + NF * 2);
    for (int i = 0; i < NF; i++) {
        float x = Fa[i] * 32768.0f;
        int v = x >= 32767.0f ? 32767 : (x <= -32768.0f ? -32768 : (int)x);
        w[i] = v;
    }
    for (int i = 0; i < NF; i++) {
        f[i] = S16a[i] * (1.0f / 32768.0f);
    }
    return NF * 6;
}
static size_t conv_v(uint8_t *out)
{
    int16_t *w = (int16_t *)out;
    float *f = (float *)(out + NF * 2);
    for (int i = 0; i < NF; i += 8) {
        vs32 a = vec_cts(vec_ld(i * 4, Fa), 15), b = vec_cts(vec_ld(i * 4 + 16, Fa), 15);
        vec_st(vec_packs(a, b), i * 2, w);
    }
    for (int i = 0; i < NF; i += 8) {
        vs16 s = vec_ld(i * 2, S16a);
        vec_st(vec_ctf(vec_unpackh(s), 15), i * 4, f);
        vec_st(vec_ctf(vec_unpackl(s), 15), i * 4 + 16, f);
    }
    return NF * 6;
}

/* float: compares: in-bounds test |a| <= |b| (vcmpbfp), a > b, a >= b, a == b */
static size_t fcmp_s(uint8_t *out)
{
    uint32_t *d = (uint32_t *)out;
    for (int i = 0; i < NF; i++) {
        float a = Fa[i], b = fabsf(Fb[i]);
        d[i] = (a > b ? 0x80000000u : 0) | (a < -b ? 0x40000000u : 0);
        d[NF + i] = (Fa[i] > Fb[i] ? 1 : 0) + (Fa[i] >= Fb[i] ? 2 : 0) + (Fa[i] == Fb[i] ? 4 : 0);
    }
    return NF * 8;
}
static size_t fcmp_v(uint8_t *out)
{
    uint32_t *d = (uint32_t *)out;
    vu32 one = vec_splat_u32(1), two = vec_splat_u32(2), four = vec_splat_u32(4);
    vu32 absm = vec_sl(vec_splat_u32(-1), vec_splat_u32(-1)); /* 0x80000000 */
    for (int i = 0; i < NF; i += 4) {
        vf a = vec_ld(i * 4, Fa), b = vec_ld(i * 4, Fb);
        vf ab = (vf)vec_andc((vu32)b, absm);
        vec_st((vu32)vec_cmpb(a, ab), i * 4, d);
        vu32 r = vec_and((vu32)vec_cmpgt(a, b), one);
        r = vec_add(r, vec_and((vu32)vec_cmpge(a, b), two));
        r = vec_add(r, vec_and((vu32)vec_cmpeq(a, b), four));
        vec_st(r, NF * 4 + i * 4, d);
    }
    return NF * 8;
}

/* pixels: alpha blend ARGB8888 over ARGB8888, exact /255 rounding */
static size_t blend_s(uint8_t *out)
{
    uint32_t *d = (uint32_t *)out;
    for (int i = 0; i < NP; i++) {
        uint32_t s = SRCPIX[i], t = DSTPIX[i], a = s >> 24, r = 0;
        for (int sh = 0; sh < 32; sh += 8) {
            uint32_t u = ((s >> sh) & 255) * a + ((t >> sh) & 255) * (255 - a) + 128;
            u += u >> 8;
            r |= (u >> 8) << sh;
        }
        d[i] = r;
    }
    return NP * 4;
}
static size_t blend_v(uint8_t *out)
{
    vu8 asplat = (vu8){0, 0, 0, 0, 4, 4, 4, 4, 8, 8, 8, 8, 12, 12, 12, 12};
    vu8 ff = (vu8)vec_splat_s8(-1);
    vu16 c128 = vec_sl(vec_splat_u16(1), vec_splat_u16(7)), c8 = vec_splat_u16(8);
    /* high bytes of the even (from e) and odd (from o) u16 lanes back into byte order */
    vu8 merge = (vu8){0, 16, 2, 18, 4, 20, 6, 22, 8, 24, 10, 26, 12, 28, 14, 30};
    for (int i = 0; i < NP; i += 4) {
        vu8 s = vec_ld(i * 4, (uint8_t *)SRCPIX), t = vec_ld(i * 4, (uint8_t *)DSTPIX);
        vu8 a = vec_perm(s, s, asplat), na = vec_sub(ff, a);
        vu16 e = vec_add(vec_mule(s, a), vec_mule(t, na));
        vu16 o = vec_add(vec_mulo(s, a), vec_mulo(t, na));
        e = vec_add(e, c128);
        o = vec_add(o, c128);
        e = vec_add(e, vec_sr(e, c8));
        o = vec_add(o, vec_sr(o, c8));
        vec_st(vec_perm((vu8)e, (vu8)o, merge), i * 4, (uint8_t *)out);
    }
    return NP * 4;
}

/* pixels: ARGB8888 -> RGB565, RGB565 -> ARGB8888 (bit replication), ARGB -> 1555 (vpkpx) */
static size_t pixfmt_s(uint8_t *out)
{
    uint16_t *h = (uint16_t *)out;
    uint32_t *w = (uint32_t *)(out + NP * 2);
    uint16_t *x = (uint16_t *)(out + NP * 6);
    for (int i = 0; i < NP; i++) {
        uint32_t p = SRCPIX[i];
        h[i] = ((p >> 8) & 0xf800) | ((p >> 5) & 0x07e0) | ((p >> 3) & 0x001f);
    }
    for (int i = 0; i < NP; i++) {
        uint32_t q = PIX565[i];
        uint32_t r = (q >> 11) & 31, g = (q >> 5) & 63, b = q & 31;
        w[i] = 0xff000000u | ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
    }
    for (int i = 0; i < NP; i++) {
        uint32_t p = SRCPIX[i];
        x[i] = ((p >> 24) & 1) << 15 | ((p >> 19) & 31) << 10 | ((p >> 11) & 31) << 5 | ((p >> 3) & 31);
    }
    return NP * 8;
}
static size_t pixfmt_v(uint8_t *out)
{
    uint16_t *h = (uint16_t *)out;
    uint32_t *w = (uint32_t *)(out + NP * 2);
    uint16_t *x = (uint16_t *)(out + NP * 6);
    vu32 c8 = vec_splat_u32(8), c5 = vec_splat_u32(5), c3 = vec_splat_u32(3);
    vu32 mr = (vu32){0xf800, 0xf800, 0xf800, 0xf800}, mg = (vu32){0x07e0, 0x07e0, 0x07e0, 0x07e0};
    vu32 mb = vec_splat_u32(15);
    mb = vec_add(vec_add(mb, mb), vec_splat_u32(1)); /* 31 */
    for (int i = 0; i < NP; i += 8) {
        vu32 p = vec_ld(i * 4, SRCPIX), q = vec_ld(i * 4 + 16, SRCPIX);
        vu32 a = vec_or(vec_or(vec_and(vec_sr(p, c8), mr), vec_and(vec_sr(p, c5), mg)), vec_and(vec_sr(p, c3), mb));
        vu32 b = vec_or(vec_or(vec_and(vec_sr(q, c8), mr), vec_and(vec_sr(q, c5), mg)), vec_and(vec_sr(q, c3), mb));
        vec_st(vec_pack(a, b), i * 2, h);
    }
    vu16 z16 = vec_splat_u16(0);
    vu32 c11 = vec_splat_u32(11), c2 = vec_splat_u32(2), c4 = vec_splat_u32(4), c16 = vec_splat_u32(-16);
    vu32 m63 = vec_add(vec_add(mb, mb), vec_splat_u32(1));
    vu32 alpha = vec_sl(vec_splat_u32(-1), vec_splat_u32(-8)); /* 0xff000000 (shift 24) */
    for (int i = 0; i < NP; i += 8) {
        vu16 s = vec_ld(i * 2, PIX565);
        for (int half = 0; half < 2; half++) {
            vu32 q = (vu32)(half ? vec_mergel(z16, s) : vec_mergeh(z16, s));
            vu32 r = vec_and(vec_sr(q, c11), mb), g = vec_and(vec_sr(q, c5), m63), b = vec_and(q, mb);
            r = vec_or(vec_sl(r, c3), vec_sr(r, c2));
            g = vec_or(vec_sl(g, c2), vec_sr(g, c4));
            b = vec_or(vec_sl(b, c3), vec_sr(b, c2));
            vu32 o = vec_or(vec_or(alpha, vec_sl(r, c16)), vec_or(vec_sl(g, c8), b));
            vec_st(o, i * 4 + half * 16, w);
        }
    }
    for (int i = 0; i < NP; i += 8) {
        vu32 p = vec_ld(i * 4, SRCPIX), q = vec_ld(i * 4 + 16, SRCPIX);
        vec_st((vu16)vec_packpx(p, q), i * 2, x);
    }
    return NP * 8;
}

/* float: 16-tap FIR filter over 4096 samples */
static size_t firf_s(uint8_t *out)
{
    float *d = (float *)out;
    for (int n = 0; n < NF; n++) {
        float acc = 0;
        for (int k = 0; k < FIRTAPS; k++) {
            acc += FIRC[k] * Fsnd[n + k];
        }
        d[n] = acc;
    }
    return NF * 4;
}
static size_t firf_v(uint8_t *out)
{
    vf c[FIRTAPS];
    vf zero = (vf)vec_splat_u32(0);
    for (int k = 0; k < FIRTAPS; k += 4) {
        vf t = vec_ld(k * 4, FIRC);
        c[k] = vec_splat(t, 0);
        c[k + 1] = vec_splat(t, 1);
        c[k + 2] = vec_splat(t, 2);
        c[k + 3] = vec_splat(t, 3);
    }
    for (int n = 0; n < NF; n += 4) {
        vf acc = zero;
        vf x0 = vec_ld(n * 4, Fsnd);
        for (int k = 0; k < FIRTAPS; k += 4) {
            vf x1 = vec_ld(n * 4 + k * 4 + 16, Fsnd);
            acc = vec_madd(c[k], x0, acc);
            acc = vec_madd(c[k + 1], vec_sld(x0, x1, 4), acc);
            acc = vec_madd(c[k + 2], vec_sld(x0, x1, 8), acc);
            acc = vec_madd(c[k + 3], vec_sld(x0, x1, 12), acc);
            x0 = x1;
        }
        vec_st(acc, n * 4, (float *)out);
    }
    return NF * 4;
}

/* float: biquad IIR on 4 interleaved channels */
static size_t biquad_s(uint8_t *out)
{
    float *d = (float *)out;
    for (int ch = 0; ch < 4; ch++) {
        float x1 = 0, x2 = 0, y1 = 0, y2 = 0;
        for (int n = ch; n < NF; n += 4) {
            float x = Fsnd[n];
            float y = BQ[0] * x + BQ[1] * x1 + BQ[2] * x2 - BQ[3] * y1 - BQ[4] * y2;
            x2 = x1;
            x1 = x;
            y2 = y1;
            y1 = y;
            d[n] = y;
        }
    }
    return NF * 4;
}
static size_t biquad_v(uint8_t *out)
{
    vf zero = (vf)vec_splat_u32(0);
    vf b0 = (vf){BQ[0], BQ[0], BQ[0], BQ[0]}, b1 = (vf){BQ[1], BQ[1], BQ[1], BQ[1]};
    vf b2 = (vf){BQ[2], BQ[2], BQ[2], BQ[2]}, a1 = (vf){BQ[3], BQ[3], BQ[3], BQ[3]};
    vf a2 = (vf){BQ[4], BQ[4], BQ[4], BQ[4]};
    vf x1 = zero, x2 = zero, y1 = zero, y2 = zero;
    for (int n = 0; n < NF; n += 4) {
        vf x = vec_ld(n * 4, Fsnd);
        vf y = vec_madd(b0, x, zero);
        y = vec_madd(b1, x1, y);
        y = vec_madd(b2, x2, y);
        y = vec_nmsub(a1, y1, y);
        y = vec_nmsub(a2, y2, y);
        x2 = x1;
        x1 = x;
        y2 = y1;
        y1 = y;
        vec_st(y, n * 4, (float *)out);
    }
    return NF * 4;
}

/* video: 8x8 inverse DCT in Q15 (rows, then columns), vmhraddshs */
static size_t idct_s(uint8_t *out)
{
    int16_t *d = (int16_t *)out;
    for (int b = 0; b < NBLK; b++) {
        const int16_t *x = BLK + b * 64;
        int16_t t[64], y[64];
        /* t[r][n] = sum_k M[k][n] * x[r][k] (input scaled by 4 for precision) */
        for (int r = 0; r < 8; r++) {
            for (int n = 0; n < 8; n++) {
                int16_t acc = 0;
                for (int k = 0; k < 8; k++) {
                    acc = mradds(IDCTM[k * 8 + n], (int16_t)(x[r * 8 + k] << 2), acc);
                }
                t[r * 8 + n] = acc;
            }
        }
        /* y[m][n] = sum_k M[k][m] * t[k][n] */
        for (int m = 0; m < 8; m++) {
            for (int n = 0; n < 8; n++) {
                int16_t acc = 0;
                for (int k = 0; k < 8; k++) {
                    acc = mradds(IDCTM[k * 8 + m], t[k * 8 + n], acc);
                }
                y[m * 8 + n] = acc;
            }
        }
        for (int i = 0; i < 64; i++) {
            d[b * 64 + i] = (int16_t)(y[i] + 2) >> 2;
        }
    }
    return NBLK * 128;
}
#define TRANSPOSE8(r0, r1, r2, r3, r4, r5, r6, r7) do { \
    vs16 a0 = vec_mergeh(r0, r4), a1 = vec_mergel(r0, r4); \
    vs16 a2 = vec_mergeh(r1, r5), a3 = vec_mergel(r1, r5); \
    vs16 a4 = vec_mergeh(r2, r6), a5 = vec_mergel(r2, r6); \
    vs16 a6 = vec_mergeh(r3, r7), a7 = vec_mergel(r3, r7); \
    vs16 b0 = vec_mergeh(a0, a4), b1 = vec_mergel(a0, a4); \
    vs16 b2 = vec_mergeh(a1, a5), b3 = vec_mergel(a1, a5); \
    vs16 b4 = vec_mergeh(a2, a6), b5 = vec_mergel(a2, a6); \
    vs16 b6 = vec_mergeh(a3, a7), b7 = vec_mergel(a3, a7); \
    r0 = vec_mergeh(b0, b4); r1 = vec_mergel(b0, b4); \
    r2 = vec_mergeh(b1, b5); r3 = vec_mergel(b1, b5); \
    r4 = vec_mergeh(b2, b6); r5 = vec_mergel(b2, b6); \
    r6 = vec_mergeh(b3, b7); r7 = vec_mergel(b3, b7); \
} while (0)
static size_t idct_v(uint8_t *out)
{
    vs16 m[8];
    vs16 zero = vec_splat_s16(0);
    vu16 two = vec_splat_u16(2);
    vs16 rnd = vec_splat_s16(2);
    for (int k = 0; k < 8; k++) {
        m[k] = vec_ld(k * 16, IDCTM);
    }
    for (int b = 0; b < NBLK; b++) {
        const int16_t *x = BLK + b * 64;
        vs16 r[8], t[8];
        for (int i = 0; i < 8; i++) {
            r[i] = vec_sl(vec_ld(i * 16, x), two);
        }
        TRANSPOSE8(r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
        /* r[k] lane j = x[j][k]; t[n] lane j = t[j][n] = sum_k M[k][n] * x[j][k] */
#define ROWPASS(N) { vs16 acc = zero; \
        for (int k = 0; k < 8; k++) acc = vec_mradds(vec_splat(m[k], N), r[k], acc); \
        t[N] = acc; }
        ROWPASS(0) ROWPASS(1) ROWPASS(2) ROWPASS(3) ROWPASS(4) ROWPASS(5) ROWPASS(6) ROWPASS(7)
        /* t[n] lane j = t[j][n]; transpose back: t[j] lane n = t[j][n] */
        TRANSPOSE8(t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7]);
        /* columns: y[m] lane n = sum_k M[k][m] * t[k][n] */
#define COLPASS(M) { vs16 acc = zero; \
        for (int k = 0; k < 8; k++) acc = vec_mradds(vec_splat(m[k], M), t[k], acc); \
        vec_st(vec_sra(vec_add(acc, rnd), two), (b * 64 + M * 8) * 2, (int16_t *)out); }
        COLPASS(0) COLPASS(1) COLPASS(2) COLPASS(3) COLPASS(4) COLPASS(5) COLPASS(6) COLPASS(7)
    }
    return NBLK * 128;
}

/* float: transform 4096 vertices by a 4x4 matrix */
static size_t xform_s(uint8_t *out)
{
    float *d = (float *)out;
    for (int i = 0; i < NV; i++) {
        const float *v = VERT + i * 4;
        for (int r = 0; r < 4; r++) {
            d[i * 4 + r] = XF[r] * v[0] + XF[4 + r] * v[1] + XF[8 + r] * v[2] + XF[12 + r] * v[3];
        }
    }
    return NV * 16;
}
static size_t xform_v(uint8_t *out)
{
    vf c0 = vec_ld(0, XF), c1 = vec_ld(16, XF), c2 = vec_ld(32, XF), c3 = vec_ld(48, XF);
    vf zero = (vf)vec_splat_u32(0);
    for (int i = 0; i < NV; i++) {
        vf v = vec_ld(i * 16, VERT);
        vf r = vec_madd(c0, vec_splat(v, 0), zero);
        r = vec_madd(c1, vec_splat(v, 1), r);
        r = vec_madd(c2, vec_splat(v, 2), r);
        r = vec_madd(c3, vec_splat(v, 3), r);
        vec_st(r, i * 16, (float *)out);
    }
    return NV * 16;
}

/* float: 32x32 matrix multiply */
static size_t matmul_s(uint8_t *out)
{
    float *c = (float *)out;
    for (int i = 0; i < MM; i++) {
        for (int j = 0; j < MM; j++) {
            float acc = 0;
            for (int k = 0; k < MM; k++) {
                acc += MA[i * MM + k] * MB[k * MM + j];
            }
            c[i * MM + j] = acc;
        }
    }
    return MM * MM * 4;
}
static size_t matmul_v(uint8_t *out)
{
    float *c = (float *)out;
    vf zero = (vf)vec_splat_u32(0);
    for (int i = 0; i < MM; i++) {
        vf acc[MM / 4];
        for (int j = 0; j < MM / 4; j++) {
            acc[j] = zero;
        }
        for (int k = 0; k < MM; k += 4) {
            vf a4 = vec_ld((i * MM + k) * 4, MA);
            vf as[4] = { vec_splat(a4, 0), vec_splat(a4, 1), vec_splat(a4, 2), vec_splat(a4, 3) };
            for (int kk = 0; kk < 4; kk++) {
                const float *brow = MB + (k + kk) * MM;
                for (int j = 0; j < MM / 4; j++) {
                    acc[j] = vec_madd(as[kk], vec_ld(j * 16, brow), acc[j]);
                }
            }
        }
        for (int j = 0; j < MM / 4; j++) {
            vec_st(acc[j], (i * MM + j * 4) * 4, c);
        }
    }
    return MM * MM * 4;
}

/* audio: MP3-style polyphase synthesis (matrixing 32 -> 64, 512-tap window, s16 out) */
static float *SYNV_s, *SYNV_v;
static size_t synth_s(uint8_t *out)
{
    int16_t *pcm = (int16_t *)out;
    float *V = SYNV_s;
    memset(V, 0, 1024 * 4);
    int pos = 0;
    for (int g = 0; g < NGRAN; g++) {
        const float *s = SUBB + g * 32;
        pos = (pos - 64) & 1023;
        for (int i = 0; i < 64; i++) {
            float acc = 0;
            for (int k = 0; k < 32; k++) {
                acc += SYNC[i * 32 + k] * s[k];
            }
            V[(pos + i) & 1023] = acc;
        }
        for (int j = 0; j < 32; j++) {
            float acc = 0;
            for (int i = 0; i < 16; i++) {
                int vi = (i >> 1) * 128 + (i & 1) * 96 + j;
                acc += SYNW[i * 32 + j] * V[(pos + vi) & 1023];
            }
            float x = acc * 32768.0f;
            pcm[g * 32 + j] = x >= 32767.0f ? 32767 : (x <= -32768.0f ? -32768 : (int)x);
        }
    }
    return NGRAN * 64;
}
static size_t synth_v(uint8_t *out)
{
    int16_t *pcm = (int16_t *)out;
    float *V = SYNV_v; /* 1024 + 64 spare so a 64-block never wraps */
    float tmp[32] __attribute__((aligned(16)));
    vf zero = (vf)vec_splat_u32(0);
    memset(V, 0, 1024 * 4);
    int pos = 0;
    for (int g = 0; g < NGRAN; g++) {
        const float *s = SUBB + g * 32;
        pos = (pos - 64) & 1023;
        vf sv[8];
        for (int k = 0; k < 8; k++) {
            sv[k] = vec_ld(k * 16, s);
        }
        /* 64 dot products of length 32: 4 rows at a time, then a 4x4 transpose-sum */
        for (int i = 0; i < 64; i += 4) {
            vf acc0 = zero, acc1 = zero, acc2 = zero, acc3 = zero;
            for (int k = 0; k < 8; k++) {
                acc0 = vec_madd(vec_ld(((i + 0) * 32 + k * 4) * 4, SYNC), sv[k], acc0);
                acc1 = vec_madd(vec_ld(((i + 1) * 32 + k * 4) * 4, SYNC), sv[k], acc1);
                acc2 = vec_madd(vec_ld(((i + 2) * 32 + k * 4) * 4, SYNC), sv[k], acc2);
                acc3 = vec_madd(vec_ld(((i + 3) * 32 + k * 4) * 4, SYNC), sv[k], acc3);
            }
            vf t0 = vec_mergeh(acc0, acc2), t1 = vec_mergel(acc0, acc2);
            vf t2 = vec_mergeh(acc1, acc3), t3 = vec_mergel(acc1, acc3);
            vf u0 = vec_mergeh(t0, t2), u1 = vec_mergel(t0, t2);
            vf u2 = vec_mergeh(t1, t3), u3 = vec_mergel(t1, t3);
            vf sum = vec_add(vec_add(u0, u1), vec_add(u2, u3));
            vec_st(sum, ((pos + i) & 1023) * 4, V);
        }
        /* window: 4 output samples at a time */
        for (int j = 0; j < 32; j += 4) {
            vf acc = zero;
            for (int i = 0; i < 16; i++) {
                int vi = (i >> 1) * 128 + (i & 1) * 96 + j;
                acc = vec_madd(vec_ld((i * 32 + j) * 4, SYNW), vec_ld(((pos + vi) & 1023) * 4, V), acc);
            }
            vec_st(acc, j * 4, tmp);
        }
        for (int j = 0; j < 32; j += 8) {
            vs32 a = vec_cts(vec_ld(j * 4, tmp), 15), b = vec_cts(vec_ld(j * 4 + 16, tmp), 15);
            vec_st(vec_packs(a, b), (g * 32 + j) * 2, pcm);
        }
    }
    return NGRAN * 64;
}

/* ---------------------------------------------------------------- driver */

struct kernel {
    const char *name;
    size_t (*sca)(uint8_t *);
    size_t (*vec)(uint8_t *);
    int reps;
    int same; /* both versions must give the same result */
};

static const struct kernel kernels[] = {
    { "copy",     copy_a_s,  copy_a_v,  22000, 1 },
    { "copy-u",   copy_u_s,  copy_u_v,  3200, 1 },
    { "store-u",  store_u_s, store_u_v, 3000, 1 },
    { "fill",     fill_s,    fill_v,    36000, 1 },
    { "strlen",   strlen_s,  strlen_v,  1600, 1 },
    { "adds-u8",  adds_s,    adds_v,    5900, 1 },
    { "mix-s16",  mix_s,     mix_v,     7400, 1 },
    { "pack",     pack_s,    pack_v,    3100, 1 },
    { "select",   select_s,  select_v,  6800, 1 },
    { "mixhash",  mixhash_s, mixhash_v, 2500, 1 },
    { "bswap",    bswap_s,   bswap_v,   3200, 1 },
    { "fir-s16",  fir16_s,   fir16_v,   610, 1 },
    { "saxpy",    saxpy_s,   saxpy_v,   630, 0 },
    { "recip",    recip_s,   recip_v,   560, 0 },
    { "gamma",    gamma_s,   gamma_v,   54, 0 },
    { "conv",     conv_s,    conv_v,    690, 1 },
    { "fcmp",     fcmp_s,    fcmp_v,    1500, 1 },
    { "blend",    blend_s,   blend_v,   1600, 1 },
    { "pixfmt",   pixfmt_s,  pixfmt_v,  4600, 1 },
    { "fir-f",    firf_s,    firf_v,    180, 0 },
    { "biquad",   biquad_s,  biquad_v,  820, 0 },
    { "idct",     idct_s,    idct_v,    210, 1 },
    { "xform",    xform_s,   xform_v,   160, 0 },
    { "matmul",   matmul_s,  matmul_v,  410, 0 },
    { "synth",    synth_s,   synth_v,   80, 0 },
};
#define NKERNELS (sizeof(kernels) / sizeof(kernels[0]))

static void logline(const char *logname, const char *line)
{
    printf("%s\n", line);
    if (logname) {
        FILE *f = fopen(logname, "a");
        if (f) {
            fprintf(f, "%s\n", line);
            fclose(f);
        }
    }
}

static double time_kernel(size_t (*fn)(uint8_t *), uint8_t *out, int reps, int rounds, size_t *len)
{
    double best = 1e30;
    for (int r = 0; r < rounds; r++) {
        double t0 = eclock_now();
        for (int i = 0; i < reps; i++) {
            *len = fn(out);
        }
        double t = eclock_now() - t0;
        if (t < best) {
            best = t;
        }
    }
    return best;
}

int bench_which = 3; /* 1 scalar, 2 AltiVec */
static int bench_nj = 1; /* VSCR[NJ] for the benchmark */
int run_bench(int rounds, double scale, const char *only, const char *logname)
{
    uint8_t *outS = av_alloc(256 * 1024), *outV = av_alloc(256 * 1024);
    double tsum_s = 0, tsum_v = 0;
    int bad = 0;
    char line[200];
    SYNV_s = av_alloc(1088 * 4);
    SYNV_v = av_alloc(1088 * 4);
    /* a fixed VSCR: non-Java mode (NJ=1, denormals flushed) as AltiVec code
     * that cares about speed sets it, or NJ=0 (AmigaOS starts tasks so) */
    vscr_set(bench_nj ? VSCR_NJ : 0);
    printf("bench: VSCR %08lx, %d rounds, scale %.2f\n", (unsigned long)vscr_get(), rounds, scale);
    printf("%-9s %10s %10s %7s  %-16s %-16s\n", "kernel", "scalar ms", "altivec ms", "speedup", "scalar hash", "altivec hash");
    for (unsigned k = 0; k < NKERNELS; k++) {
        const struct kernel *K = &kernels[k];
        if (only && strcmp(only, K->name)) {
            continue;
        }
        int reps = (int)(K->reps * scale + 0.5);
        if (reps < 1) {
            reps = 1;
        }
        size_t ls = 0, lv = 0;
        memset(outS, 0, 256 * 1024);
        memset(outV, 0, 256 * 1024);
        double ts = bench_which & 1 ? time_kernel(K->sca, outS, reps, rounds, &ls) : 0;
        double tv = bench_which & 2 ? time_kernel(K->vec, outV, reps, rounds, &lv) : 0;
        uint64_t hs = fnv_buf(FNV_INIT, outS, ls), hv = fnv_buf(FNV_INIT, outV, lv);
        const char *mark = bench_which != 3 ? "" : K->same ? (ls == lv && !memcmp(outS, outV, ls) ? "=" : "DIFF") : "";
        if (K->same && *mark == 'D') {
            bad++;
        }
        printf("%-9s %10.2f %10.2f %6.2fx  %08lx%08lx %08lx%08lx %s\n", K->name, ts * 1000, tv * 1000, tv > 0 ? ts / tv : 0,
               (unsigned long)(hs >> 32), (unsigned long)hs, (unsigned long)(hv >> 32), (unsigned long)hv, mark);
        snprintf(line, sizeof(line), "CPUBENCH av-%s secs=%.4f rc=0", K->name, tv);
        if (logname) {
            FILE *f = fopen(logname, "a");
            if (f) {
                fprintf(f, "%s\n", line);
                fclose(f);
            }
        }
        tsum_s += ts;
        tsum_v += tv;
    }
    snprintf(line, sizeof(line), "CPUBENCH altivec secs=%.3f rc=%d", tsum_v, bad ? 10 : 0);
    logline(logname, line);
    snprintf(line, sizeof(line), "CPUBENCH altivec-scalar secs=%.3f rc=0", tsum_s);
    logline(logname, line);
    if (bad) {
        printf("%d kernels: scalar and AltiVec results differ\n", bad);
    }
    return bad ? 10 : 0;
}

int main(int argc, char **argv)
{
    const char *mode = "all", *only = NULL, *logname = NULL;
    int rounds = 3, verbose = 0, rc = 0;
    double scale = 1.0;
    for (int a = 1; a < argc; a++) {
        if (!strncasecmp(argv[a], "ROUNDS=", 7)) {
            rounds = atoi(argv[a] + 7);
        } else if (!strncasecmp(argv[a], "SCALE=", 6)) {
            scale = atof(argv[a] + 6);
        } else if (!strncasecmp(argv[a], "ONLY=", 5)) {
            only = argv[a] + 5;
        } else if (!strncasecmp(argv[a], "LOG=", 4)) {
            logname = argv[a] + 4;
        } else if (!strncasecmp(argv[a], "NJ=", 3)) {
            bench_nj = atoi(argv[a] + 3) != 0;
        } else if (!strcasecmp(argv[a], "VEC")) {
            bench_which = 2;
        } else if (!strcasecmp(argv[a], "SCALAR")) {
            bench_which = 1;
        } else if (!strcasecmp(argv[a], "VERBOSE")) {
            verbose = 1;
        } else if (!strcasecmp(argv[a], "bench") || !strcasecmp(argv[a], "exact") || !strcasecmp(argv[a], "all")) {
            mode = argv[a];
        } else {
            printf("usage: avbench [bench|exact|all] [ROUNDS=n] [SCALE=x] [ONLY=name] [LOG=file] [VEC|SCALAR] [NJ=0|1] [VERBOSE]\n");
            return 10;
        }
    }
    uint32 vu = 0;
    IExec->GetCPUInfoTags(GCIT_VectorUnit, &vu, TAG_DONE);
    if (vu != VECTORTYPE_ALTIVEC) {
        printf("avbench: this CPU has no AltiVec (GCIT_VectorUnit %lu)\n", (unsigned long)vu);
        return 20;
    }
    if (rounds < 1) {
        rounds = 1;
    }
    init_inputs();
    if (!strcasecmp(mode, "exact") || !strcasecmp(mode, "all")) {
        rc = run_exact(only, verbose);
    }
    if (!strcasecmp(mode, "bench") || !strcasecmp(mode, "all")) {
        int r = run_bench(rounds, scale, only, logname);
        rc = r > rc ? r : rc;
    }
    eclock_close();
    return rc;
}
