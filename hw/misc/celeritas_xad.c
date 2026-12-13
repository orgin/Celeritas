/*
 * Celeritas archive decoding on the host: the packed streams of LhA, Zip,
 * gzip and LZX archives, decoded for xadmaster.library's clients (through
 * celxad.library and celeritas-accel's CA_REG_XAD). See
 * include/hw/misc/celeritas_xad.h and celeritas_accel.h.
 *
 * Exactness: decoding a valid stream gives one result, so a session is
 * only finished when it decodes to exactly the size the guest expects;
 * the guest then compares the archive's CRC (CA_XDOP_CHECK) before it
 * writes a byte. Anything else refuses the session, and the guest's own
 * client decodes the entry as before (with its own errors for damaged
 * data).
 *
 * Long streams are decoded in a coroutine that yields after a few
 * milliseconds, so the single guest CPU is never held for long.
 *
 * The LhA decoder follows libxad's (xadmaster's clients, LGPL 2.1 by Dirk
 * Stoecker; used here under the GPL as section 3 of the LGPL 2.1 allows),
 * generalised from -lh5- to -lh4- .. -lh7-.
 *
 * Copyright (c) 2026 Celeritas contributors
 * Copyright (C) 1998 and later by Dirk Stoecker (the LhA decoding)
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifdef CXA_STANDALONE
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>
#define g_try_malloc malloc
#define g_free free
#define g_new0(t, n) ((t *)calloc((n), sizeof(t)))
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
#else
#include "qemu/osdep.h"
#include "qemu/coroutine.h"
#include "qemu/timer.h"
#include <zlib.h>
#endif
#include "hw/misc/celeritas_accel.h"
#include "hw/misc/celeritas_xad.h"

/* ---- time slices ---- */

static int64_t cxa_deadline; /* host clock, ns; 0 = no limit */
static bool __attribute__((unused)) cxa_in_coroutine;
static bool cxa_cancel;

static int64_t now_ns(void)
{
#ifdef CXA_STANDALONE
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
#else
    return get_clock();
#endif
}

/* called by the decoders now and then: -1 when the session is being closed */
static int cxa_slice(void)
{
#ifndef CXA_STANDALONE
    if (cxa_in_coroutine && cxa_deadline && now_ns() > cxa_deadline) {
        qemu_coroutine_yield();
    }
#endif
    return cxa_cancel ? -1 : 0;
}

#define SLICE_BYTES (256u << 10) /* output between time checks */

/* ---- CRCs ---- */

uint16_t cxa_crc16(uint16_t crc, const uint8_t *p, size_t n)
{
    static uint16_t t[256];
    if (!t[1]) {
        for (unsigned i = 0; i < 256; i++) {
            uint16_t c = i;
            for (int k = 0; k < 8; k++) {
                c = (c & 1) ? (c >> 1) ^ 0xA001 : c >> 1;
            }
            t[i] = c;
        }
    }
    while (n--) {
        crc = t[(crc ^ *p++) & 0xff] ^ (crc >> 8);
    }
    return crc;
}

uint32_t cxa_crc32(uint32_t crc, const uint8_t *p, size_t n)
{
    /* xadCalcCRC32(XADCRC32_ID1, init, ...) is zlib's crc32 without the
       inversions: crc32() inverts in and out */
    while (n) {
        uInt k = n > (1u << 30) ? (1u << 30) : (uInt)n;
        crc = ~crc32(~crc, p, k);
        p += k;
        n -= k;
    }
    return crc;
}

/* ---- deflate ---- */

int cxa_inflate(const uint8_t *in, size_t inlen, uint8_t *out, size_t outlen, size_t *used)
{
    z_stream z;
    memset(&z, 0, sizeof z);
    if (inflateInit2(&z, -15) != Z_OK) {
        return -1;
    }
    size_t done = 0;
    int rc = Z_OK;
    z.next_in = (Bytef *)in;
    size_t inleft = inlen;
    while (rc == Z_OK) {
        uInt ia = inleft > (1u << 30) ? (1u << 30) : (uInt)inleft;
        z.next_in = (Bytef *)in + (inlen - inleft);
        z.avail_in = ia;
        /* one byte of room past the end shows a stream longer than expected */
        size_t room = outlen - done + 1;
        uInt oa = room > SLICE_BYTES ? SLICE_BYTES : (uInt)room;
        uint8_t spare;
        z.next_out = done < outlen ? out + done : &spare;
        z.avail_out = done < outlen ? (oa > outlen - done ? (uInt)(outlen - done) : oa) : 1;
        uInt before_out = z.avail_out;
        rc = inflate(&z, Z_NO_FLUSH);
        inleft -= ia - z.avail_in;
        size_t got = before_out - z.avail_out;
        if (done >= outlen && got) {
            rc = Z_DATA_ERROR; /* more data than expected */
            break;
        }
        done += got;
        if (rc == Z_BUF_ERROR && got == 0 && z.avail_in == 0) {
            break; /* the stream needs more than there is */
        }
        if (rc == Z_BUF_ERROR) {
            rc = Z_OK;
        }
        if (cxa_slice() < 0) {
            rc = Z_DATA_ERROR;
        }
    }
    inflateEnd(&z);
    if (used) {
        *used = inlen - inleft;
    }
    return rc == Z_STREAM_END && done == outlen ? 0 : -1;
}

/* ---- LhA -lh4- .. -lh7- (libxad's decoder) ---- */

#define LH_UCHAR_MAX 255
#define LH_MAXMATCH  256
#define LH_THRESHOLD 3
#define LH_NC        (LH_UCHAR_MAX + LH_MAXMATCH + 2 - LH_THRESHOLD)
#define LH_NPT       0x80
#define LH_CBIT      9
#define LH_TBIT      5
#define LH_NT        (16 + 3)

typedef struct LhDec {
    const uint8_t *in;
    size_t inlen, inpos;
    unsigned overrun; /* bytes read past the packed data */
    bool error;
    uint16_t bitbuf;
    uint8_t subbitbuf, bitcount;
    int np, pbit;
    uint16_t blocksize;
    uint16_t c_table[4096];
    uint16_t pt_table[256];
    uint16_t left[2 * LH_NC - 1];
    uint16_t right[2 * LH_NC - 1];
    uint8_t c_len[LH_NC];
    uint8_t pt_len[LH_NPT];
} LhDec;

static uint8_t lh_getc(LhDec *d)
{
    if (d->inpos < d->inlen) {
        return d->in[d->inpos++];
    }
    d->overrun++; /* the bit buffer reads up to two bytes ahead */
    if (d->overrun > 8) {
        d->error = true;
    }
    return 0;
}

static void lh_fillbuf(LhDec *d, uint8_t n)
{
    while (n > d->bitcount) {
        n -= d->bitcount;
        d->bitbuf = (d->bitbuf << d->bitcount) + (d->subbitbuf >> (8 - d->bitcount));
        d->subbitbuf = lh_getc(d);
        d->bitcount = 8;
    }
    d->bitcount -= n;
    d->bitbuf = (d->bitbuf << n) + (d->subbitbuf >> (8 - n));
    d->subbitbuf <<= n;
}

static uint16_t lh_getbits(LhDec *d, uint8_t n)
{
    uint16_t x = d->bitbuf >> (16 - n);
    lh_fillbuf(d, n);
    return x;
}

static void lh_make_table(LhDec *d, int16_t nchar, uint8_t bitlen[], int16_t tablebits, uint16_t table[],
                          size_t tablesize)
{
    uint16_t count[17], weight[17], start[18];
    uint16_t total;
    int32_t j, k, l, m, n, avail = nchar;
    uint32_t i;
    uint16_t *p;

    if (d->error) {
        return;
    }
    memset(count, 0, sizeof count);
    for (i = 1; i <= 16; i++) {
        weight[i] = 1 << (16 - i);
    }
    for (i = 0; i < (uint32_t)nchar; i++) {
        if (bitlen[i] > 16) {
            d->error = true;
            return;
        }
        count[bitlen[i]]++;
    }
    total = 0;
    for (i = 1; i <= 16; i++) {
        start[i] = total;
        total += weight[i] * count[i];
    }
    start[17] = total;
    if (total & 0xFFFF) {
        d->error = true;
        return;
    }
    m = 16 - tablebits;
    for (i = 1; i <= (uint32_t)tablebits; i++) {
        start[i] >>= m;
        weight[i] >>= m;
    }
    j = start[tablebits + 1] >> m;
    k = 1 << tablebits;
    if (j != 0) {
        for (i = j; i < (uint32_t)k; i++) {
            table[i] = 0;
        }
    }
    for (j = 0; j < nchar; j++) {
        k = bitlen[j];
        if (k == 0) {
            continue;
        }
        l = start[k] + weight[k];
        if (k <= tablebits) {
            if ((size_t)l > tablesize) {
                d->error = true;
                return;
            }
            for (i = start[k]; i < (uint32_t)l; i++) {
                table[i] = j;
            }
        } else {
            i = start[k];
            if ((i >> m) >= tablesize) {
                d->error = true;
                return;
            }
            p = &table[i >> m];
            i <<= tablebits;
            n = k - tablebits;
            while (--n >= 0) {
                if (*p == 0) {
                    if (avail >= 2 * LH_NC - 1) {
                        d->error = true;
                        return;
                    }
                    d->right[avail] = d->left[avail] = 0;
                    *p = avail++;
                }
                if (*p >= 2 * LH_NC - 1) {
                    d->error = true;
                    return;
                }
                p = (i & 0x8000) ? &d->right[*p] : &d->left[*p];
                i <<= 1;
            }
            *p = j;
        }
        start[k] = l;
    }
}

static void lh_read_pt_len(LhDec *d, int16_t nn, int16_t nbit, int16_t i_special)
{
    int16_t i, c, n;

    if (!(n = lh_getbits(d, nbit))) {
        c = lh_getbits(d, nbit);
        for (i = 0; i < nn; i++) {
            d->pt_len[i] = 0;
        }
        for (i = 0; i < 256; i++) {
            d->pt_table[i] = c;
        }
    } else {
        i = 0;
        if (n > nn) {
            d->error = true;
            return;
        }
        while (i < n) {
            c = d->bitbuf >> (16 - 3);
            if (c == 7) {
                uint16_t mask = 1 << (16 - 4);
                while (mask & d->bitbuf) {
                    mask >>= 1;
                    c++;
                }
                if (c > 16) {
                    d->error = true;
                    return;
                }
            }
            lh_fillbuf(d, (c < 7) ? 3 : c - 3);
            d->pt_len[i++] = c;
            if (i == i_special) {
                c = lh_getbits(d, 2);
                while (--c >= 0 && i < LH_NPT) {
                    d->pt_len[i++] = 0;
                }
            }
        }
        while (i < nn) {
            d->pt_len[i++] = 0;
        }
        lh_make_table(d, nn, d->pt_len, 8, d->pt_table, 256);
    }
}

static void lh_read_c_len(LhDec *d)
{
    int16_t i, c, n;

    if (!(n = lh_getbits(d, LH_CBIT))) {
        c = lh_getbits(d, LH_CBIT);
        for (i = 0; i < LH_NC; i++) {
            d->c_len[i] = 0;
        }
        for (i = 0; i < 4096; i++) {
            d->c_table[i] = c;
        }
    } else {
        if (n > LH_NC) {
            d->error = true;
            return;
        }
        i = 0;
        while (i < n && !d->error) {
            c = d->pt_table[d->bitbuf >> (16 - 8)];
            if (c >= LH_NT) {
                uint16_t mask = 1 << (16 - 9);
                do {
                    c = (d->bitbuf & mask) ? d->right[c] : d->left[c];
                    mask >>= 1;
                } while (c >= LH_NT && mask);
                if (c >= LH_NT) {
                    d->error = true;
                    return;
                }
            }
            lh_fillbuf(d, d->pt_len[c]);
            if (c <= 2) {
                if (!c) {
                    c = 1;
                } else if (c == 1) {
                    c = lh_getbits(d, 4) + 3;
                } else {
                    c = lh_getbits(d, LH_CBIT) + 20;
                }
                while (--c >= 0) {
                    if (i >= LH_NC) {
                        d->error = true;
                        return;
                    }
                    d->c_len[i++] = 0;
                }
            } else {
                d->c_len[i++] = c - 2;
            }
        }
        while (i < LH_NC) {
            d->c_len[i++] = 0;
        }
        lh_make_table(d, LH_NC, d->c_len, 12, d->c_table, 4096);
    }
}

static uint16_t lh_decode_c(LhDec *d)
{
    uint16_t j, mask;

    if (!d->blocksize) {
        d->blocksize = lh_getbits(d, 16);
        lh_read_pt_len(d, LH_NT, LH_TBIT, 3);
        lh_read_c_len(d);
        lh_read_pt_len(d, d->np, d->pbit, -1);
        if (d->error) {
            return 0;
        }
    }
    d->blocksize--;
    j = d->c_table[d->bitbuf >> 4];
    if (j < LH_NC) {
        lh_fillbuf(d, d->c_len[j]);
    } else {
        lh_fillbuf(d, 12);
        mask = 1 << (16 - 1);
        do {
            if (j >= 2 * LH_NC - 1) {
                d->error = true;
                return 0;
            }
            j = (d->bitbuf & mask) ? d->right[j] : d->left[j];
            mask >>= 1;
        } while (j >= LH_NC && mask);
        if (j >= LH_NC || d->c_len[j] < 12) {
            d->error = true;
            return 0;
        }
        lh_fillbuf(d, d->c_len[j] - 12);
    }
    return j;
}

static uint16_t lh_decode_p(LhDec *d)
{
    uint16_t j, mask;

    j = d->pt_table[d->bitbuf >> (16 - 8)];
    if (j < d->np) {
        lh_fillbuf(d, d->pt_len[j]);
    } else {
        lh_fillbuf(d, 8);
        mask = 1 << (16 - 1);
        do {
            if (j >= 2 * LH_NC - 1) {
                d->error = true;
                return 0;
            }
            j = (d->bitbuf & mask) ? d->right[j] : d->left[j];
            mask >>= 1;
        } while (j >= d->np && mask);
        if (j >= d->np || d->pt_len[j] < 8) {
            d->error = true;
            return 0;
        }
        lh_fillbuf(d, d->pt_len[j] - 8);
    }
    if (j) {
        j = (1 << (j - 1)) + lh_getbits(d, j - 1);
    }
    return j;
}

int cxa_unlha(const uint8_t *in, size_t inlen, uint8_t *out, size_t outlen, unsigned dicbit)
{
    if (dicbit != 12 && dicbit != 13 && dicbit != 15 && dicbit != 16) {
        return -1;
    }
    LhDec *d = g_new0(LhDec, 1);
    uint32_t dicsiz = 1u << dicbit;
    uint8_t *text = g_try_malloc(dicsiz);
    if (!d || !text) {
        g_free(d);
        g_free(text);
        return -1;
    }
    memset(text, ' ', dicsiz);
    d->in = in;
    d->inlen = inlen;
    if (dicbit <= 13) {
        d->np = 14;
        d->pbit = 4;
    } else {
        d->np = dicbit == 16 ? 17 : 16;
        d->pbit = 5;
    }
    lh_fillbuf(d, 16);
    uint32_t mask = dicsiz - 1, loc = 0;
    size_t pos = 0, nextslice = SLICE_BYTES;
    while (pos < outlen && !d->error) {
        int c = lh_decode_c(d);
        if (d->error) {
            break;
        }
        if (c <= LH_UCHAR_MAX) {
            text[loc++] = out[pos++] = c;
            loc &= mask;
        } else {
            c -= 0x100 - 3;
            uint32_t i = loc - lh_decode_p(d) - 1;
            while (c-- && pos < outlen) {
                text[loc++] = out[pos++] = text[i++ & mask];
                loc &= mask;
            }
        }
        if (pos >= nextslice) {
            nextslice = pos + SLICE_BYTES;
            if (cxa_slice() < 0) {
                d->error = true;
            }
        }
    }
    bool ok = !d->error && pos == outlen;
    g_free(text);
    g_free(d);
    return ok ? 0 : -1;
}

/* ---- LZX (Amiga) ---- */

/*
 * One merged group (pack mode 2): the format as Amiga LZX 1.21 writes it and
 * unlzx reads it. Blocks of verbatim (1: the previous tables), normal (2) or
 * aligned-offset (3) data, each with its decoded length; a 64 KB window.
 * Decoded straight into the output; the window before the group's start is
 * zeros, as in the client's freshly cleared buffer.
 */
typedef struct LzxDec {
    const uint8_t *in;
    size_t inlen, inpos;
    unsigned overrun;
    uint32_t control;
    int shift;
    unsigned method;
    int32_t length; /* decoded bytes left in this block (can go below 0 by a match) */
    uint8_t offset_len[8];
    uint16_t offset_table[128];
    uint8_t literal_len[768];
    uint16_t literal_table[5120];
    uint8_t h20_len[20];
    uint16_t h20_table[96];
} LzxDec;

static const uint8_t lzx_one[32] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
                                     7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14 };
static const uint32_t lzx_two[32] = { 0, 1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 512,
                                      768, 1024, 1536, 2048, 3072, 4096, 6144, 8192, 12288, 16384, 24576,
                                      32768, 49152 };
static const uint32_t lzx_three[16] = { 0, 1, 3, 7, 15, 31, 63, 127, 255, 511, 1023, 2047, 4095, 8191, 16383, 32767 };
static const uint8_t lzx_four[34] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
                                      0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };

static uint32_t lzx_byte(LzxDec *d)
{
    if (d->inpos < d->inlen) {
        return d->in[d->inpos++];
    }
    d->overrun++;
    return 0;
}

/* after taking n bits: refill 16 at a time, as unlzx does */
static void lzx_drop(LzxDec *d, int n)
{
    d->control >>= n;
    if ((d->shift -= n) < 0) {
        d->shift += 16;
        d->control += lzx_byte(d) << (8 + d->shift);
        d->control += lzx_byte(d) << d->shift;
    }
}

static void lzx_drop1(LzxDec *d)
{
    if (!d->shift--) {
        d->shift += 16;
        d->control += lzx_byte(d) << 24;
        d->control += lzx_byte(d) << 16;
    }
    d->control >>= 1;
}

static int lzx_make_table(uint32_t nsym, uint32_t tbits, const uint8_t *len, uint16_t *table, uint32_t tsize)
{
    uint32_t bit_num = 1, pos = 0, table_mask = 1u << tbits, bit_mask = table_mask >> 1;
    uint32_t sym, leaf, fill, rev, next;

    while (bit_num <= tbits) {
        for (sym = 0; sym < nsym; sym++) {
            if (len[sym] == bit_num) {
                rev = pos;
                leaf = 0;
                fill = tbits;
                do {
                    leaf = (leaf << 1) + (rev & 1);
                    rev >>= 1;
                } while (--fill);
                if ((pos += bit_mask) > table_mask) {
                    return -1;
                }
                fill = bit_mask;
                next = 1u << bit_num;
                do {
                    if (leaf >= tsize) {
                        return -1;
                    }
                    table[leaf] = sym;
                    leaf += next;
                } while (--fill);
            }
        }
        bit_mask >>= 1;
        bit_num++;
    }
    if (pos != table_mask) {
        for (sym = pos; sym < table_mask; sym++) {
            rev = sym;
            leaf = 0;
            fill = tbits;
            do {
                leaf = (leaf << 1) + (rev & 1);
                rev >>= 1;
            } while (--fill);
            table[leaf] = 0;
        }
        next = table_mask >> 1;
        pos <<= 16;
        table_mask <<= 16;
        bit_mask = 32768;
        while (bit_num <= 16) {
            for (sym = 0; sym < nsym; sym++) {
                if (len[sym] == bit_num) {
                    rev = pos >> 16;
                    leaf = 0;
                    fill = tbits;
                    do {
                        leaf = (leaf << 1) + (rev & 1);
                        rev >>= 1;
                    } while (--fill);
                    for (fill = 0; fill < bit_num - tbits; fill++) {
                        if (leaf >= tsize || (next << 1) + 1 >= tsize) {
                            return -1;
                        }
                        if (table[leaf] == 0) {
                            table[next << 1] = 0;
                            table[(next << 1) + 1] = 0;
                            table[leaf] = next++;
                        }
                        leaf = table[leaf] << 1;
                        leaf += (pos >> (15 - fill)) & 1;
                    }
                    if (leaf >= tsize) {
                        return -1;
                    }
                    table[leaf] = sym;
                    if ((pos += bit_mask) > table_mask) {
                        return -1;
                    }
                }
            }
            bit_mask >>= 1;
            bit_num++;
        }
    }
    return pos == table_mask ? 0 : -1;
}

/* a symbol of the pre-tree: table lookup, then the tree one bit at a time */
static int lzx_h20(LzxDec *d)
{
    uint32_t sym = d->h20_table[d->control & 63];
    int n;
    if (sym >= 20) {
        int guard = 16;
        do {
            uint32_t i = ((d->control >> 6) & 1) + (sym << 1);
            if (i >= 96 || !guard--) {
                return -1;
            }
            sym = d->h20_table[i];
            lzx_drop1(d);
        } while (sym >= 20);
        n = 6;
    } else {
        n = d->h20_len[sym];
    }
    lzx_drop(d, n);
    return sym;
}

static int lzx_tables(LzxDec *d)
{
    d->method = d->control & 7;
    lzx_drop(d, 3);
    if (d->method < 1 || d->method > 3) {
        return -1; /* not a block kind LZX writes */
    }
    if (d->method == 3) {
        for (int i = 0; i < 8; i++) {
            d->offset_len[i] = d->control & 7;
            lzx_drop(d, 3);
        }
        if (lzx_make_table(8, 7, d->offset_len, d->offset_table, 128) < 0) {
            return -1;
        }
    }
    int32_t len = (d->control & 255) << 16;
    lzx_drop(d, 8);
    len += (d->control & 255) << 8;
    lzx_drop(d, 8);
    len += d->control & 255;
    lzx_drop(d, 8);
    d->length = len;
    if (d->method != 1) {
        uint32_t pos = 0, max = 256;
        int fix = 1;
        do {
            for (int i = 0; i < 20; i++) {
                d->h20_len[i] = d->control & 15;
                lzx_drop(d, 4);
            }
            if (lzx_make_table(20, 6, d->h20_len, d->h20_table, 96) < 0) {
                return -1;
            }
            do {
                int sym = lzx_h20(d);
                if (sym < 0) {
                    return -1;
                }
                if (sym == 17 || sym == 18) {
                    int n = sym == 17 ? 4 : 6 - fix;
                    uint32_t count = (sym == 17 ? 3 : 19) + (d->control & lzx_three[n]) + fix;
                    lzx_drop(d, n);
                    while (pos < max && count--) {
                        d->literal_len[pos++] = 0;
                    }
                } else if (sym == 19) {
                    uint32_t count = (d->control & 1) + 3 + fix;
                    lzx_drop1(d);
                    sym = lzx_h20(d);
                    if (sym < 0 || sym > 16) {
                        return -1;
                    }
                    uint8_t v = lzx_four[d->literal_len[pos] + 17 - sym];
                    while (pos < max && count--) {
                        d->literal_len[pos++] = v;
                    }
                } else {
                    d->literal_len[pos] = lzx_four[d->literal_len[pos] + 17 - sym];
                    pos++;
                }
                if (d->overrun > 64) {
                    return -1;
                }
            } while (pos < max);
            fix--;
            max += 512;
        } while (max == 768);
        if (lzx_make_table(768, 12, d->literal_len, d->literal_table, 5120) < 0) {
            return -1;
        }
    }
    return 0;
}

/*
 * The decoding loop of unlzx's extract_normal, which the LZX clients follow:
 * a 64 KB window (decrunch_buffer + 258 + 65536), a 16 KB read buffer whose
 * last 1 KB starts a refill, and decrunch() runs that stop at the end of a
 * block, the end of the window or the refill point (a match may run on).
 * The output is the same whatever the runs; where each run stops is where
 * the client writes (its progress calls), so the runs' ends are recorded.
 */
#define LZX_WINDOW  65536
#define LZX_MARGIN  258
#define LZX_RBUF    16384
#define LZX_REFILL  (LZX_RBUF - 1024)

int cxa_unlzx_runs(const uint8_t *in, size_t inlen, uint8_t *out, size_t outlen, uint64_t **runs, size_t *nruns)
{
    LzxDec *d = g_new0(LzxDec, 1);
    if (!d) {
        return -1;
    }
    d->in = in;
    d->inlen = inlen;
    d->shift = -16;
    uint32_t last_offset = 1;
    size_t pos = 0, nextslice = SLICE_BYTES, cap = 0, n = 0;
    uint64_t *r = NULL;
    int64_t rb = -(int64_t)LZX_RBUF; /* the input position of read_buffer[0] */
    size_t win = LZX_MARGIN + LZX_WINDOW; /* destination - decrunch_buffer */
    int err = 0;
    while (pos < outlen && !err) {
        /* time to fill the read buffer? */
        if ((int64_t)d->inpos - rb >= LZX_REFILL) {
            rb = d->inpos;
            if (d->inpos >= d->inlen) {
                err = -1; /* no more data */
                break;
            }
        }
        if (d->length <= 0) {
            if (d->shift < 0) {
                d->shift += 16;
                d->control += lzx_byte(d) << (8 + d->shift);
                d->control += lzx_byte(d) << d->shift;
            }
            if (lzx_tables(d) < 0) {
                err = -1;
                break;
            }
        }
        if (win >= LZX_MARGIN + LZX_WINDOW) {
            win -= LZX_WINDOW;
        }
        size_t end = win + (d->length > 0 ? (size_t)d->length : 0);
        if (end > LZX_MARGIN + LZX_WINDOW) {
            end = LZX_MARGIN + LZX_WINDOW;
        }
        size_t start = pos;
        /* one decrunch() run */
        do {
            uint32_t sym = d->literal_table[d->control & 4095];
            if (sym >= 768) {
                lzx_drop(d, 12);
                int guard = 16;
                do {
                    uint32_t i = (d->control & 1) + (sym << 1);
                    if (i >= 5120 || !guard--) {
                        err = -1;
                        break;
                    }
                    sym = d->literal_table[i];
                    lzx_drop1(d);
                } while (sym >= 768);
                if (err) {
                    break;
                }
            } else {
                lzx_drop(d, d->literal_len[sym]);
            }
            if (sym < 256) {
                if (pos < outlen) {
                    out[pos] = sym;
                }
                pos++;
                win++;
            } else {
                sym -= 256;
                uint32_t t = sym & 31, count = lzx_two[t], nb = lzx_one[t];
                if (nb >= 3 && d->method == 3) {
                    nb -= 3;
                    count += (d->control & lzx_three[nb]) << 3;
                    lzx_drop(d, nb);
                    uint32_t o = d->offset_table[d->control & 127];
                    count += o;
                    nb = d->offset_len[o];
                } else {
                    count += d->control & lzx_three[nb];
                    if (!count) {
                        count = last_offset;
                    }
                }
                lzx_drop(d, nb);
                last_offset = count;
                t = (sym >> 5) & 15;
                uint32_t mlen = lzx_two[t] + 3;
                nb = lzx_one[t];
                mlen += d->control & lzx_three[nb];
                lzx_drop(d, nb);
                if (last_offset == 0 || last_offset > LZX_MARGIN + LZX_WINDOW) {
                    err = -1;
                    break;
                }
                win += mlen;
                /* the window starts cleared (the client allocates it with
                   MEMF_CLEAR for every group): before the group's start
                   there are zeros, which real archives do refer to */
                while (mlen--) {
                    if (pos < outlen) {
                        out[pos] = pos >= last_offset ? out[pos - last_offset] : 0;
                    }
                    pos++;
                }
            }
            if (d->overrun > 64) {
                err = -1;
            }
        } while (!err && win < end && (int64_t)d->inpos - rb < LZX_REFILL);
        d->length -= (int32_t)(pos - start);
        if (runs) {
            /* a run ends at a block end at the latest: real archives have
               blocks of kilobytes; one run per few bytes is a crafted
               stream (8 bytes of host memory per run) */
            size_t lim = outlen / 64 + 4096; /* runs_room() counts this many */
            if (n >= lim) {
                err = -1;
                break;
            }
            if (n == cap) {
                cap = MIN(cap ? cap * 2 : 256, lim);
                uint64_t *nr = g_try_malloc(cap * sizeof *nr);
                if (!nr) {
                    err = -1;
                    break;
                }
                if (n) {
                    memcpy(nr, r, n * sizeof *nr);
                }
                g_free(r);
                r = nr;
            }
            r[n++] = pos;
        }
        if (pos >= nextslice) {
            nextslice = pos + SLICE_BYTES;
            if (cxa_slice() < 0) {
                err = -1;
            }
        }
    }
    g_free(d);
    if (err || pos < outlen) {
        g_free(r);
        return -1;
    }
    if (runs) {
        *runs = r;
        *nruns = n;
    }
    return 0;
}

int cxa_unlzx(const uint8_t *in, size_t inlen, uint8_t *out, size_t outlen)
{
    return cxa_unlzx_runs(in, inlen, out, outlen, NULL, NULL);
}

/* ---- sessions ---- */

typedef struct CXSession {
    bool used, finished, ok;
    uint32_t owner, method, param;
    uint64_t size;
    uint8_t *in, *out;
    size_t inlen, incap;
    uint64_t *runs; /* LZX: where the client's decrunch runs end */
    size_t nruns;
#ifndef CXA_STANDALONE
    Coroutine *co;
#endif
    uint32_t gen; /* the id's upper 24 bits */
} CXSession;

static CXSession sess[CXA_SESSIONS];

static uint64_t max_size(void)
{
    static uint64_t m;
    if (!m) {
        const char *e = getenv("CELERITAS_XAD_MAXMB");
        m = (uint64_t)(e && atoi(e) > 0 ? atoi(e) : 1024) << 20;
    }
    return m;
}

/*
 * Host memory of all sessions together (output and input buffers): a
 * guest that opens every session at the largest size, or feeds bombs,
 * must not push the host into swap or the OOM killer. Past the budget,
 * OPEN and FEED are refused and the client decodes on the guest.
 * CELERITAS_XAD_BUDGETMB, default twice the largest output plus 256 MB.
 */
static uint64_t xad_used;

static uint64_t budget(void)
{
    static uint64_t b;
    if (!b) {
        const char *e = getenv("CELERITAS_XAD_BUDGETMB");
        b = e && atoi(e) > 0 ? (uint64_t)atoi(e) << 20 : 2 * max_size() + (256u << 20);
    }
    return b;
}

/* the packed input a session may hold: the largest any compressor makes
   of this output (stored data plus block overhead), with room for tiny
   members; past that the stream is not a real archive's */
static uint64_t max_input(const CXSession *s)
{
    return MIN(s->size * 2 + (64u << 10), max_size() + (1u << 20));
}

/* LZX: the most run ends a session records (cxa_unlzx_runs' cap) */
static uint64_t runs_room(uint32_t method, uint64_t size)
{
    return method == CA_XM_LZX ? (size / 64 + 4096) * sizeof(uint64_t) : 0;
}

/*
 * A session id is its slot (low byte, from 1) and a generation (upper 24
 * bits) that changes with every open and does not start at the same value
 * in each QEMU process: an id the guest kept across a reset or loadvm
 * (celxad's LZX group sessions) names no newer session
 */
static uint32_t sess_gen;

/* the id of the session in slot I */
static uint32_t slot_id(uint32_t i)
{
    return sess[i].gen << 8 | (i + 1);
}

static CXSession *get(uint32_t id)
{
    uint32_t i = (id & 0xff) - 1;
    return i < CXA_SESSIONS && sess[i].used && sess[i].gen == id >> 8 ? &sess[i] : NULL;
}

uint32_t cxa_open(uint32_t owner, uint32_t method, uint32_t param, uint64_t size)
{
    if (method < CA_XM_DEFLATE || method > CA_XM_LZX || size == 0 || size > max_size() ||
        size + runs_room(method, size) > budget() - xad_used) {
        return 0;
    }
    for (uint32_t i = 0; i < CXA_SESSIONS; i++) {
        if (!sess[i].used) {
            uint8_t *out = g_try_malloc(size);
            if (!out) {
                return 0;
            }
            xad_used += size + runs_room(method, size);
            memset(&sess[i], 0, sizeof sess[i]);
            sess[i].used = true;
            sess[i].owner = owner;
            sess[i].method = method;
            sess[i].param = param;
            sess[i].size = size;
            sess[i].out = out;
            if (!sess_gen) {
                sess_gen = (uint32_t)time(NULL);
            }
            sess_gen = (sess_gen + 1) & 0xffffff;
            sess[i].gen = sess_gen;
            return slot_id(i);
        }
    }
    return 0;
}

int cxa_feed(uint32_t id, const uint8_t *p, size_t n)
{
    CXSession *s = get(id);
    if (!s || s->finished
#ifndef CXA_STANDALONE
        || s->co
#endif
        || n > max_input(s) || s->inlen > max_input(s) - n) {
        return -1;
    }
    if (s->inlen + n > s->incap) {
        /* grow by half (feeds come in pieces), never past the input limit */
        uint64_t want = s->inlen + n, cap = MAX(want, MIN(s->incap + s->incap / 2, max_input(s)));
        cap = MAX(cap, MIN(64u << 10, max_input(s)));
        if (cap - s->incap > budget() - xad_used) {
            return -1;
        }
        uint8_t *b = g_try_malloc(cap);
        if (!b) {
            return -1;
        }
        if (s->inlen) {
            memcpy(b, s->in, s->inlen);
        }
        g_free(s->in);
        s->in = b;
        xad_used += cap - s->incap;
        s->incap = cap;
    }
    memcpy(s->in + s->inlen, p, n);
    s->inlen += n;
    return 0;
}

static int run_decoder(CXSession *s)
{
    switch (s->method) {
    case CA_XM_DEFLATE: {
        /* the stream must use exactly the packed bytes the archive gives */
        size_t used = 0;
        return cxa_inflate(s->in, s->inlen, s->out, s->size, &used) || used != s->inlen ? -1 : 0;
    }
    case CA_XM_LHA:
        return cxa_unlha(s->in, s->inlen, s->out, s->size, s->param);
    case CA_XM_LZX:
        return cxa_unlzx_runs(s->in, s->inlen, s->out, s->size, &s->runs, &s->nruns);
    }
    return -1;
}

#ifndef CXA_STANDALONE
static void coroutine_fn decode_co(void *opaque)
{
    CXSession *s = opaque;
    s->ok = run_decoder(s) == 0;
    s->finished = true;
    s->co = NULL;
}
#endif

int cxa_decode(uint32_t id, int64_t budget_ns, bool *now_done)
{
    CXSession *s = get(id);
    if (now_done) {
        *now_done = false;
    }
    if (!s) {
        return -1;
    }
    if (!s->finished) {
        cxa_deadline = budget_ns > 0 ? now_ns() + budget_ns : 0;
#ifdef CXA_STANDALONE
        s->ok = run_decoder(s) == 0;
        s->finished = true;
#else
        if (!s->co) {
            s->co = qemu_coroutine_create(decode_co, s);
        }
        cxa_in_coroutine = true;
        qemu_coroutine_enter(s->co);
        cxa_in_coroutine = false;
#endif
        cxa_deadline = 0;
        if (!s->finished) {
            return 1;
        }
        if (now_done && s->ok) {
            *now_done = true;
        }
    }
    return s->ok ? 0 : -1;
}

const uint8_t *cxa_output(uint32_t id, uint64_t pos, uint64_t len)
{
    CXSession *s = get(id);
    if (!s || !s->finished || !s->ok || pos > s->size || len > s->size - pos) {
        return NULL;
    }
    return s->out + pos;
}

uint64_t cxa_next(uint32_t id, uint64_t pos)
{
    CXSession *s = get(id);
    if (!s || !s->finished || !s->ok || pos >= s->size) {
        return 0;
    }
    if (!s->runs) {
        return s->size - pos;
    }
    size_t lo = 0, hi = s->nruns; /* the first run end after pos */
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (s->runs[mid] <= pos) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    uint64_t e = lo < s->nruns ? s->runs[lo] : s->size;
    return (e > s->size ? s->size : e) - pos;
}

void cxa_close(uint32_t id)
{
    CXSession *s = get(id);
    if (!s) {
        return;
    }
#ifndef CXA_STANDALONE
    if (s->co) {
        /* a decoder that yielded runs to its next check and gives up */
        cxa_cancel = true;
        cxa_in_coroutine = true;
        while (s->co) {
            qemu_coroutine_enter(s->co);
        }
        cxa_in_coroutine = false;
        cxa_cancel = false;
    }
#endif
    g_free(s->in);
    g_free(s->out);
    g_free(s->runs);
    xad_used -= s->size + s->incap + runs_room(s->method, s->size);
    memset(s, 0, sizeof *s);
}

void cxa_drop_owner(uint32_t owner)
{
    for (uint32_t i = 0; i < CXA_SESSIONS; i++) {
        if (sess[i].used && sess[i].owner == owner) {
            cxa_close(slot_id(i));
        }
    }
}

void cxa_reset(void)
{
    for (uint32_t i = 0; i < CXA_SESSIONS; i++) {
        cxa_close(slot_id(i));
    }
}
