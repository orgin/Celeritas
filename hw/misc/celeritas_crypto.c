/*
 * Celeritas host crypto: AES-CTR and AES-GCM bulk work for the guest's TLS
 * and SSH libraries, done with the host's libcrypto (which picks AES-NI and
 * the like at run time) and a GHASH that uses PCLMULQDQ (x86-64) or PMULL (ARM64) when the host CPU
 * has it. See include/hw/misc/celeritas_crypto.h.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <string.h>
#include "hw/misc/celeritas_crypto.h"

static inline uint64_t ld64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v = v << 8 | p[i];
    }
    return v;
}

static inline void st64(uint8_t *p, uint64_t v)
{
    for (int i = 7; i >= 0; i--) {
        p[i] = v;
        v >>= 8;
    }
}

/* GHASH, NIST SP 800-38D algorithm 1, bit by bit: the reference */
void ccr_ghash_generic(uint8_t Xi[16], const uint8_t H[16], const uint8_t *in, size_t len)
{
    uint64_t xh = ld64(Xi), xl = ld64(Xi + 8);
    const uint64_t hh = ld64(H), hl = ld64(H + 8);
    for (size_t off = 0; off + 16 <= len; off += 16) {
        xh ^= ld64(in + off);
        xl ^= ld64(in + off + 8);
        uint64_t zh = 0, zl = 0, vh = hh, vl = hl;
        for (int i = 0; i < 128; i++) {
            uint64_t bit = i < 64 ? (xh >> (63 - i)) & 1 : (xl >> (127 - i)) & 1;
            uint64_t m = -bit;
            zh ^= vh & m;
            zl ^= vl & m;
            uint64_t lsb = vl & 1;
            vl = (vl >> 1) | (vh << 63);
            vh = (vh >> 1) ^ (-lsb & 0xe100000000000000ull);
        }
        xh = zh;
        xl = zl;
    }
    st64(Xi, xh);
    st64(Xi + 8, xl);
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>

/* Intel's carry-less multiplication white paper, algorithm 5: a * b in
   GF(2^128) on byte-reversed operands */
__attribute__((target("pclmul,ssse3"))) static __m128i gfmul(__m128i a, __m128i b)
{
    __m128i t3 = _mm_clmulepi64_si128(a, b, 0x00);
    __m128i t4 = _mm_clmulepi64_si128(a, b, 0x10);
    __m128i t5 = _mm_clmulepi64_si128(a, b, 0x01);
    __m128i t6 = _mm_clmulepi64_si128(a, b, 0x11);
    t4 = _mm_xor_si128(t4, t5);
    t5 = _mm_slli_si128(t4, 8);
    t4 = _mm_srli_si128(t4, 8);
    t3 = _mm_xor_si128(t3, t5);
    t6 = _mm_xor_si128(t6, t4);
    __m128i t7 = _mm_srli_epi32(t3, 31);
    __m128i t8 = _mm_srli_epi32(t6, 31);
    t3 = _mm_slli_epi32(t3, 1);
    t6 = _mm_slli_epi32(t6, 1);
    __m128i t9 = _mm_srli_si128(t7, 12);
    t8 = _mm_slli_si128(t8, 4);
    t7 = _mm_slli_si128(t7, 4);
    t3 = _mm_or_si128(t3, t7);
    t6 = _mm_or_si128(t6, t8);
    t6 = _mm_or_si128(t6, t9);
    t7 = _mm_slli_epi32(t3, 31);
    t8 = _mm_slli_epi32(t3, 30);
    t9 = _mm_slli_epi32(t3, 25);
    t7 = _mm_xor_si128(t7, t8);
    t7 = _mm_xor_si128(t7, t9);
    t8 = _mm_srli_si128(t7, 4);
    t7 = _mm_slli_si128(t7, 12);
    t3 = _mm_xor_si128(t3, t7);
    __m128i t2 = _mm_srli_epi32(t3, 1);
    t4 = _mm_srli_epi32(t3, 2);
    t5 = _mm_srli_epi32(t3, 7);
    t2 = _mm_xor_si128(t2, t4);
    t2 = _mm_xor_si128(t2, t5);
    t2 = _mm_xor_si128(t2, t8);
    t3 = _mm_xor_si128(t3, t2);
    return _mm_xor_si128(t6, t3);
}

__attribute__((target("pclmul,ssse3"))) static void ghash_clmul(uint8_t Xi[16], const uint8_t H[16],
                                                                const uint8_t *in, size_t len)
{
    const __m128i rev = _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
    __m128i h = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)H), rev);
    __m128i x = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)Xi), rev);
    for (size_t off = 0; off + 16 <= len; off += 16) {
        __m128i d = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(in + off)), rev);
        x = gfmul(_mm_xor_si128(x, d), h);
    }
    _mm_storeu_si128((__m128i *)Xi, _mm_shuffle_epi8(x, rev));
}

static int have_clmul(void)
{
    static int have = -1;
    if (have < 0) {
        __builtin_cpu_init();
        have = __builtin_cpu_supports("pclmul") && __builtin_cpu_supports("ssse3");
    }
    return have;
}

void ccr_ghash(uint8_t Xi[16], const uint8_t H[16], const uint8_t *in, size_t len)
{
    if (have_clmul()) {
        ghash_clmul(Xi, H, in, len);
    } else {
        ccr_ghash_generic(Xi, H, in, len);
    }
}
#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__)) && \
    (defined(__linux__) || defined(__APPLE__))
#include <arm_neon.h>
#ifdef __linux__
#include <sys/auxv.h>
#endif
#ifdef __clang__
#define CCR_PMULL __attribute__((target("aes")))
#else
#define CCR_PMULL __attribute__((target("+crypto")))
#endif

/* 64 x 64 -> 128 carry-less (PMULL): *hi:*lo */
CCR_PMULL static inline void clmul64(uint64_t a, uint64_t b, uint64_t *hi, uint64_t *lo)
{
    uint64x2_t r = vreinterpretq_u64_p128(vmull_p64((poly64_t)a, (poly64_t)b));
    *lo = vgetq_lane_u64(r, 0);
    *hi = vgetq_lane_u64(r, 1);
}

/*
 * a * b in GF(2^128) on byte-reversed operands (each a 128-bit number
 * ah:al), as gfmul above: the 256-bit carry-less product, shifted left one
 * bit (the bit order is reflected), reduced by x^128 + x^7 + x^2 + x + 1
 * (Intel's white paper, algorithm 5, in 64-bit halves).
 */
CCR_PMULL static void gfmul64(uint64_t ah, uint64_t al, uint64_t bh, uint64_t bl, uint64_t *rh, uint64_t *rl)
{
    uint64_t p0h, p0l, p1h, p1l, mah, mal, mbh, mbl;
    clmul64(al, bl, &p0h, &p0l);
    clmul64(ah, bh, &p1h, &p1l);
    clmul64(al, bh, &mah, &mal);
    clmul64(ah, bl, &mbh, &mbl);
    uint64_t mh = mah ^ mbh, ml = mal ^ mbl;
    /* X3:X2:X1:X0 = p1 << 128 ^ m << 64 ^ p0 */
    uint64_t x0 = p0l, x1 = p0h ^ ml, x2 = p1l ^ mh, x3 = p1h;
    /* << 1 */
    x3 = x3 << 1 | x2 >> 63;
    x2 = x2 << 1 | x1 >> 63;
    x1 = x1 << 1 | x0 >> 63;
    x0 <<= 1;
    /* reduction */
    uint64_t d = x1 ^ (x0 << 63) ^ (x0 << 62) ^ (x0 << 57);
    uint64_t e1 = d >> 1, e0 = x0 >> 1 | d << 63;
    uint64_t f1 = d >> 2, f0 = x0 >> 2 | d << 62;
    uint64_t g1 = d >> 7, g0 = x0 >> 7 | d << 57;
    *rh = x3 ^ d ^ e1 ^ f1 ^ g1;
    *rl = x2 ^ x0 ^ e0 ^ f0 ^ g0;
}

static int have_pmull(void)
{
#ifdef __APPLE__
    return 1; /* every Apple Silicon CPU has it */
#else
    static int have = -1;
    if (have < 0) {
        have = (getauxval(AT_HWCAP) & HWCAP_PMULL) != 0;
    }
    return have;
#endif
}

void ccr_ghash(uint8_t Xi[16], const uint8_t H[16], const uint8_t *in, size_t len)
{
    if (!have_pmull()) {
        ccr_ghash_generic(Xi, H, in, len);
        return;
    }
    uint64_t xh = ld64(Xi), xl = ld64(Xi + 8);
    const uint64_t hh = ld64(H), hl = ld64(H + 8);
    for (size_t off = 0; off + 16 <= len; off += 16) {
        gfmul64(xh ^ ld64(in + off), xl ^ ld64(in + off + 8), hh, hl, &xh, &xl);
    }
    st64(Xi, xh);
    st64(Xi + 8, xl);
}
#else
void ccr_ghash(uint8_t Xi[16], const uint8_t H[16], const uint8_t *in, size_t len)
{
    ccr_ghash_generic(Xi, H, in, len);
}
#endif

#ifdef CELERITAS_HAVE_LIBCRYPTO
#include <openssl/evp.h>

int ccr_available(void)
{
    return 1;
}

static const EVP_CIPHER *ctr_cipher(int keybits)
{
    switch (keybits) {
    case 128:
        return EVP_aes_128_ctr();
    case 192:
        return EVP_aes_192_ctr();
    case 256:
        return EVP_aes_256_ctr();
    }
    return NULL;
}

/* one EVP context per thread (each vCPU thread), reused */
static EVP_CIPHER_CTX *thread_ctx(void)
{
    static __thread EVP_CIPHER_CTX *ctx;
    if (!ctx) {
        ctx = EVP_CIPHER_CTX_new();
    }
    return ctx;
}

/* keystream XOR for blocks from the counter block ctr, 128-bit counting by
   libcrypto: the caller keeps runs within one 32-bit counter cycle */
static int ctr_run(EVP_CIPHER_CTX *c, const EVP_CIPHER *ci, int keybits, const uint8_t *key,
                   const uint8_t ctr[16], const uint8_t *in, uint8_t *out, size_t blocks)
{
    /* the thread's context keeps the last key's schedule: the same key
       (a TLS connection's records) sets only the counter block */
    static __thread uint8_t last[32];
    static __thread int lastbits;
    int outl;
    if (keybits == lastbits && !memcmp(key, last, keybits / 8)) {
        if (!EVP_EncryptInit_ex(c, NULL, NULL, NULL, ctr)) {
            lastbits = 0;
            return -1;
        }
    } else {
        if (!EVP_EncryptInit_ex(c, ci, NULL, key, ctr)) {
            lastbits = 0;
            return -1;
        }
        memcpy(last, key, keybits / 8);
        lastbits = keybits;
    }
    while (blocks > 0) {
        size_t n = blocks > (1u << 20) ? (1u << 20) : blocks;
        if (!EVP_EncryptUpdate(c, out, &outl, in, (int)(n * 16))) {
            return -1;
        }
        in += n * 16;
        out += n * 16;
        blocks -= n;
    }
    return 0;
}

/* counter mode with a 32-bit counter: runs split where the counter wraps */
static int ctr32(const uint8_t *key, int keybits, const uint8_t ivec[16], const uint8_t *in, uint8_t *out,
                 size_t blocks)
{
    const EVP_CIPHER *ci = ctr_cipher(keybits);
    EVP_CIPHER_CTX *c = thread_ctx();
    if (!ci || !c) {
        return -1;
    }
    uint8_t ctr[16];
    memcpy(ctr, ivec, 16);
    while (blocks > 0) {
        uint32_t lo = (uint32_t)ctr[12] << 24 | ctr[13] << 16 | ctr[14] << 8 | ctr[15];
        uint64_t room = 0x100000000ull - lo;
        size_t n = blocks < room ? blocks : (size_t)room;
        if (ctr_run(c, ci, keybits, key, ctr, in, out, n)) {
            return -1;
        }
        in += n * 16;
        out += n * 16;
        blocks -= n;
        lo += (uint32_t)n;
        ctr[12] = lo >> 24;
        ctr[13] = lo >> 16;
        ctr[14] = lo >> 8;
        ctr[15] = lo;
    }
    return 0;
}

int ccr_aes_ctr32(const uint8_t *key, int keybits, const uint8_t ivec[16], const uint8_t *in, uint8_t *out,
                  size_t blocks)
{
    return ctr32(key, keybits, ivec, in, out, blocks);
}

int ccr_aes_block(const uint8_t *key, int keybits, const uint8_t in[16], uint8_t out[16])
{
    static __thread EVP_CIPHER_CTX *c;
    static __thread uint8_t last[32];
    static __thread int lastbits;
    int outl;
    if (!c && !(c = EVP_CIPHER_CTX_new())) {
        return -1;
    }
    if (keybits != lastbits || memcmp(key, last, keybits / 8)) {
        const EVP_CIPHER *ci = keybits == 128 ? EVP_aes_128_ecb() : keybits == 192 ? EVP_aes_192_ecb()
                             : keybits == 256 ? EVP_aes_256_ecb() : NULL;
        if (!ci || !EVP_EncryptInit_ex(c, ci, NULL, key, NULL)) {
            lastbits = 0;
            return -1;
        }
        EVP_CIPHER_CTX_set_padding(c, 0);
        memcpy(last, key, keybits / 8);
        lastbits = keybits;
    }
    return EVP_EncryptUpdate(c, out, &outl, in, 16) ? 0 : -1;
}

int ccr_aes_gcm(int enc, const uint8_t *key, int keybits, uint8_t Yi[16], uint8_t Xi[16], const uint8_t *in,
                uint8_t *out, size_t len)
{
    static const uint8_t zero[16];
    uint8_t H[16];
    size_t blocks = len / 16;
    if (len % 16) {
        return -1;
    }
    /* H = AES_K(0), with the block cipher's cached key schedule */
    if (ccr_aes_block(key, keybits, zero, H)) {
        return -1;
    }
    if (!enc) {
        ccr_ghash(Xi, H, in, len);
    }
    if (ctr32(key, keybits, Yi, in, out, blocks)) {
        return -1;
    }
    if (enc) {
        ccr_ghash(Xi, H, out, len);
    }
    uint32_t lo = (uint32_t)Yi[12] << 24 | Yi[13] << 16 | Yi[14] << 8 | Yi[15];
    lo += (uint32_t)blocks;
    Yi[12] = lo >> 24;
    Yi[13] = lo >> 16;
    Yi[14] = lo >> 8;
    Yi[15] = lo;
    return 0;
}

/* GCM128_CONTEXT on a 32-bit big-endian guest */
enum { G_YI = 0, G_EKI = 16, G_LEN = 48, G_XI = 64, G_H = 80, G_MRES = 364, G_ARES = 368, G_XN = 380 };

static uint32_t ld32be(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static void st32be(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

/*
 * The state OpenSSL keeps: Xi the GHASH of everything before the mres
 * bytes in Xn (ciphertext not hashed yet), EKi the keystream block of the
 * current partial block (position mres % 16), Yi the next counter block.
 * Any split between Xi and Xn that keeps that meaning is equivalent: OpenSSL
 * itself flushes Xn at different points depending on the call lengths. This
 * keeps at most the current partial block in Xn.
 */
int ccr_gcm128_crypt(int enc, uint8_t *ctx, const uint8_t *key, int keybits, const uint8_t *in, uint8_t *out,
                     size_t len)
{
    static const uint8_t zero[16];
    uint8_t *Yi = ctx + G_YI, *EKi = ctx + G_EKI, *Xi = ctx + G_XI, *H = ctx + G_H, *Xn = ctx + G_XN;
    uint64_t mlen = ld64(ctx + G_LEN + 8) + len;
    uint32_t mres = ld32be(ctx + G_MRES), ares = ld32be(ctx + G_ARES);

    if (mlen > ((1ull << 36) - 32) || mres > 48 || ares > 16 || (ares && len == 0)) {
        return 1;
    }
    st64(ctx + G_LEN + 8, mlen);
    if (ares) { /* the AAD's last GHASH step */
        ccr_ghash(Xi, H, zero, 16);
        st32be(ctx + G_ARES, 0);
    }
    /* finish the partial block in progress (mres % 16 bytes of it done) */
    uint32_t n = mres % 16;
    while (n && len) {
        uint8_t c = enc ? (*out++ = *in++ ^ EKi[n]) : *in;
        if (!enc) {
            *out++ = *in++ ^ EKi[n];
        }
        Xn[mres++] = c;
        len--;
        n = (n + 1) % 16;
    }
    if (n) {
        st32be(ctx + G_MRES, mres);
        return 0;
    }
    if (mres) { /* whole pending blocks */
        ccr_ghash(Xi, H, Xn, mres);
        mres = 0;
    }
    size_t full = len / 16;
    if (full) {
        if (!enc) {
            ccr_ghash(Xi, H, in, full * 16);
        }
        if (ctr32(key, keybits, Yi, in, out, full)) {
            return -1;
        }
        if (enc) {
            ccr_ghash(Xi, H, out, full * 16);
        }
        st32be(Yi + 12, ld32be(Yi + 12) + (uint32_t)full);
        in += full * 16;
        out += full * 16;
        len -= full * 16;
    }
    if (len) { /* the start of a new partial block */
        if (ccr_aes_block(key, keybits, Yi, EKi)) {
            return -1;
        }
        st32be(Yi + 12, ld32be(Yi + 12) + 1);
        for (size_t i = 0; i < len; i++) {
            uint8_t c = enc ? (out[i] = in[i] ^ EKi[i]) : in[i];
            if (!enc) {
                out[i] = in[i] ^ EKi[i];
            }
            Xn[mres++] = c;
        }
    }
    st32be(ctx + G_MRES, mres);
    return 0;
}
#else
int ccr_available(void)
{
    return 0;
}

int ccr_aes_ctr32(const uint8_t *key, int keybits, const uint8_t ivec[16], const uint8_t *in, uint8_t *out,
                  size_t blocks)
{
    return -1;
}

int ccr_aes_gcm(int enc, const uint8_t *key, int keybits, uint8_t Yi[16], uint8_t Xi[16], const uint8_t *in,
                uint8_t *out, size_t len)
{
    return -1;
}

int ccr_aes_block(const uint8_t *key, int keybits, const uint8_t in[16], uint8_t out[16])
{
    return -1;
}

int ccr_gcm128_crypt(int enc, uint8_t *ctx, const uint8_t *key, int keybits, const uint8_t *in, uint8_t *out,
                     size_t len)
{
    return -1;
}
#endif
