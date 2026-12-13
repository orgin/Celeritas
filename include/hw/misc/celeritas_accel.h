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
 *
 * Version 2 adds 2D drawing for an AmigaOS board driver ("host 2D"):
 *
 *   CA_REG_CAPS     R   CA_CAP_* bits
 *   CA_REG_REGION   W   guest virtual address of a struct CARegion {base, size,
 *                       status}: the board memory. It must be RAM to the guest
 *                       CPU (writable, mapped now) and one block of guest
 *                       physical memory. Up to 8 regions (one per program);
 *                       registering the same base again replaces it, size 0
 *                       removes it. Regions are also dropped when the device is
 *                       reset, when their memory leaves the address space, and
 *                       at a new boot.
 *   CA_REG_BLIT     W   guest virtual address of a 2D request (CA_B_* words):
 *                       done before the write returns, status CA_DONE, or
 *                       CA_REFUSED with nothing written (then the guest draws
 *                       it itself).
 *
 * A request works in the region that holds its destination: the destination
 * rectangle (and copy sources, composite sources and masks) must lie in it; templates and patterns may be anywhere in RAM. Pixels are
 * 1, 2, 3 or 4 bytes, colours already in the destination's format, stored the
 * way the big-endian guest CPU stores them. Every operation draws exactly what
 * the guest's own code would (the reference is the board driver's C code).
 *
 * Version 3 adds bulk encryption for the guest's TLS/SSH libraries ("host
 * crypto"), when CA_CAP_CRYPTO is set (QEMU built with libcrypto):
 *
 *   CA_REG_CRYPTO   W   guest virtual address of a crypto request (CA_X_*
 *                       words): done before the write returns, status
 *                       CA_DONE, or CA_REFUSED with nothing written (then the
 *                       guest does it itself).
 *
 * All addresses are guest virtual, translated by the guest CPU's MMU; input
 * and output may be the same buffer. The key is the raw AES key (16, 24 or
 * 32 bytes; OpenSSL's AES_KEY starts with it on a big-endian CPU).
 *   CA_XOP_AES_CTR32    CA_X_LEN bytes (whole blocks) in counter mode from the
 *                       counter block at CA_X_IV (last 4 bytes a big-endian
 *                       counter, wrapping within 32 bits); the block itself
 *                       is not changed (OpenSSL's ctr128_f).
 *   CA_XOP_AES_GCM_ENC  AES-GCM bulk: CA_X_LEN bytes (whole blocks), the next
 *   CA_XOP_AES_GCM_DEC  counter block at CA_X_IV and the GHASH accumulator at
 *                       CA_X_XI (16 bytes each, both updated).
 * At most CA_X_MAXLEN bytes per request.
 *
 * Version 4 adds memory fills (CA_CAP_FILL):
 *
 *   CA_REG_FILL     W   guest virtual address of a struct CAFill {dest, value,
 *                       len, status}: len bytes from dest set to the low byte
 *                       of value, like memset, done or refused (nothing
 *                       written) before the write returns.
 *
 * Version 5 adds what the host does that the guest cannot see (for status
 * programs):
 *
 *   CA_REG_INFO     W   guest virtual address of a struct CAInfo (CA_I_*
 *                       words), filled before the write returns; status
 *                       CA_DONE.
 *
 *   CA_I_HOSTFEAT  CA_HF_* bits: the host-side speed-ups switched on
 *   CA_I_FUNCS     bit (1 << n) per guest routine the host has recognised and
 *                  does itself so far (CA_FN_*; recognition happens when the
 *                  routine first runs)
 *   CA_I_TLBMIN    log2 of the soft TLB's smallest and largest table while
 *   CA_I_TLBMAX    class flushes are used
 *   CA_I_COPIES    requests done by the device since boot: copies, fills,
 *   CA_I_FILLS     2D operations, crypto requests (each wraps at 2^32)
 *   CA_I_BLITS
 *   CA_I_CRYPTOS
 *   CA_I_IMAGES    (version 6, after the name) pictures decoded since boot
 *   CA_I_ZLIB      (version 7) zlib streams inflated since boot
 *   CA_I_NAME      32 bytes: the host build, NUL-terminated ("Celeritas
 *                  11.0.1, Dec  2 2026": QEMU version, build date)
 *
 * Version 6 adds picture decoding for the guest's datatypes ("host
 * datatypes"), when CA_CAP_IMAGE is set (QEMU built with libjpeg and
 * libpng):
 *
 *   CA_REG_IMAGE    W   guest virtual address of a struct CAImage (CA_IM_*
 *                       words), done before the write returns: status
 *                       CA_DONE, or CA_REFUSED (then the guest's own
 *                       datatype decodes the picture).
 *
 * CA_IMOP_PROBE reads the picture's header from CA_IM_SRC (CA_IM_SRCLEN
 * bytes, the whole file) and fills CA_IM_FORMAT .. CA_IM_TRANS and, with
 * CA_IM_PAL set, 768 bytes of palette (RGB triples) there. CA_IMOP_DECODE
 * also writes all pixels to CA_IM_DST (CA_IM_DSTLEN bytes at least
 * w * h * bytes per pixel of CA_IM_KIND, rows without padding). Only
 * pictures decoded exactly as AmigaOS 4's jpeg.datatype 53.7 and
 * png.datatype 53.10 decode them are done; anything else is refused.
 * CELERITAS_IMAGE=0 on the host turns the feature off.
 *
 * Version 7 adds zlib decompression (CA_CAP_ZLIB), for z.library's
 * one-shot Uncompress()/Uncompress2():
 *
 *   CA_REG_ZLIB     W   guest virtual address of a struct CAZlib (CA_Z_*
 *                       words): CA_Z_SRCLEN bytes at CA_Z_SRC (a zlib
 *                       stream) inflated to CA_Z_DST (room for CA_Z_DSTLEN
 *                       bytes); done (CA_DONE, CA_Z_DSTLEN = bytes written,
 *                       CA_Z_SRCLEN = bytes used) only when the whole
 *                       stream fits and is valid (zlib's Z_OK), else
 *                       CA_REFUSED with nothing written: the guest's own
 *                       z.library then does it (and gives its own result).
 *
 * Version 8 adds archive decoding (CA_CAP_XAD), for xadmaster.library's
 * clients (celxad.library):
 *
 *   CA_REG_XAD      W   guest virtual address of a struct CAXad (CA_XD_*
 *                       words), done before the write returns.
 *
 * A session holds one packed stream and what it decodes to, on the host:
 *   CA_XDOP_OPEN    method (CA_XD_METHOD, CA_XD_PARAM) and the exact
 *                   decoded size (CA_XD_SIZE); CA_XD_OWNER is the guest's
 *                   archive (its xadArchiveInfo). Gives CA_XD_SESSION.
 *   CA_XDOP_FEED    CA_XD_LEN packed bytes at CA_XD_BUF, appended.
 *   CA_XDOP_DECODE  decodes for at most a few milliseconds: CA_XD_MORE
 *                   (call again), CA_DONE (exactly CA_XD_SIZE bytes, the
 *                   packed data used up as the method requires), or
 *                   CA_REFUSED (damaged data, anything unexpected: the
 *                   session is dead and the guest's own code decodes).
 *   CA_XDOP_CHECK   CRC (CA_XD_PARAM: 16 = CRC-16/ARC, 32 = CRC-32) of
 *                   CA_XD_LEN decoded bytes from CA_XD_POS, into CA_XD_CRC.
 *   CA_XDOP_READ    CA_XD_LEN decoded bytes from CA_XD_POS to CA_XD_BUF.
 *   CA_XDOP_NEXT    into CA_XD_LEN: the decoded bytes from CA_XD_POS to the
 *                   end of the decoder run that holds it (LZX: where the
 *                   guest's client writes; other methods: the rest).
 *   CA_XDOP_CLOSE   the session is freed.
 *   CA_XDOP_DROP    every session of CA_XD_OWNER is freed.
 * Sessions also end at a device reset. CELERITAS_XAD=0 on the host turns
 * the feature off; CELERITAS_XAD_MAXMB limits a session's decoded size
 * (default 1024).
 *
 * Version 9 adds a shared clipboard with the host (CA_CAP_CLIP), for the
 * guest's celclip program; text only, UTF-8 without a NUL, at most
 * CA_CL_MAX bytes. Both registers are served under QEMU's big lock:
 *
 *   CA_REG_CLIPSEQ  R   the host clipboard's change counter: it moves when a
 *                       host-side peer (a VNC client, the SDL window's
 *                       desktop) puts new text there or empties it, never
 *                       for text the guest set itself. The guest polls it.
 *   CA_REG_CLIP     W   guest virtual address of a struct CAClip (CA_CL_*
 *                       words), done before the write returns:
 *   CA_CLOP_GET     the host text to CA_CL_BUF (room for CA_CL_LEN bytes):
 *                   CA_DONE with CA_CL_LEN = its bytes (0: no text), or
 *                   CA_REFUSED with CA_CL_LEN = the bytes needed (room too
 *                   small, or more than CA_CL_MAX: then it is never given).
 *                   CA_CL_SEQ = the counter the text belongs to.
 *   CA_CLOP_SET     CA_CL_LEN bytes at CA_CL_BUF become the host clipboard
 *                   (refused above CA_CL_MAX or when not valid UTF-8);
 *                   CA_CL_SEQ = the counter now (unchanged by this).
 * CELERITAS_CLIPBOARD=0 on the host turns the feature off.
 *
 * A guest checks CA_REG_VERSION >= the version it needs (newer devices keep
 * every older register).
 */
#ifndef CELERITAS_ACCEL_H
#define CELERITAS_ACCEL_H

#define CA_VENDOR_ID     0x1b36
#define CA_DEVICE_ID     0x00cf

#define CA_MAGIC         0x43454c41 /* "CELA" */
#define CA_VERSION       9

#define CA_REG_MAGIC     0x00
#define CA_REG_VERSION   0x04
#define CA_REG_COPY      0x08
#define CA_REG_CAPS      0x0c
#define CA_REG_REGION    0x10
#define CA_REG_BLIT      0x14
#define CA_REG_CRYPTO    0x18
#define CA_REG_FILL      0x1c
#define CA_REG_INFO      0x20
#define CA_REG_IMAGE     0x24
#define CA_REG_ZLIB      0x28
#define CA_REG_XAD       0x2c
#define CA_REG_CLIP      0x30
#define CA_REG_CLIPSEQ   0x34

#define CA_CAP_COPY      (1u << 0)
#define CA_CAP_2D        (1u << 1)
#define CA_CAP_CRYPTO    (1u << 2)
#define CA_CAP_FILL      (1u << 3)
#define CA_CAP_IMAGE     (1u << 4)
#define CA_CAP_ZLIB      (1u << 5)
#define CA_CAP_XAD       (1u << 6)
#define CA_CAP_CLIP      (1u << 7)

/* struct CARegion */
#define CA_RG_BASE       0
#define CA_RG_SIZE       1
#define CA_RG_STATUS     2
#define CA_RG_WORDS      3

/* 2D request words */
#define CA_B_OP          0  /* CA_OP_* | bytes per pixel << 8 | CA_F_* << 16 */
#define CA_B_STATUS      1
#define CA_B_DST         2  /* address of the first pixel (LINE: of the surface) */
#define CA_B_DBPR        3
#define CA_B_W           4
#define CA_B_H           5
#define CA_B_SRC         6  /* COPY/TEMPLATE/PATTERN/COMPOSITE source; FILL colour */
#define CA_B_SBPR        7  /* COPY/COMPOSITE source and TEMPLATE bytes per row */
#define CA_B_A           8  /* COPY: 4-bit operation; TEMPLATE/PATTERN/LINE: FgPen;
                               COMPOSITE: mask address */
#define CA_B_B           9  /* TEMPLATE/PATTERN/LINE: BgPen; COMPOSITE: mask bytes per row */
#define CA_B_C           10 /* TEMPLATE: XOffset; PATTERN: XOffset | YOffset << 16;
                               COMPOSITE: mode | alpha << 8 */
#define CA_B_D           11 /* TEMPLATE/PATTERN/LINE: draw mode; PATTERN: rows << 8 */
#define CA_B_LX          12 /* LINE: X, Y, Length, dX, dY, sDelta, lDelta,
                               twoSDminusLD, LinePtrn, PatternShift, Horizontal */
#define CA_B_LY          13
#define CA_B_LLEN        14
#define CA_B_LDX         15
#define CA_B_LDY         16
#define CA_B_LSD         17
#define CA_B_LLD         18
#define CA_B_LERR        19
#define CA_B_LPTRN       20
#define CA_B_LSHIFT      21
#define CA_B_LHORIZ      22
#define CA_B_BOX         23 /* LINE, out: min x, min y, max x, max y (4 words) */
#define CA_B_WORDS       27

#define CA_OP_NOP        0  /* nothing (for timing the request) */
#define CA_OP_FILL       1
#define CA_OP_INVERT     2  /* every byte inverted */
#define CA_OP_COPY       3  /* with a 4-bit operation over (S, D): bit 3 S&D, 2 S&~D, 1 ~S&D, 0 ~S&~D */
#define CA_OP_TEMPLATE   4  /* 1-bit template, MSB first */
#define CA_OP_PATTERN    5  /* 16-pixel pattern rows (big-endian words) */
#define CA_OP_LINE       6
#define CA_OP_COMPOSITE  7  /* 32-bit Src_Over_Dest, the destination keeps its alpha */

#define CA_F_SAME        0x01 /* COPY: source and destination are one surface */
#define CA_F_UP          0x02 /* COPY: rows from the last up */
#define CA_F_BACK        0x04 /* COPY: bytes of a row from the last back (operations other than 0xC) */

/* draw mode bits (TEMPLATE, PATTERN, LINE), as AmigaOS's */
#define CA_DM_JAM2       1
#define CA_DM_COMPLEMENT 2
#define CA_DM_INVERSVID  4

/* COMPOSITE mode bits: 1 constant alpha, 2 an 8-bit mask, 4 IgnoreDestAlpha (required) */

/* crypto request words */
#define CA_X_OP          0  /* CA_XOP_* */
#define CA_X_STATUS      1
#define CA_X_KEY         2  /* address of the raw key */
#define CA_X_KEYBITS     3  /* 128, 192 or 256 */
#define CA_X_IV          4  /* address of the 16-byte counter block */
#define CA_X_XI          5  /* GCM: address of the 16-byte GHASH accumulator */
#define CA_X_IN          6
#define CA_X_OUT         7
#define CA_X_LEN         8  /* bytes, a multiple of 16 */
#define CA_X_WORDS       12

#define CA_XOP_AES_CTR32   1
#define CA_XOP_AES_GCM_ENC 2
#define CA_XOP_AES_GCM_DEC 3

#define CA_X_MAXLEN      (1u << 20)

/* struct CAFill */
#define CA_FL_DEST       0
#define CA_FL_VALUE      1
#define CA_FL_LEN        2
#define CA_FL_STATUS     3
#define CA_FL_WORDS      4

#define CA_CP_DEST       0
#define CA_CP_SRC        1
#define CA_CP_LEN        2
#define CA_CP_STATUS     3
#define CA_CP_WORDS      4

/* struct CAImage */
#define CA_IM_OP         0  /* CA_IMOP_* */
#define CA_IM_STATUS     1
#define CA_IM_SRC        2
#define CA_IM_SRCLEN     3
#define CA_IM_DST        4
#define CA_IM_DSTLEN     5
#define CA_IM_PAL        6  /* 768 bytes for the palette, or 0 */
#define CA_IM_FORMAT     7  /* out: CA_IF_* */
#define CA_IM_W          8  /* out */
#define CA_IM_H          9  /* out */
#define CA_IM_KIND       10 /* out: CA_IK_*, the pixel format to write */
#define CA_IM_DEPTH      11 /* out: BitMapHeader depth */
#define CA_IM_NCOLORS    12 /* out: palette entries */
#define CA_IM_MASKING    13 /* out: BitMapHeader masking */
#define CA_IM_TRANS      14 /* out: BitMapHeader transparent colour */
#define CA_IM_WORDS      16

#define CA_IMOP_PROBE    1
#define CA_IMOP_DECODE   2

#define CA_IF_JPEG       1
#define CA_IF_PNG        2

#define CA_IK_RGB        0  /* 3 bytes per pixel: PBPAFMT_RGB */
#define CA_IK_ARGB       2  /* 4: PBPAFMT_ARGB */
#define CA_IK_LUT8       3  /* 1: PBPAFMT_LUT8, with the palette */
#define CA_IK_GREY8      4  /* 1: PBPAFMT_GREY8 */

#define CA_IM_MAXSRC     (64u << 20)
#define CA_IM_MAXPIXELS  (64u << 20)

/* struct CAZlib */
#define CA_Z_STATUS      0
#define CA_Z_DST         1
#define CA_Z_DSTLEN      2  /* in: room; out: bytes written */
#define CA_Z_SRC         3
#define CA_Z_SRCLEN      4  /* in: bytes there; out: bytes used */
#define CA_Z_WORDS       5
#define CA_Z_MAXLEN      (64u << 20)

/* struct CAXad */
#define CA_XD_OP         0  /* CA_XDOP_* */
#define CA_XD_STATUS     1  /* CA_DONE, CA_REFUSED, CA_XD_MORE */
#define CA_XD_SESSION    2
#define CA_XD_OWNER      3
#define CA_XD_METHOD     4  /* CA_XM_* */
#define CA_XD_PARAM      5
#define CA_XD_BUF        6
#define CA_XD_LEN        7
#define CA_XD_SIZEHI     8  /* decoded size, 64 bits */
#define CA_XD_SIZELO     9
#define CA_XD_POSHI      10 /* position in the decoded data, 64 bits */
#define CA_XD_POSLO      11
#define CA_XD_CRC        12
#define CA_XD_WORDS      16

#define CA_XDOP_OPEN     1
#define CA_XDOP_FEED     2
#define CA_XDOP_DECODE   3
#define CA_XDOP_CHECK    4
#define CA_XDOP_READ     5
#define CA_XDOP_CLOSE    6
#define CA_XDOP_DROP     7
#define CA_XDOP_NEXT     8

#define CA_XD_MORE       2

#define CA_XM_DEFLATE    1  /* raw deflate (RFC 1951) to its end block; packed bytes after it refused */
#define CA_XM_LHA        2  /* LhA -lh4- .. -lh7-: CA_XD_PARAM = dictionary bits 12, 13, 15 or 16 */
#define CA_XM_LZX        3  /* Amiga LZX, one merged group (mode 2) */

#define CA_XD_MAXFEED    (16u << 20)

/* struct CAClip */
#define CA_CL_OP         0  /* CA_CLOP_* */
#define CA_CL_STATUS     1
#define CA_CL_BUF        2
#define CA_CL_LEN        3
#define CA_CL_SEQ        4
#define CA_CL_WORDS      5

#define CA_CLOP_GET      1
#define CA_CLOP_SET      2

#define CA_CL_MAX        (1u << 20)

/* struct CAInfo */
#define CA_I_STATUS      0
#define CA_I_HOSTFEAT    1
#define CA_I_FUNCS       2
#define CA_I_TLBMIN      3
#define CA_I_TLBMAX      4
#define CA_I_COPIES      5
#define CA_I_FILLS       6
#define CA_I_BLITS       7
#define CA_I_CRYPTOS     8
#define CA_I_NAME        9
#define CA_I_NAMELEN     32
#define CA_I_IMAGES      (CA_I_NAME + CA_I_NAMELEN / 4) /* version 6: pictures decoded */
#define CA_I_ZLIB        (CA_I_IMAGES + 1)              /* version 7: zlib streams inflated */
#define CA_I_XAD         (CA_I_ZLIB + 1)                /* version 8: archive streams decoded */
#define CA_I_WORDS       (CA_I_XAD + 1)
/* in CA_I_HOSTFEAT before the call: CA_I_LEN(n), the words the guest's
   buffer has; the device writes no more. Without it (a guest from before
   this field) it writes CA_I_WORDS_V8, the size up to device version 8 */
#define CA_I_LEN(n)      (0x4c450000u | ((n) & 0xffff))
#define CA_I_LEN_OK(w)   (((w) & 0xffff0000u) == 0x4c450000u)
#define CA_I_WORDS_V8    (CA_I_XAD + 1)

#define CA_HF_IDLE        (1u << 0) /* idle loops wait on the host (CELERITAS_IDLE) */
#define CA_HF_FAST_SC     (1u << 1) /* fast system calls (CELERITAS_FAST_SC) */
#define CA_HF_MSRSC       (1u << 2) /* fast Disable/Enable/Supervisor (CELERITAS_MSRSC) */
#define CA_HF_TLB_CLASSES (1u << 3) /* tlbie flushes one congruence class (CELERITAS_TLB_CLASSES) */
#define CA_HF_FUNCS       (1u << 4) /* recognised routines run on the host (CELERITAS_FUNCS) */
#define CA_HF_FASTNOTIFY  (1u << 5) /* virtio notifies without the big lock (CELERITAS_VIRTIO_FASTNOTIFY) */
#define CA_HF_FS_ASYNC    (1u << 6) /* celfs commits in the background (not CELERITAS_FS_SYNC) */

/* CA_I_FUNCS bits */
#define CA_FN_AES_ENCRYPT 0 /* OpenSSL AES_encrypt */
#define CA_FN_GCM_GMULT   1 /* gcm_gmult_4bit */
#define CA_FN_GCM_GHASH   2 /* gcm_ghash_4bit */
#define CA_FN_GCM_ENC     3 /* CRYPTO_gcm128_encrypt */
#define CA_FN_GCM_DEC     4 /* CRYPTO_gcm128_decrypt */

#define CA_DONE          0
#define CA_REFUSED       1

#endif
