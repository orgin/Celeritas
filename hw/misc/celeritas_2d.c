/*
 * Celeritas host 2D: the drawing operations of celeritas-accel version 2
 * (include/hw/misc/celeritas_accel.h), on host memory. No QEMU types: the
 * device (celeritas_accel.c) and the host test (tests/celeritas-2d) both
 * build this file.
 *
 * Every operation draws exactly what an AmigaOS board driver's own C code
 * draws on the guest CPU (byte for byte, big-endian pixels); the host test
 * compares the two on random input.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "hw/misc/celeritas_2d.h"
#include "hw/misc/celeritas_accel.h"

static inline void st16(uint8_t *p, uint32_t v) { p[0] = v >> 8; p[1] = v; }
static inline void st32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static inline uint32_t ld32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static inline void put_px(uint8_t *p, uint32_t bpp, uint32_t c)
{
    switch (bpp) {
    case 4:
        st32(p, c);
        break;
    case 2:
        st16(p, c);
        break;
    case 1:
        *p = c;
        break;
    default:
        p[0] = c >> 16;
        p[1] = c >> 8;
        p[2] = c;
        break;
    }
}

static inline void xor_px(uint8_t *p, uint32_t bpp)
{
    for (uint32_t i = 0; i < bpp; i++) {
        p[i] ^= 0xff;
    }
}

/*
 * A rectangle of h rows of n bytes, bpr apart, from guest address a: its
 * offset in the region, or -1 when any byte lies outside it.
 */
static int64_t rect_off(const C2DRegion *r, uint32_t a, uint32_t bpr, uint32_t n, uint32_t h)
{
    if (n == 0 || h == 0) {
        return -1;
    }
    uint64_t off = (uint32_t)(a - r->base);
    uint64_t end = off + (uint64_t)(h - 1) * bpr + n;
    if (a < r->base || end > r->size) {
        return -1;
    }
    return off;
}

static void dirty(const C2DRegion *r, uint64_t off, uint64_t len)
{
    if (r->dirty) {
        r->dirty(r->opaque, off, len);
    }
}

static int op_fill(const C2DRegion *r, const uint32_t *b, uint32_t bpp)
{
    uint32_t w = b[CA_B_W], h = b[CA_B_H], bpr = b[CA_B_DBPR], n = w * bpp, c = b[CA_B_SRC];
    int64_t off = rect_off(r, b[CA_B_DST], bpr, n, h);
    /* overlapping rows (bpr < n): the row copy below would not draw what
       the guest's pixel loop draws; leave those to the guest */
    if (off < 0 || (h > 1 && bpr < n)) {
        return -1;
    }
    uint8_t *p = r->mem + off, *first = p;
    if (bpp == 1) {
        memset(p, c & 0xff, w);
    } else {
        for (uint32_t i = 0; i < w; i++) {
            put_px(p + i * bpp, bpp, c);
        }
    }
    for (uint32_t y = 1; y < h; y++) {
        p += bpr;
        memmove(p, first, n); /* rows overlap when bpr < n */
    }
    dirty(r, off, (uint64_t)(h - 1) * bpr + n);
    return 0;
}

static int op_invert(const C2DRegion *r, const uint32_t *b, uint32_t bpp)
{
    uint32_t w = b[CA_B_W], h = b[CA_B_H], bpr = b[CA_B_DBPR], n = w * bpp;
    int64_t off = rect_off(r, b[CA_B_DST], bpr, n, h);
    if (off < 0) {
        return -1;
    }
    uint8_t *p = r->mem + off;
    for (uint32_t y = 0; y < h; y++, p += bpr) {
        uint32_t i = 0;
        for (; i + 8 <= n; i += 8) {
            uint64_t v;
            memcpy(&v, p + i, 8);
            v = ~v;
            memcpy(p + i, &v, 8);
        }
        for (; i < n; i++) {
            p[i] ^= 0xff;
        }
    }
    dirty(r, off, (uint64_t)(h - 1) * bpr + n);
    return 0;
}

static inline uint8_t rop(uint32_t op, uint8_t s, uint8_t d)
{
    uint8_t v = 0;
    if (op & 8) {
        v |= s & d;
    }
    if (op & 4) {
        v |= s & ~d;
    }
    if (op & 2) {
        v |= ~s & d;
    }
    if (op & 1) {
        v |= ~s & ~d;
    }
    return v;
}

static int op_copy(const C2DRegion *r, const uint32_t *b, uint32_t bpp, uint32_t f)
{
    uint32_t w = b[CA_B_W], h = b[CA_B_H], db = b[CA_B_DBPR], sb = b[CA_B_SBPR], n = w * bpp;
    uint32_t op = b[CA_B_A] & 15;
    int64_t doff = rect_off(r, b[CA_B_DST], db, n, h), soff = rect_off(r, b[CA_B_SRC], sb, n, h);
    if (doff < 0 || soff < 0) {
        return -1;
    }
    if (op == 0xa) {
        return 0; /* the destination unchanged */
    }
    uint8_t *s0 = r->mem + soff, *d0 = r->mem + doff;
    int up = (f & CA_F_UP) != 0;
    for (uint32_t i = 0; i < h; i++) {
        uint32_t row = up ? h - 1 - i : i;
        uint8_t *s = s0 + (uint64_t)row * sb, *d = d0 + (uint64_t)row * db;
        if (op == 0xc) {
            memmove(d, s, n);
        } else if (f & CA_F_BACK) {
            for (uint32_t k = n; k--;) {
                d[k] = rop(op, s[k], d[k]);
            }
        } else {
            for (uint32_t k = 0; k < n; k++) {
                d[k] = rop(op, s[k], d[k]);
            }
        }
    }
    dirty(r, doff, (uint64_t)(h - 1) * db + n);
    return 0;
}

/* one bit-mapped pixel by the draw mode: JAM1 FgPen where set, JAM2 also
   BgPen where clear, COMPLEMENT inverts where set; INVERSVID swaps first */
static inline void mode_px(uint8_t *p, uint32_t bpp, int set, uint32_t dm, uint32_t fg, uint32_t bg)
{
    if (dm & CA_DM_INVERSVID) {
        set = !set;
    }
    if (dm & CA_DM_COMPLEMENT) {
        if (set) {
            xor_px(p, bpp);
        }
    } else if (set) {
        put_px(p, bpp, fg);
    } else if (dm & CA_DM_JAM2) {
        put_px(p, bpp, bg);
    }
}

#define SRC_MAX (256 * 1024) /* template or pattern bytes read from the guest at most */

static int op_template(const C2DRegion *r, const uint32_t *b, uint32_t bpp)
{
    uint32_t w = b[CA_B_W], h = b[CA_B_H], bpr = b[CA_B_DBPR];
    int32_t tb = (int32_t)b[CA_B_SBPR];
    uint32_t xo = b[CA_B_C] & 0xff, dm = b[CA_B_D] & 0xff, fg = b[CA_B_A], bg = b[CA_B_B];
    int64_t off = rect_off(r, b[CA_B_DST], bpr, w * bpp, h);
    uint32_t need = (xo + w + 7) >> 3; /* template bytes per row used */
    if (off < 0 || (uint64_t)need * h > SRC_MAX) {
        return -1;
    }
    /* rows tb apart: read the whole span at once when it is not much more
       than the rows themselves (a font's strip is wide), else row by row */
    uint64_t span = tb > 0 ? (uint64_t)(h - 1) * tb + need : 0;
    int whole = tb >= (int32_t)need && span <= SRC_MAX && span <= 4 * (uint64_t)need * h + 4096;
    uint64_t bytes = whole ? span : (uint64_t)need * h;
    uint32_t stride = whole ? (uint32_t)tb : need;
    uint8_t stackbuf[8192], *t = bytes <= sizeof(stackbuf) ? stackbuf : malloc(bytes);
    if (!t) {
        return -1;
    }
    int ok = 0;
    if (whole) {
        if (r->read(r->opaque, b[CA_B_SRC], t, (uint32_t)span)) {
            goto out;
        }
    } else {
        for (uint32_t y = 0; y < h; y++) {
            if (r->read(r->opaque, b[CA_B_SRC] + y * (uint32_t)tb, t + y * need, need)) {
                goto out;
            }
        }
    }
    uint8_t *row = r->mem + off;
    for (uint32_t y = 0; y < h; y++, row += bpr) {
        const uint8_t *src = t + (uint64_t)y * stride;
        uint8_t *p = row;
        if (bpp == 4 && !(dm & (CA_DM_COMPLEMENT | CA_DM_INVERSVID))) {
            /* the common case (text): JAM1 or JAM2 in 32 bits */
            for (uint32_t c = 0; c < w; c++, p += 4) {
                uint32_t bit = xo + c;
                if ((src[bit >> 3] >> (7 - (bit & 7))) & 1) {
                    st32(p, fg);
                } else if (dm & CA_DM_JAM2) {
                    st32(p, bg);
                }
            }
            continue;
        }
        for (uint32_t c = 0; c < w; c++, p += bpp) {
            uint32_t bit = xo + c;
            mode_px(p, bpp, (src[bit >> 3] >> (7 - (bit & 7))) & 1, dm, fg, bg);
        }
    }
    dirty(r, off, (uint64_t)(h - 1) * bpr + w * bpp);
    ok = 1;
out:
    if (t != stackbuf) {
        free(t);
    }
    return ok ? 0 : -1;
}

static int op_pattern(const C2DRegion *r, const uint32_t *b, uint32_t bpp)
{
    uint32_t w = b[CA_B_W], h = b[CA_B_H], bpr = b[CA_B_DBPR];
    uint32_t xo = b[CA_B_C] & 0xffff, yo = b[CA_B_C] >> 16, dm = b[CA_B_D] & 0xff, rows = (b[CA_B_D] >> 8) & 0xffff;
    uint32_t fg = b[CA_B_A], bg = b[CA_B_B];
    int64_t off = rect_off(r, b[CA_B_DST], bpr, w * bpp, h);
    if (off < 0 || rows == 0 || (rows & (rows - 1)) || rows > 256) {
        return -1;
    }
    uint8_t pat[512];
    if (r->read(r->opaque, b[CA_B_SRC], pat, rows * 2)) {
        return -1;
    }
    uint8_t *row = r->mem + off;
    for (uint32_t y = 0; y < h; y++, row += bpr) {
        uint32_t i = (yo + y) & (rows - 1);
        uint32_t bits = ((uint32_t)pat[2 * i] << 8) | pat[2 * i + 1];
        uint8_t *p = row;
        for (uint32_t c = 0; c < w; c++, p += bpp) {
            mode_px(p, bpp, (bits >> (15 - ((xo + c) & 15))) & 1, dm, fg, bg);
        }
    }
    dirty(r, off, (uint64_t)(h - 1) * bpr + w * bpp);
    return 0;
}

/* graphics.library's lines: Length + 1 pixels, the minor step at err >= 0,
   the pattern from bit PatternShift down */
static int op_line(const C2DRegion *r, uint32_t *b, uint32_t bpp)
{
    uint32_t bpr = b[CA_B_DBPR], dm = b[CA_B_D] & 0xff, fg = b[CA_B_A], bg = b[CA_B_B];
    int32_t x0 = (int16_t)b[CA_B_LX], y0 = (int16_t)b[CA_B_LY];
    uint32_t len = b[CA_B_LLEN] & 0xffff, ptrn = b[CA_B_LPTRN] & 0xffff, shift = b[CA_B_LSHIFT] & 0xffff;
    int32_t sx = (int16_t)b[CA_B_LDX] >= 0 ? 1 : -1, sy = (int16_t)b[CA_B_LDY] >= 0 ? 1 : -1;
    int32_t sd = (int16_t)b[CA_B_LSD], ld = (int16_t)b[CA_B_LLD], err0 = (int16_t)b[CA_B_LERR];
    int horiz = (b[CA_B_LHORIZ] & 0xffff) != 0;
    /*
     * The box first (all pixels checked before any is written). px and py
     * stay within int16 +- 65536; err moves by up to 4 * 32767 per pixel,
     * so it is int64 (no signed overflow over 65536 pixels).
     */
    int32_t px = x0, py = y0, minx = px, maxx = px, miny = py, maxy = py;
    int64_t err = err0;
    for (uint32_t i = 0; i <= len; i++) {
        minx = px < minx ? px : minx;
        maxx = px > maxx ? px : maxx;
        miny = py < miny ? py : miny;
        maxy = py > maxy ? py : maxy;
        if (horiz) {
            px += sx;
            if (err >= 0) {
                py += sy;
                err -= 2 * (int64_t)ld;
            }
        } else {
            py += sy;
            if (err >= 0) {
                px += sx;
                err -= 2 * (int64_t)ld;
            }
        }
        err += 2 * (int64_t)sd;
    }
    if (minx < 0 || miny < 0) {
        return -1;
    }
    /*
     * The box's first byte in 64 bits: an address past 4 GB is refused (the
     * guest's own 32-bit address would wrap there). Every pixel below is
     * addressed from the checked offset, in 64 bits, so it lies in the box.
     */
    uint64_t a = (uint64_t)b[CA_B_DST] + (uint64_t)miny * bpr + (uint64_t)minx * bpp;
    if (a > UINT32_MAX) {
        return -1;
    }
    uint32_t n = (uint32_t)(maxx - minx + 1) * bpp;
    int64_t off = rect_off(r, (uint32_t)a, bpr, n, (uint32_t)(maxy - miny + 1));
    if (off < 0) {
        return -1;
    }
    uint8_t *base = r->mem + off;
    px = x0, py = y0, err = err0;
    for (uint32_t i = 0; i <= len; i++) {
        mode_px(base + (uint64_t)(py - miny) * bpr + (uint64_t)(px - minx) * bpp, bpp,
                (ptrn >> ((shift - i) & 15)) & 1, dm, fg, bg);
        if (horiz) {
            px += sx;
            if (err >= 0) {
                py += sy;
                err -= 2 * (int64_t)ld;
            }
        } else {
            py += sy;
            if (err >= 0) {
                px += sx;
                err -= 2 * (int64_t)ld;
            }
        }
        err += 2 * (int64_t)sd;
    }
    b[CA_B_BOX] = minx;
    b[CA_B_BOX + 1] = miny;
    b[CA_B_BOX + 2] = maxx;
    b[CA_B_BOX + 3] = maxy;
    dirty(r, off, (uint64_t)(maxy - miny) * bpr + n);
    return 0;
}

/* the board's CPU blend (IgnoreDestAlpha): ea 255 takes the source's colour,
   else each channel (s * ea >> 8) + (d * (255 - ea) >> 8); alpha stays */
static inline uint32_t blend(uint32_t s, uint32_t d, uint32_t ea)
{
    if (ea == 255) {
        return (d & 0xff000000) | (s & 0x00ffffff);
    }
    uint32_t ie = 255 - ea;
    uint32_t rb = ((((s & 0x00ff00ff) * ea) >> 8) & 0x00ff00ff) + ((((d & 0x00ff00ff) * ie) >> 8) & 0x00ff00ff);
    uint32_t g = ((((s & 0x0000ff00) * ea) >> 8) & 0x0000ff00) + ((((d & 0x0000ff00) * ie) >> 8) & 0x0000ff00);
    return (d & 0xff000000) | rb | g;
}

static int op_composite(const C2DRegion *r, const uint32_t *b)
{
    uint32_t w = b[CA_B_W], h = b[CA_B_H], dp = b[CA_B_DBPR], sp = b[CA_B_SBPR], mp = b[CA_B_B];
    uint32_t mode = b[CA_B_C] & 7, a8 = (b[CA_B_C] >> 8) & 0xff;
    if (!(mode & 4)) {
        return -1;
    }
    int64_t doff = rect_off(r, b[CA_B_DST], dp, w * 4, h), soff = rect_off(r, b[CA_B_SRC], sp, w * 4, h);
    int64_t moff = (mode & 2) ? rect_off(r, b[CA_B_A], mp, w, h) : 0;
    if (doff < 0 || soff < 0 || moff < 0) {
        return -1;
    }
    uint64_t dend = doff + (uint64_t)(h - 1) * dp + w * 4, send = soff + (uint64_t)(h - 1) * sp + w * 4;
    if (((doff | soff | dp | sp) & 3) || ((uint64_t)soff < dend && (uint64_t)doff < send)) {
        return -1;
    }
    uint8_t tab[256];
    for (uint32_t v = 0; v < 256; v++) {
        tab[v] = v == 255 ? a8 : a8 == 255 ? v : (v * a8) >> 8;
    }
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *s = r->mem + soff + (uint64_t)y * sp;
        uint8_t *d = r->mem + doff + (uint64_t)y * dp;
        const uint8_t *m = (mode & 2) ? r->mem + moff + (uint64_t)y * mp : NULL;
        for (uint32_t x = 0; x < w; x++) {
            uint32_t sv = ld32(s + 4 * x), dv = ld32(d + 4 * x), out;
            if ((mode & 1) && a8 == 255) {
                out = (dv & 0xff000000) | (sv & 0x00ffffff);
            } else if (mode & 1) {
                out = blend(sv, dv, a8);
            } else if (mode & 2) {
                out = blend(sv, dv, tab[m[x]]);
            } else {
                out = blend(sv, dv, tab[sv >> 24]);
            }
            st32(d + 4 * x, out);
        }
    }
    dirty(r, doff, dend - doff);
    return 0;
}

int c2d_run(const C2DRegion *r, uint32_t *b)
{
    uint32_t op = b[CA_B_OP] & 0xff, bpp = (b[CA_B_OP] >> 8) & 0xff, f = b[CA_B_OP] >> 16;
    if (op == CA_OP_NOP) {
        return 0;
    }
    if (!r->mem || bpp < 1 || bpp > 4 || b[CA_B_W] > 16384 || b[CA_B_H] > 16384) {
        return -1;
    }
    switch (op) {
    case CA_OP_FILL:
        return op_fill(r, b, bpp);
    case CA_OP_INVERT:
        return op_invert(r, b, bpp);
    case CA_OP_COPY:
        return op_copy(r, b, bpp, f);
    case CA_OP_TEMPLATE:
        return op_template(r, b, bpp);
    case CA_OP_PATTERN:
        return op_pattern(r, b, bpp);
    case CA_OP_LINE:
        return op_line(r, b, bpp);
    case CA_OP_COMPOSITE:
        return bpp == 4 ? op_composite(r, b) : -1;
    }
    return -1;
}
