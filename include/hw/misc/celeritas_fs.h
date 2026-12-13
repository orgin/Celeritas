/*
 * Celeritas file system device: AmigaDOS file systems done by the host.
 * Shared by QEMU (hw/misc/celeritas_fs.c) and the guest's handler
 * (amigaos/guest/celfs.c); plain C, no QEMU types.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: MIT
 *
 * A PCI function (1b36:00d0) with one 4 KB memory BAR; 32-bit big-endian
 * registers:
 *
 *   CF_REG_MAGIC    R   CF_MAGIC
 *   CF_REG_VERSION  R   CF_VERSION
 *   CF_REG_CAPS     R   CF_CAP_* bits: what this host does beyond version
 *                       1 (an older host reads 0 here)
 *   CF_REG_CALL     W   guest virtual address of a struct CFReq; the call
 *                       is done before the write returns
 *
 * The host works on block numbers ("keys") of the partition; locks, open
 * files and access modes are kept by the guest handler. All words of
 * CFReq and CFInfo are big-endian; names are NUL-terminated (Amiga
 * Latin-1) at guest virtual addresses.
 */
#ifndef CELERITAS_FS_H
#define CELERITAS_FS_H

#define CF_VENDOR_ID 0x1b36
#define CF_DEVICE_ID 0x00d0

#define CF_MAGIC     0x43454c46 /* "CELF" */
#define CF_VERSION   1

#define CF_REG_MAGIC   0x00
#define CF_REG_VERSION 0x04
#define CF_REG_CALL    0x08
#define CF_REG_CAPS    0x0c

/* CF_REG_CAPS */
#define CF_CAP_LOCATE_NOFOLLOW 0x01 /* CF_OP_LOCATE a1 bit 0 */
#define CF_CAP_UNMOUNT         0x02 /* CF_OP_UNMOUNT frees the volume slot */
#define CF_CAP_FLUSH_DETACH    0x04 /* CF_OP_FLUSH a0 bit 0 */
#define CF_CAPS (CF_CAP_LOCATE_NOFOLLOW | CF_CAP_UNMOUNT | CF_CAP_FLUSH_DETACH)

/* operations (CFReq.op) */
#define CF_OP_MOUNT    1  /* a0/a1 partition byte offset hi/lo, a2 blocks,
                             a3 block size, a4 reserved blocks, a5 flags
                             (CF_MOUNT_*) | unit << 8, name = exec device
                             name -> r0 volume, r1 dostype, r2 root;
                             ERROR_NO_DISK (226) for a partition that is not
                             on the device's drive (properties devname, unit);
                             ERROR_NOT_A_DOS_DISK (225) with r0 set: the
                             volume slot is kept (no file system yet: only
                             FORMAT, REMOUNT, FLUSH and UNMOUNT work) */
#define CF_OP_UNMOUNT  2
#define CF_OP_VOLINFO  3  /* buf: struct CFInfo (name, date = creation,
                             size = blocks total, blocks = used); r0 block
                             size, r1 = 1 if writable */
#define CF_OP_LOCATE   4  /* a0 dir key (0 = root), name -> r0 key; a1 bit 0: a hard
                             link at the end is not followed (the entry's own key) */
#define CF_OP_EXAMINE  5  /* a0 key, buf: CFInfo */
#define CF_OP_DIRNEXT  6  /* a0 dir, a1/a2 cursor in -> r0/r1 cursor out,
                             buf: CFInfo */
#define CF_OP_PARENT   7  /* a0 key -> r0 parent key */
#define CF_OP_READ     8  /* a0 key, a1/a2 position hi/lo, buf, len -> r0 */
#define CF_OP_READLINK 9  /* a0 key, buf, len */

/* writing: names may contain a path; dates in a3..a5 (days, minutes,
   ticks) are the guest's current time */
#define CF_OP_CREATE     10 /* a0 dir, name, a1 type (-3 file, 2 dir) -> r0 key */
#define CF_OP_WRITE      11 /* a0 key, a1/a2 position, buf, len -> r0 written */
#define CF_OP_SETSIZE    12 /* a0 key, a1/a2 size */
#define CF_OP_DELETE     13 /* a0 dir, name */
#define CF_OP_RENAME     14 /* a0 dir, name, a1 dir2, name2 */
#define CF_OP_SETPROT    15 /* a0 key, a1 protection */
#define CF_OP_SETCOMMENT 16 /* a0 key, name = comment */
#define CF_OP_SETDATE    17 /* a0 key, a3..a5 date */
#define CF_OP_MAKELINK   18 /* a0 dir, name, a1 target key (hard link) or
                               a2 = 1 and name2 = soft link text -> r0 key */
#define CF_OP_RELABEL    19 /* name */
#define CF_OP_FLUSH      20 /* the volume's queued writes to the disk now; a0
                               bit 0 (CF_FLUSH_DETACH, for Inhibit): then the
                               host drops the volume and writes nothing more
                               to it until CF_OP_REMOUNT or CF_OP_FORMAT */
#define CF_FLUSH_DETACH  0x01
#define CF_OP_FORMAT     21 /* name = volume name, a1 dostype, a3..a5 date: a new,
                               empty file system; then mounted -> r1 dostype,
                               r2 root */
#define CF_OP_REMOUNT    22 /* reads the partition again (after an inhibit)
                               -> r1 dostype, r2 root */
#define CF_OP_DIRBATCH   23 /* as DIRNEXT for up to len entries: a0 dir, a1/a2
                               cursor in -> r0/r1 cursor out, r2 count; buf:
                               count CFInfo, CF_IN_BYTES apart. An error only
                               when no entry comes (ERROR_NO_MORE_ENTRIES at
                               the end) */

#define CF_MOUNT_READONLY 1

#define CF_MAX_VOLUMES 8

/* CFReq: 22 words */
#define CF_RQ_OP     0
#define CF_RQ_VOL    1
#define CF_RQ_ERROR  2   /* 0 or an AmigaDOS error code */
#define CF_RQ_A0     3   /* a0..a5: words 3..8 */
#define CF_RQ_R0     9   /* r0..r5: words 9..14 */
#define CF_RQ_NAME   15
#define CF_RQ_NAME2  16
#define CF_RQ_BUF    17
#define CF_RQ_LEN    18
#define CF_RQ_WORDS  19

/* CFInfo: 11 words, then name[112] and comment[256] */
#define CF_IN_KEY      0
#define CF_IN_TYPE     1
#define CF_IN_REALKEY  2
#define CF_IN_PROTECT  3
#define CF_IN_SIZEHI   4
#define CF_IN_SIZELO   5
#define CF_IN_BLOCKS   6
#define CF_IN_DAYS     7
#define CF_IN_MINS     8
#define CF_IN_TICKS    9
#define CF_IN_PARENT   10
#define CF_IN_NAME_OFF    44
#define CF_IN_COMMENT_OFF 156
#define CF_IN_BYTES       412

#endif
