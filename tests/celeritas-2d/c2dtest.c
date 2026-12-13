/*
 * c2dtest: host test for Celeritas host 2D (hw/misc/celeritas_2d.c).
 *
 * The reference is the board driver's own drawing code, as the guest CPU
 * runs it: native stores of 16- and 32-bit pixels. On this little-endian host
 * it runs on a copy of the image with every 2- and 4-byte pixel byte-swapped
 * (the guest's big-endian bytes seen in host order); each operation then runs
 * on both images and they must agree byte for byte after swapping back.
 * Operations partly outside the region must be refused with nothing written.
 *
 *   cc -O2 -Iinclude -o c2dtest tests/celeritas-2d/c2dtest.c hw/misc/celeritas_2d.c
 *   ./c2dtest [rounds] [seed]
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hw/misc/celeritas_2d.h"
#include "hw/misc/celeritas_accel.h"

#define REGION_VA 0x80000000u
#define REGION_SIZE (512u << 10)
#define RAM_VA 0x10000000u /* templates and patterns */
#define RAM_SIZE (256u << 10)

static uint8_t *dev, *ref, *ram;

static uint32_t rng_state;
static uint32_t rnd(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}
static uint32_t rr(uint32_t n) { return n ? rnd() % n : 0; }

/* ---- the reference: the board driver's loops (guest CPU, native stores) ---- */

#define JAM2 1
#define COMPLEMENT 2
#define INVERSVID 4

static inline void putPixel(uint8_t *p, uint32_t bpp, uint32_t c)
{
    if (bpp == 4) {
        *(uint32_t *)p = c;
    } else if (bpp == 2) {
        *(uint16_t *)p = (uint16_t)c;
    } else if (bpp == 1) {
        *p = (uint8_t)c;
    } else {
        p[0] = (uint8_t)(c >> 16);
        p[1] = (uint8_t)(c >> 8);
        p[2] = (uint8_t)c;
    }
}
static inline void xorPixel(uint8_t *p, uint32_t bpp)
{
    for (uint32_t i = 0; i < bpp; i++) {
        p[i] ^= 0xFF;
    }
}
static void fillRow(uint8_t *p, uint32_t w, uint32_t bpp, uint32_t c)
{
    if (bpp == 2 && !((uintptr_t)p & 2) && w >= 2) {
        c = (c & 0xFFFF) | (c << 16);
        for (uint32_t i = 0; i < (w >> 1); i++) {
            ((uint32_t *)p)[i] = c;
        }
        if (w & 1) {
            *(uint16_t *)(p + (w & ~1U) * 2) = (uint16_t)c;
        }
    } else if (bpp == 4) {
        for (uint32_t i = 0; i < w; i++) {
            ((uint32_t *)p)[i] = c;
        }
    } else if (bpp == 2) {
        uint16_t *q = (uint16_t *)p;
        while (w--) {
            *q++ = (uint16_t)c;
        }
    } else if (bpp == 1) {
        memset(p, (int)(c & 0xFF), w);
    } else {
        for (; w; w--, p += bpp) {
            putPixel(p, bpp, c);
        }
    }
}
static void r_fill(uint8_t *p, uint32_t bpr, uint32_t w, uint32_t h, uint32_t bpp, uint32_t color)
{
    for (uint32_t r = 0; r < h; r++, p += bpr) {
        fillRow(p, w, bpp, color);
    }
}
static void r_invert(uint8_t *p, uint32_t bpr, uint32_t w, uint32_t h, uint32_t bpp)
{
    uint32_t n = w * bpp;
    for (uint32_t r = 0; r < h; r++, p += bpr) {
        for (uint32_t i = 0; i < n; i++) {
            p[i] ^= 0xFF;
        }
    }
}
static inline uint8_t rop(uint32_t op, uint8_t s, uint8_t d)
{
    uint8_t r = 0;
    if (op & 8) r |= s & d;
    if (op & 4) r |= s & ~d;
    if (op & 2) r |= ~s & d;
    if (op & 1) r |= ~s & ~d;
    return r;
}
/* BlitRectNoMaskComplete (and BlitRect: op 0xC, same surface) */
static void r_copy(uint8_t *srcMem, uint32_t sb, uint8_t *dstMem, uint32_t db, int32_t x, int32_t y, int32_t dx,
                   int32_t dy, uint32_t w, uint32_t h, uint32_t op, uint32_t bpp)
{
    uint32_t n = w * bpp;
    if (op == 0xC) {
        uint8_t *s = srcMem + (uint32_t)y * sb + (uint32_t)x * bpp;
        uint8_t *d = dstMem + (uint32_t)dy * db + (uint32_t)dx * bpp;
        if (srcMem == dstMem && dy > y) {
            s += (h - 1) * sb;
            d += (h - 1) * db;
            for (uint32_t r = 0; r < h; r++, s -= sb, d -= db) {
                memmove(d, s, n);
            }
        } else {
            for (uint32_t r = 0; r < h; r++, s += sb, d += db) {
                memmove(d, s, n);
            }
        }
    } else if (op == 0xA) {
    } else {
        uint8_t *sBase = srcMem + (uint32_t)y * sb + (uint32_t)x * bpp;
        uint8_t *dBase = dstMem + (uint32_t)dy * db + (uint32_t)dx * bpp;
        int up = srcMem == dstMem && dy > y;
        for (uint32_t r = 0; r < h; r++) {
            uint32_t row = up ? h - 1 - r : r;
            uint8_t *s = sBase + row * sb, *d = dBase + row * db;
            if (srcMem == dstMem && dy == y && dx > x) {
                for (uint32_t i = n; i--;) {
                    d[i] = rop(op, s[i], d[i]);
                }
            } else {
                for (uint32_t i = 0; i < n; i++) {
                    d[i] = rop(op, s[i], d[i]);
                }
            }
        }
    }
}
static void r_template(uint8_t *row, uint32_t bpr, const uint8_t *src, int32_t tbpr, uint32_t xo, uint32_t dm,
                       uint32_t fg, uint32_t bg, uint32_t w, uint32_t h, uint32_t bpp)
{
    for (uint32_t r = 0; r < h; r++, row += bpr, src += tbpr) {
        uint8_t *p = row;
        for (uint32_t c = 0; c < w; c++, p += bpp) {
            uint32_t b = xo + c;
            int set = (src[b >> 3] >> (7 - (b & 7))) & 1;
            if (dm & INVERSVID) set = !set;
            if (dm & COMPLEMENT) {
                if (set) xorPixel(p, bpp);
            } else if (set) {
                putPixel(p, bpp, fg);
            } else if (dm & JAM2) {
                putPixel(p, bpp, bg);
            }
        }
    }
}
static void r_pattern(uint8_t *row, uint32_t bpr, const uint16_t *pat, uint32_t rows, uint32_t xo, uint32_t yo,
                      uint32_t dm, uint32_t fg, uint32_t bg, uint32_t w, uint32_t h, uint32_t bpp)
{
    for (uint32_t r = 0; r < h; r++, row += bpr) {
        uint16_t bits = pat[(yo + r) & (rows - 1)];
        uint8_t *p = row;
        for (uint32_t c = 0; c < w; c++, p += bpp) {
            int set = (bits >> (15 - ((xo + c) & 15))) & 1;
            if (dm & INVERSVID) set = !set;
            if (dm & COMPLEMENT) {
                if (set) xorPixel(p, bpp);
            } else if (set) {
                putPixel(p, bpp, fg);
            } else if (dm & JAM2) {
                putPixel(p, bpp, bg);
            }
        }
    }
}
struct Line {
    int16_t X, Y;
    uint16_t Length;
    int16_t dX, dY, sDelta, lDelta, twoSDminusLD;
    uint16_t LinePtrn, PatternShift;
    uint32_t FgPen, BgPen;
    uint16_t Horizontal;
    uint8_t DrawMode;
};
static void r_line(uint8_t *base, uint32_t bpr, const struct Line *l, uint32_t bpp, int32_t *box)
{
    int32_t px = l->X, py = l->Y;
    int32_t sx = l->dX >= 0 ? 1 : -1, sy = l->dY >= 0 ? 1 : -1;
    int32_t err = l->twoSDminusLD;
    int32_t minX = px, maxX = px, minY = py, maxY = py;
    for (uint32_t i = 0; i <= l->Length; i++) {
        int set = (l->LinePtrn >> ((l->PatternShift - i) & 15)) & 1;
        uint8_t *p = base + (uint32_t)py * bpr + (uint32_t)px * bpp;
        if (l->DrawMode & INVERSVID) set = !set;
        if (l->DrawMode & COMPLEMENT) {
            if (set) xorPixel(p, bpp);
        } else if (set) {
            putPixel(p, bpp, l->FgPen);
        } else if (l->DrawMode & JAM2) {
            putPixel(p, bpp, l->BgPen);
        }
        minX = px < minX ? px : minX;
        maxX = px > maxX ? px : maxX;
        minY = py < minY ? py : minY;
        maxY = py > maxY ? py : maxY;
        if (l->Horizontal) {
            px += sx;
            if (err >= 0) {
                py += sy;
                err -= 2 * l->lDelta;
            }
        } else {
            py += sy;
            if (err >= 0) {
                px += sx;
                err -= 2 * l->lDelta;
            }
        }
        err += 2 * l->sDelta;
    }
    box[0] = minX, box[1] = minY, box[2] = maxX, box[3] = maxY;
}
static inline uint32_t blendPx(uint32_t s, uint32_t d, uint32_t ea)
{
    if (ea == 255) {
        return (d & 0xFF000000) | (s & 0x00FFFFFF);
    }
    uint32_t ie = 255 - ea;
    uint32_t rb = ((((s & 0x00FF00FF) * ea) >> 8) & 0x00FF00FF) + ((((d & 0x00FF00FF) * ie) >> 8) & 0x00FF00FF);
    uint32_t g = ((((s & 0x0000FF00) * ea) >> 8) & 0x0000FF00) + ((((d & 0x0000FF00) * ie) >> 8) & 0x0000FF00);
    return (d & 0xFF000000) | rb | g;
}
static void r_composite(uint8_t *dst, uint32_t dp, const uint8_t *src, uint32_t sp, const uint8_t *msk, uint32_t mp,
                        uint32_t w, uint32_t h, uint32_t mode, uint32_t a8)
{
    uint8_t tab[256];
    for (uint32_t b = 0; b < 256; b++) {
        tab[b] = b == 255 ? a8 : a8 == 255 ? b : (b * a8) >> 8;
    }
    for (uint32_t y = 0; y < h; y++) {
        const uint32_t *sr = (const uint32_t *)(src + y * sp);
        uint32_t *dr = (uint32_t *)(dst + y * dp);
        if ((mode & 1) && a8 == 255) {
            for (uint32_t x = 0; x < w; x++) dr[x] = (dr[x] & 0xFF000000) | (sr[x] & 0x00FFFFFF);
        } else if (mode & 1) {
            for (uint32_t x = 0; x < w; x++) dr[x] = blendPx(sr[x], dr[x], a8);
        } else if (mode & 2) {
            const uint8_t *mr = msk + y * mp;
            for (uint32_t x = 0; x < w; x++) dr[x] = blendPx(sr[x], dr[x], tab[mr[x]]);
        } else {
            for (uint32_t x = 0; x < w; x++) {
                uint32_t sv = sr[x];
                dr[x] = blendPx(sv, dr[x], tab[sv >> 24]);
            }
        }
    }
}

/* ---- harness ---- */

static int ram_read(void *opaque __attribute__((unused)), uint32_t va, uint8_t *buf, uint32_t len)
{
    if (va < RAM_VA || (uint64_t)va + len > (uint64_t)RAM_VA + RAM_SIZE) {
        return -1;
    }
    memcpy(buf, ram + (va - RAM_VA), len);
    return 0;
}
static uint64_t dirty_lo, dirty_hi;
static void on_dirty(void *opaque __attribute__((unused)), uint64_t off, uint64_t len)
{
    if (off < dirty_lo) dirty_lo = off;
    if (off + len > dirty_hi) dirty_hi = off + len;
}

/* the reference's view of a span of pixels: 2- and 4-byte pixels byte-swapped */
static void swap_px(uint8_t *p, uint64_t len, uint32_t bpp)
{
    if (bpp == 2) {
        for (uint64_t i = 0; i + 2 <= len; i += 2) {
            uint8_t t = p[i];
            p[i] = p[i + 1];
            p[i + 1] = t;
        }
    } else if (bpp == 4) {
        for (uint64_t i = 0; i + 4 <= len; i += 4) {
            uint8_t t0 = p[i], t1 = p[i + 1];
            p[i] = p[i + 3], p[i + 1] = p[i + 2], p[i + 2] = t1, p[i + 3] = t0;
        }
    }
}

static const char *const opName[] = {"nop", "fill", "invert", "copy", "template", "pattern", "line", "composite"};
static uint32_t tests[8], refused[8], fails;

/* random rectangle of w x h pixels in the region at pixel alignment; bpr a
   multiple of bpp */
static void pick(uint32_t bpp, uint32_t *bpr, uint32_t *w, uint32_t *h, uint32_t *off, int small)
{
    uint32_t maxw = small ? 40 : 300;
    *w = 1 + rr(maxw);
    *h = 1 + rr(small ? 40 : 120);
    *bpr = (*w + rr(300)) * bpp;
    if (rr(4) == 0) *bpr = *w * bpp;
    uint64_t need = (uint64_t)(*h - 1) * *bpr + *w * bpp;
    if (need > REGION_SIZE) {
        *h = 1;
        need = *w * bpp;
    }
    *off = rr((uint32_t)((REGION_SIZE - need) / bpp + 1)) * bpp;
}

/* dev against the reference view (2- and 4-byte pixels swapped): the first
   differing byte, or REGION_SIZE */
static uint64_t first_diff(uint32_t bpp)
{
    if (bpp == 1 || bpp == 3) {
        uint64_t i = 0;
        if (memcmp(dev, ref, REGION_SIZE) == 0) return REGION_SIZE;
        while (dev[i] == ref[i]) i++;
        return i;
    }
    for (uint64_t i = 0; i < REGION_SIZE; i += bpp) {
        for (uint32_t k = 0; k < bpp; k++) {
            if (dev[i + k] != ref[i + bpp - 1 - k]) return i + k;
        }
    }
    return REGION_SIZE;
}

static void check(int op, uint32_t bpp, const uint32_t *b, const int32_t *rbox)
{
    tests[op]++;
    uint64_t i = first_diff(bpp);
    int boxbad = rbox && memcmp(rbox, b + CA_B_BOX, 16);
    if (i < REGION_SIZE || boxbad) {
        if (fails++ < 10) {
            printf("FAIL %s bpp %u w %u h %u op/flags %08x a %08x c %08x d %08x: first difference at %llu%s\n",
                   opName[op], bpp, b[CA_B_W], b[CA_B_H], b[CA_B_OP], b[CA_B_A], b[CA_B_C], b[CA_B_D],
                   (unsigned long long)i, boxbad ? " (box)" : "");
        }
        memcpy(ref, dev, REGION_SIZE); /* go on from the device's image */
        swap_px(ref, REGION_SIZE, bpp);
    }
}


/*
 * Hostile requests from the 12-13 review: each must be refused (or stay
 * inside the region) with nothing written outside it. Before the fix the
 * LINE cases wrote k x 4 GB away from the region (a crash, or host memory
 * corruption); run under ASan to see any stray access.
 */
static void line_req(uint32_t *b, uint32_t bpp, uint32_t dst, uint32_t bpr, int32_t x, int32_t y,
                     uint32_t len, int32_t dx, int32_t dy, int horiz)
{
    memset(b, 0, CA_B_WORDS * sizeof(*b));
    b[CA_B_OP] = CA_OP_LINE | bpp << 8;
    b[CA_B_DST] = dst, b[CA_B_DBPR] = bpr, b[CA_B_W] = 1, b[CA_B_H] = 1;
    b[CA_B_A] = 0xffffffff, b[CA_B_D] = JAM2;
    b[CA_B_LX] = (uint16_t)x, b[CA_B_LY] = (uint16_t)y, b[CA_B_LLEN] = len;
    b[CA_B_LDX] = (uint16_t)dx, b[CA_B_LDY] = (uint16_t)dy;
    b[CA_B_LSD] = 0, b[CA_B_LLD] = 0, b[CA_B_LERR] = 0xffff;
    b[CA_B_LPTRN] = 0xffff, b[CA_B_LSHIFT] = 15, b[CA_B_LHORIZ] = horiz;
}

static void hostile(const C2DRegion *R)
{
    uint32_t b[CA_B_WORDS];
    uint8_t *save = malloc(REGION_SIZE);
    struct { const char *what; int want_ok; } cases[] = {
        {"LINE y*bpr past 4 GB, DST wrapped back into the region (A)", 0},
        {"LINE bpp 4, DBPR 0x80000001, Y 2 (B)", 0},
        {"LINE bpr 131076 from Y 32767 down (C)", 0},
        {"LINE err near int32 overflow, inside the region", 1},
        {"FILL with overlapping rows (bpr < row)", 0},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        switch (i) {
        case 0: {
            uint32_t bpr = 0x30000, y = 30000;
            line_req(b, 1, REGION_VA + 0x100 - (uint32_t)((uint64_t)y * bpr), bpr, 0, (int32_t)y, 0, 1, 0, 1);
            break;
        }
        case 1:
            line_req(b, 4, REGION_VA, 0x80000001u, 0, 2, 0, 1, 0, 1);
            break;
        case 2:
            line_req(b, 1, REGION_VA - (uint32_t)(32767ull * 131076), 131076, 0, 32767, 1, 0, -1, 0);
            break;
        case 3:
            /* 65536 horizontal pixels on one row with sDelta 32767: err
               climbs past 2^31 (it stays >= 0 only while sd > ld; here
               ld = -32768 makes each minor step add 65536) */
            line_req(b, 1, REGION_VA, 0, 0, 0, 65535, 1, 0, 1);
            b[CA_B_LSD] = 0x7fff, b[CA_B_LLD] = 0x8000, b[CA_B_LERR] = 0x7fff, b[CA_B_LDY] = 0;
            b[CA_B_DBPR] = 0; /* every row on the first: stays inside */
            break;
        case 4:
            memset(b, 0, sizeof(b));
            b[CA_B_OP] = CA_OP_FILL | 4 << 8;
            b[CA_B_DST] = REGION_VA, b[CA_B_DBPR] = 6, b[CA_B_W] = 4, b[CA_B_H] = 8, b[CA_B_SRC] = 0x11223344;
            break;
        }
        memcpy(save, dev, REGION_SIZE);
        int rc = c2d_run(R, b);
        int ok = cases[i].want_ok ? rc == 0 : rc != 0 && !memcmp(save, dev, REGION_SIZE);
        tests[0]++;
        if (!ok) {
            fails++;
            printf("FAIL hostile: %s (rc %d)\n", cases[i].what, rc);
        }
    }
    free(save);
}

int main(int argc, char **argv)
{
    uint32_t rounds = argc > 1 ? strtoul(argv[1], NULL, 0) : 20000;
    rng_state = argc > 2 ? strtoul(argv[2], NULL, 0) : 12345;
    dev = malloc(REGION_SIZE), ref = malloc(REGION_SIZE), ram = malloc(RAM_SIZE);
    for (uint32_t i = 0; i < REGION_SIZE; i++) dev[i] = rnd();
    for (uint32_t i = 0; i < RAM_SIZE; i++) ram[i] = rnd();
    C2DRegion R = {dev, REGION_VA, REGION_SIZE, ram_read, on_dirty, NULL};
    uint32_t cur_bpp = 1;
    hostile(&R);
    printf("hostile    %6u tests\n", tests[0]);
    memcpy(ref, dev, REGION_SIZE); /* the reference view for bpp 1 */
    for (uint32_t n = 0; n < rounds; n++) {
        int op = 1 + rr(7);
        uint32_t bpp = op == CA_OP_COMPOSITE ? 4 : 1 + rr(4);
        if (bpp != cur_bpp) { /* re-view the reference for this pixel size */
            memcpy(ref, dev, REGION_SIZE);
            swap_px(ref, REGION_SIZE, bpp);
            cur_bpp = bpp;
        }
        uint32_t b[CA_B_WORDS];
        memset(b, 0, sizeof(b));
        uint32_t bpr, w, h, off;
        int small = rr(3) == 0;
        pick(bpp, &bpr, &w, &h, &off, small);
        b[CA_B_DST] = REGION_VA + off;
        b[CA_B_DBPR] = bpr;
        b[CA_B_W] = w;
        b[CA_B_H] = h;
        uint32_t fg = rnd(), bg = rnd();
        if (bpp == 2) fg &= 0xffff, bg &= 0xffff;
        if (bpp == 1) fg &= 0xff, bg &= 0xff;
        if (bpp == 3) fg &= 0xffffff, bg &= 0xffffff;
        int32_t rbox[4], *pbox = NULL;
        uint32_t flags = 0;
        int outside = rr(16) == 0; /* a rectangle reaching past the region: refused, nothing written */
        switch (op) {
        case CA_OP_FILL:
            b[CA_B_SRC] = fg;
            if (!outside) r_fill(ref + off, bpr, w, h, bpp, fg);
            break;
        case CA_OP_INVERT:
            if (!outside) r_invert(ref + off, bpr, w, h, bpp);
            break;
        case CA_OP_COPY: {
            uint32_t opc = rr(3) ? 0xC : rr(16);
            int same = rr(2);
            uint32_t sb = bpr, soff;
            if (same) {
                /* source near the destination, overlapping often */
                int32_t ddx = (int32_t)rr(41) - 20, ddy = (int32_t)rr(21) - 10;
                int64_t so = (int64_t)off + (int64_t)ddy * bpr + (int64_t)ddx * (int32_t)bpp;
                if (so < 0 || so + (uint64_t)(h - 1) * bpr + w * bpp > REGION_SIZE) so = off;
                soff = (uint32_t)so;
            } else {
                sb = (w + rr(100)) * bpp;
                uint64_t need = (uint64_t)(h - 1) * sb + w * bpp;
                soff = need > REGION_SIZE ? off : rr((uint32_t)((REGION_SIZE - need) / bpp + 1)) * bpp;
                if (need > REGION_SIZE) sb = bpr;
            }
            b[CA_B_SRC] = REGION_VA + soff;
            b[CA_B_SBPR] = sb;
            b[CA_B_A] = opc;
            /* the driver's flags from surface coordinates: one surface at the
               region's start, bpr as given */
            if (same) {
                int32_t sy = soff / bpr, sx = (soff % bpr) / bpp, dy = off / bpr, dx = (off % bpr) / bpp;
                flags |= CA_F_SAME;
                if (dy > sy) flags |= CA_F_UP;
                if (dy == sy && dx > sx) flags |= CA_F_BACK;
                if (!outside) r_copy(ref, bpr, ref, bpr, sx, sy, dx, dy, w, h, opc, bpp);
            } else if (!outside) {
                r_copy(ref + soff, sb, ref + off, bpr, 0, 0, 0, 0, w, h, opc, bpp);
            }
            break;
        }
        case CA_OP_TEMPLATE: {
            uint32_t xo = rr(16), dm = rr(8);
            uint32_t need = (xo + w + 7) >> 3;
            int32_t tb = (int32_t)(need + rr(8));
            if ((uint64_t)tb * h + need > RAM_SIZE) h = 1, b[CA_B_H] = 1;
            uint32_t toff = rr(RAM_SIZE - (uint32_t)(tb * (int32_t)(h - 1) + need));
            b[CA_B_SRC] = RAM_VA + toff;
            b[CA_B_SBPR] = (uint32_t)tb;
            b[CA_B_A] = fg, b[CA_B_B] = bg, b[CA_B_C] = xo, b[CA_B_D] = dm;
            if (!outside) r_template(ref + off, bpr, ram + toff, tb, xo, dm, fg, bg, w, h, bpp);
            break;
        }
        case CA_OP_PATTERN: {
            uint32_t size = rr(9), rows = 1u << size, xo = rr(65536), yo = rr(65536), dm = rr(8);
            uint32_t poff = rr(RAM_SIZE - 2 * rows) & ~1u;
            uint16_t pat[256];
            for (uint32_t i = 0; i < rows; i++) pat[i] = (uint16_t)((ram[poff + 2 * i] << 8) | ram[poff + 2 * i + 1]);
            b[CA_B_SRC] = RAM_VA + poff;
            b[CA_B_A] = fg, b[CA_B_B] = bg, b[CA_B_C] = xo | yo << 16, b[CA_B_D] = dm | rows << 8;
            if (!outside) r_pattern(ref + off, bpr, pat, rows, xo, yo, dm, fg, bg, w, h, bpp);
            break;
        }
        case CA_OP_LINE: {
            /* a surface of sw x sh pixels at off; a line inside it */
            uint32_t sw = bpr / bpp, sh = h;
            struct Line l;
            memset(&l, 0, sizeof(l));
            int32_t x0 = rr(sw), y0 = rr(sh), x1 = rr(sw), y1 = rr(sh);
            if (outside) x1 = sw + 5, y1 = sh + 5;
            int32_t dx = x1 - x0, dy = y1 - y0, adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
            l.X = x0, l.Y = y0, l.dX = dx, l.dY = dy;
            l.Horizontal = adx >= ady;
            l.lDelta = l.Horizontal ? adx : ady;
            l.sDelta = l.Horizontal ? ady : adx;
            l.twoSDminusLD = 2 * l.sDelta - l.lDelta;
            l.Length = l.lDelta;
            l.LinePtrn = rnd(), l.PatternShift = rr(16), l.FgPen = fg, l.BgPen = bg, l.DrawMode = rr(8);
            b[CA_B_DST] = REGION_VA + off;
            b[CA_B_W] = 1, b[CA_B_H] = 1;
            b[CA_B_A] = fg, b[CA_B_B] = bg, b[CA_B_D] = l.DrawMode;
            b[CA_B_LX] = (uint16_t)l.X, b[CA_B_LY] = (uint16_t)l.Y, b[CA_B_LLEN] = l.Length;
            b[CA_B_LDX] = (uint16_t)l.dX, b[CA_B_LDY] = (uint16_t)l.dY, b[CA_B_LSD] = (uint16_t)l.sDelta;
            b[CA_B_LLD] = (uint16_t)l.lDelta, b[CA_B_LERR] = (uint16_t)l.twoSDminusLD;
            b[CA_B_LPTRN] = l.LinePtrn, b[CA_B_LSHIFT] = l.PatternShift, b[CA_B_LHORIZ] = l.Horizontal;
            /* past the region's end: decided by the line's own box */
            {
                int32_t px = l.X, py = l.Y, err = l.twoSDminusLD, mx = px, my = py, Mx = px, My = py;
                int32_t sx = l.dX >= 0 ? 1 : -1, sy = l.dY >= 0 ? 1 : -1;
                for (uint32_t i = 0; i <= l.Length; i++) {
                    mx = px < mx ? px : mx, Mx = px > Mx ? px : Mx, my = py < my ? py : my, My = py > My ? py : My;
                    if (l.Horizontal) { px += sx; if (err >= 0) { py += sy; err -= 2 * l.lDelta; } }
                    else { py += sy; if (err >= 0) { px += sx; err -= 2 * l.lDelta; } }
                    err += 2 * l.sDelta;
                }
                outside = mx < 0 || my < 0 ||
                          (uint64_t)off + (uint64_t)My * bpr + (uint64_t)(Mx + 1) * bpp > REGION_SIZE;
            }
            if (!outside) {
                r_line(ref + off, bpr, &l, bpp, rbox);
                pbox = rbox;
            }
            break;
        }
        case CA_OP_COMPOSITE: {
            uint32_t mode = 4 | rr(4), a8 = rr(4) ? rr(256) : 255;
            if ((mode & 3) == 3) mode &= ~2u; /* constant alpha or a mask, not both */
            uint32_t sp = (w + rr(50)) * 4, mp = w + rr(50);
            uint64_t sneed = (uint64_t)(h - 1) * sp + w * 4, mneed = (uint64_t)(h - 1) * mp + w;
            /* source and mask after the destination (no overlap) */
            uint64_t dend = (uint64_t)off + (uint64_t)(h - 1) * bpr + w * 4;
            uint64_t soff = (dend + 3) & ~3ull, moff = soff + sneed;
            if (moff + mneed > REGION_SIZE) {
                h = 1, b[CA_B_H] = 1;
                dend = off + w * 4, soff = (dend + 3) & ~3ull, sneed = w * 4, moff = soff + sneed, mneed = w;
                if (moff + mneed > REGION_SIZE) { /* the destination at the start then */
                    off = 0, b[CA_B_DST] = REGION_VA, soff = w * 4, moff = soff + sneed;
                }
            }
            b[CA_B_SRC] = REGION_VA + (uint32_t)soff, b[CA_B_SBPR] = sp;
            b[CA_B_A] = REGION_VA + (uint32_t)moff, b[CA_B_B] = mp;
            b[CA_B_C] = mode | a8 << 8;
            /* the mask is bytes: the guest's view, not a swapped one */
            if (!outside) r_composite(ref + off, bpr, ref + soff, sp, dev + moff, mp, w, h, mode, a8);
            break;
        }
        }
        if (outside && op != CA_OP_LINE) {
            h = b[CA_B_H];
            b[CA_B_DST] = REGION_VA + REGION_SIZE - (w * bpp) / 2 - (uint32_t)((uint64_t)(h - 1) * bpr);
        }
        b[CA_B_OP] = op | bpp << 8 | flags << 16;
        dirty_lo = UINT64_MAX, dirty_hi = 0;
        int rc = c2d_run(&R, b);
        if (outside) {
            refused[op]++;
            if (rc == 0 && fails++ < 10) {
                printf("FAIL %s past the region's end was done\n", opName[op]);
            }
        } else if (rc != 0) {
            if (fails++ < 10) {
                printf("FAIL %s bpp %u w %u h %u refused\n", opName[op], bpp, w, h);
            }
        }
        check(op, bpp, b, pbox);
    }
    for (int i = 1; i < 8; i++) {
        printf("%-10s %6u tests, %5u refused as they should\n", opName[i], tests[i], refused[i]);
    }
    printf("%s (%u failures)\n", fails ? "FAILED" : "ALL PASSED", fails);
    return fails != 0;
}
