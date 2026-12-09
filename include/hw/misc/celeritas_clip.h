/*
 * Celeritas shared clipboard: the host side of celeritas-accel's CA_REG_CLIP
 * (version 9), a peer of QEMU's clipboard (ui/clipboard.c) next to the VNC
 * server and the SDL window. Called under the big lock.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MISC_CELERITAS_CLIP_H
#define HW_MISC_CELERITAS_CLIP_H

#include <stdbool.h>
#include <stdint.h>

/* registers the peer once, unless CELERITAS_CLIPBOARD=0 */
void ccl_init(void);
bool ccl_enabled(void);
/* the change counter (moves for text from the host side only) */
uint32_t ccl_seq(void);
/* the clipboard text now (UTF-8, no NUL; NULL with *len 0 when there is
   none) and the counter it belongs to */
const uint8_t *ccl_text(uint32_t *len, uint32_t *seq);
/* the guest's text becomes the clipboard's: 0, or -1 (too long, not UTF-8) */
int ccl_set(const uint8_t *p, uint32_t len);

#endif
