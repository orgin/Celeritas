/*
 * Celeritas host crypto: the bulk cipher work of celeritas-accel version 3
 * (include/hw/misc/celeritas_accel.h), on host memory. No QEMU types: the
 * device (celeritas_accel.c) and the host test (tests/celeritas-crypto)
 * both build this file.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CELERITAS_CRYPTO_H
#define CELERITAS_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

/* true when the host side is built in (libcrypto found) */
int ccr_available(void);

/*
 * AES in counter mode the way OpenSSL's ctr128_f stream functions do it:
 * blocks of keystream from the 16-byte counter block ivec, whose last 4
 * bytes are a big-endian counter that wraps within 32 bits; ivec itself is
 * not changed. keybits 128, 192 or 256. Returns 0, or -1 on a host error.
 */
int ccr_aes_ctr32(const uint8_t *key, int keybits, const uint8_t ivec[16], const uint8_t *in, uint8_t *out,
                  size_t blocks);

/*
 * AES-GCM bulk: len (a multiple of 16) bytes from in to out, with Yi the
 * next counter block (advanced, 32-bit counter) and Xi the GHASH
 * accumulator (updated with the ciphertext: out when encrypting, in when
 * decrypting), both 16 bytes in the specification's byte order. H is
 * AES_K(0). Returns 0, or -1 on a host error.
 */
int ccr_aes_gcm(int enc, const uint8_t *key, int keybits, uint8_t Yi[16], uint8_t Xi[16], const uint8_t *in,
                uint8_t *out, size_t len);

/* one AES block (ECB), the key schedule cached per thread; 0 or -1 */
int ccr_aes_block(const uint8_t *key, int keybits, const uint8_t in[16], uint8_t out[16]);

/*
 * OpenSSL's CRYPTO_gcm128_encrypt/decrypt (AmiSSL 5 and 6, 32-bit
 * big-endian GCM128_CONTEXT, GHASH with a 48-byte Xn buffer) on an image of
 * the context: CCR_GCM128_CTX_SIZE bytes from the guest, changed in place.
 * in_addr/out_addr are the guest addresses (OpenSSL's alignment test).
 * Returns 0 when done exactly as OpenSSL would leave the context (an
 * equivalent GHASH state), 1 when the guest should do it itself (cases left
 * out), -1 on a host error.
 */
#define CCR_GCM128_CTX_SIZE 428
int ccr_gcm128_crypt(int enc, uint8_t *ctx, const uint8_t *key, int keybits, const uint8_t *in, uint8_t *out,
                     size_t len);

/* GHASH of len (multiple of 16) bytes into Xi with the hash key H (for tests) */
void ccr_ghash(uint8_t Xi[16], const uint8_t H[16], const uint8_t *in, size_t len);
/* the portable version, whatever the host has (for tests) */
void ccr_ghash_generic(uint8_t Xi[16], const uint8_t H[16], const uint8_t *in, size_t len);

#endif
