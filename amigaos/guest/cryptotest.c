/*
 * cryptotest: checks AES-GCM and AES-CTR through AmiSSL, with and without
 * Celeritas host crypto, and times them.
 *
 * A Celeritas AmiSSL hands updates of 256 bytes or more to the host and does
 * smaller ones itself. So each message is encrypted twice: in one update (the
 * host's path) and in random small pieces (the guest's own path); ciphertext
 * and tag must agree, and both must decrypt (in one go and in pieces) with the
 * tag accepted. Sizes from 256 bytes to 2.5 MB (above the 1 MB request limit),
 * 128/192/256-bit keys, with and without AAD.
 *
 *   cryptotest [ROUNDS]          "CRYPTOTEST" lines; last line ALL PASSED / n FAILED
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <proto/exec.h>
#include <openssl/evp.h>
#include <libraries/amisslmaster.h>

/* the 5.1 API (amissl_v3xx: any AmiSSL 5.1 or newer), or with -DAMISSL6 and
   the AmiSSL 6 SDK the 6.1 API (amissl_v41x); the SDK default would ask for
   its own exact version */
#ifdef AMISSL6
LONG AmiSSLAPIVersion = AMISSL_V4xx;
#else
LONG AmiSSLAPIVersion = AMISSL_V3xx;
#endif

static unsigned int seed = 12345;
static unsigned int rnd(void)
{
    seed = seed * 1103515245u + 12345u;
    return seed >> 8;
}
static void fill(unsigned char *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        p[i] = rnd();
    }
}

static int fails;
static void out(const char *fmt, const char *a, long b, long c)
{
    char line[200];
    snprintf(line, sizeof line, fmt, a, b, c);
    printf("%s", line);
    IExec->DebugPrintF("%s", line);
}
#define FAIL(what, bits, len) do { fails++; out("CRYPTOTEST FAIL %s (%ld-bit, %ld bytes)\n", what, bits, len); } while (0)

static const EVP_CIPHER *gcm(int bits)
{
    return bits == 128 ? EVP_aes_128_gcm() : bits == 192 ? EVP_aes_192_gcm() : EVP_aes_256_gcm();
}
static const EVP_CIPHER *ctr(int bits)
{
    return bits == 128 ? EVP_aes_128_ctr() : bits == 192 ? EVP_aes_192_ctr() : EVP_aes_256_ctr();
}

/* in pieces (max) or whole (max == 0); returns 1 on success */
static int run(const EVP_CIPHER *ci, int enc, const unsigned char *key, const unsigned char *iv,
               const unsigned char *aad, int aadlen, const unsigned char *in, size_t len, unsigned char *o,
               unsigned char *tag, size_t max)
{
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    int l, ok = 1;
    int is_gcm = EVP_CIPHER_get_mode(ci) == EVP_CIPH_GCM_MODE;
    ok &= EVP_CipherInit_ex(c, ci, NULL, key, iv, enc);
    if (is_gcm && aadlen) {
        ok &= EVP_CipherUpdate(c, NULL, &l, aad, aadlen);
    }
    size_t done = 0;
    while (done < len) {
        size_t n = max ? 1 + rnd() % max : len - done;
        if (n > len - done) {
            n = len - done;
        }
        ok &= EVP_CipherUpdate(c, o + done, &l, in + done, (int)n);
        done += n;
    }
    if (is_gcm && !enc) {
        ok &= EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_TAG, 16, tag);
    }
    ok &= EVP_CipherFinal_ex(c, o + done, &l);
    if (is_gcm && enc) {
        ok &= EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16, tag);
    }
    EVP_CIPHER_CTX_free(c);
    return ok;
}

static void one(int is_gcm, int bits, size_t len, int aadlen)
{
    unsigned char key[32], iv[16], aad[64], t1[16], t2[16];
    unsigned char *pt = malloc(len + 16), *c1 = malloc(len + 16), *c2 = malloc(len + 16), *b = malloc(len + 16);
    const EVP_CIPHER *ci = is_gcm ? gcm(bits) : ctr(bits);
    const char *name = is_gcm ? "gcm" : "ctr";
    fill(key, 32);
    fill(iv, 16);
    fill(aad, sizeof aad);
    fill(pt, len);
    if (is_gcm && rnd() % 2) { /* a counter that wraps within the message */
        iv[0] = rnd();
    }
    if (!is_gcm && rnd() % 2) {
        iv[12] = iv[13] = iv[14] = 0xff;
        iv[15] = 0xff - rnd() % 8;
    }
    if (!run(ci, 1, key, iv, aad, aadlen, pt, len, c1, t1, 0) || !run(ci, 1, key, iv, aad, aadlen, pt, len, c2, t2, 200)) {
        FAIL("encrypt call", bits, (long)len);
    } else if (memcmp(c1, c2, len) || (is_gcm && memcmp(t1, t2, 16))) {
        out("CRYPTOTEST FAIL %s whole != pieces (%ld-bit, %ld bytes)\n", name, bits, (long)len);
        fails++;
    }
    if (!run(ci, 0, key, iv, aad, aadlen, c1, len, b, t1, 0) || memcmp(b, pt, len)) {
        FAIL(is_gcm ? "gcm decrypt whole" : "ctr decrypt whole", bits, (long)len);
    }
    if (!run(ci, 0, key, iv, aad, aadlen, c1, len, b, t1, 200) || memcmp(b, pt, len)) {
        FAIL(is_gcm ? "gcm decrypt pieces" : "ctr decrypt pieces", bits, (long)len);
    }
    if (is_gcm && len > 300) { /* a changed byte must fail the tag */
        c1[len / 2] ^= 1;
        if (run(ci, 0, key, iv, aad, aadlen, c1, len, b, t1, 0)) {
            FAIL("gcm tag accepted a changed message", bits, (long)len);
        }
    }
    free(pt);
    free(c1);
    free(c2);
    free(b);
}

static void bench(const char *name, const EVP_CIPHER *ci)
{
    static unsigned char buf[16384], o[16384 + 16];
    unsigned char key[32], iv[16];
    int l;
    fill(key, 32);
    fill(iv, 16);
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    EVP_EncryptInit_ex(c, ci, NULL, key, iv);
    clock_t t0 = clock();
    long n = 0;
    while (clock() - t0 < CLOCKS_PER_SEC) {
        for (int i = 0; i < 16; i++) {
            EVP_EncryptUpdate(c, o, &l, buf, sizeof buf);
        }
        n += 16;
    }
    double s = (double)(clock() - t0) / CLOCKS_PER_SEC;
    EVP_CIPHER_CTX_free(c);
    char line[120];
    snprintf(line, sizeof line, "CRYPTOTEST speed %-12s %8.1f MB/s (16 KB updates)\n", name, n * 16384.0 / s / 1e6);
    printf("%s", line);
    IExec->DebugPrintF("%s", line);
}

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 60;
    static const size_t sizes[] = {256, 257, 1000, 4096, 16384, 16400, 65536, 100000, 1048576 + 48, 2621440 + 5};
    for (int r = 0; r < rounds; r++) {
        size_t len = sizes[r % 10] + (r >= 10 ? rnd() % 64 : 0);
        int bits = (int[]){128, 192, 256}[r % 3];
        one(1, bits, len, (int)(rnd() % 3) * 13);
        one(0, bits, len, 0);
    }
    bench("aes-256-gcm", EVP_aes_256_gcm());
    bench("aes-128-gcm", EVP_aes_128_gcm());
    bench("aes-128-ctr", EVP_aes_128_ctr());
    char line[80];
    snprintf(line, sizeof line, fails ? "CRYPTOTEST %d FAILED\n" : "CRYPTOTEST ALL PASSED\n", fails);
    printf("%s", line);
    IExec->DebugPrintF("%s", line);
    return fails ? 10 : 0;
}
