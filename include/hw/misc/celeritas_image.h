/*
 * Celeritas picture decoding on the host ("host datatypes"): JPEG and PNG
 * decoded exactly as AmigaOS 4's jpeg.datatype 53.7 and png.datatype 53.10
 * decode them, for celeritas-accel's CA_REG_IMAGE. Anything those may decode
 * differently is refused, and the guest's own datatype does it.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MISC_CELERITAS_IMAGE_H
#define HW_MISC_CELERITAS_IMAGE_H

#include <stddef.h>
#include <stdint.h>

typedef struct CIInfo {
    uint32_t format;   /* CA_IF_* */
    uint32_t w, h;
    uint32_t kind;     /* CA_IK_*: the pixel format the datatype writes */
    uint32_t depth;    /* its BitMapHeader depth */
    uint32_t ncolors;  /* palette entries (CA_IK_LUT8) */
    uint32_t masking;  /* BitMapHeader masking */
    uint32_t trans;    /* BitMapHeader transparent colour */
    uint8_t pal[256 * 3];
} CIInfo;

/* 1 when this QEMU was built with libjpeg and libpng */
int cim_available(void);
/* the header only: 0 and *info, or -1 (not a picture this does exactly) */
int cim_probe(const uint8_t *src, size_t len, CIInfo *info);
/* the whole picture into dst (rows of w * cim_bpp(kind) bytes): 0, or -1 */
int cim_decode(const uint8_t *src, size_t len, CIInfo *info, uint8_t *dst, size_t dstlen);
uint32_t cim_bpp(uint32_t kind);

#endif
