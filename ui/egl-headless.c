#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "ui/console.h"
#include "ui/egl-helpers.h"
#include "ui/egl-context.h"
#include "ui/shader.h"

typedef struct egl_dpy {
    DisplayChangeListener dcl;
    DisplayGLCtx *ctx;
    DisplaySurface *ds;
    QemuGLShader *gls;
    egl_fb guest_fb;
    egl_fb cursor_fb;
    egl_fb blit_fb;
    bool y_0_top;
    uint32_t pos_x;
    uint32_t pos_y;
    bool stale; /* Celeritas: flushes not read back (nobody looking) */
} egl_dpy;

static GPtrArray *egl_dpys;

/* ------------------------------------------------------------------ */

/*
 * Celeritas: reading the whole screen back after every flush (glReadPixels
 * of 1920x1080x4, a GPU stall on the main thread, which also runs virgl)
 * cost ~3 ms per flush. Only the flushed rectangle is read back, and nothing
 * while no VNC client is connected and no screendump waits; the surface is
 * brought up to date when a client connects (next refresh) or a screendump
 * asks (dpy_dump_sync, then the device's update reads back as well).
 * CELERITAS_EGL_FULL_READBACK=1: upstream's full readback after every flush.
 */
static bool full_readback(void)
{
    static int full = -1;
    if (full < 0) {
        const char *e = getenv("CELERITAS_EGL_FULL_READBACK");
        full = e && *e == '1';
    }
    return full;
}

/* someone reads the surface: a VNC client, or a screendump waiting */
static bool have_readers(egl_dpy *edpy)
{
    if (qemu_console_dump_pending(edpy->dcl.con) || qemu_console_other_2d_listener(edpy->dcl.con, &edpy->dcl)) {
        return true; /* a screendump, or another display (Spice or D-Bus without GL) */
    }
#ifdef CONFIG_VNC
    return vnc_has_clients();
#else
    return true;
#endif
}

/* rows y..y+h-1 of the blit framebuffer into the same rows of the surface
   (its row r is the surface's row r, as for egl_fb_read) */
static void read_rect(DisplaySurface *dst, egl_fb *src, int x, int y, int w, int h)
{
    glBindFramebuffer(GL_READ_FRAMEBUFFER, src->framebuffer);
    glReadBuffer(GL_COLOR_ATTACHMENT0_EXT);
    glPixelStorei(GL_PACK_ROW_LENGTH, surface_stride(dst) / 4);
    glReadPixels(x, y, w, h, GL_BGRA, GL_UNSIGNED_BYTE,
                 surface_data(dst) + (size_t)y * surface_stride(dst) + (size_t)x * 4);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
}

/*
 * CELERITAS_EGL_VERIFY=1: every 64th flush also reads the whole screen into a
 * buffer of its own and compares it with the surface kept by the rectangle
 * readbacks; the counts go to stdout (a check of this code, slow).
 */
static void egl_verify(egl_dpy *edpy)
{
    static int on = -1;
    static uint64_t flushes, checks, bad;
    if (on < 0) {
        const char *e = getenv("CELERITAS_EGL_VERIFY");
        on = e && *e == '1';
    }
    if (!on || ++flushes % 64) {
        return;
    }
    int w = surface_width(edpy->ds), h = surface_height(edpy->ds), stride = surface_stride(edpy->ds);
    g_autofree uint8_t *ref = g_malloc((size_t)stride * h);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, edpy->blit_fb.framebuffer);
    glReadBuffer(GL_COLOR_ATTACHMENT0_EXT);
    glPixelStorei(GL_PACK_ROW_LENGTH, stride / 4);
    glReadPixels(0, 0, w, h, GL_BGRA, GL_UNSIGNED_BYTE, ref);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    int rows = 0, first = -1;
    for (int r = 0; r < h; r++) {
        if (memcmp(ref + (size_t)r * stride, surface_data(edpy->ds) + (size_t)r * stride, (size_t)w * 4)) {
            rows++;
            first = first < 0 ? r : first;
        }
    }
    checks++;
    bad += rows != 0;
    if (rows || checks % 20 == 0) {
        printf("egl-headless verify: %" PRIu64 " checks, %" PRIu64 " differing; this one %d rows (first %d)\n",
               checks, bad, rows, first);
        fflush(stdout);
    }
}

static void egl_catch_up(egl_dpy *edpy)
{
    if (!edpy->stale || !edpy->ds || !edpy->blit_fb.framebuffer ||
        surface_width(edpy->ds) != edpy->blit_fb.width ||
        surface_height(edpy->ds) != edpy->blit_fb.height) {
        return;
    }
    /* called from the refresh timer and the screendump bh: QEMU's own GL
       context, as upstream's egl-headless callbacks do (11.2) */
    eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   qemu_egl_rn_ctx);
    egl_fb_read(edpy->ds, &edpy->blit_fb);
    edpy->stale = false;
    qemu_console_update(edpy->dcl.con, 0, 0, surface_width(edpy->ds), surface_height(edpy->ds));
}

static void egl_refresh(DisplayChangeListener *dcl)
{
    egl_dpy *edpy = container_of(dcl, egl_dpy, dcl);

    if (edpy->stale && have_readers(edpy)) {
        egl_catch_up(edpy); /* a client connected since */
    }
    qemu_console_hw_update(dcl->con);
}

static void egl_dump_sync(DisplayChangeListener *dcl)
{
    egl_catch_up(container_of(dcl, egl_dpy, dcl)); /* skipped flushes */
}

static void egl_gfx_update(DisplayChangeListener *dcl,
                           int x, int y, int w, int h)
{
}

static void egl_gfx_switch(DisplayChangeListener *dcl,
                           struct DisplaySurface *new_surface)
{
    egl_dpy *edpy = container_of(dcl, egl_dpy, dcl);

    edpy->ds = new_surface;
    edpy->stale = true; /* a new surface: everything to read back */
}

static QEMUGLContext egl_create_context(DisplayGLCtx *dgc,
                                        QEMUGLParams *params)
{
    return qemu_egl_create_context(dgc, params, qemu_egl_rn_ctx);
}

static void egl_scanout_disable(DisplayChangeListener *dcl)
{
    egl_dpy *edpy = container_of(dcl, egl_dpy, dcl);

    eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE,
                   EGL_NO_SURFACE, qemu_egl_rn_ctx);
    egl_fb_destroy(&edpy->guest_fb);
    egl_fb_destroy(&edpy->blit_fb);
}

static void egl_scanout_texture(DisplayChangeListener *dcl,
                                uint32_t backing_id,
                                bool backing_y_0_top,
                                uint32_t backing_width,
                                uint32_t backing_height,
                                uint32_t x, uint32_t y,
                                uint32_t w, uint32_t h,
                                void *d3d_tex2d)
{
    egl_dpy *edpy = container_of(dcl, egl_dpy, dcl);

    edpy->y_0_top = backing_y_0_top;

    eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE,
                   EGL_NO_SURFACE, qemu_egl_rn_ctx);

    /* source framebuffer */
    egl_fb_setup_for_tex(&edpy->guest_fb,
                         backing_width, backing_height, backing_id, false);

    /* dest framebuffer */
    if (edpy->blit_fb.width  != backing_width ||
        edpy->blit_fb.height != backing_height) {
        egl_fb_destroy(&edpy->blit_fb);
        egl_fb_setup_new_tex(&edpy->blit_fb, backing_width, backing_height);
    }
}

#ifdef CONFIG_GBM

static void egl_scanout_dmabuf(DisplayChangeListener *dcl,
                               QemuDmaBuf *dmabuf)
{
    uint32_t width, height, texture;

    eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE,
                   EGL_NO_SURFACE, qemu_egl_rn_ctx);
    egl_dmabuf_import_texture(dmabuf);
    texture = qemu_dmabuf_get_texture(dmabuf);
    if (!texture) {
        return;
    }

    width = qemu_dmabuf_get_width(dmabuf);
    height = qemu_dmabuf_get_height(dmabuf);

    egl_scanout_texture(dcl, texture, false, width, height, 0, 0,
                        width, height, NULL);
}

static void egl_cursor_dmabuf(DisplayChangeListener *dcl,
                              QemuDmaBuf *dmabuf, bool have_hot,
                              uint32_t hot_x, uint32_t hot_y)
{
    uint32_t width, height, texture;
    egl_dpy *edpy = container_of(dcl, egl_dpy, dcl);

    eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE,
                   EGL_NO_SURFACE, qemu_egl_rn_ctx);
    if (dmabuf) {
        egl_dmabuf_import_texture(dmabuf);
        texture = qemu_dmabuf_get_texture(dmabuf);
        if (!texture) {
            return;
        }

        width = qemu_dmabuf_get_width(dmabuf);
        height = qemu_dmabuf_get_height(dmabuf);
        egl_fb_setup_for_tex(&edpy->cursor_fb, width, height, texture, false);
    } else {
        egl_fb_destroy(&edpy->cursor_fb);
    }
}

static void egl_release_dmabuf(DisplayChangeListener *dcl,
                               QemuDmaBuf *dmabuf)
{
    eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE,
                   EGL_NO_SURFACE, qemu_egl_rn_ctx);
    egl_dmabuf_release_texture(dmabuf);
}

#endif

static void egl_cursor_position(DisplayChangeListener *dcl,
                                uint32_t pos_x, uint32_t pos_y)
{
    egl_dpy *edpy = container_of(dcl, egl_dpy, dcl);

    edpy->pos_x = pos_x;
    edpy->pos_y = pos_y;
}

static void egl_scanout_flush(DisplayChangeListener *dcl,
                              uint32_t x, uint32_t y,
                              uint32_t w, uint32_t h)
{
    egl_dpy *edpy = container_of(dcl, egl_dpy, dcl);

    if (!edpy->guest_fb.texture || !edpy->ds) {
        return;
    }
    assert(surface_format(edpy->ds) == PIXMAN_x8r8g8b8);

    eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE,
                   EGL_NO_SURFACE, qemu_egl_rn_ctx);
    if (edpy->cursor_fb.texture) {
        /* have cursor -> render using textures */
        egl_texture_blit(edpy->gls, &edpy->blit_fb, &edpy->guest_fb,
                         !edpy->y_0_top);
        egl_texture_blend(edpy->gls, &edpy->blit_fb, &edpy->cursor_fb,
                          !edpy->y_0_top, edpy->pos_x, edpy->pos_y,
                          1.0, 1.0);
    } else {
        /* no cursor -> use simple framebuffer blit */
        egl_fb_blit(&edpy->blit_fb, &edpy->guest_fb, edpy->y_0_top);
    }

    if (full_readback() || edpy->cursor_fb.texture ||
        surface_width(edpy->ds) != edpy->blit_fb.width ||
        surface_height(edpy->ds) != edpy->blit_fb.height) {
        egl_fb_read(edpy->ds, &edpy->blit_fb);
        edpy->stale = false;
        qemu_console_update(edpy->dcl.con, x, y, w, h);
        return;
    }
    if (!have_readers(edpy)) {
        edpy->stale = true; /* read back when someone looks */
        return;
    }
    if (edpy->stale) {
        egl_catch_up(edpy);
        return;
    }
    /* the flushed rectangle only, clipped to the surface (the guest gives
       it: 64-bit sums, so x >= 2^31 or x + w past 2^32 cannot wrap) */
    int sw = surface_width(edpy->ds), sh = surface_height(edpy->ds);
    int x0 = (int)MIN((uint64_t)x, (uint64_t)sw), y0 = (int)MIN((uint64_t)y, (uint64_t)sh);
    int x1 = (int)MIN((uint64_t)x + w, (uint64_t)sw), y1 = (int)MIN((uint64_t)y + h, (uint64_t)sh);
    if (w == 0 || h == 0) { /* no rectangle given: the whole screen */
        x0 = y0 = 0;
        x1 = sw;
        y1 = sh;
    }
    if (x1 > x0 && y1 > y0) {
        read_rect(edpy->ds, &edpy->blit_fb, x0, y0, x1 - x0, y1 - y0);
        qemu_console_update(edpy->dcl.con, x0, y0, x1 - x0, y1 - y0);
    }
    egl_verify(edpy);
}

static const DisplayChangeListenerOps egl_ops = {
    .dpy_name                = "egl-headless",
    .dpy_refresh             = egl_refresh,
    .dpy_dump_sync           = egl_dump_sync,
    .dpy_gfx_update          = egl_gfx_update,
    .dpy_gfx_switch          = egl_gfx_switch,

    .dpy_gl_scanout_disable  = egl_scanout_disable,
    .dpy_gl_scanout_texture  = egl_scanout_texture,
#ifdef CONFIG_GBM
    .dpy_gl_scanout_dmabuf   = egl_scanout_dmabuf,
    .dpy_gl_cursor_dmabuf    = egl_cursor_dmabuf,
    .dpy_gl_release_dmabuf   = egl_release_dmabuf,
#endif
    .dpy_gl_cursor_position  = egl_cursor_position,
    .dpy_gl_update           = egl_scanout_flush,
};

static bool
egl_is_compatible_dcl(DisplayGLCtx *dgc,
                      DisplayChangeListener *dcl)
{
    if (!dcl->ops->dpy_gl_update) {
        /*
         * egl-headless is compatible with all 2d listeners, as it blits the GL
         * updates on the 2d console surface.
         */
        return true;
    }

    return dcl->ops == &egl_ops;
}

static const DisplayGLCtxOps eglctx_ops = {
    .dpy_gl_ctx_is_compatible_dcl = egl_is_compatible_dcl,
    .dpy_gl_ctx_create       = egl_create_context,
    .dpy_gl_ctx_destroy      = qemu_egl_destroy_context,
    .dpy_gl_ctx_make_current = qemu_egl_make_context_current,
};

static void early_egl_headless_init(DisplayOptions *opts)
{
    DisplayGLMode mode = DISPLAY_GL_MODE_ON;

    if (opts->has_gl) {
        mode = opts->gl;
    }

    egl_init(opts->u.egl_headless.rendernode, mode, &error_fatal);
}

static void egl_headless_init(DisplayState *ds, DisplayOptions *opts)
{
    QemuConsole *con;
    egl_dpy *edpy;
    int idx;

    egl_dpys = g_ptr_array_new();

    eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE,
                   EGL_NO_SURFACE, qemu_egl_rn_ctx);
    for (idx = 0;; idx++) {
        DisplayGLCtx *ctx;

        con = qemu_console_lookup_by_index(idx);
        if (!con || !qemu_console_is_graphic(con)) {
            break;
        }

        edpy = g_new0(egl_dpy, 1);
        edpy->gls = qemu_gl_init_shader();
        ctx = g_new0(DisplayGLCtx, 1);
        ctx->ops = &eglctx_ops;
        edpy->ctx = ctx;
        qemu_console_set_display_gl_ctx(con, ctx);
        qemu_console_register_listener(con, &edpy->dcl, &egl_ops);
        g_ptr_array_add(egl_dpys, edpy);
    }
}

static void egl_headless_cleanup(void)
{
    if (!egl_dpys) {
        return;
    }

    eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE,
                   EGL_NO_SURFACE, qemu_egl_rn_ctx);
    for (guint i = 0; i < egl_dpys->len; i++) {
        egl_dpy *edpy = g_ptr_array_index(egl_dpys, i);

        qemu_console_unregister_listener(&edpy->dcl);
        qemu_console_set_display_gl_ctx(edpy->dcl.con, NULL);
        egl_fb_destroy(&edpy->guest_fb);
        egl_fb_destroy(&edpy->cursor_fb);
        egl_fb_destroy(&edpy->blit_fb);
        qemu_gl_fini_shader(edpy->gls);
        g_free(edpy->ctx);
        g_free(edpy);
    }
    g_clear_pointer(&egl_dpys, g_ptr_array_unref);

    egl_cleanup();
}

static QemuDisplay qemu_display_egl = {
    .type       = DISPLAY_TYPE_EGL_HEADLESS,
    .early_init = early_egl_headless_init,
    .init       = egl_headless_init,
    .cleanup    = egl_headless_cleanup,
};

static void register_egl(void)
{
    qemu_display_register(&qemu_display_egl);
}

type_init(register_egl);

module_dep("ui-opengl");
