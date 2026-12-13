/*
 * celclip: the AmigaOS clipboard (clipboard.device unit 0) shared with the
 * host's (celeritas-accel version 9, CA_REG_CLIP): text copied on the host
 * (desktop through the SDL window, or a VNC client) can be pasted in the
 * guest, and text copied in the guest can be pasted on the host.
 *
 * Guest to host: a change hook on unit 0 wakes the program; the new clip
 * is read (IFF FTXT, its CHRS chunks; a UTF8 chunk is taken as it is),
 * converted from the system charset (diskfont.library's map table of the
 * default charset; ISO-8859-1 when there is none) to UTF-8, and handed to
 * the host.
 * Host to guest: the host's change counter is read four times a second;
 * when it moved, the host text is fetched, CR LF made LF, converted to the
 * system charset (characters it lacks: a few look-alikes, else '?'), and
 * written to unit 0 as FTXT CHRS.
 * Loop guard: a clip celclip wrote itself (its clip ID) is never sent back,
 * and the host never reports text the guest set.
 *
 * Without the device (plain QEMU, an older Celeritas, CELERITAS_CLIPBOARD=0)
 * it quits at once without a word. A second start does nothing; QUIT (or
 * Ctrl-C / Break) stops a running one.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <exec/exec.h>
#include <dos/dos.h>
#include <devices/clipboard.h>
#include <devices/timer.h>
#include <expansion/pci.h>
#include <diskfont/diskfonttag.h>
#include <utility/hooks.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <interfaces/expansion.h>
#include <interfaces/diskfont.h>
#include <string.h>
#include "celeritas_accel.h"

#ifndef CELCLIP_NO_VERSTAG /* cliptest includes this file and has its own */
static const char __attribute__((used)) verstag[] = "\0$VER: celclip 1.1 (13.12.2026) Celeritas"; /* a string of its own for strings(1) */
#endif

#define PORTNAME  "celclip"
#define POLL_US   250000
#define ID_FORM   0x464f524d
#define ID_FTXT   0x46545854
#define ID_CHRS   0x43485253
#define ID_UTF8   0x55544638

static volatile uint32 *regs;
static uint32 unimap[256];   /* system charset -> Unicode */
static struct Task *me;
static uint32 hooksig;

/* ---------------------------------------------------------------- device */

static BOOL find_device(void)
{
    struct Library *ExpansionBase = IExec->OpenLibrary("expansion.library", 50);
    struct PCIIFace *IPCI =
        ExpansionBase ? (struct PCIIFace *)IExec->GetInterface(ExpansionBase, "pci", 1, NULL) : NULL;
    BOOL ok = FALSE;
    if (!IPCI) {
        IExec->CloseLibrary(ExpansionBase);
        return FALSE;
    }
    struct PCIDevice *dev = IPCI->FindDeviceTags(FDT_VendorID, CA_VENDOR_ID, FDT_DeviceID, CA_DEVICE_ID, TAG_DONE);
    if (dev && dev->Lock(PCI_LOCK_SHARED)) {
        dev->WriteConfigWord(PCI_COMMAND, dev->ReadConfigWord(PCI_COMMAND) | PCI_COMMAND_MEMORY);
        uint32 phys = dev->ReadConfigLong(PCI_BASE_ADDRESS_0) & PCI_BASE_ADDRESS_MEM_MASK;
        struct PCIResourceRange *rr = dev->GetResourceRange(0);
        if (rr) {
            if (rr->Physical == phys) {
                regs = (volatile uint32 *)rr->BaseAddress;
            }
            dev->FreeResourceRange(rr);
        }
        ok = regs && regs[CA_REG_MAGIC / 4] == CA_MAGIC && regs[CA_REG_VERSION / 4] >= 9 &&
             (regs[CA_REG_CAPS / 4] & CA_CAP_CLIP);
        /* the device stays locked (shared) while celclip runs, as the libraries keep it */
    } else if (dev) {
        IPCI->FreeDevice(dev);
    }
    IExec->DropInterface((struct Interface *)IPCI);
    IExec->CloseLibrary(ExpansionBase);
    return ok;
}

/* one request; m is CA_CL_WORDS words on our stack or in our memory. The
   barriers make the compiler write m (and the buffer) before and read
   the device's answer after. */
static void clip_req(uint32 *m)
{
    __asm__ volatile("sync" ::: "memory");
    regs[CA_REG_CLIP / 4] = (uint32)m;
    __asm__ volatile("sync" ::: "memory");
}

/* ------------------------------------------------------------- charset */

static void load_charset(void)
{
    for (int i = 0; i < 256; i++) {
        unimap[i] = i; /* ISO-8859-1 */
    }
    struct Library *DiskfontBase = IExec->OpenLibrary("diskfont.library", 50);
    struct DiskfontIFace *IDiskfont =
        DiskfontBase ? (struct DiskfontIFace *)IExec->GetInterface(DiskfontBase, "main", 1, NULL) : NULL;
    if (IDiskfont) {
        uint32 cs = IDiskfont->GetDiskFontCtrl(DFCTRL_CHARSET);
        uint32 *t = cs ? (uint32 *)IDiskfont->ObtainCharsetInfo(DFCS_NUMBER, cs, DFCS_MAPTABLE) : NULL;
        if (t) {
            for (int i = 0; i < 256; i++) {
                unimap[i] = t[i];
            }
        }
        IExec->DropInterface((struct Interface *)IDiskfont);
    }
    if (DiskfontBase) {
        IExec->CloseLibrary(DiskfontBase);
    }
}

static int put_utf8(uint8 *o, uint32 c)
{
    if (c < 0x80) {
        o[0] = c;
        return 1;
    }
    if (c < 0x800) {
        o[0] = 0xc0 | c >> 6;
        o[1] = 0x80 | (c & 0x3f);
        return 2;
    }
    if (c < 0x10000) {
        o[0] = 0xe0 | c >> 12;
        o[1] = 0x80 | (c >> 6 & 0x3f);
        o[2] = 0x80 | (c & 0x3f);
        return 3;
    }
    o[0] = 0xf0 | c >> 18;
    o[1] = 0x80 | (c >> 12 & 0x3f);
    o[2] = 0x80 | (c >> 6 & 0x3f);
    o[3] = 0x80 | (c & 0x3f);
    return 4;
}

/* the next code point of UTF-8 at *p (before end); bad bytes give U+FFFD */
static uint32 get_utf8(const uint8 **pp, const uint8 *end)
{
    const uint8 *p = *pp;
    uint32 c = *p++;
    int n = c >= 0xf8 ? 0 : c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc2 ? 1 : 0; /* 0xc0/c1: overlong */
    if (c >= 0x80 && n == 0) {
        *pp = p;
        return 0xfffd;
    }
    if (n) {
        c &= 0x3f >> n;
        for (int i = 0; i < n; i++) {
            if (p >= end || (*p & 0xc0) != 0x80) {
                *pp = p;
                return 0xfffd;
            }
            c = c << 6 | (*p++ & 0x3f);
        }
        /* overlong forms, UTF-16 surrogates, beyond U+10FFFF */
        if ((n == 2 && c < 0x800) || (n == 3 && c < 0x10000) || (c >= 0xd800 && c < 0xe000) || c > 0x10ffff) {
            c = 0xfffd;
        }
    }
    *pp = p;
    return c;
}

/* charset bytes -> UTF-8 (out: up to 4 * n bytes); its length */
static uint32 to_utf8(const uint8 *s, uint32 n, uint8 *o)
{
    uint32 k = 0;
    for (uint32 i = 0; i < n; i++) {
        uint32 c = unimap[s[i]];
        if (c == 0 && s[i]) {
            c = '?';
        }
        k += put_utf8(o + k, c);
    }
    return k;
}

/* look-alikes for characters a charset lacks (the euro sign "EUR") */
static const char *lookalike(uint32 c)
{
    switch (c) {
    case 0x20ac: return "EUR";
    case 0x2018: case 0x2019: case 0x201a: case 0x2032: return "'";
    case 0x201c: case 0x201d: case 0x201e: case 0x2033: return "\"";
    case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2212: return "-";
    case 0x2026: return "...";
    case 0x2022: return "*";
    case 0x2009: case 0x200a: case 0x202f: case 0x2007: return " ";
    case 0x200b: case 0x200c: case 0x200d: case 0xfeff: return "";
    case 0x2122: return "TM";
    }
    return "?";
}

/* UTF-8 -> charset (out: up to 3 * n bytes, a look-alike is at most 4 for
   a code point of as many bytes); CR LF becomes LF; its length */
static uint32 from_utf8(const uint8 *s, uint32 n, uint8 *o)
{
    const uint8 *p = s, *end = s + n;
    uint32 k = 0;
    while (p < end) {
        uint32 c = get_utf8(&p, end);
        if (c == '\r' && p < end && *p == '\n') {
            continue;
        }
        int b = -1;
        if (c < 256 && unimap[c] == c) {
            b = c;
        } else {
            for (int i = 0; i < 256; i++) {
                if (unimap[i] == c) {
                    b = i;
                    break;
                }
            }
        }
        if (b >= 0) {
            o[k++] = b;
        } else {
            const char *l = lookalike(c);
            while (*l) {
                o[k++] = *l++;
            }
        }
    }
    return k;
}

/* ----------------------------------------------------------- clipboard */

static uint32 get32(const uint8 *p)
{
    return (uint32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static void put32(uint8 *p, uint32 v)
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

/* the clip of unit 0 as UTF-8 (allocated, *len bytes), or NULL when it is
   not text; the read is always finished (clipboard.device wants that) */
static uint8 *read_clip(struct IOClipReq *io, uint32 *len, int32 *clipid)
{
    uint8 hdr[12], *raw = NULL, *out = NULL;
    uint32 total = 0, size;
    BOOL utf8 = FALSE, ended;
    io->io_ClipID = 0;
    io->io_Offset = 0;
    io->io_Command = CMD_READ;
    io->io_Data = (STRPTR)hdr;
    io->io_Length = 12;
    ended = IExec->DoIO((struct IORequest *)io) != 0 || io->io_Actual == 0;
    if (!ended && io->io_Actual == 12 && get32(hdr) == ID_FORM &&
        get32(hdr + 8) == ID_FTXT) {
        size = get32(hdr + 4);
        uint32 left = size >= 4 ? size - 4 : 0;
        uint32 room = left; /* raw's bytes, past its NUL */
        if (left <= 4 * CA_CL_MAX) {
            raw = IExec->AllocVecTags(left + 1, AVT_Type, MEMF_PRIVATE, TAG_DONE);
        }
        while (raw && left >= 8) {
            uint8 ch[8];
            io->io_Command = CMD_READ;
            io->io_Data = (STRPTR)ch;
            io->io_Length = 8;
            if (IExec->DoIO((struct IORequest *)io) || io->io_Actual != 8) {
                break;
            }
            uint32 id = get32(ch), cl = get32(ch + 4), pad = cl & 1;
            left -= 8;
            /* a chunk longer than what is left of the FORM (any writer can
               put 0xFFFFFFFF there: cl + pad must not wrap) ends it */
            if (cl > left || pad > left - cl) {
                cl = left;
                pad = 0;
            }
            BOOL take = id == ID_UTF8 || (id == ID_CHRS && !utf8);
            if (id == ID_UTF8 && !utf8) {
                utf8 = TRUE;
                total = 0; /* the UTF8 chunk replaces CHRS read so far */
            }
            if (take && cl) {
                io->io_Command = CMD_READ;
                io->io_Data = (STRPTR)raw + total;
                io->io_Length = cl <= room - total ? cl : room - total;
                IExec->DoIO((struct IORequest *)io);
                uint32 got = io->io_Actual <= io->io_Length ? io->io_Actual : io->io_Length;
                total += got;
                io->io_Offset += cl - got;
            } else {
                io->io_Offset += cl;
            }
            io->io_Offset += pad;
            left -= cl + pad;
        }
    }
    *clipid = io->io_ClipID;
    /* read past the end: the read is over */
    uint8 dummy[64];
    while (!ended) {
        io->io_Command = CMD_READ;
        io->io_Data = (STRPTR)dummy;
        io->io_Length = sizeof dummy;
        io->io_Offset = 0x7ffffff0;
        ended = IExec->DoIO((struct IORequest *)io) != 0 || io->io_Actual == 0;
    }
    if (raw && total) {
        if (utf8) {
            out = raw;
            raw = NULL;
            *len = total;
        } else {
            out = IExec->AllocVecTags(4 * total + 1, AVT_Type, MEMF_PRIVATE, TAG_DONE);
            if (out) {
                *len = to_utf8(raw, total, out);
            }
        }
    }
    IExec->FreeVec(raw);
    return out;
}

static BOOL write_part(struct IOClipReq *io, const void *p, uint32 n)
{
    io->io_Command = CMD_WRITE;
    io->io_Data = (STRPTR)p;
    io->io_Length = n;
    return IExec->DoIO((struct IORequest *)io) == 0 && io->io_Actual == n;
}

/* text (charset bytes) as FTXT CHRS to unit 0; the clip's ID, or 0 */
static int32 write_clip(struct IOClipReq *io, const uint8 *s, uint32 n)
{
    uint8 hdr[20], pad = 0;
    put32(hdr, ID_FORM);
    put32(hdr + 4, 12 + n + (n & 1));
    put32(hdr + 8, ID_FTXT);
    put32(hdr + 12, ID_CHRS);
    put32(hdr + 16, n);
    io->io_ClipID = 0;
    io->io_Offset = 0;
    BOOL ok = write_part(io, hdr, 20) && write_part(io, s, n) && (!(n & 1) || write_part(io, &pad, 1));
    io->io_Command = CMD_UPDATE;
    io->io_Length = 0;
    IExec->DoIO((struct IORequest *)io);
    return ok ? io->io_ClipID : 0;
}

static int32 current_id(struct IOClipReq *io)
{
    io->io_Command = CBD_CURRENTREADID;
    io->io_ClipID = 0;
    IExec->DoIO((struct IORequest *)io);
    return io->io_ClipID;
}

/* clipboard.device's change hook: runs in the writer's context */
static uint32 change_hook(struct Hook *h, APTR obj, struct ClipHookMsg *msg)
{
    IExec->Signal(me, hooksig);
    return 0;
}

/* ---------------------------------------------------------------- main */

int main(void)
{
    int32 args[1] = { 0 };
    struct RDArgs *rda = IDOS->ReadArgs("QUIT/S", args, NULL);
    if (!rda) {
        IDOS->PrintFault(IDOS->IoErr(), "celclip");
        return RETURN_FAIL;
    }
    IDOS->FreeArgs(rda);

    /* one at a time; QUIT stops the running one. The port is made
       public in the same Forbid as the look for another one, so two
       started together cannot both miss each other */
    me = IExec->FindTask(NULL);
    /* named by hand: with ASOPORT_Name, FindPort found the new port before AddPort */
    struct MsgPort *pub = IExec->AllocSysObjectTags(ASOT_PORT, ASOPORT_AllocSig, FALSE, ASOPORT_Action, PA_IGNORE,
                                                    TAG_DONE);
    if (!pub) {
        return RETURN_FAIL;
    }
    pub->mp_SigTask = me; /* a second celclip signals this task */
    pub->mp_Node.ln_Name = (STRPTR)PORTNAME;
    pub->mp_Node.ln_Pri = 0;
    IExec->Forbid();
    struct MsgPort *other = IExec->FindPort(PORTNAME);
    if (other) {
        IExec->Signal(other->mp_SigTask, SIGBREAKF_CTRL_C);
    } else if (!args[0]) {
        IExec->AddPort(pub);
    }
    IExec->Permit();
    if (other || args[0]) {
        pub->mp_Node.ln_Name = NULL;
        IExec->FreeSysObject(ASOT_PORT, pub);
        return RETURN_OK;
    }
    if (!find_device()) {
        IExec->RemPort(pub);
        pub->mp_Node.ln_Name = NULL;
        IExec->FreeSysObject(ASOT_PORT, pub);
        return RETURN_WARN; /* not Celeritas (or no clipboard there): quietly */
    }
    load_charset();
    struct MsgPort *cport = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
    struct MsgPort *tport = IExec->AllocSysObjectTags(ASOT_PORT, TAG_DONE);
    struct IOClipReq *io = cport ? IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct IOClipReq),
                                                             ASOIOR_ReplyPort, cport, TAG_DONE) : NULL;
    struct TimeRequest *tr = tport ? IExec->AllocSysObjectTags(ASOT_IOREQUEST, ASOIOR_Size, sizeof(struct TimeRequest),
                                                               ASOIOR_ReplyPort, tport, TAG_DONE) : NULL;
    int32 bit = IExec->AllocSignal(-1);
    BOOL cbopen = FALSE, tmopen = FALSE, hooked = FALSE;
    struct Hook hook = { .h_Entry = (HOOKFUNC)change_hook };
    uint32 room = 64 * 1024;
    uint8 *buf = IExec->AllocVecTags(room, AVT_Type, MEMF_SHARED, TAG_DONE);
    uint8 *conv = NULL;

    if (!io || !tr || bit < 0 || !buf) {
        goto out;
    }
    hooksig = 1u << bit;
    cbopen = IExec->OpenDevice("clipboard.device", PRIMARY_CLIP, (struct IORequest *)io, 0) == 0;
    tmopen = cbopen && IExec->OpenDevice("timer.device", UNIT_VBLANK, (struct IORequest *)tr, 0) == 0;
    if (!tmopen) {
        goto out;
    }
    io->io_Command = CBD_CHANGEHOOK;
    io->io_Data = (STRPTR)&hook;
    io->io_Length = 1;
    hooked = IExec->DoIO((struct IORequest *)io) == 0;
    if (!hooked) {
        goto out;
    }

    int32 own_id = -1;   /* the clip celclip wrote last */
    uint32 seen = 0;     /* the host's counter last taken */
    BOOL check_host = TRUE; /* host text from before the start comes in at once */
    uint32 sigs = 0;
    tr->Request.io_Command = TR_ADDREQUEST;
    tr->Time.Seconds = 0;
    tr->Time.Microseconds = POLL_US;
    IExec->SendIO((struct IORequest *)tr);
    uint32 tsig = 1u << tport->mp_SigBit;

    for (;;) {
        if (sigs & SIGBREAKF_CTRL_C) {
            break;
        }
        if (sigs & tsig) {
            IExec->WaitIO((struct IORequest *)tr);
            check_host = TRUE;
            tr->Request.io_Command = TR_ADDREQUEST;
            tr->Time.Seconds = 0;
            tr->Time.Microseconds = POLL_US;
            IExec->SendIO((struct IORequest *)tr);
        }
        if (sigs & hooksig) {
            /* the guest's clipboard changed: send it unless celclip wrote it */
            int32 id = current_id(io);
            if (id != own_id) {
                uint32 n = 0;
                int32 cid;
                uint8 *t = read_clip(io, &n, &cid);
                if (t && n <= CA_CL_MAX && cid != own_id) {
                    uint32 m[CA_CL_WORDS] = { CA_CLOP_SET, CA_REFUSED, (uint32)t, n, 0 };
                    clip_req(m);
                }
                IExec->FreeVec(t);
            }
        }
        if (check_host && regs[CA_REG_CLIPSEQ / 4] != seen) {
            /* new host text: into the guest's clipboard */
            uint32 m[CA_CL_WORDS] = { CA_CLOP_GET, CA_REFUSED, (uint32)buf, room, 0 };
            clip_req(m);
            if (m[CA_CL_STATUS] != CA_DONE && m[CA_CL_LEN] <= CA_CL_MAX && m[CA_CL_LEN] > room) {
                uint8 *nb = IExec->AllocVecTags(m[CA_CL_LEN], AVT_Type, MEMF_SHARED, TAG_DONE);
                if (nb) {
                    IExec->FreeVec(buf);
                    buf = nb;
                    room = m[CA_CL_LEN];
                    m[CA_CL_OP] = CA_CLOP_GET;
                    m[CA_CL_STATUS] = CA_REFUSED;
                    m[CA_CL_BUF] = (uint32)buf;
                    m[CA_CL_LEN] = room;
                    clip_req(m);
                }
            }
            if (m[CA_CL_STATUS] == CA_DONE || m[CA_CL_LEN] <= room || m[CA_CL_LEN] > CA_CL_MAX) {
                seen = m[CA_CL_SEQ]; /* else no memory for it yet: again at the next poll */
            }
            if (m[CA_CL_STATUS] == CA_DONE && m[CA_CL_LEN] > 0) {
                uint32 n = m[CA_CL_LEN];
                conv = IExec->AllocVecTags(3 * n + 1, AVT_Type, MEMF_PRIVATE, TAG_DONE);
                if (conv) {
                    uint32 k = from_utf8(buf, n, conv);
                    int32 id = write_clip(io, conv, k);
                    if (id) {
                        own_id = id;
                    }
                    IExec->FreeVec(conv);
                    conv = NULL;
                }
            }
        }
        check_host = FALSE;
        sigs = IExec->Wait(SIGBREAKF_CTRL_C | tsig | hooksig);
    }
    IExec->AbortIO((struct IORequest *)tr);
    IExec->WaitIO((struct IORequest *)tr);

out:
    if (hooked) {
        io->io_Command = CBD_CHANGEHOOK;
        io->io_Data = (STRPTR)&hook;
        io->io_Length = 0;
        IExec->DoIO((struct IORequest *)io);
    }
    if (tmopen) {
        IExec->CloseDevice((struct IORequest *)tr);
    }
    if (cbopen) {
        IExec->CloseDevice((struct IORequest *)io);
    }
    IExec->FreeVec(buf);
    if (bit >= 0) {
        IExec->FreeSignal(bit);
    }
    IExec->FreeSysObject(ASOT_IOREQUEST, tr);
    IExec->FreeSysObject(ASOT_IOREQUEST, io);
    IExec->FreeSysObject(ASOT_PORT, tport);
    IExec->FreeSysObject(ASOT_PORT, cport);
    IExec->RemPort(pub);
    pub->mp_Node.ln_Name = NULL;
    IExec->FreeSysObject(ASOT_PORT, pub);
    return RETURN_OK;
}
