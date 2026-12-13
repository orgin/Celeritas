/*
 * Celeritas host datatypes: JPEG and PNG decoded on the host exactly as
 * AmigaOS 4's jpeg.datatype 53.7 and png.datatype 53.10 decode them. See
 * include/hw/misc/celeritas_image.h and celeritas_accel.h (CA_REG_IMAGE).
 *
 * What the datatypes do (checked pixel by pixel against them, 2.12.2026):
 *   jpeg.datatype: libjpeg with the exact integer IDCT (JDCT_ISLOW) and
 *     without fancy upsampling; colour pictures written as RGB (depth 24),
 *     greyscale as GREY8 (depth 8); Adobe CMYK/YCCK as RGB with
 *     R = C * K / 255 (truncated) on the inverted values.
 *   png.datatype: libpng 1.2.50; 16-bit samples keep their high byte; no
 *     gamma; greyscale (any depth) as GREY8 depth 8; RGB as RGB depth 24;
 *     RGBA and grey+alpha as ARGB depth 32, masking 4; palettes as LUT8
 *     with the PLTE entries as colours and the bits they need as depth.
 *   PNG transparency (tRNS): a palette with exactly one fully transparent
 *     entry (all others opaque) stays a palette, masking 2, that entry as
 *     transparent colour; any other palette tRNS becomes ARGB with the
 *     entries' alpha; 8-bit grey with a key stays GREY8, masking 2, the key
 *     as transparent colour; 8-bit RGB with a key becomes ARGB, alpha 0
 *     where the colour matches.
 * Refused (the guest's datatype decodes them): arithmetic coding, 12-bit
 * and lossless JPEG, CMYK without an Adobe marker, other colour spaces,
 * tRNS on other grey or RGB depths, and any picture the decoder warns about
 * (damaged or truncated data), so a damaged picture behaves as before.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/misc/celeritas_accel.h"
#include "hw/misc/celeritas_image.h"

uint32_t cim_bpp(uint32_t kind)
{
    return kind == CA_IK_RGB ? 3 : kind == CA_IK_ARGB ? 4 : 1;
}

#if defined(CELERITAS_HAVE_LIBJPEG) && defined(CELERITAS_HAVE_LIBPNG)

#include <setjmp.h>
#include <jpeglib.h>
#include <png.h>

int cim_available(void)
{
    return 1;
}

/* ---- JPEG ---- */

/*
 * The decoders' error paths longjmp back to the setjmp in jpeg_run and
 * png_run. Local variables changed after setjmp are indeterminate there
 * (C11 7.13.2.1) unless volatile: at -O2 the error path saw NULL and
 * leaked each buffer. The buffers allocated during a decode are kept in
 * these volatile fields, and both paths free them from there.
 */
struct jerr {
    struct jpeg_error_mgr mgr;
    jmp_buf jb;
    bool warned;
    JSAMPROW volatile row; /* CMYK scanline */
    struct jpeg_progress_mgr prog;
    int64_t deadline;
};

/*
 * A decode runs in one request, while the guest's CPU waits for it: a
 * picture whose decode would hold it longer is refused (the datatype
 * decodes it, in time slices of its own). A progressive JPEG can have any
 * number of scans, each a pass over the whole picture: more than
 * CIM_MAX_SCANS is refused too (libjpeg-turbo's djpeg advises such a
 * limit for untrusted files).
 */
#ifndef CIM_DEADLINE_US /* the tests set lower ones */
#define CIM_DEADLINE_US (2 * G_USEC_PER_SEC)
#endif
#ifndef CIM_MAX_SCANS
#define CIM_MAX_SCANS 1000
#endif

static void j_progress(j_common_ptr c)
{
    struct jerr *je = (struct jerr *)c->err; /* mgr is its first member */
    if ((c->is_decompressor && ((j_decompress_ptr)c)->input_scan_number > CIM_MAX_SCANS) ||
        g_get_monotonic_time() > je->deadline) {
        longjmp(je->jb, 1);
    }
}

static void j_error_exit(j_common_ptr c)
{
    longjmp(((struct jerr *)c->err)->jb, 1);
}

static void j_emit(j_common_ptr c, int level)
{
    if (level < 0) {
        ((struct jerr *)c->err)->warned = true; /* damaged data: the guest's own decoder */
    }
}

static void j_output(j_common_ptr c)
{
}

/* header checks; 0 when the picture is one the datatype decodes like this */
static int j_setup(struct jpeg_decompress_struct *d, CIInfo *info)
{
    if (d->arith_code || d->data_precision != 8 || d->image_width == 0 || d->image_height == 0 ||
        (uint64_t)d->image_width * d->image_height > CA_IM_MAXPIXELS) {
        return -1;
    }
#if JPEG_LIB_VERSION >= 70
    if (d->scale_num != d->scale_denom) {
        return -1;
    }
#endif
    d->dct_method = JDCT_ISLOW;
    d->do_fancy_upsampling = FALSE;
    d->do_block_smoothing = TRUE; /* the library default, as the datatype leaves it */
    memset(info, 0, sizeof *info);
    info->format = CA_IF_JPEG;
    info->w = d->image_width;
    info->h = d->image_height;
    switch (d->jpeg_color_space) {
    case JCS_GRAYSCALE:
        if (d->num_components != 1) {
            return -1;
        }
        d->out_color_space = JCS_GRAYSCALE;
        info->kind = CA_IK_GREY8;
        info->depth = 8;
        return 0;
    case JCS_YCbCr:
    case JCS_RGB:
        if (d->num_components != 3) {
            return -1;
        }
        d->out_color_space = JCS_RGB;
        info->kind = CA_IK_RGB;
        info->depth = 24;
        return 0;
    case JCS_CMYK:
    case JCS_YCCK:
        if (d->num_components != 4 || !d->saw_Adobe_marker) {
            return -1;
        }
        d->out_color_space = JCS_CMYK;
        info->kind = CA_IK_RGB;
        info->depth = 24;
        return 0;
    default:
        return -1;
    }
}

/*
 * A lossless JPEG (SOF3, SOF7): libjpeg-turbo 3 decodes it, the datatype's
 * libjpeg 6b refuses it, so the host refuses it too. The marker segments
 * up to the first frame header or scan are walked.
 */
static bool j_lossless(const uint8_t *p, size_t len)
{
    size_t i = 2; /* after SOI */
    while (i + 4 <= len && p[i] == 0xff) {
        uint8_t m = p[i + 1];
        if (m == 0xff) { /* fill byte */
            i++;
            continue;
        }
        if (m == 0xc3 || m == 0xc7) {
            return true;
        }
        if ((m >= 0xc0 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc) || m == 0xda) {
            return false; /* another frame header, or the scan */
        }
        i += 2 + ((size_t)p[i + 2] << 8 | p[i + 3]);
    }
    return false;
}

static int jpeg_run(const uint8_t *src, size_t len, CIInfo *info, uint8_t *dst, size_t dstlen)
{
#ifndef LIBJPEG_TURBO_VERSION
    /*
     * IJG libjpeg 7-9 (Homebrew's "jpeg") upsamples and smooths otherwise
     * than the 6b in the datatype: pixel-exact only with libjpeg-turbo
     */
    return -1;
#endif
    if (j_lossless(src, len)) {
        return -1;
    }
    struct jpeg_decompress_struct d;
    struct jerr je;
    int rc = -1;
    memset(&d, 0, sizeof d);
    d.err = jpeg_std_error(&je.mgr);
    je.mgr.error_exit = j_error_exit;
    je.mgr.emit_message = j_emit;
    je.mgr.output_message = j_output;
    je.warned = false;
    je.row = NULL;
    je.prog.progress_monitor = j_progress;
    je.deadline = g_get_monotonic_time() + CIM_DEADLINE_US;
    if (setjmp(je.jb)) {
        g_free(je.row);
        jpeg_destroy_decompress(&d);
        return -1;
    }
    jpeg_create_decompress(&d);
    d.progress = &je.prog; /* after create, which clears the struct */
    jpeg_mem_src(&d, (unsigned char *)src, len);
    if (jpeg_read_header(&d, TRUE) != JPEG_HEADER_OK || j_setup(&d, info)) {
        goto out;
    }
    if (!dst) {
        rc = je.warned ? -1 : 0;
        goto out;
    }
    uint32_t bpp = cim_bpp(info->kind);
    if (dstlen < (uint64_t)info->w * info->h * bpp) {
        goto out;
    }
    jpeg_start_decompress(&d);
    if (d.output_width != info->w || d.output_height != info->h) {
        goto out;
    }
    bool cmyk = d.out_color_space == JCS_CMYK;
    if (cmyk) {
        je.row = g_try_malloc((size_t)info->w * 4);
        if (!je.row) {
            goto out;
        }
    }
    JSAMPROW row = je.row;
    while (d.output_scanline < d.output_height) {
        uint8_t *out = dst + (size_t)d.output_scanline * info->w * bpp;
        JSAMPROW r = cmyk ? row : out;
        if (jpeg_read_scanlines(&d, &r, 1) != 1) {
            goto out;
        }
        if (cmyk) {
            /* Adobe CMYK is stored inverted: the datatype's R = C * K / 255 */
            for (uint32_t x = 0; x < info->w; x++) {
                uint32_t k = row[4 * x + 3];
                out[3 * x] = row[4 * x] * k / 255;
                out[3 * x + 1] = row[4 * x + 1] * k / 255;
                out[3 * x + 2] = row[4 * x + 2] * k / 255;
            }
        }
    }
    jpeg_finish_decompress(&d);
    rc = je.warned ? -1 : 0;
out:
    g_free(je.row);
    jpeg_destroy_decompress(&d);
    return rc;
}

/* ---- PNG ---- */

struct pread {
    const uint8_t *src;
    size_t len, pos;
    bool warned;
    int64_t deadline; /* as CIM_DEADLINE_US for JPEG */
    jmp_buf jb;
    png_bytep *volatile rows; /* row pointers */
    uint8_t *volatile tmp;    /* grey+alpha rows before conversion */
};

static void p_read(png_structp p, png_bytep out, png_size_t n)
{
    struct pread *r = png_get_io_ptr(p);
    if (n > r->len - r->pos) {
        png_error(p, "truncated");
    }
    memcpy(out, r->src + r->pos, n);
    r->pos += n;
}

static void p_error(png_structp p, png_const_charp msg)
{
    longjmp(((struct pread *)png_get_error_ptr(p))->jb, 1);
}

/* after each row (each pass's row for interlaced pictures) */
static void p_row_done(png_structp p, png_uint_32 row, int pass)
{
    struct pread *r = png_get_error_ptr(p);
    if (g_get_monotonic_time() > r->deadline) {
        longjmp(r->jb, 1);
    }
}

static void p_warning(png_structp p, png_const_charp msg)
{
    ((struct pread *)png_get_error_ptr(p))->warned = true;
}

static int png_run(const uint8_t *src, size_t len, CIInfo *info, uint8_t *dst, size_t dstlen)
{
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    if (len < 8 || memcmp(src, sig, 8)) {
        return -1;
    }
    struct pread r = { .src = src, .len = len };
    png_structp p = png_create_read_struct(PNG_LIBPNG_VER_STRING, &r, p_error, p_warning);
    png_infop pi = p ? png_create_info_struct(p) : NULL;
    int rc = -1;
    if (!pi) {
        png_destroy_read_struct(&p, NULL, NULL);
        return -1;
    }
    if (setjmp(r.jb)) {
        g_free(r.rows);
        g_free(r.tmp);
        png_destroy_read_struct(&p, &pi, NULL);
        return -1;
    }
    png_set_read_fn(p, &r, p_read);
    r.deadline = g_get_monotonic_time() + CIM_DEADLINE_US;
    png_set_read_status_fn(p, p_row_done);
    png_set_user_limits(p, 1u << 20, 1u << 20);
    png_read_info(p, pi);
    png_uint_32 w, h;
    int bits, ct, il;
    png_get_IHDR(p, pi, &w, &h, &bits, &ct, &il, NULL, NULL);
    if (w == 0 || h == 0 || (uint64_t)w * h > CA_IM_MAXPIXELS) {
        goto out;
    }
    png_bytep trns = NULL;
    int ntrns = 0;
    png_color_16p trns_key = NULL;
    bool has_trns = png_get_valid(p, pi, PNG_INFO_tRNS) && png_get_tRNS(p, pi, &trns, &ntrns, &trns_key);
    memset(info, 0, sizeof *info);
    info->format = CA_IF_PNG;
    info->w = w;
    info->h = h;
    bool grey_alpha = false;
    switch (ct) {
    case PNG_COLOR_TYPE_PALETTE: {
        png_colorp pal;
        int n = 0;
        if (!png_get_PLTE(p, pi, &pal, &n) || n < 1 || n > 256) {
            goto out;
        }
        if (has_trns) {
            /* one fully transparent entry, all others opaque: the datatype
               keeps the palette with that entry as transparent colour;
               anything else becomes ARGB with the entries' alpha */
            int zero = -1, other = 0;
            if (ntrns < 1 || ntrns > n) {
                goto out;
            }
            for (int i = 0; i < ntrns; i++) {
                if (trns[i] == 0 && zero < 0) {
                    zero = i;
                } else if (trns[i] != 255) {
                    other++;
                }
            }
            if (zero < 0 || other) {
                info->kind = CA_IK_ARGB;
                info->depth = 32;
                info->masking = 4;
                png_set_palette_to_rgb(p);
                png_set_tRNS_to_alpha(p);
                png_set_swap_alpha(p);
                break;
            }
            info->masking = 2;
            info->trans = zero;
        }
        info->kind = CA_IK_LUT8;
        info->ncolors = n;
        /* the depth the colours need, not the file's bit depth (15
           colours stored as 8 bits: depth 4) */
        info->depth = 1;
        while ((1 << info->depth) < n) {
            info->depth++;
        }
        for (int i = 0; i < n; i++) {
            info->pal[3 * i] = pal[i].red;
            info->pal[3 * i + 1] = pal[i].green;
            info->pal[3 * i + 2] = pal[i].blue;
        }
        if (bits < 8) {
            png_set_packing(p);
        }
        break;
    }
    case PNG_COLOR_TYPE_GRAY:
        if (has_trns) {
            /* 8-bit grey with a key: the datatype's transparent colour */
            if (bits != 8 || !trns_key) {
                goto out;
            }
            info->masking = 2;
            info->trans = trns_key->gray;
        }
        info->kind = CA_IK_GREY8;
        info->depth = 8;
        if (bits < 8) {
            png_set_expand_gray_1_2_4_to_8(p);
        }
        break;
    case PNG_COLOR_TYPE_GRAY_ALPHA:
        if (has_trns) {
            goto out;
        }
        info->kind = CA_IK_ARGB;
        info->depth = 32;
        info->masking = 4;
        grey_alpha = true;
        break;
    case PNG_COLOR_TYPE_RGB:
        if (has_trns) {
            /* 8-bit RGB with a key colour: ARGB, alpha 0 where it matches */
            if (bits != 8) {
                goto out;
            }
            info->kind = CA_IK_ARGB;
            info->depth = 32;
            info->masking = 4;
            png_set_tRNS_to_alpha(p);
            png_set_swap_alpha(p);
            break;
        }
        info->kind = CA_IK_RGB;
        info->depth = 24;
        break;
    case PNG_COLOR_TYPE_RGB_ALPHA:
        if (has_trns) {
            goto out;
        }
        info->kind = CA_IK_ARGB;
        info->depth = 32;
        info->masking = 4;
        png_set_swap_alpha(p);
        break;
    default:
        goto out;
    }
    if (!dst) {
        rc = r.warned ? -1 : 0;
        goto out;
    }
    uint32_t bpp = cim_bpp(info->kind);
    if (dstlen < (uint64_t)w * h * bpp) {
        goto out;
    }
    if (bits == 16) {
        png_set_strip_16(p); /* the high byte, as the datatype keeps it */
    }
    png_set_interlace_handling(p);
    png_read_update_info(p, pi);
    png_bytep *rows = r.rows = g_try_new(png_bytep, h);
    if (!rows) {
        goto out;
    }
    uint8_t *tmp = NULL;
    if (grey_alpha) {
        /* libpng gives grey, alpha: the datatype's ARGB has R = G = B = grey */
        tmp = r.tmp = g_try_malloc((size_t)w * h * 2);
        if (!tmp) {
            goto out;
        }
        for (png_uint_32 y = 0; y < h; y++) {
            rows[y] = tmp + (size_t)y * w * 2;
        }
    } else {
        for (png_uint_32 y = 0; y < h; y++) {
            rows[y] = dst + (size_t)y * w * bpp;
        }
    }
    if (png_get_rowbytes(p, pi) != (size_t)w * (grey_alpha ? 2 : bpp)) {
        goto out;
    }
    png_read_image(p, rows);
    png_read_end(p, NULL);
    if (grey_alpha) {
        for (size_t i = 0; i < (size_t)w * h; i++) {
            uint8_t g = tmp[2 * i], a = tmp[2 * i + 1];
            dst[4 * i] = a;
            dst[4 * i + 1] = g;
            dst[4 * i + 2] = g;
            dst[4 * i + 3] = g;
        }
    }
    rc = r.warned ? -1 : 0;
out:
    g_free(r.rows);
    g_free(r.tmp);
    png_destroy_read_struct(&p, &pi, NULL);
    return rc;
}

/* ---- entry points ---- */

static int run(const uint8_t *src, size_t len, CIInfo *info, uint8_t *dst, size_t dstlen)
{
    if (len >= 3 && src[0] == 0xff && src[1] == 0xd8 && src[2] == 0xff) {
        return jpeg_run(src, len, info, dst, dstlen);
    }
    return png_run(src, len, info, dst, dstlen);
}

int cim_probe(const uint8_t *src, size_t len, CIInfo *info)
{
    return run(src, len, info, NULL, 0);
}

int cim_decode(const uint8_t *src, size_t len, CIInfo *info, uint8_t *dst, size_t dstlen)
{
    return run(src, len, info, dst, dstlen);
}

#else

int cim_available(void)
{
    return 0;
}

int cim_probe(const uint8_t *src, size_t len, CIInfo *info)
{
    return -1;
}

int cim_decode(const uint8_t *src, size_t len, CIInfo *info, uint8_t *dst, size_t dstlen)
{
    return -1;
}

#endif
