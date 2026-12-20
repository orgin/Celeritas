/*
 * SDL2 clipboard peer: the host desktop's clipboard (text) shared with
 * QEMU's clipboard (ui/clipboard.c), the same on Linux (X11, Wayland),
 * Windows and macOS. Runs on the main thread, where SDL's video functions
 * must run: host changes come as SDL_CLIPBOARDUPDATE (and are looked for
 * again when the window gets the focus, for SDL builds that only report
 * losing the selection), other peers' text goes out from their update.
 * On Windows, SDL (SDL3 3.4 under sdl2-compat at least) reports clipboard
 * changes only when the window gets the focus, so a copy made while the
 * window is in front would wait for the next focus change: there the
 * refresh timer also asks Windows for its clipboard sequence number every
 * SDL2_CB_POLL_MS (one cheap call, no clipboard read unless it changed).
 * A new number is read one poll later, when it has not moved since: the
 * copying program bumps it while it still holds the clipboard open.
 * CELERITAS_CLIPBOARD=0 turns it off.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "ui/console.h"
#include "ui/clipboard.h"
#include "ui/sdl2.h"

static QemuClipboardPeer sdl2_cb_peer;
static bool sdl2_cb_on;
/* the text the host clipboard has as far as we know (set or seen by us),
   so neither our own update nor its echo goes round again */
static char *sdl2_cb_last;

#ifdef _WIN32
#define SDL2_CB_POLL_MS 250
/* Windows' clipboard sequence number when we last read (or set) the
   clipboard, and as the previous poll saw it */
static DWORD sdl2_cb_winseq;
static DWORD sdl2_cb_winseen;
static int64_t sdl2_cb_next_poll;
#endif

void sdl2_clipboard_check(void)
{
    if (!sdl2_cb_on) {
        return;
    }
#ifdef _WIN32
    sdl2_cb_winseq = GetClipboardSequenceNumber();
#endif
    if (!SDL_HasClipboardText()) {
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

/* the window got the focus: the host clipboard read again, unless Windows'
   sequence number says it has not changed since we last read it */
void sdl2_clipboard_focus(void)
{
#ifdef _WIN32
    if (sdl2_cb_on && GetClipboardSequenceNumber() == sdl2_cb_winseq) {
        return;
    }
#endif
    sdl2_clipboard_check();
}

void sdl2_clipboard_poll(void)
{
#ifdef _WIN32
    if (!sdl2_cb_on) {
        return;
    }
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    if (now < sdl2_cb_next_poll) {
        return; /* called per console and per refresh: at most every 250 ms */
    }
    sdl2_cb_next_poll = now + SDL2_CB_POLL_MS;
    DWORD seq = GetClipboardSequenceNumber();
    if (seq == sdl2_cb_winseq) {
        return; /* nothing new (the idle case) */
    }
    if (seq != sdl2_cb_winseen) {
        sdl2_cb_winseen = seq; /* still changing, or just changed */
        return;
    }
    sdl2_clipboard_check();
#endif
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
#ifdef _WIN32
    /* our own change: not read back (sdl2_cb_last would stop it anyway) */
    sdl2_cb_winseq = GetClipboardSequenceNumber();
#endif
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

/* at display cleanup: no clipboard updates to a window that is gone */
void sdl2_clipboard_cleanup(void)
{
    if (!sdl2_cb_on) {
        return;
    }
    qemu_clipboard_peer_unregister(&sdl2_cb_peer);
    sdl2_cb_on = false;
    g_clear_pointer(&sdl2_cb_last, g_free);
}
