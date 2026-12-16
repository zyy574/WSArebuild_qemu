/*
 * EX5: show the egl-headless readback surface in a native SDL2 window.
 *
 * egl-headless blits the virtio-gpu GL scanout into the console 2D surface
 * (egl_fb_read) so that plain 2D listeners can display it.  This helper takes
 * that same surface and presents it in a normal SDL2 window, using the
 * software renderer only (no GL context of its own), so the window inherits
 * exactly the pixels QEMU already produced for the console.
 *
 * Enabled with the QEMU_EX5_WIN=1 environment variable; without it behaviour
 * is identical to upstream egl-headless (no window is created).
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "ui/console.h"
#include "ui/surface.h"
#include "system/runstate.h"
#include "qemu/timer.h"

#include <SDL.h>
#include <SDL_syswm.h>
#ifdef _WIN32
#include <windows.h>
#endif

static SDL_Window   *ex5_win;
static SDL_Renderer *ex5_ren;
static SDL_Texture  *ex5_tex;
static int ex5_w, ex5_h;
static bool ex5_on;

static void ex5_win_create(int w, int h)
{
    ex5_win = SDL_CreateWindow("QEMU - Android guest (EX5)", SDL_WINDOWPOS_CENTERED,
                               SDL_WINDOWPOS_CENTERED, w, h, SDL_WINDOW_SHOWN);
    if (!ex5_win) {
        error_report("ex5-win: SDL_CreateWindow failed: %s", SDL_GetError());
        return;
    }
    ex5_ren = SDL_CreateRenderer(ex5_win, -1, SDL_RENDERER_SOFTWARE);
    if (!ex5_ren) {
        error_report("ex5-win: SDL_CreateRenderer failed: %s", SDL_GetError());
        SDL_DestroyWindow(ex5_win);
        ex5_win = NULL;
        return;
    }
    ex5_w = w;
    ex5_h = h;
    error_report("ex5-win: window created %dx%d", w, h);

    /* EX5: give gfxstream the window so DisplayVk can create a VkSurfaceKHR /
     * VkSwapchainKHR and present directly (Vulkan native swapchain path).  The
     * backend creates its own child HWND inside this one.  Resolved through
     * GetProcAddress to avoid adding a new import to the QEMU binary. */
    if (getenv("QEMU_EX5_VK")) {
        SDL_SysWMinfo wm;
        SDL_VERSION(&wm.version);
        if (SDL_GetWindowWMInfo(ex5_win, &wm)) {
#ifdef _WIN32
            HWND hwnd = wm.info.win.window;
            HMODULE gm = GetModuleHandleA("gfxstream_backend.dll");
            typedef void (*Ex5SetupWindowFn)(void *, int, int, int, int, int, int);
            Ex5SetupWindowFn fn = NULL;

            if (gm) {
                fn = (Ex5SetupWindowFn)(void *)GetProcAddress(gm,
                                                              "gfxstream_backend_setup_window");
            }
            if (fn) {
                fn((void *)hwnd, 0, 0, w, h, w, h);
                error_report("ex5-win: gfxstream surface bound hwnd=%p (%dx%d)",
                             (void *)hwnd, w, h);
            } else {
                error_report("ex5-win: gfxstream_backend_setup_window not available");
            }
#else
            error_report("ex5-win: QEMU_EX5_VK only implemented for win32");
#endif
        } else {
            error_report("ex5-win: SDL_GetWindowWMInfo failed: %s", SDL_GetError());
        }
    }
}

static void ex5_win_resize(int w, int h)
{
    SDL_SetWindowSize(ex5_win, w, h);
    if (ex5_tex) {
        SDL_DestroyTexture(ex5_tex);
        ex5_tex = NULL;
    }
    ex5_w = w;
    ex5_h = h;
}

static void ex5_win_pump(void)
{
    SDL_Event ev;

    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
        case SDL_QUIT:
            qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
            break;
        default:
            break;
        }
    }
}

/* called on the main thread (console refresh timer) */
void ex5_win_present(DisplaySurface *ds)
{
    int w, h;

    if (!getenv("QEMU_EX5_WIN")) {
        return;
    }
    if (!ex5_on) {
        if (SDL_Init(SDL_INIT_VIDEO) != 0) {
            error_report("ex5-win: SDL_Init failed: %s", SDL_GetError());
            return;
        }
        ex5_on = true;
    }
    if (!ds || !surface_data(ds)) {
        ex5_win_pump();
        return;
    }
    w = surface_width(ds);
    h = surface_height(ds);
    if (w <= 0 || h <= 0) {
        return;
    }
    if (!ex5_win) {
        ex5_win_create(w, h);
        if (!ex5_win) {
            return;
        }
    } else if (w != ex5_w || h != ex5_h) {
        ex5_win_resize(w, h);
    }
    if (!ex5_tex) {
        ex5_tex = SDL_CreateTexture(ex5_ren, SDL_PIXELFORMAT_ARGB8888,
                                    SDL_TEXTUREACCESS_STREAMING, w, h);
        if (!ex5_tex) {
            error_report("ex5-win: SDL_CreateTexture failed: %s", SDL_GetError());
            return;
        }
    }
    int64_t ex5_t0 = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    if (SDL_UpdateTexture(ex5_tex, NULL, surface_data(ds), surface_stride(ds)) != 0) {
        return;
    }
    SDL_RenderClear(ex5_ren);
    SDL_RenderCopy(ex5_ren, ex5_tex, NULL, NULL);
    SDL_RenderPresent(ex5_ren);
    {
        static unsigned cnt;
        static int64_t acc, last_report;
        static double sum_ms;
        int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        sum_ms += (double)(now - ex5_t0);
        cnt++;
        if (last_report == 0) {
            last_report = now;
        }
        if (cnt % 40 == 0) {
            error_report("ex5-win: present n=%u render_avg=%.2fms interval=%.1fms host_fps=%.1f",
                         cnt, sum_ms / 40.0,
                         (double)(now - last_report) / 40.0,
                         40000.0 / (double)(now - last_report));
            sum_ms = 0;
            last_report = now;
        }
    }
    ex5_win_pump();
}

void ex5_win_cleanup(void)
{
    if (ex5_tex) {
        SDL_DestroyTexture(ex5_tex);
        ex5_tex = NULL;
    }
    if (ex5_ren) {
        SDL_DestroyRenderer(ex5_ren);
        ex5_ren = NULL;
    }
    if (ex5_win) {
        SDL_DestroyWindow(ex5_win);
        ex5_win = NULL;
    }
    if (ex5_on) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        ex5_on = false;
    }
}
