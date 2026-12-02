/*
 * cimtest: the host datatypes decoder (hw/misc/celeritas_image.c) against
 * dumps of AmigaOS 4's own datatypes. For each picture FILE with a dump
 * DUMPDIR/FILE.dtb ("DTB1", width, height, ARGB words as read back with
 * PDTM_READPIXELARRAY from the original datatype, see amigaos/guest/dtbench.c)
 * the decoder's pixels are expanded to ARGB the way picture.datatype does
 * and compared. Prints one line per picture; exit code 1 when any differs.
 *
 *   cimtest DUMPDIR FILE...
 *
 * Build: see tests/celeritas-image/build.sh
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/misc/celeritas_accel.h"
#include "hw/misc/celeritas_image.h"

static uint8_t *slurp(const char *p, size_t *len)
{
    gchar *d = NULL;
    gsize l = 0;
    if (!g_file_get_contents(p, &d, &l, NULL)) {
        return NULL;
    }
    *len = l;
    return (uint8_t *)d;
}

int main(int argc, char **argv)
{
    int bad = 0;
    for (int i = 2; i < argc; i++) {
        const char *base = strrchr(argv[i], '/') ? strrchr(argv[i], '/') + 1 : argv[i];
        size_t len, dlen;
        uint8_t *src = slurp(argv[i], &len);
        gchar *dp = g_strdup_printf("%s/%s.dtb", argv[1], base);
        uint8_t *dump = slurp(dp, &dlen);
        CIInfo info;
        if (!src || cim_probe(src, len, &info)) {
            printf("%-20s refused (the guest's datatype decodes it)\n", base);
            continue;
        }
        size_t n = (size_t)info.w * info.h, bpp = cim_bpp(info.kind);
        uint8_t *px = g_malloc(n * bpp);
        if (cim_decode(src, len, &info, px, n * bpp)) {
            printf("%-20s decode refused\n", base);
            continue;
        }
        if (!dump || dlen < 12 + n * 4) {
            printf("%-20s %ux%u kind %u depth %u ncolors %u masking %u: no dump\n", base, info.w, info.h,
                   info.kind, info.depth, info.ncolors, info.masking);
            continue;
        }
        size_t diff = 0, first = (size_t)-1;
        for (size_t k = 0; k < n; k++) {
            uint8_t a = 255, r, g, b;
            const uint8_t *q = px + k * bpp;
            switch (info.kind) {
            case CA_IK_RGB: r = q[0]; g = q[1]; b = q[2]; break;
            case CA_IK_ARGB: a = q[0]; r = q[1]; g = q[2]; b = q[3]; break;
            case CA_IK_GREY8: r = g = b = q[0]; break;
            default: r = info.pal[3 * q[0]]; g = info.pal[3 * q[0] + 1]; b = info.pal[3 * q[0] + 2]; break;
            }
            const uint8_t *o = dump + 12 + k * 4;
            if (o[0] != a || o[1] != r || o[2] != g || o[3] != b) {
                if (first == (size_t)-1) {
                    first = k;
                }
                diff++;
            }
        }
        printf("%-20s %ux%u kind %u depth %u ncolors %u masking %u: %s", base, info.w, info.h, info.kind,
               info.depth, info.ncolors, info.masking, diff ? "DIFFERENT" : "identical");
        if (diff) {
            printf(" (%zu pixels, first at %zu,%zu)", diff, first % info.w, first / info.w);
            bad = 1;
        }
        printf("\n");
        g_free(px);
        g_free(src);
        g_free(dump);
        g_free(dp);
    }
    return bad;
}
