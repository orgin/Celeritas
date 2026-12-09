/*
 * SDL2 clipboard peer: the host desktop's clipboard (text) shared with
 * QEMU's clipboard (ui/clipboard.c), the same on Linux (X11, Wayland),
 * Windows and macOS. Runs on the main thread, where SDL's video functions
 * must run: host changes come as SDL_CLIPBOARDUPDATE (and are looked for
 * again when the window gets the focus, for SDL builds that only report
 * losing the selection), other peers' text goes out from their update.
 * CELERITAS_CLIPBOARD=0 turns it off.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "ui/console.h"
#include "ui/clipboard.h"
#include "ui/sdl2.h"

static QemuClipboardPeer sdl2_cb_peer;
static bool sdl2_cb_on;
/* the text the host clipboard has as far as we know (set or seen by us),
   so neither our own update nor its echo goes round again */
static char *sdl2_cb_last;

void sdl2_clipboard_check(void)
{
    if (!sdl2_cb_on || !SDL_HasClipboardText()) {
        return; /* an empty host clipboard leaves the others as they are */
    }
    char *text = SDL_GetClipboardText();
    if (!text || !*text || (sdl2_cb_last && strcmp(text, sdl2_cb_last) == 0)) {
        SDL_free(text);
        return;
    }
    g_free(sdl2_cb_last);
    sdl2_cb_last = g_strdup(text);
    g_autoptr(QemuClipboardInfo) info =
        qemu_clipboard_info_new(&sdl2_cb_peer, QEMU_CLIPBOARD_SELECTION_CLIPBOARD);
    qemu_clipboard_set_data(&sdl2_cb_peer, info, QEMU_CLIPBOARD_TYPE_TEXT, strlen(text), text, true);
    SDL_free(text);
}

static void sdl2_cb_update(QemuClipboardInfo *info)
{
    if (info->selection != QEMU_CLIPBOARD_SELECTION_CLIPBOARD || info->owner == &sdl2_cb_peer) {
        return;
    }
    QemuClipboardContent *t = &info->types[QEMU_CLIPBOARD_TYPE_TEXT];
    if (!t->available) {
        return;
    }
    if (!t->data) {
        if (info->owner && info->owner->request) {
            qemu_clipboard_request(info, QEMU_CLIPBOARD_TYPE_TEXT); /* data in a later update */
        }
        return;
    }
    char *text = g_strndup(t->data, t->size);
    if (!*text || (sdl2_cb_last && strcmp(text, sdl2_cb_last) == 0)) {
        g_free(text);
        return;
    }
    g_free(sdl2_cb_last);
    sdl2_cb_last = text;
    SDL_SetClipboardText(text);
}

static void sdl2_cb_notify(Notifier *n, void *data)
{
    QemuClipboardNotify *notify = data;
    if (notify->type == QEMU_CLIPBOARD_UPDATE_INFO) {
        sdl2_cb_update(notify->info);
    }
}

/* never called: every update of this peer carries its data */
static void sdl2_cb_request(QemuClipboardInfo *info, QemuClipboardType type)
{
}

void sdl2_clipboard_init(void)
{
    const char *e = getenv("CELERITAS_CLIPBOARD");
    if (sdl2_cb_on || (e && *e == '0')) {
        return;
    }
    sdl2_cb_peer.name = "sdl2";
    sdl2_cb_peer.notifier.notify = sdl2_cb_notify;
    sdl2_cb_peer.request = sdl2_cb_request;
    qemu_clipboard_peer_register(&sdl2_cb_peer);
    sdl2_cb_on = true;
    sdl2_clipboard_check();
}
