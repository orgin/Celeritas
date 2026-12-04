/*
 * Celeritas archive decoding on the host, for celeritas-accel's CA_REG_XAD
 * (xadmaster.library's clients through celxad.library). A session takes
 * one packed stream and decodes it to exactly the size the guest expects;
 * anything unexpected refuses the session, and the guest's own client
 * decodes instead.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MISC_CELERITAS_XAD_H
#define HW_MISC_CELERITAS_XAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CXA_SESSIONS 16

/* a new session (CA_XM_* method): its id (1..CXA_SESSIONS), or 0 */
uint32_t cxa_open(uint32_t owner, uint32_t method, uint32_t param, uint64_t size);
/* packed bytes appended: 0, or -1 (unknown session, too much) */
int cxa_feed(uint32_t id, const uint8_t *p, size_t n);
/* decoding for at most budget_ns: 0 done, 1 more, -1 refused (session dead);
   *now_done is set when this call finished it */
int cxa_decode(uint32_t id, int64_t budget_ns, bool *now_done);
/* the decoded bytes of a finished session [pos, pos + len): a pointer, or NULL */
const uint8_t *cxa_output(uint32_t id, uint64_t pos, uint64_t len);
/* bytes from pos to the end of the decoder run that holds it (LZX: where
   the client's write stops; other methods: the rest) */
uint64_t cxa_next(uint32_t id, uint64_t pos);
void cxa_close(uint32_t id);
void cxa_drop_owner(uint32_t owner);
void cxa_reset(void);

uint16_t cxa_crc16(uint16_t crc, const uint8_t *p, size_t n); /* CRC-16/ARC, as xadmaster's XADCRC16_ID1 */
uint32_t cxa_crc32(uint32_t crc, const uint8_t *p, size_t n); /* CRC-32 without the final xor of zlib's */

/* the decoders on whole buffers (also for host tests): 0, or -1 */
int cxa_inflate(const uint8_t *in, size_t inlen, uint8_t *out, size_t outlen, size_t *used);
int cxa_unlha(const uint8_t *in, size_t inlen, uint8_t *out, size_t outlen, unsigned dicbit);
int cxa_unlzx(const uint8_t *in, size_t inlen, uint8_t *out, size_t outlen);
int cxa_unlzx_runs(const uint8_t *in, size_t inlen, uint8_t *out, size_t outlen, uint64_t **runs, size_t *nruns);

#endif
