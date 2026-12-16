/*
 * QEMU SDL2 display -- OpenGL via EGL window surface (Windows/ANGLE).
 *
 * QEMU on Windows renders with ANGLE (EGL + D3D11).  SDL's own GL context is
 * a WGL one, which cannot share textures with the ANGLE context used by
 * virglrenderer, so "-display sdl,gl=on" cannot show a virtio-gpu-gl
 * scanout.  This file instead creates an EGL window surface on QEMU's own
 * EGL display for the SDL window and blits GL scanouts into it, keeping the
 * SDL window/event handling of ui/sdl2.c.
 *
 * This work is licensed under the GNU GPL v2 or later.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "ui/console.h"
#include "ui/egl-helpers.h"
#include "ui/egl-context.h"
#include "ui/shader.h"
#include "ui/surface.h"
#include "ui/sdl2.h"

#ifdef WIN32

#define SDL2_EGL_MAX_CONSOLE 16

typedef struct sdl2_egl_console {
    struct sdl2_console *scon;
    EGLContext ectx;
    EGLSurface esurf;
    egl_fb guest_fb;
    egl_fb win_fb;
    DisplaySurface *ds;
    bool y0_top;
    int surf_w;
    int surf_h;
} sdl2_egl_console;

static sdl2_egl_console sdl2_egl_state[SDL2_EGL_MAX_CONSOLE];

static sdl2_egl_console *sdl2_egl_of(struct sdl2_console *scon)
{
    assert(scon->idx < SDL2_EGL_MAX_CONSOLE);
    return &sdl2_egl_state[scon->idx];
}

static EGLNativeWindowType sdl2_egl_hwnd(struct sdl2_console *scon)
{
    SDL_SysWMinfo info;

    memset(&info, 0, sizeof(info));
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(scon->real_window, &info)) {
        return 0;
    }
    return (EGLNativeWindowType)info.info.win.window;
}

static EGLSurface sdl2_egl_new_surface(struct sdl2_console *scon, int w, int h)
{
    static const EGLint att[] = { EGL_NONE };
    EGLNativeWindowType win = sdl2_egl_hwnd(scon);
    EGLSurface es;

    if (!win) {
        error_report("sdl-egl: no HWND for console %d", scon->idx);
        return EGL_NO_SURFACE;
    }
    es = eglCreateWindowSurface(qemu_egl_display, qemu_egl_config, win,
                                (EGLint *)att);
    if (es == EGL_NO_SURFACE) {
        error_report("sdl-egl: eglCreateWindowSurface failed: %s",
                     qemu_egl_get_error_string());
        return EGL_NO_SURFACE;
    }
    return es;
}

void sdl2_egl_win32_console_init(struct sdl2_console *scon)
{
    sdl2_egl_console *c = sdl2_egl_of(scon);
    int w, h;

    c->scon = scon;
    if (!c->ectx) {
        c->ectx = qemu_egl_init_ctx();
    }
    if (!c->ectx) {
        error_report("sdl-egl: no EGL context");
        return;
    }
    SDL_GetWindowSize(scon->real_window, &w, &h);
    c->esurf = sdl2_egl_new_surface(scon, w, h);
    c->surf_w = w;
    c->surf_h = h;
    error_report("sdl-egl: init idx=%d win=%dx%d hwnd=%p esurf=%p",
                 scon->idx, w, h, (void *)sdl2_egl_hwnd(scon), (void *)c->esurf);
    if (c->esurf != EGL_NO_SURFACE) {
        eglMakeCurrent(qemu_egl_display, c->esurf, c->esurf, c->ectx);
        eglSwapInterval(qemu_egl_display, 0);
    }
}

void sdl2_egl_win32_console_fini(struct sdl2_console *scon)
{
    sdl2_egl_console *c = sdl2_egl_of(scon);

    if (c->esurf != EGL_NO_SURFACE && c->esurf) {
        eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       EGL_NO_CONTEXT);
        eglDestroySurface(qemu_egl_display, c->esurf);
    }
    c->esurf = EGL_NO_SURFACE;
    egl_fb_destroy(&c->guest_fb);
    if (c->ectx) {
        eglDestroyContext(qemu_egl_display, c->ectx);
        c->ectx = NULL;
    }
}

void sdl2_egl_win32_draw(struct sdl2_console *scon)
{
    sdl2_egl_console *c = sdl2_egl_of(scon);
    int w, h;

    if (!c->esurf || c->esurf == EGL_NO_SURFACE || !c->ectx) {
        return;
    }
    if (!c->guest_fb.texture) {
        return;
    }

    SDL_GetWindowSize(scon->real_window, &w, &h);
    if (w <= 0 || h <= 0) {
        return;
    }
    if (w != c->surf_w || h != c->surf_h) {
        eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       c->ectx);
        eglDestroySurface(qemu_egl_display, c->esurf);
        c->esurf = sdl2_egl_new_surface(scon, w, h);
        c->surf_w = w;
        c->surf_h = h;
        if (!c->esurf || c->esurf == EGL_NO_SURFACE) {
            return;
        }
    }

    if (!eglMakeCurrent(qemu_egl_display, c->esurf, c->esurf, c->ectx)) {
        return;
    }
    egl_fb_setup_default(&c->win_fb, w, h, 0, 0);
    egl_fb_blit(&c->win_fb, &c->guest_fb, !c->y0_top);
    eglSwapBuffers(qemu_egl_display, c->esurf);
}

/* ---- DisplayChangeListener ops -------------------------------------- */

static void se_refresh(DisplayChangeListener *dcl)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);

    qemu_console_hw_update(dcl->con);
    if (scon->real_window) {
        sdl2_egl_win32_draw(scon);
        sdl2_poll_events(scon);
    }
}

static void se_gfx_update(DisplayChangeListener *dcl, int x, int y, int w, int h)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);

    sdl2_egl_win32_draw(scon);
}

static void se_gfx_switch(DisplayChangeListener *dcl,
                          struct DisplaySurface *new_surface)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);
    sdl2_egl_console *c = sdl2_egl_of(scon);
    DisplaySurface *old = scon->surface;

    if (surface_is_placeholder(new_surface) &&
        qemu_console_get_index(dcl->con)) {
        scon->surface = new_surface;
        sdl2_window_destroy(scon);
        return;
    }

    scon->surface = new_surface;
    if (!scon->real_window) {
        sdl2_window_create(scon);
    } else if (old &&
               (surface_width(old) != surface_width(new_surface) ||
                surface_height(old) != surface_height(new_surface))) {
        sdl2_window_resize(scon);
    }
    c->ds = new_surface;
}

static void se_scanout_disable(DisplayChangeListener *dcl)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);
    sdl2_egl_console *c = sdl2_egl_of(scon);

    c->guest_fb.texture = 0;
    c->guest_fb.framebuffer = 0;
    c->guest_fb.width = 0;
    c->guest_fb.height = 0;
}

static void se_scanout_texture(DisplayChangeListener *dcl,
                               uint32_t backing_id,
                               bool backing_y_0_top,
                               uint32_t backing_width,
                               uint32_t backing_height,
                               uint32_t x, uint32_t y,
                               uint32_t w, uint32_t h,
                               void *d3d_tex2d)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);
    sdl2_egl_console *c = sdl2_egl_of(scon);

    if (!scon->real_window) {
        if (!scon->surface) {
            scon->surface = qemu_create_displaysurface(backing_width,
                                                       backing_height);
        }
        sdl2_window_create_wh(scon, backing_width, backing_height);
    }
    c->y0_top = backing_y_0_top;
    egl_fb_setup_for_tex(&c->guest_fb, backing_width, backing_height,
                         backing_id, false);
}

static void se_cursor_position(DisplayChangeListener *dcl,
                               uint32_t pos_x, uint32_t pos_y)
{
}

static void se_gl_update(DisplayChangeListener *dcl,
                         uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);

    sdl2_egl_win32_draw(scon);
}

static const DisplayChangeListenerOps sdl2_egl_dcl_ops = {
    .dpy_name               = "sdl2-egl",
    .dpy_refresh            = se_refresh,
    .dpy_gfx_update         = se_gfx_update,
    .dpy_gfx_switch         = se_gfx_switch,
    .dpy_gl_scanout_disable = se_scanout_disable,
    .dpy_gl_scanout_texture = se_scanout_texture,
    .dpy_gl_cursor_position = se_cursor_position,
    .dpy_gl_update          = se_gl_update,
};

const DisplayChangeListenerOps *sdl2_egl_win32_ops(void)
{
    return &sdl2_egl_dcl_ops;
}

/* ---- DisplayGLCtx ops ------------------------------------------------ */

static bool se_is_compatible_dcl(DisplayGLCtx *dgc,
                                 DisplayChangeListener *dcl)
{
    return dcl->ops == &sdl2_egl_dcl_ops;
}

static QEMUGLContext se_create_context(DisplayGLCtx *dgc,
                                       QEMUGLParams *params)
{
    struct sdl2_console *scon = container_of(dgc, struct sdl2_console, dgc);
    sdl2_egl_console *c = sdl2_egl_of(scon);

    /* share with the display context so the scanout texture is visible */
    return qemu_egl_create_context(dgc, params, c->ectx);
}

static void se_destroy_context(DisplayGLCtx *dgc, QEMUGLContext ctx)
{
    qemu_egl_destroy_context(dgc, ctx);
}

static int se_make_context_current(DisplayGLCtx *dgc, QEMUGLContext ctx)
{
    struct sdl2_console *scon = container_of(dgc, struct sdl2_console, dgc);
    sdl2_egl_console *c = sdl2_egl_of(scon);

    if (!c->esurf || c->esurf == EGL_NO_SURFACE) {
        /* rendering into GL objects only; no window surface needed yet */
        if (!eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                            ctx)) {
            error_report("egl: eglMakeCurrent (nosurf) failed: %s",
                         qemu_egl_get_error_string());
            return -1;
        }
        return 0;
    }
    if (!eglMakeCurrent(qemu_egl_display, c->esurf, c->esurf, ctx)) {
        error_report("egl: eglMakeCurrent failed: %s",
                     qemu_egl_get_error_string());
        return -1;
    }
    return 0;
}

static const DisplayGLCtxOps sdl2_egl_ctx_ops = {
    .dpy_gl_ctx_is_compatible_dcl = se_is_compatible_dcl,
    .dpy_gl_ctx_create            = se_create_context,
    .dpy_gl_ctx_destroy           = se_destroy_context,
    .dpy_gl_ctx_make_current      = se_make_context_current,
};

const DisplayGLCtxOps *sdl2_egl_win32_ctx_ops(void)
{
    return &sdl2_egl_ctx_ops;
}

#endif /* WIN32 */
