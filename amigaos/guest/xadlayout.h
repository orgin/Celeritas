/*
 * The fields of struct xadFileInfo after xfi_Date as xadmaster.library 13.2
 * (AmigaOS 4) has them: it is built with natural alignment, while the SDK's
 * xadmaster.h packs the structure to 2 bytes (struct xadDate is 16 bytes in
 * the library, 14 in the header), so every field after the date is 2 or 4
 * bytes further on than a program built with the header reads it.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CELERITAS_XADLAYOUT_H
#define CELERITAS_XADLAYOUT_H
#define XFI_TAIL(fi, off, type) (*(type *)((uint8 *)&(fi)->xfi_Date + (off)))
#define XFI_GENERATION(fi)  XFI_TAIL(fi, 16, uint16)
#define XFI_DATAPOS(fi)     XFI_TAIL(fi, 20, uint32)
#define XFI_MACFORK(fi)     XFI_TAIL(fi, 24, struct xadFileInfo *)
#define XFI_UNIXPROTECT(fi) XFI_TAIL(fi, 28, uint16)
#define XFI_DOSPROTECT(fi)  XFI_TAIL(fi, 30, uint8)
#define XFI_FILETYPE(fi)    XFI_TAIL(fi, 31, uint8)
#define XFI_SPECIAL(fi)     XFI_TAIL(fi, 32, struct xadSpecial *)
#endif
