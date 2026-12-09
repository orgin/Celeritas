/*
 * Celeritas shared clipboard: the guest's clipboard (through celclip and
 * celeritas-accel's CA_REG_CLIP) as one more peer of QEMU's clipboard, so
 * text goes both ways with whatever else is a peer there: a VNC client
 * with the extended clipboard, the SDL window's desktop (Linux, Windows,
 * macOS). Text only, UTF-8, at most CA_CL_MAX bytes. See
 * include/hw/misc/celeritas_accel.h.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "ui/clipboard.h"
#include "hw/misc/celeritas_accel.h"
#include "hw/misc/celeritas_clip.h"

static QemuClipboardPeer ccl_peer;
static bool ccl_on;
static uint32_t ccl_count;
/* the newest text of the clipboard selection, as the guest gets it */
static GByteArray *ccl_last;
/* the guest's newest text, handed to the other peers from the main loop
   (the vCPU's write must not run their code: SDL's must be on the main
   thread) */
static GByteArray *ccl_pending;
static QEMUBH *ccl_bh;

/* the text of an update as UTF-8 without trailing NULs: a peer may send a
   NUL at the end, and a VNC client without the extended clipboard sends
   ISO-8859-1 */
static GByteArray *ccl_take(const QemuClipboardContent *t)
{
    GByteArray *b = g_byte_array_new();
    if (!t->available || !t->data) {
        return b;
    }
    const char *p = t->data;
    gsize n = t->size;
    while (n > 0 && p[n - 1] == 0) {
        n--;
    }
    if (g_utf8_validate_len(p, n, NULL)) {
        g_byte_array_append(b, (const guint8 *)p, n);
    } else {
        gsize w = 0;
        g_autofree gchar *u = g_convert(p, n, "UTF-8", "ISO-8859-1", NULL, &w, NULL);
        if (u) {
            g_byte_array_append(b, (const guint8 *)u, w);
        }
    }
    return b;
}

static bool ccl_same(const GByteArray *a, const GByteArray *b)
{
    return a && b && a->len == b->len && memcmp(a->data, b->data, a->len) == 0;
}

static void ccl_update(QemuClipboardInfo *info)
{
    if (info->selection != QEMU_CLIPBOARD_SELECTION_CLIPBOARD || info->owner == &ccl_peer) {
        return;
    }
    QemuClipboardContent *t = &info->types[QEMU_CLIPBOARD_TYPE_TEXT];
    if (t->available && !t->data) {
        /* announced only: ask the owner; its data comes in a later update */
        if (info->owner && info->owner->request) {
            qemu_clipboard_request(info, QEMU_CLIPBOARD_TYPE_TEXT);
        }
        return;
    }
    GByteArray *b = ccl_take(t);
    if (ccl_same(b, ccl_last)) {
        g_byte_array_unref(b); /* the same text again (a resume, our own echo) */
        return;
    }
    if (ccl_last) {
        g_byte_array_unref(ccl_last);
    }
    ccl_last = b;
    ccl_count++;
}

static void ccl_notify(Notifier *n, void *data)
{
    QemuClipboardNotify *notify = data;
    if (notify->type == QEMU_CLIPBOARD_UPDATE_INFO) {
        ccl_update(notify->info);
    }
}

/* never called: every update of this peer carries its data */
static void ccl_request(QemuClipboardInfo *info, QemuClipboardType type)
{
}

static void ccl_publish(void *opaque)
{
    GByteArray *b = ccl_pending;
    ccl_pending = NULL;
    if (!b) {
        return;
    }
    g_autoptr(QemuClipboardInfo) info = qemu_clipboard_info_new(&ccl_peer, QEMU_CLIPBOARD_SELECTION_CLIPBOARD);
    qemu_clipboard_set_data(&ccl_peer, info, QEMU_CLIPBOARD_TYPE_TEXT, b->len, b->data, true);
    g_byte_array_unref(b);
}

void ccl_init(void)
{
    const char *e = getenv("CELERITAS_CLIPBOARD");
    if (ccl_on || (e && *e == '0')) {
        return;
    }
    ccl_peer.name = "celeritas";
    ccl_peer.notifier.notify = ccl_notify;
    ccl_peer.request = ccl_request;
    ccl_bh = qemu_bh_new(ccl_publish, NULL);
    qemu_clipboard_peer_register(&ccl_peer);
    ccl_on = true;
    /* what a peer put there before the device came up */
    QemuClipboardInfo *info = qemu_clipboard_info(QEMU_CLIPBOARD_SELECTION_CLIPBOARD);
    if (info) {
        ccl_update(info);
    }
}

bool ccl_enabled(void)
{
    return ccl_on;
}

uint32_t ccl_seq(void)
{
    return ccl_count;
}

const uint8_t *ccl_text(uint32_t *len, uint32_t *seq)
{
    *seq = ccl_count;
    *len = ccl_last ? ccl_last->len : 0;
    return *len ? ccl_last->data : NULL;
}

int ccl_set(const uint8_t *p, uint32_t len)
{
    if (!ccl_on || len > CA_CL_MAX || !g_utf8_validate_len((const char *)p, len, NULL)) {
        return -1;
    }
    GByteArray *b = g_byte_array_new();
    g_byte_array_append(b, p, len);
    if (ccl_last) {
        g_byte_array_unref(ccl_last);
    }
    ccl_last = b; /* the guest has it: not news to the guest */
    if (ccl_pending) {
        g_byte_array_unref(ccl_pending);
    }
    ccl_pending = g_byte_array_ref(b);
    qemu_bh_schedule(ccl_bh);
    return 0;
}
