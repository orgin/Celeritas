/*
 * cctest: checks the Celeritas host crypto (hw/misc/celeritas_crypto.c)
 * against the host's libcrypto, on random input:
 *   - GHASH with PCLMULQDQ against the bit-by-bit reference;
 *   - AES-GCM (128/192/256-bit keys, AAD, data split over several calls,
 *     encrypt and decrypt) against EVP AES-GCM: ciphertext and tag;
 *   - AES-CTR with a 32-bit counter (wrap included) against AES-ECB.
 *
 *   cc -O2 -Iinclude -DCELERITAS_HAVE_LIBCRYPTO -o cctest \
 *      tests/celeritas-crypto/cctest.c hw/misc/celeritas_crypto.c -lcrypto
 *   ./cctest [ROUNDS]
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <openssl/evp.h>
#include "hw/misc/celeritas_crypto.h"

static unsigned long long seed = 88172645463325252ull;
static uint32_t rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return (uint32_t)seed;
}
static void fill(uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        p[i] = rnd();
    }
}

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; if (fails < 20) { printf("FAIL: " __VA_ARGS__); printf("\n"); } } } while (0)

static const EVP_CIPHER *gcm(int bits)
{
    return bits == 128 ? EVP_aes_128_gcm() : bits == 192 ? EVP_aes_192_gcm() : EVP_aes_256_gcm();
}
static const EVP_CIPHER *ecb(int bits)
{
    return bits == 128 ? EVP_aes_128_ecb() : bits == 192 ? EVP_aes_192_ecb() : EVP_aes_256_ecb();
}

static void aes_block(const uint8_t *key, int bits, const uint8_t in[16], uint8_t out[16])
{
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    int l;
    EVP_EncryptInit_ex(c, ecb(bits), NULL, key, NULL);
    EVP_CIPHER_CTX_set_padding(c, 0);
    EVP_EncryptUpdate(c, out, &l, in, 16);
    EVP_CIPHER_CTX_free(c);
}

static void test_ghash(void)
{
    uint8_t H[16], X1[16], X2[16], d[16 * 64];
    for (int r = 0; r < 2000; r++) {
        fill(H, 16);
        fill(X1, 16);
        memcpy(X2, X1, 16);
        size_t n = 16 * (1 + rnd() % 64);
        fill(d, n);
        ccr_ghash(X1, H, d, n);
        ccr_ghash_generic(X2, H, d, n);
        CHECK(!memcmp(X1, X2, 16), "ghash round %d", r);
    }
}

/* one GCM message through the host functions and through EVP */
static void test_gcm_one(int bits, size_t aadlen, size_t len, int pieces)
{
    uint8_t key[32], iv[12], aad[64], *pt = malloc(len + 16), *ct1 = malloc(len + 16), *ct2 = malloc(len + 16),
                                       *back = malloc(len + 16), tag1[16], tag2[16];
    fill(key, 32);
    fill(iv, 12);
    fill(aad, sizeof aad);
    fill(pt, len);
    /* EVP */
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    int l;
    EVP_EncryptInit_ex(c, gcm(bits), NULL, key, iv);
    EVP_EncryptUpdate(c, NULL, &l, aad, (int)aadlen);
    EVP_EncryptUpdate(c, ct1, &l, pt, (int)len);
    EVP_EncryptFinal_ex(c, ct1 + l, &l);
    EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16, tag1);
    EVP_CIPHER_CTX_free(c);
    /* host functions: J0 = IV || 1, Yi = J0 + 1, Xi = GHASH(AAD) */
    uint8_t J0[16], Yi[16], Xi[16] = {0}, H[16], zero[16] = {0}, blk[16] = {0};
    memcpy(J0, iv, 12);
    J0[12] = J0[13] = J0[14] = 0;
    J0[15] = 1;
    memcpy(Yi, J0, 16);
    Yi[15] = 2;
    aes_block(key, bits, zero, H);
    for (size_t o = 0; o < aadlen; o += 16) {
        memset(blk, 0, 16);
        memcpy(blk, aad + o, aadlen - o < 16 ? aadlen - o : 16);
        ccr_ghash_generic(Xi, H, blk, 16);
    }
    size_t full = len / 16 * 16, done = 0;
    for (int p = 0; p < pieces; p++) {
        size_t n = p == pieces - 1 ? full - done : (full / 16 / pieces) * 16;
        CHECK(ccr_aes_gcm(1, key, bits, Yi, Xi, pt + done, ct2 + done, n) == 0, "gcm call");
        done += n;
    }
    if (len > full) { /* the last partial block, as OpenSSL's generic code does it */
        uint8_t ks[16];
        aes_block(key, bits, Yi, ks);
        memset(blk, 0, 16);
        for (size_t i = 0; i < len - full; i++) {
            ct2[full + i] = pt[full + i] ^ ks[i];
            blk[i] = ct2[full + i];
        }
        ccr_ghash_generic(Xi, H, blk, 16);
    }
    uint64_t abits = aadlen * 8, cbits = len * 8;
    for (int i = 0; i < 8; i++) {
        blk[7 - i] = abits >> (8 * i);
        blk[15 - i] = cbits >> (8 * i);
    }
    ccr_ghash_generic(Xi, H, blk, 16);
    uint8_t ek0[16];
    aes_block(key, bits, J0, ek0);
    for (int i = 0; i < 16; i++) {
        tag2[i] = Xi[i] ^ ek0[i];
    }
    CHECK(!memcmp(ct1, ct2, len), "gcm %d-bit ciphertext, aad %zu, len %zu, %d pieces", bits, aadlen, len, pieces);
    CHECK(!memcmp(tag1, tag2, 16), "gcm %d-bit tag, aad %zu, len %zu, %d pieces", bits, aadlen, len, pieces);
    /* decrypting the full blocks gives the plaintext and the same GHASH */
    uint8_t Yd[16], Xd[16] = {0}, Xe[16] = {0}, Ye[16];
    memcpy(Yd, J0, 16);
    Yd[15] = 2;
    memcpy(Ye, Yd, 16);
    CHECK(ccr_aes_gcm(0, key, bits, Yd, Xd, ct1, back, full) == 0, "gcm decrypt call");
    CHECK(!memcmp(back, pt, full), "gcm %d-bit decrypt, len %zu", bits, len);
    ccr_aes_gcm(1, key, bits, Ye, Xe, pt, ct2, full);
    CHECK(!memcmp(Xd, Xe, 16) && !memcmp(Yd, Ye, 16), "gcm %d-bit decrypt state", bits);
    free(pt);
    free(ct1);
    free(ct2);
    free(back);
}

static void test_ctr(void)
{
    for (int r = 0; r < 300; r++) {
        int bits = (int[]){128, 192, 256}[r % 3];
        uint8_t key[32], iv[16], ivc[16], in[16 * 40], out[16 * 40], ref[16 * 40];
        fill(key, 32);
        fill(iv, 16);
        if (r % 2) { /* close to the 32-bit wrap */
            iv[12] = iv[13] = iv[14] = 0xff;
            iv[15] = 0xff - rnd() % 20;
        }
        memcpy(ivc, iv, 16);
        size_t blocks = 1 + rnd() % 40;
        fill(in, blocks * 16);
        CHECK(ccr_aes_ctr32(key, bits, iv, in, out, blocks) == 0, "ctr call");
        CHECK(!memcmp(iv, ivc, 16), "ctr changed ivec");
        uint8_t ctr[16], ks[16];
        memcpy(ctr, iv, 16);
        for (size_t b = 0; b < blocks; b++) {
            aes_block(key, bits, ctr, ks);
            for (int i = 0; i < 16; i++) {
                ref[b * 16 + i] = in[b * 16 + i] ^ ks[i];
            }
            uint32_t lo = (uint32_t)ctr[12] << 24 | ctr[13] << 16 | ctr[14] << 8 | ctr[15];
            lo++;
            ctr[12] = lo >> 24;
            ctr[13] = lo >> 16;
            ctr[14] = lo >> 8;
            ctr[15] = lo;
        }
        CHECK(!memcmp(out, ref, blocks * 16), "ctr %d-bit round %d (%zu blocks, wrap %d)", bits, r, blocks, r % 2);
    }
}

/* OpenSSL's GCM128 flow on a 32-bit big-endian context image: setiv,
   aad and finish as OpenSSL does them, the data through ccr_gcm128_crypt in
   random pieces; checked against EVP */
static void be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void test_gcm128_one(int bits, size_t aadlen, size_t len, int enc_first)
{
    uint8_t key[32], iv[12], aad[64], *pt = malloc(len + 1), *ct = malloc(len + 1), *ref = malloc(len + 16),
                                       *back = malloc(len + 1), reftag[16], ctx[CCR_GCM128_CTX_SIZE];
    static const uint8_t zero[16];
    fill(key, 32);
    fill(iv, 12);
    fill(aad, sizeof aad);
    fill(pt, len);
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    int l;
    EVP_EncryptInit_ex(c, gcm(bits), NULL, key, iv);
    EVP_EncryptUpdate(c, NULL, &l, aad, (int)aadlen);
    EVP_EncryptUpdate(c, ref, &l, pt, (int)len);
    EVP_EncryptFinal_ex(c, ref + l, &l);
    EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16, reftag);
    EVP_CIPHER_CTX_free(c);
    for (int enc = 1; enc >= 0; enc--) {
        memset(ctx, 0xa5, sizeof ctx);
        uint8_t *Yi = ctx, *EK0 = ctx + 32, *Xi = ctx + 64, *H = ctx + 80, *Xn = ctx + 380;
        /* setiv */
        memcpy(Yi, iv, 12);
        be32(Yi + 12, 1);
        aes_block(key, bits, Yi, EK0);
        be32(Yi + 12, 2);
        memset(ctx + 48, 0, 16);
        memset(Xi, 0, 16);
        aes_block(key, bits, zero, H);
        be32(ctx + 364, 0);
        be32(ctx + 368, 0);
        /* aad */
        unsigned n = 0;
        for (size_t i = 0; i < aadlen; i++) {
            Xi[n] ^= aad[i];
            n = (n + 1) % 16;
            if (n == 0) {
                ccr_ghash_generic(Xi, H, zero, 16);
            }
        }
        be32(ctx + 368, n);
        for (int i = 0; i < 8; i++) {
            ctx[48 + 7 - i] = (uint8_t)((uint64_t)aadlen >> (8 * i));
        }
        /* data in random pieces */
        size_t done = 0;
        while (done < len) {
            size_t k = rnd() % 4 == 0 ? 1 + rnd() % 15 : 1 + rnd() % 5000;
            if (k > len - done) {
                k = len - done;
            }
            int rc = ccr_gcm128_crypt(enc, ctx, key, bits, enc ? pt + done : ref + done, enc ? ct + done : back + done, k);
            CHECK(rc == 0, "gcm128 call rc %d", rc);
            done += k;
        }
        /* finish: pending Xn, or the AAD's last step, then the lengths */
        uint32_t mres = (uint32_t)ctx[364] << 24 | ctx[365] << 16 | ctx[366] << 8 | ctx[367];
        uint32_t ares = (uint32_t)ctx[368] << 24 | ctx[369] << 16 | ctx[370] << 8 | ctx[371];
        if (mres) {
            uint8_t pad[64] = {0};
            memcpy(pad, Xn, mres);
            ccr_ghash_generic(Xi, H, pad, (mres + 15) / 16 * 16);
        } else if (ares) {
            ccr_ghash_generic(Xi, H, zero, 16);
        }
        uint8_t lb[16];
        uint64_t ab = aadlen * 8, cb = len * 8;
        for (int i = 0; i < 8; i++) {
            lb[7 - i] = ab >> (8 * i);
            lb[15 - i] = cb >> (8 * i);
        }
        ccr_ghash_generic(Xi, H, lb, 16);
        uint8_t tag[16];
        for (int i = 0; i < 16; i++) {
            tag[i] = Xi[i] ^ EK0[i];
        }
        CHECK(!memcmp(tag, reftag, 16), "gcm128 %s tag (%d-bit, aad %zu, len %zu)", enc ? "encrypt" : "decrypt", bits, aadlen, len);
        if (enc) {
            CHECK(!memcmp(ct, ref, len), "gcm128 ciphertext (%d-bit, aad %zu, len %zu)", bits, aadlen, len);
        } else {
            CHECK(!memcmp(back, pt, len), "gcm128 plaintext (%d-bit, aad %zu, len %zu)", bits, aadlen, len);
        }
    }
    (void)enc_first;
    free(pt);
    free(ct);
    free(ref);
    free(back);
}

static void bench(void)
{
    static uint8_t buf[16384], out[16384];
    uint8_t key[32], Yi[16] = {0}, Xi[16] = {0};
    fill(key, 32);
    fill(buf, sizeof buf);
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    int n = 20000;
    for (int i = 0; i < n; i++) {
        ccr_aes_gcm(1, key, 256, Yi, Xi, buf, out, sizeof buf);
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    double s = (b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) / 1e9;
    printf("AES-256-GCM, 16 KB calls: %.2f us each, %.0f MB/s\n", s * 1e6 / n, n * 16384.0 / s / 1e6);
    /* GHASH alone: the host's (PCLMULQDQ, PMULL) against the bit-by-bit one */
    for (int g = 0; g < 2; g++) {
        int m = g ? 200 : 4000;
        clock_gettime(CLOCK_MONOTONIC, &a);
        for (int i = 0; i < m; i++) {
            (g ? ccr_ghash_generic : ccr_ghash)(Xi, key, buf, sizeof buf);
        }
        clock_gettime(CLOCK_MONOTONIC, &b);
        s = (b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) / 1e9;
        printf("GHASH %s: %.0f MB/s\n", g ? "bit by bit" : "host", m * 16384.0 / s / 1e6);
    }
}

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 200;
    if (!ccr_available()) {
        printf("host crypto not built in\n");
        return 1;
    }
    test_ghash();
    test_ctr();
    for (int r = 0; r < rounds; r++) {
        int bits = (int[]){128, 192, 256}[r % 3];
        size_t aad = (size_t[]){0, 13, 16, 20, 48}[r % 5];
        size_t len = (r % 7 == 0) ? 16 * (1 + rnd() % 4) : 16 * (rnd() % 1100) + (r % 4 == 1 ? rnd() % 16 : 0);
        test_gcm_one(bits, aad, len, 1 + (int)(rnd() % 4));
    }
    for (int r = 0; r < rounds; r++) {
        test_gcm128_one((int[]){128, 192, 256}[r % 3], (size_t[]){0, 5, 13, 16, 20}[r % 5], rnd() % 40000, 1);
    }
    bench();
    printf(fails ? "%d FAILED\n" : "ALL PASSED\n", fails);
    return fails != 0;
}
