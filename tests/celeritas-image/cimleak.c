/*
 * cimleak: damaged pictures must not leak host memory in the host
 * datatypes decoder (hw/misc/celeritas_image.c).
 *
 * The decoders' fatal errors longjmp out of libjpeg/libpng. Before the
 * 12-13 review's fix the buffers allocated after setjmp were lost on that
 * path at -O2: a truncated grey+alpha PNG leaked 2 x w x h bytes per
 * request, a damaged CMYK JPEG one scanline. Each case here is decoded
 * many times; the test fails when the heap grows (glibc), and LeakSanitizer
 * reports any loss in an ASan build.
 *
 *   tests/celeritas-image/build.sh   (builds cimtest and cimleak)
 *   tests/celeritas-image/cimleak
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <jpeglib.h>
#include <png.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include "hw/misc/celeritas_accel.h"
#include "hw/misc/celeritas_image.h"

#define ROUNDS 40

/* ---- a grey+alpha PNG, written with libpng, then cut short ---- */

struct membuf {
    uint8_t *p;
    size_t n;
};

static void mw(png_structp p, png_bytep d, png_size_t n)
{
    struct membuf *m = png_get_io_ptr(p);
    m->p = g_realloc(m->p, m->n + n);
    memcpy(m->p + m->n, d, n);
    m->n += n;
}

static void mf(png_structp p)
{
}

static uint8_t *make_png(uint32_t w, uint32_t h, size_t *len)
{
    struct membuf m = { NULL, 0 };
    png_structp p = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop pi = png_create_info_struct(p);
    if (setjmp(png_jmpbuf(p))) {
        abort();
    }
    png_set_write_fn(p, &m, mw, mf);
    png_set_IHDR(p, pi, w, h, 8, PNG_COLOR_TYPE_GRAY_ALPHA, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
                 PNG_FILTER_TYPE_DEFAULT);
    png_write_info(p, pi);
    uint8_t *row = g_malloc((size_t)w * 2);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w * 2; x++) {
            row[x] = (uint8_t)(x * 7 + y * 13);
        }
        png_write_row(p, row);
    }
    png_write_end(p, pi);
    png_destroy_write_struct(&p, &pi);
    g_free(row);
    *len = m.n;
    return m.p;
}

/* ---- an Adobe CMYK JPEG; EOI replaced by a second SOF (fatal at the end) ---- */

static uint8_t *make_cmyk_jpeg(uint32_t w, uint32_t h, size_t *len)
{
    struct jpeg_compress_struct c;
    struct jpeg_error_mgr e;
    unsigned char *out = NULL;
    unsigned long n = 0;
    c.err = jpeg_std_error(&e);
    jpeg_create_compress(&c);
    jpeg_mem_dest(&c, &out, &n);
    c.image_width = w;
    c.image_height = h;
    c.input_components = 4;
    c.in_color_space = JCS_CMYK;
    jpeg_set_defaults(&c);
    jpeg_set_colorspace(&c, JCS_YCCK); /* writes the Adobe marker */
    jpeg_start_compress(&c, TRUE);
    uint8_t *row = g_malloc((size_t)w * 4);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w * 4; x++) {
            row[x] = (uint8_t)(x * 3 + y);
        }
        JSAMPROW r = row;
        jpeg_write_scanlines(&c, &r, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    g_free(row);
    /* ... FF D9 -> FF C0 + a minimal SOF body: "duplicate SOF", fatal */
    static const uint8_t sof[] = { 0xff, 0xc0, 0x00, 0x0b, 0x08, 0x00, 0x10, 0x00, 0x10, 0x01, 0x01, 0x11, 0x00 };
    uint8_t *p = g_malloc(n - 2 + sizeof sof);
    memcpy(p, out, n - 2);
    memcpy(p + n - 2, sof, sizeof sof);
    free(out);
    *len = n - 2 + sizeof sof;
    return p;
}

static size_t heap_used(void)
{
#ifdef __GLIBC__
    struct mallinfo2 mi = mallinfo2();
    return mi.uordblks + mi.hblkhd;
#else
    return 0;
#endif
}

static int run_case(const char *what, const uint8_t *src, size_t len, size_t max_growth)
{
    CIInfo info;
    if (cim_probe(src, len, &info)) {
        printf("FAIL %s: probe refused (the case tests the decode path)\n", what);
        return 1;
    }
    size_t need = (size_t)info.w * info.h * cim_bpp(info.kind);
    uint8_t *dst = g_malloc(need);
    int rc = cim_decode(src, len, &info, dst, need) == 0; /* warm-up: library state */
    size_t before = heap_used();
    for (int i = 0; i < ROUNDS; i++) {
        rc |= cim_decode(src, len, &info, dst, need) == 0;
    }
    size_t after = heap_used();
    g_free(dst);
    size_t grew = after > before ? after - before : 0;
    if (rc) {
        printf("FAIL %s: a damaged picture was decoded\n", what);
        return 1;
    }
    if (grew > max_growth) {
        printf("FAIL %s: heap grew %zu KB over %d decodes\n", what, grew >> 10, ROUNDS);
        return 1;
    }
    printf("ok   %s: refused %d times, heap grew %zu KB\n", what, ROUNDS, grew >> 10);
    return 0;
}

int main(void)
{
    int bad = 0;
    size_t len;
    /* 1000 x 1000 grey+alpha, cut in the middle of the image data: each
       leak was 2 MB (tmp) + 8 KB (rows) */
    uint8_t *png = make_png(1000, 1000, &len);
    bad += run_case("truncated grey+alpha PNG", png, len / 2, 1 << 20);
    g_free(png);
    /* 4000-pixel-wide CMYK: each leak was one 16 KB scanline */
    uint8_t *jpg = make_cmyk_jpeg(4000, 16, &len);
    bad += run_case("CMYK JPEG with a fatal error at its end", jpg, len, 256 << 10);
    g_free(jpg);
    printf("%s\n", bad ? "FAILED" : "ALL PASSED");
    return bad != 0;
}
