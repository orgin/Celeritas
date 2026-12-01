/*
 * Celeritas host 2D (celeritas-accel version 2): the drawing operations on
 * host memory. Plain C, no QEMU types (shared with tests/celeritas-2d).
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CELERITAS_2D_H
#define CELERITAS_2D_H

#include <stdint.h>

typedef struct C2DRegion {
    uint8_t *mem;     /* host pointer of the region's first byte; NULL: none */
    uint32_t base;    /* its guest virtual address */
    uint32_t size;
    /* reads len bytes of guest memory outside the region (templates,
       patterns); nonzero when that cannot be done */
    int (*read)(void *opaque, uint32_t va, uint8_t *buf, uint32_t len);
    /* bytes [off, off+len) of the region were written (may be NULL) */
    void (*dirty)(void *opaque, uint64_t off, uint64_t len);
    void *opaque;
} C2DRegion;

/* runs the request b (CA_B_* words, host order; LINE writes its box back):
   0 done, -1 refused with nothing written */
int c2d_run(const C2DRegion *r, uint32_t *b);

#endif
