/*
 * Celeritas accelerator device: work the guest hands to the host. Shared by
 * QEMU and the guest's celaccel.library; plain C, no QEMU types.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: MIT
 *
 * A PCI function with one 4 KB memory BAR (BAR0); 32-bit big-endian
 * registers:
 *
 *   CA_REG_MAGIC    R   CA_MAGIC
 *   CA_REG_VERSION  R   CA_VERSION
 *   CA_REG_COPY     W   guest virtual address of a struct CACopy: the copy
 *                       is done (or refused) before the write returns
 *
 * struct CACopy (big-endian words): dest, src, len, status. The device
 * copies len bytes from src to dest like memmove (overlap allowed), with
 * the guest CPU's own MMU translating both. status is CA_DONE, or
 * CA_REFUSED when a page could not be translated or is not RAM: then
 * nothing was written and the guest copies by itself.
 */
#ifndef CELERITAS_ACCEL_H
#define CELERITAS_ACCEL_H

#define CA_VENDOR_ID     0x1b36
#define CA_DEVICE_ID     0x00cf

#define CA_MAGIC         0x43454c41 /* "CELA" */
#define CA_VERSION       1

#define CA_REG_MAGIC     0x00
#define CA_REG_VERSION   0x04
#define CA_REG_COPY      0x08

#define CA_CP_DEST       0
#define CA_CP_SRC        1
#define CA_CP_LEN        2
#define CA_CP_STATUS     3
#define CA_CP_WORDS      4

#define CA_DONE          0
#define CA_REFUSED       1

#endif
