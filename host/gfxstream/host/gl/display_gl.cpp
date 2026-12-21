// Copyright (C) 2022 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "display_gl.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "OpenGLESDispatch/DispatchTables.h"
#include "OpenGLESDispatch/EGLDispatch.h"
#include "color_buffer_gl.h"
#include "display_surface_gl.h"
#include "emulation_gl.h"
#include "gfxstream/common/logging.h"
#include "gfxstream/host/display_operations.h"
#include "gfxstream/host/p0_layer_sink.h"
#include "texture_draw.h"

namespace gfxstream {

static const char* p0LogDir() {
    const char* d = getenv("WSAREBUILD_LOG_DIR");
    return (d && *d) ? d : "log";
}

static std::string p0LogPath(const char* name) {
    return std::string(p0LogDir()) + "/" + name;
}
namespace host {
namespace gl {
namespace {

std::shared_future<void> getCompletedFuture() {
    std::shared_future<void> completedFuture =
        std::async(std::launch::deferred, [] {}).share();
    completedFuture.wait();
    return completedFuture;
}

/* P0 present instrumentation (env P0_PRESENT_LOG=1): counts actual
 * DisplayGl::post executions (Windows window presents via eglSwapBuffers)
 * and SwapBuffers durations, printed once per second to stderr.
 * Lets us compare host-side on-screen present rate against guest-side
 * fence/framestats rates to detect dropped or duplicated frames. */
bool p0PresentLogEnabled() {
    static const bool enabled = getenv("P0_PRESENT_LOG") != nullptr;
    return enabled;
}

std::atomic<unsigned long long> g_p0PresentCount{0};
std::atomic<long long> g_p0PresentGapSumNs{0};
std::atomic<unsigned long long> g_p0PresentGapCount{0};
std::atomic<long long> g_p0LastPresentNs{0};
std::atomic<long long> g_p0SwapSumUs{0};
std::atomic<long long> g_p0SwapMaxUs{0};
std::atomic<unsigned long long> g_p0SwapCount{0};
std::atomic<bool> g_p0PresentThreadStarted{false};

void p0PresentThread() {
    unsigned long long prev = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        unsigned long long cur = g_p0PresentCount.load();
        double rate = (double)(cur - prev);
        prev = cur;
        long long gapSum = g_p0PresentGapSumNs.exchange(0);
        unsigned long long gapCnt = g_p0PresentGapCount.exchange(0);
        double gapMs = gapCnt ? (double)gapSum / (double)gapCnt / 1e6 : 0.0;
        long long swapSum = g_p0SwapSumUs.exchange(0);
        long long swapMax = g_p0SwapMaxUs.exchange(0);
        unsigned long long swapCnt = g_p0SwapCount.exchange(0);
        double swapAvgUs = swapCnt ? (double)swapSum / (double)swapCnt : 0.0;
        fprintf(stderr,
                "[p0-present] disp=0 guest=0 presents/s=%.1f gap_avg=%.2fms swap_avg=%.1fus swap_max=%lldus "
                "total=%llu\n",
                rate, gapMs, swapAvgUs, swapMax, cur);
        fflush(stderr);
    }
}

void p0PresentTick(long long swapUs) {
    g_p0PresentCount.fetch_add(1);
    auto nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                     std::chrono::steady_clock::now().time_since_epoch())
                     .count();
    long long last = g_p0LastPresentNs.exchange(nowNs);
    if (last && nowNs > last && (nowNs - last) < 100 * 1000LL * 1000LL) {
        g_p0PresentGapSumNs.fetch_add(nowNs - last);
        g_p0PresentGapCount.fetch_add(1);
    }
    g_p0SwapSumUs.fetch_add(swapUs);
    g_p0SwapCount.fetch_add(1);
    long long curMax = g_p0SwapMaxUs.load();
    while (swapUs > curMax &&
           !g_p0SwapMaxUs.compare_exchange_weak(curMax, swapUs)) {
    }
    if (!g_p0PresentThreadStarted.exchange(true)) {
        std::thread(p0PresentThread).detach();
    }
}

}  // namespace

std::shared_future<void> DisplayGl::post(const Post& post) {
    const auto* surface = getBoundSurface();
    if (!surface) {
        return getCompletedFuture();
    }
    if (post.layers.empty()) {
        clear();
        return getCompletedFuture();
    }
    const auto* surfaceGl = static_cast<const DisplaySurfaceGl*>(surface->getImpl());

    bool hasDrawLayer = false;
    for (const PostLayer& layer : post.layers) {
        if (!layer.colorBuffer) continue;
        auto cbGl = layer.colorBuffer->getColorBufferGl();
        if (!cbGl) continue;

        if (layer.layerOptions) {
            if (!hasDrawLayer) {
                mTextureDraw->prepareForDrawLayer();
                hasDrawLayer = true;
            }
            cbGl->postLayer(*layer.layerOptions, post.frameWidth, post.frameHeight,
                            post.colorTransform);
        } else if (layer.overlayOptions) {
            if (hasDrawLayer) {
                GFXSTREAM_ERROR("Cannot mix colorBuffer.postLayer with postWithOverlay!");
            }

            cbGl->postViewportScaledWithOverlay(
                layer.overlayOptions->rotation, layer.overlayOptions->dx, layer.overlayOptions->dy,
                layer.overlayOptions->scaleX, layer.overlayOptions->scaleY, layer.colorTransform);
        }
    }
    if (hasDrawLayer) {
        mTextureDraw->cleanupForDrawLayer();
    }
    /* TK-S4-D: deferred main-display capture, dumped pre-swap while the
     * composed frame is still in the bound default framebuffer.
     * post.frameWidth/Height are 0 on this path (measured), so fall back
     * to the viewport size set at surface setup. */
    mP0MainPostCount.fetch_add(1); /* §48: reveal gate's main-frame clock */
    p0MainCaptureIfPending(post.frameWidth ? post.frameWidth : (uint32_t)mViewportWidth,
                           post.frameHeight ? post.frameHeight : (uint32_t)mViewportHeight);
    p0StoreLastMainFrame(post.frameWidth ? post.frameWidth : (uint32_t)mViewportWidth,
                         post.frameHeight ? post.frameHeight : (uint32_t)mViewportHeight);
    if (p0PresentLogEnabled()) {
        auto p0t0 = std::chrono::steady_clock::now();
        s_egl.eglSwapBuffers(surfaceGl->mDisplay, surfaceGl->mSurface);
        auto p0t1 = std::chrono::steady_clock::now();
        long long swapUs = (long long)std::chrono::duration_cast<
                               std::chrono::microseconds>(p0t1 - p0t0)
                               .count();
        p0PresentTick(swapUs);
    } else {
        s_egl.eglSwapBuffers(surfaceGl->mDisplay, surfaceGl->mSurface);
    }
    {
        /* Per-frame main-swap timestamp (env P0_PRESENT_TIMING=1):
         * cadence comparison against external enq/paintcall series. */
        static const bool s_swap0Timing = getenv("P0_PRESENT_TIMING") != nullptr;
        if (s_swap0Timing) {
            long long tms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            fprintf(stderr, "[p0-swap0] t=%lld\n", tms);
            fflush(stderr);
        }
    }

    /* P0 M1.2: same composed texture, cropped per app window. No readback. */
    p0PresentWindows(post);

    return getCompletedFuture();
}

/* ---- P0 M1.2: per-app windows --------------------------------------------
 * The composed frame already lives in a GPU texture (CompositorGl renders all
 * layers into targetCbGl->getTexture(), and the main window just draws that
 * texture as one quad).  A per-app window is therefore nothing but the same
 * texture drawn with a different source crop into another window surface that
 * shares this context.  No glReadPixels, no onPost memcpy, no GDI. */
namespace {

bool p0M1LogEnabled() {
    static const bool enabled = getenv("P0_M1_LOG") != nullptr;
    return enabled;
}

typedef EGLBoolean (*P0SwapIntervalFn)(EGLDisplay display, EGLint interval);

P0SwapIntervalFn p0SwapIntervalFn() {
    static P0SwapIntervalFn fn =
        (P0SwapIntervalFn)s_egl.eglGetProcAddress("eglSwapInterval");
    return fn;
}

#ifdef _WIN32
/* In desktop-WGL mode the translator EGL does not implement
 * eglSwapInterval (getProcAddress returns null), and its
 * WinSurface::onMakeCurrent sets wglSwapInterval(0) on the first
 * makeCurrent of every window surface.  To pace a multi-display
 * surface to vsync we must therefore call the real
 * wglSwapIntervalEXT after binding, and read it back with
 * wglGetSwapIntervalEXT so the applied interval is observable. */
typedef BOOL(WINAPI* P0WglSwapIntervalExtFn)(int);
typedef int(WINAPI* P0WglGetSwapIntervalExtFn)(void);
typedef void*(WINAPI* P0WglGetProcAddressFn)(const char*);

P0WglSwapIntervalExtFn p0WglSwapIntervalExtFn() {
    static P0WglSwapIntervalExtFn fn = []() -> P0WglSwapIntervalExtFn {
        HMODULE gl = LoadLibraryA("opengl32.dll");
        if (!gl) return nullptr;
        auto getProc = (P0WglGetProcAddressFn)(void*)GetProcAddress(gl, "wglGetProcAddress");
        if (!getProc) return nullptr;
        return (P0WglSwapIntervalExtFn)(void*)getProc("wglSwapIntervalEXT");
    }();
    return fn;
}

P0WglGetSwapIntervalExtFn p0WglGetSwapIntervalExtFn() {
    static P0WglGetSwapIntervalExtFn fn = []() -> P0WglGetSwapIntervalExtFn {
        HMODULE gl = LoadLibraryA("opengl32.dll");
        if (!gl) return nullptr;
        auto getProc = (P0WglGetProcAddressFn)(void*)GetProcAddress(gl, "wglGetProcAddress");
        if (!getProc) return nullptr;
        return (P0WglGetSwapIntervalExtFn)(void*)getProc("wglGetSwapIntervalEXT");
    }();
    return fn;
}
#endif

/* Set the swap interval for the currently bound multi-display context
 * through whichever path the active backend implements; readback is
 * reported via wglGetSwapIntervalEXT when available (-999 otherwise). */
bool p0SetMultiSwapInterval(EGLDisplay display, int interval, int* readback) {
    bool ok = false;
    *readback = -999;
    if (auto* eglFn = p0SwapIntervalFn()) {
        if (eglFn(display, interval) == EGL_TRUE) ok = true;
    }
#ifdef _WIN32
    if (auto* wglFn = p0WglSwapIntervalExtFn()) {
        if (wglFn(interval)) ok = true;
    }
    if (auto* getFn = p0WglGetSwapIntervalExtFn()) {
        *readback = getFn();
    }
#endif
    return ok;
}

/* Diagnostic only (P0_M1_PNG=1): read back our own window surface once and dump
 * a 24-bit BMP.  Reads the EGL back buffer inside the render thread, so it never
 * touches DWM/GDI (the GDI path is what crashed nvoglv64 before). */
static void p0WriteBmpFromRgba(const char* path, int w, int h, const unsigned char* px) {
    if (!path || w <= 0 || h <= 0 || !px) return;
    const size_t stride = ((size_t)w * 3 + 3) & ~(size_t)3;
    FILE* f = fopen(path, "wb");
    if (!f) return;
    unsigned char hdr[54] = {0};
    const uint32_t imgSize = (uint32_t)(stride * h);
    hdr[0] = 'B'; hdr[1] = 'M';
    uint32_t fileSize = 54 + imgSize;
    memcpy(hdr + 2, &fileSize, 4);
    uint32_t off = 54;
    memcpy(hdr + 10, &off, 4);
    uint32_t ihs = 40;
    memcpy(hdr + 14, &ihs, 4);
    int32_t ww = w, hh = h;
    memcpy(hdr + 18, &ww, 4);
    memcpy(hdr + 22, &hh, 4);
    uint16_t planes = 1, bpp = 24;
    memcpy(hdr + 26, &planes, 2);
    memcpy(hdr + 28, &bpp, 2);
    memcpy(hdr + 34, &imgSize, 4);
    fwrite(hdr, 1, 54, f);
    std::vector<unsigned char> row(stride, 0);
    for (int y = 0; y < h; ++y) {
        const unsigned char* src = px + (size_t)y * w * 4;
        for (int x = 0; x < w; ++x) {
            row[(size_t)x * 3 + 0] = src[(size_t)x * 4 + 2];
            row[(size_t)x * 3 + 1] = src[(size_t)x * 4 + 1];
            row[(size_t)x * 3 + 2] = src[(size_t)x * 4 + 0];
        }
        fwrite(row.data(), 1, stride, f);
    }
    fclose(f);
}

void p0DumpWindowBmp(const char* path, int w, int h) {
    if (w <= 0 || h <= 0) return;
    std::vector<unsigned char> px((size_t)w * h * 4);
    s_gles2.glPixelStorei(GL_PACK_ALIGNMENT, 1);
    s_gles2.glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    p0WriteBmpFromRgba(path, w, h, px.data());
}

/* §42: RGBA bottom-up pixels (glReadPixels layout) -> 32bpp HBITMAP with
 * the same bottom-up row order (positive height). Caller owns the bitmap. */
static HBITMAP p0HBitmapFromRgbaBottomUp(const unsigned char* px, int w, int h) {
    if (!px || w <= 0 || h <= 0) return nullptr;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC screen = GetDC(nullptr);
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (!bmp || !bits) return nullptr;
    uint32_t* dst = (uint32_t*)bits;
    const uint32_t* src = (const uint32_t*)px;
    const long n = (long)w * (long)h;
    for (long i = 0; i < n; ++i) {
        const uint32_t p = src[i]; /* LE bytes R,G,B,A */
        dst[i] = (p & 0xFF00FF00u) | ((p & 0x000000FFu) << 16) | ((p & 0x00FF0000u) >> 16) | 0xFF000000u;
    }
    return bmp;
}

bool p0M1PngEnabled() {
    static const bool enabled = getenv("P0_M1_PNG") != nullptr;
    return enabled;
}

/* One-shot diagnostic (P0_M1_LOG=1): dump the EGL objects and GL state the
 * first small-window draw runs with, so a wrong surface/framebuffer can be told
 * apart from a wrong crop without relying on a screenshot. */
bool p0DiagDone = false;

/* Only dump a window image once it has presented steadily.  Frame 0 is a
 * splash / partially composed image; 180 frames in, after the app has scrolled,
 * the list is fully laid out and carries text -- which is the only reliable way
 * to tell upright from upside down. */
constexpr uint64_t kP0DumpFrame = 600;

/* On-demand capture series: while this file exists, every composed frame is
 * written to m1-full-%03d.bmp, up to kP0SeriesFrames, then the request is
 * removed.  A single-frame trigger can never land on a transient animation
 * frame (shade drag, Recents), which is exactly where the app used to flash. */
static std::string p0DumpRequestPath() { return p0LogPath("m1-dump.req"); }
constexpr int kP0SeriesFrames = 90;

int p0DumpSeries() {
    static bool active = false;
    static int idx = 0;
    if (!active) {
        FILE* f = fopen(p0DumpRequestPath().c_str(), "rb");
        if (!f) return -1;
        fclose(f);
        active = true;
        idx = 0;
    }
    if (idx >= kP0SeriesFrames) {
        ::remove(p0DumpRequestPath().c_str());
        active = false;
        return -1;
    }
    return idx++;
}

/* Set when a small window has been dumped, so the next frame also dumps the
 * whole composed frame.  With both images we can measure the alignment error
 * numerically instead of judging it by eye. */
std::atomic<bool> p0WantFullDump{false};

}  // namespace

void DisplayGl::p0SetEmulation(EmulationGl* emulation) {
    std::lock_guard<std::mutex> lk(mP0Mx);
    mP0Emulation = emulation;
}

void DisplayGl::p0WindowAdd(uintptr_t hwnd, uint32_t width, uint32_t height,
                            const float crop[4]) {
    if (!hwnd || !width || !height) return;
    std::lock_guard<std::mutex> lk(mP0Mx);
    for (P0WindowTarget& t : mP0Windows) {
        if (t.hwnd != hwnd) continue;
        t.width = width;
        t.height = height;
        if (crop) memcpy(t.crop, crop, sizeof(t.crop));
        /* Surface size is fixed at creation; a resize needs a new surface. */
        if (t.surface && (t.surface->getWidth() != width || t.surface->getHeight() != height)) {
            t.surface.reset();
        }
        return;
    }
    P0WindowTarget t;
    t.hwnd = hwnd;
    t.width = width;
    t.height = height;
    if (crop) memcpy(t.crop, crop, sizeof(t.crop));
    mP0Windows.push_back(std::move(t));
    if (p0M1LogEnabled()) {
        fprintf(stderr, "[p0-m1] win add hwnd=%llx %ux%u crop=%.4f,%.4f,%.4f,%.4f\n",
                (unsigned long long)hwnd, width, height, t.crop[0], t.crop[1], t.crop[2],
                t.crop[3]);
        fflush(stderr);
    }
}

void DisplayGl::p0WindowUpdate(uintptr_t hwnd, const float crop[4]) {
    if (!hwnd || !crop) return;
    std::lock_guard<std::mutex> lk(mP0Mx);
    for (P0WindowTarget& t : mP0Windows) {
        if (t.hwnd != hwnd) continue;
        memcpy(t.crop, crop, sizeof(t.crop));
        return;
    }
}

void DisplayGl::p0WindowRemove(uintptr_t hwnd) {
    if (!hwnd) return;
    std::lock_guard<std::mutex> lk(mP0Mx);
    for (size_t i = 0; i < mP0Windows.size(); ++i) {
        if (mP0Windows[i].hwnd != hwnd) continue;
        if (p0M1LogEnabled()) {
            fprintf(stderr, "[p0-m1] win remove hwnd=%llx presented=%llu\n",
                    (unsigned long long)hwnd,
                    (unsigned long long)mP0Windows[i].presented);
            fflush(stderr);
        }
        mP0Windows.erase(mP0Windows.begin() + i);
        return;
    }
}

void DisplayGl::p0WindowClear() {
    std::lock_guard<std::mutex> lk(mP0Mx);
    mP0Windows.clear();
}

/* M4 route B: draw one physical display's composed color buffer whole into
 * that display's window.  This is the stock post primitive (one cb texture,
 * one drawLayer quad) targeted at the display's own window surface -- not a
 * crop of the main frame and not a layer replay.  Runs on the post thread
 * with the main window context bound; the main context/surface/viewport are
 * restored exactly as found (a failed restore is the hard flicker signal). */
/* Portrait adaptation: the single transform lookup from the host visible
 * rotation (clockwise 90-degree steps applied to the visible image) to the
 * TextureDraw/HWC enum. Rotation 0 is the historical FLIP_V quad; composing
 * that with HAL rotation bits gives:
 *   0   -> FLIP_V          (landscape, unchanged baseline)
 *   90  -> FLIP_V_ROT_90
 *   180 -> FLIP_H
 *   270 -> FLIP_H_ROT_90
 * Used by both the live paint path and on-demand capture so they can never
 * disagree. */
static hwc_transform_t p0MultiTransformForRot(int rot) {
    static const hwc_transform_t kTable[4] = {
        HWC_TRANSFORM_FLIP_V,         /* 0   : landscape baseline */
        HWC_TRANSFORM_FLIP_H_ROT_90,  /* 90  : rotate visible image clockwise 90 */
        HWC_TRANSFORM_FLIP_H,         /* 180 */
        HWC_TRANSFORM_FLIP_V_ROT_90,  /* 270 : rotate visible image clockwise 270 */
    };
    return kTable[((rot % 4) + 4) % 4];
}

/* Free-size host window: fit the rotated guest frame inside the current GL
 * child preserving aspect (letterbox) instead of stretching it.  For a 1:1
 * window this returns the full window rect. P0_MULTI_NO_LETTERBOX=1 opts
 * back into the old stretch behavior for A/B diagnosis. */
static void p0MultiLetterbox(int rot, int cbWidth, int cbHeight, int winW, int winH,
                             int* outX, int* outY, int* outW, int* outH) {
    int dstX = 0, dstY = 0, dstW = winW, dstH = winH;
    static const bool s_noLetterbox = getenv("P0_MULTI_NO_LETTERBOX") != nullptr;
    if (!s_noLetterbox) {
        const double srcW = (rot & 1) ? (double)cbHeight : (double)cbWidth;
        const double srcH = (rot & 1) ? (double)cbWidth : (double)cbHeight;
        if (srcW > 0.0 && srcH > 0.0 && winW > 0 && winH > 0) {
            const double sx = (double)winW / srcW;
            const double sy = (double)winH / srcH;
            const double sc = sx < sy ? sx : sy;
            dstW = (int)(srcW * sc + 0.5);
            dstH = (int)(srcH * sc + 0.5);
            if (dstW < 1) dstW = 1;
            if (dstH < 1) dstH = 1;
            if (dstW > winW) dstW = winW;
            if (dstH > winH) dstH = winH;
            dstX = (winW - dstW) / 2;
            dstY = (winH - dstH) / 2;
        }
    }
    *outX = dstX;
    *outY = dstY;
    *outW = dstW;
    *outH = dstH;
}

bool DisplayGl::p0PaintMultiDisplay(uintptr_t hwnd, uint32_t width, uint32_t height, GLuint tex,
                                    int cbWidth, int cbHeight, int rotation) {
    if (!hwnd || !tex || cbWidth <= 0 || cbHeight <= 0) return false;
    rotation = ((rotation % 4) + 4) % 4;
    auto p0t0 = std::chrono::steady_clock::now();
    auto p0tBind = p0t0;
    auto p0tDraw = p0t0;
    /* Defense in depth: never create a surface from a garbage size (a
     * 3670072x0 "pose" created a screen-spanning window and wedged the UI
     * thread in surface creation on 2026-12-12). */
    if (width < 16 || width > 4096 || height < 16 || height > 4096) return false;
    const auto* mainSurface = getBoundSurface();
    if (!mainSurface) return false;
    const auto* mainGl = static_cast<const DisplaySurfaceGl*>(mainSurface->getImpl());
    if (!mainGl) return false;

    std::lock_guard<std::mutex> lk(mP0Mx);
    P0MultiTarget* t = nullptr;
    for (P0MultiTarget& c : mP0MultiWindows) {
        if (c.hwnd == hwnd) { t = &c; break; }
    }
    if (!t) {
        P0MultiTarget nt;
        nt.hwnd = hwnd;
        nt.width = width;
        nt.height = height;
        mP0MultiWindows.push_back(std::move(nt));
        t = &mP0MultiWindows.back();
    }
    if (t->width != width || t->height != height) {
        /* Surface size is fixed at creation; a size change needs a new one. */
        t->width = width;
        t->height = height;
        t->surface.reset();
        t->attempts = 0;
    }
    if (t->rot != rotation) {
        /* Transform changed: rebuild the window surface so the next swap
         * presents the new orientation cleanly (same rule as a resize).
         * Keep lastTex/dims so capture keeps working from the last frame. */
        fprintf(stderr, "[p0-multi] rotation hwnd=%llx %d->%d\n",
                (unsigned long long)hwnd, t->rot, rotation);
        fflush(stderr);
        t->rot = rotation;
        t->surface.reset();
        t->attempts = 0;
    }
    bool fresh = false;
    if (!t->surface) {
        if (t->attempts >= 3) return false;
        ++t->attempts;
        if (!mP0Emulation) return false;
        t->surface = mP0Emulation->createWindowSurface(width, height,
                                                       (EGLNativeWindowType)hwnd);
        if (!t->surface) {
            fprintf(stderr, "[p0-multi] surface create failed hwnd=%llx %ux%u attempt=%u\n",
                    (unsigned long long)hwnd, width, height, t->attempts);
            fflush(stderr);
            return false;
        }
        fresh = true;
    }
    const auto* sg = static_cast<const DisplaySurfaceGl*>(t->surface->getImpl());
    if (!sg) return false;
    /* D: bind through this surface's ContextHelper (stack-based
     * setup/teardown, the same mechanism every other shared-context
     * user goes through) instead of a raw bindContext().  The helper
     * saves and restores the previously current context/surfaces. */
    ContextHelper* helper = sg->getContextHelper();
    if (!helper || !helper->setupContext()) return false;
    p0tBind = std::chrono::steady_clock::now();
    if (fresh) {
        /* A: pace this display's swaps to vsync (interval 1, env
         * P0_MULTI_SWAPINT overrides) instead of the translator's
         * default 0, so the driver flip queue cannot accumulate
         * frames behind DWM.  Must run after the bind: the WGL
         * translator sets wglSwapInterval(0) on first makeCurrent. */
        static const int s_swapInt =
            getenv("P0_MULTI_SWAPINT") ? atoi(getenv("P0_MULTI_SWAPINT")) : 1;
        int readback = -999;
        const bool ok = p0SetMultiSwapInterval(sg->mDisplay, s_swapInt, &readback);
        fprintf(stderr,
                "[p0-multi] surface created hwnd=%llx %ux%u swapint_req=%d ok=%d readback=%d\n",
                (unsigned long long)hwnd, width, height, s_swapInt, ok ? 1 : 0, readback);
        fflush(stderr);
    }

    s_gles2.glBindFramebuffer(GL_FRAMEBUFFER, 0);
    s_gles2.glDisable(GL_SCISSOR_TEST);
    s_gles2.glViewport(0, 0, (GLsizei)t->width, (GLsizei)t->height);
    s_gles2.glClearColor(0.05f, 0.05f, 0.07f, 1.0f);
    s_gles2.glClear(GL_COLOR_BUFFER_BIT);

    ComposeLayer lc;
    memset(&lc, 0, sizeof(lc));
    lc.composeMode = HWC2_COMPOSITION_DEVICE;
    lc.blendMode = HWC2_BLEND_MODE_NONE;
    lc.alpha = 1.0f;
    /* The cb texture is GL-oriented; the received frame must be flipped once
     * (P0_MULTI_NO_FLIP=1 selects the unflipped quad for A/B). */
    lc.transform = p0MultiTransformForRot(t->rot);
    {
        int dx = 0, dy = 0, dw = 0, dh = 0;
        p0MultiLetterbox(t->rot, cbWidth, cbHeight, (int)t->width, (int)t->height,
                         &dx, &dy, &dw, &dh);
        lc.displayFrame.left = dx;
        lc.displayFrame.top = dy;
        lc.displayFrame.right = dx + dw;
        lc.displayFrame.bottom = dy + dh;
    }
    lc.crop.left = 0.0f;
    lc.crop.top = 0.0f;
    lc.crop.right = (float)cbWidth;
    lc.crop.bottom = (float)cbHeight;
    mTextureDraw->drawLayer(lc, (int)t->width, (int)t->height, cbWidth, cbHeight, tex,
                            std::nullopt);
    mTextureDraw->cleanupForDrawLayer();
    t->lastTex = tex;
    t->lastCbW = cbWidth;
    t->lastCbH = cbHeight;
    p0tDraw = std::chrono::steady_clock::now();

    if (p0M1LogEnabled() && t->presented == 30 && getenv("P0_MULTI_DUMP")) {
        p0DumpWindowBmp(p0LogPath("multi-disp.bmp").c_str(),
                        (int)t->width, (int)t->height);
    }
    s_egl.eglSwapBuffers(sg->mDisplay, sg->mSurface);
    const uint64_t n = ++t->presented;
    {
        /* Per-frame present timing for the 1024-wide display (env
         * P0_PRESENT_TIMING=1): host steady-clock ms after swap, used
         * to check whether burst-tail frames present late. */
        static const bool s_presTiming = getenv("P0_PRESENT_TIMING") != nullptr;
        if (s_presTiming && (t->width == 1024 || t->width == 800)) {
            auto p0t1 = std::chrono::steady_clock::now();
            long long tms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                p0t1.time_since_epoch()).count();
            long long bindUs = (long long)std::chrono::duration_cast<std::chrono::microseconds>(
                p0tBind - p0t0).count();
            long long drawUs = (long long)std::chrono::duration_cast<std::chrono::microseconds>(
                p0tDraw - p0tBind).count();
            long long swapUs = (long long)std::chrono::duration_cast<std::chrono::microseconds>(
                p0t1 - p0tDraw).count();
            fprintf(stderr, "[p0-present7] t=%lld w=%u n=%llu bind=%lld draw=%lld swap=%lld\n",
                    tms, t->width, (unsigned long long)n, bindUs, drawUs, swapUs);
            fflush(stderr);
        }
    }
    if (n == 1 || (p0M1LogEnabled() && (n % 600) == 0)) {
        fprintf(stderr,
                "[p0-multi] paint hwnd=%llx %ux%u tex=%u cb=%dx%d n=%llu\n",
                (unsigned long long)hwnd, t->width, t->height, tex, cbWidth, cbHeight,
                (unsigned long long)n);
        fflush(stderr);
    }

    /* Hand the frame back to the main post exactly as found: helper
     * teardown restores the saved context, then verify and fall back
     * to an explicit main-surface restore.  The fallback matters on
     * WGL, where eglGetCurrentSurface may answer EGL_NO_SURFACE and a
     * NO_SURFACE restore would leave the main post drawing nowhere. */
    helper->teardownContext();
    if (s_egl.eglGetCurrentContext() != mainGl->getContextForShareContext() ||
        s_egl.eglGetCurrentSurface(EGL_DRAW) != mainGl->mSurface) {
        if (!s_egl.eglMakeCurrent(mainGl->mDisplay, mainGl->mSurface, mainGl->mSurface,
                                  mainGl->getContextForShareContext())) {
            fprintf(stderr, "[p0-multi] restore main context failed err=0x%x\n",
                    (unsigned)s_egl.eglGetError());
            fflush(stderr);
            return false;
        }
    }
    s_gles2.glBindFramebuffer(GL_FRAMEBUFFER, 0);
    s_gles2.glViewport(0, 0, mViewportWidth, mViewportHeight);
    return true;
}

void DisplayGl::p0MainCaptureIfPending(uint32_t frameW, uint32_t frameH)
{
    std::string path;
    bool wantPx = false;
    {
        std::lock_guard<std::mutex> lk(mP0Mx);
        if (mP0MainCapPath.empty() && !mP0MainCapWantPixels) return;
        path = mP0MainCapPath;
        wantPx = mP0MainCapWantPixels;
    }
    /* Called from post() pre-swap: default FB is the bound main surface
     * with the composed frame already drawn (same readback point as the
     * M1 diagnostic dumps). §42: read back once; serve the file dump
     * and/or the in-process pixel stash for the bitmap variant. */
    bool existed = false;
    {
        std::vector<unsigned char> px((size_t)frameW * frameH * 4);
        s_gles2.glPixelStorei(GL_PACK_ALIGNMENT, 1);
        s_gles2.glReadPixels(0, 0, (GLsizei)frameW, (GLsizei)frameH, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        if (!path.empty()) {
            p0WriteBmpFromRgba(path.c_str(), (int)frameW, (int)frameH, px.data());
            if (FILE* probe = fopen(path.c_str(), "rb")) { fclose(probe); existed = true; }
        } else {
            existed = true;
        }
        if (wantPx) {
            std::lock_guard<std::mutex> lk(mP0Mx);
            mP0MainCapPx = std::move(px);
            mP0MainCapW = (int)frameW;
            mP0MainCapH = (int)frameH;
        }
    }
    fprintf(stderr, "[p0-cap] main dump path=%s %ux%u existed=%d\n", path.c_str(), frameW, frameH,
            (int)existed);
    fflush(stderr);
    {
        std::lock_guard<std::mutex> lk(mP0Mx);
        mP0MainCapPath.clear();
        mP0MainCapWantPixels = false;
        mP0MainCapOk = existed;
        if (mP0MainCapDone) SetEvent((HANDLE)mP0MainCapDone);
    }
}

/* P0-P2B: the periodic main-frame stash below used to do a full-surface
 * glReadPixels every 250ms unconditionally (8 MB at 1920x1080, and it forces
 * a GPU pipeline flush). Nothing consumes the stashed pixels until a capture
 * API is actually called (p0ctl screenshot / freeze thumbnail), so keep the
 * readback completely off until the first capture request enables it. */
static std::atomic<bool> g_p0CaptureStashEnabled{false};

void DisplayGl::p0StoreLastMainFrame(uint32_t frameW, uint32_t frameH)
{
    if (!frameW || !frameH) return;
    const int64_t nowMs = (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    /* §48: while QEMU's reveal gate wants presented-frame signatures,
     * read back every post (not just the 250ms storage cadence) and
     * fingerprint the frame being presented right now. */
    const bool wantSig = mP0SigWanted.load();
    if (!wantSig && !g_p0CaptureStashEnabled.load(std::memory_order_relaxed)) return;
    bool doStore = true;
    {
        std::lock_guard<std::mutex> lk(mP0Mx);
        if ((!mP0MainCapPath.empty() || mP0MainCapWantPixels) && !wantSig) return;  /* pending hook dumps this frame directly */
        if (mP0LastMainW == (int)frameW && mP0LastMainH == (int)frameH && !mP0LastMainPx.empty() &&
            nowMs - mP0LastStoreMs < 250) {
            doStore = false;
            if (!wantSig) return;
        }
    }
    std::vector<unsigned char> px((size_t)frameW * frameH * 4);
    s_gles2.glPixelStorei(GL_PACK_ALIGNMENT, 1);
    s_gles2.glReadPixels(0, 0, (GLsizei)frameW, (GLsizei)frameH, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    if (wantSig) {
        /* 32x18 luma grid; px rows are bottom-up (GL), grid row 0 = top. */
        std::vector<unsigned char> sig(32 * 18);
        double sum = 0;
        for (int gy = 0; gy < 18; ++gy) {
            int yFromBottom = (gy * 2 + 1) * (int)frameH / 36;
            int y = (int)frameH - 1 - yFromBottom;
            const unsigned char* row = px.data() + (size_t)y * (size_t)frameW * 4;
            for (int gx = 0; gx < 32; ++gx) {
                int x = (gx * 2 + 1) * (int)frameW / 64;
                const unsigned char* p = row + (size_t)x * 4;
                int luma = (299 * p[0] + 587 * p[1] + 114 * p[2]) / 1000;
                sig[gy * 32 + gx] = (unsigned char)luma;
                sum += luma;
            }
        }
        std::lock_guard<std::mutex> lk(mP0Mx);
        mP0Sig = sig;
        mP0SigMean = (float)(sum / (32 * 18));
        mP0SigCounter = mP0MainPostCount.load();
    }
    if (!doStore) return;
    std::lock_guard<std::mutex> lk(mP0Mx);
    mP0LastMainPx = std::move(px);
    mP0LastMainW = (int)frameW;
    mP0LastMainH = (int)frameH;
    mP0LastStoreMs = nowMs;
}

bool DisplayGl::p0MainSigQuery(unsigned char* outSig576, float* outMean, int* outCounter)
{
    if (!outSig576 || !outMean || !outCounter) return false;
    std::lock_guard<std::mutex> lk(mP0Mx);
    if (mP0Sig.size() != 32 * 18) return false;
    std::memcpy(outSig576, mP0Sig.data(), mP0Sig.size());
    *outMean = mP0SigMean;
    *outCounter = mP0SigCounter;
    return true;
}

/* §42 core: deferred main capture shared by the BMP-file variant (legacy
 * CAPTURE) and the in-process bitmap variant (FREEZE_APP). When outPx is
 * set, pixels are returned instead of/in addition to any file write. */
bool DisplayGl::p0CaptureMain(const char* bmpPath)
{
    if (!bmpPath || !*bmpPath) return false;
    return p0CaptureMainCore(bmpPath, false, nullptr, nullptr, nullptr);
}

void* DisplayGl::p0CaptureMainBitmap()
{
    std::vector<unsigned char> px;
    int w = 0, h = 0;
    if (!p0CaptureMainCore(nullptr, true, &px, &w, &h)) return nullptr;
    return (void*)p0HBitmapFromRgbaBottomUp(px.data(), w, h);
}

bool DisplayGl::p0CaptureMainCore(const char* bmpPath, bool wantPixels,
                                  std::vector<unsigned char>* outPx, int* outW, int* outH)
{
    /* Deferred path (only route): wait for the next post() to dump
     * (pre-swap). Direct cross-thread redraws sampled black (EGLImage
     * attachment is per-context); see frame_buffer.cpp note. */
    /* A capture is actually in use: enable the periodic last-frame stash. */
    g_p0CaptureStashEnabled.store(true, std::memory_order_relaxed);
    HANDLE done = nullptr;
    {
        std::lock_guard<std::mutex> lk(this->mP0Mx);
        if (!this->mP0MainCapDone) {
            this->mP0MainCapDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!this->mP0MainCapDone) return false;
        }
        ResetEvent((HANDLE)this->mP0MainCapDone);
        this->mP0MainCapPath = bmpPath ? bmpPath : "";
        this->mP0MainCapWantPixels = wantPixels;
        this->mP0MainCapPx.clear();
        this->mP0MainCapW = this->mP0MainCapH = 0;
        this->mP0MainCapOk = false;
        done = (HANDLE)this->mP0MainCapDone;
    }
    /* 100ms hook window, then stored-frame fallback: a static screen
     * never posts again, and waiting the full 5s made every swap-out of
     * a static app (e.g. Settings) lag seconds while ticking apps (the
     * frame hook hits instantly) switched fast -- very asymmetric.
     * §37: 600ms was still paid on every static victim; the stored
     * frame (refreshed every 250ms on post) is at most ~450ms stale,
     * invisible for a freeze thumbnail.
     * §42: 200ms -> 100ms (same reasoning; staleness <=~350ms). */
    if (WaitForSingleObject(done, 100) != WAIT_OBJECT_0) {
        std::vector<unsigned char> px;
        int w = 0, h = 0;
        {
            std::lock_guard<std::mutex> lk(this->mP0Mx);
            this->mP0MainCapPath.clear();  /* abandon the deferred dump */
            this->mP0MainCapWantPixels = false;
            if (this->mP0LastMainW > 0 && this->mP0LastMainH > 0 && !this->mP0LastMainPx.empty()) {
                px = this->mP0LastMainPx;
                w = this->mP0LastMainW;
                h = this->mP0LastMainH;
            }
        }
        if (!px.empty()) {
            /* Static screen: no further post() arrived within the window.
             * Fall back to the last completed frame kept CPU-side. */
            if (outPx) {
                *outPx = std::move(px);
                *outW = w;
                *outH = h;
                return true;
            }
            p0WriteBmpFromRgba(bmpPath, w, h, px.data());
            FILE* probe = fopen(bmpPath, "rb");
            if (probe) {
                bool ok = false;
                if (fseek(probe, 0, SEEK_END) == 0 && ftell(probe) > 54) ok = true;
                fclose(probe);
                if (ok) {
                    fprintf(stderr, "[p0-cap] main dump from stored frame %ux%u\n", w, h);
                    fflush(stderr);
                    return true;
                }
            }
        }
        return false;
    }
    std::lock_guard<std::mutex> lk(this->mP0Mx);
    if (!this->mP0MainCapOk) return false;
    if (outPx) {
        if (this->mP0MainCapPx.empty()) return false;
        *outPx = this->mP0MainCapPx;
        *outW = this->mP0MainCapW;
        *outH = this->mP0MainCapH;
        return true;
    }
    return true;
}

/* §42: shared core -- replay the stored frame, read back into RGBA
 * pixels (bottom-up). File and HBITMAP variants wrap this. */
bool DisplayGl::p0CaptureMultiDisplay(uintptr_t hwnd, const char* bmpPath)
{
    if (!hwnd || !bmpPath) return false;
    std::vector<unsigned char> px;
    int w = 0, h = 0;
    if (!p0CaptureMultiPixels(hwnd, px, w, h)) return false;
    p0WriteBmpFromRgba(bmpPath, w, h, px.data());
    FILE* probe = fopen(bmpPath, "rb");
    if (!probe) return false;
    fseek(probe, 0, SEEK_END);
    long sz = ftell(probe);
    fclose(probe);
    return sz > 54;
}

void* DisplayGl::p0CaptureDisplayBitmap(uintptr_t hwnd)
{
    if (!hwnd) return nullptr;
    std::vector<unsigned char> px;
    int w = 0, h = 0;
    if (!p0CaptureMultiPixels(hwnd, px, w, h)) return nullptr;
    return (void*)p0HBitmapFromRgbaBottomUp(px.data(), w, h);
}

bool DisplayGl::p0CaptureMultiPixels(uintptr_t hwnd,
                                     std::vector<unsigned char>& outPx, int& outW, int& outH)
{
    std::lock_guard<std::mutex> lk(mP0Mx);
    P0MultiTarget* t = nullptr;
    for (P0MultiTarget& c : this->mP0MultiWindows) {
        if (c.hwnd == hwnd) { t = &c; break; }
    }
    if (!t || !t->surface || !t->lastTex || t->lastCbW <= 0 || t->lastCbH <= 0) return false;
    const auto* sg = static_cast<const DisplaySurfaceGl*>(t->surface->getImpl());
    if (!sg) return false;
    ContextHelper* helper = sg->getContextHelper();
    if (!helper || !helper->setupContext()) return false;
    /* Replay the stored frame exactly as paint does, read back, NO swap:
     * the next paint clears+redraws, so the back buffer touched here
     * never reaches the screen. */
    s_gles2.glBindFramebuffer(GL_FRAMEBUFFER, 0);
    s_gles2.glDisable(GL_SCISSOR_TEST);
    s_gles2.glViewport(0, 0, (GLsizei)t->width, (GLsizei)t->height);
    s_gles2.glClearColor(0.05f, 0.05f, 0.07f, 1.0f);
    s_gles2.glClear(GL_COLOR_BUFFER_BIT);
    ComposeLayer lc;
    memset(&lc, 0, sizeof(lc));
    lc.composeMode = HWC2_COMPOSITION_DEVICE;
    lc.blendMode = HWC2_BLEND_MODE_NONE;
    lc.alpha = 1.0f;
    lc.transform = p0MultiTransformForRot(t->rot);
    {
        int dx = 0, dy = 0, dw = 0, dh = 0;
        p0MultiLetterbox(t->rot, t->lastCbW, t->lastCbH, (int)t->width, (int)t->height,
                         &dx, &dy, &dw, &dh);
        lc.displayFrame.left = dx;
        lc.displayFrame.top = dy;
        lc.displayFrame.right = dx + dw;
        lc.displayFrame.bottom = dy + dh;
    }
    lc.crop.left = 0.0f;
    lc.crop.top = 0.0f;
    lc.crop.right = (float)t->lastCbW;
    lc.crop.bottom = (float)t->lastCbH;
    this->mTextureDraw->drawLayer(lc, (int)t->width, (int)t->height, t->lastCbW, t->lastCbH, t->lastTex,
                                  std::nullopt);
    this->mTextureDraw->cleanupForDrawLayer();
    outPx.assign((size_t)t->width * t->height * 4, 0);
    s_gles2.glPixelStorei(GL_PACK_ALIGNMENT, 1);
    s_gles2.glReadPixels(0, 0, (GLsizei)t->width, (GLsizei)t->height, GL_RGBA, GL_UNSIGNED_BYTE,
                         outPx.data());
    outW = (int)t->width;
    outH = (int)t->height;
    helper->teardownContext();
    return true;
}

bool DisplayGl::p0ResetMultiSurface(uintptr_t hwnd)
{
    if (!hwnd) return false;
    std::lock_guard<std::mutex> lk(mP0Mx);
    for (P0MultiTarget& c : mP0MultiWindows) {
        if (c.hwnd == hwnd) {
            c.surface.reset();
            c.attempts = 0;
            c.lastTex = 0;
            c.lastCbW = c.lastCbH = 0;
            fprintf(stderr, "[p0-multi] surface reset hwnd=%llx (reparent)\n", (unsigned long long)hwnd);
            fflush(stderr);
            return true;
        }
    }
    return false;
}

bool DisplayGl::p0SuspendMultiSurface(uintptr_t hwnd)
{
    if (!hwnd) return false;
    std::lock_guard<std::mutex> lk(mP0Mx);
    for (P0MultiTarget& c : mP0MultiWindows) {
        if (c.hwnd != hwnd) continue;
        if (c.surface) {
            c.surface.reset();
            fprintf(stderr, "[p0-multi] suspend surface hwnd=%llx (keep lastTex=%u %dx%d)\n",
                    (unsigned long long)hwnd, (unsigned)c.lastTex, c.lastCbW, c.lastCbH);
            fflush(stderr);
        }
        c.attempts = 0;
        return true;
    }
    return false;
}

bool DisplayGl::p0RepaintMultiDisplay(uintptr_t hwnd)
{
    if (!hwnd) return false;
    auto p0t0 = std::chrono::steady_clock::now();
    auto p0tBind = p0t0;
    auto p0tDraw = p0t0;
    const auto* mainSurface = getBoundSurface();
    if (!mainSurface) return false;
    const auto* mainGl = static_cast<const DisplaySurfaceGl*>(mainSurface->getImpl());
    if (!mainGl) return false;

    std::lock_guard<std::mutex> lk(mP0Mx);
    P0MultiTarget* t = nullptr;
    for (P0MultiTarget& c : mP0MultiWindows) {
        if (c.hwnd == hwnd) { t = &c; break; }
    }
    if (!t || !t->lastTex || t->lastCbW <= 0 || t->lastCbH <= 0) return false;
    if (t->width < 16 || t->width > 4096 || t->height < 16 || t->height > 4096) return false;
    bool fresh = false;
    if (!t->surface) {
        if (t->attempts >= 3) return false;
        ++t->attempts;
        if (!mP0Emulation) return false;
        t->surface = mP0Emulation->createWindowSurface(t->width, t->height,
                                                       (EGLNativeWindowType)hwnd);
        if (!t->surface) {
            fprintf(stderr, "[p0-multi] repaint surface create failed hwnd=%llx %ux%u attempt=%u\n",
                    (unsigned long long)hwnd, t->width, t->height, t->attempts);
            fflush(stderr);
            return false;
        }
        fresh = true;
    }
    const auto* sg = static_cast<const DisplaySurfaceGl*>(t->surface->getImpl());
    if (!sg) return false;
    ContextHelper* helper = sg->getContextHelper();
    if (!helper || !helper->setupContext()) return false;
    p0tBind = std::chrono::steady_clock::now();
    if (fresh) {
        static const int s_swapInt =
            getenv("P0_MULTI_SWAPINT") ? atoi(getenv("P0_MULTI_SWAPINT")) : 1;
        int readback = -999;
        const bool ok = p0SetMultiSwapInterval(sg->mDisplay, s_swapInt, &readback);
        fprintf(stderr,
                "[p0-multi] repaint surface created hwnd=%llx %ux%u swapint_req=%d ok=%d readback=%d\n",
                (unsigned long long)hwnd, t->width, t->height, s_swapInt, ok ? 1 : 0, readback);
        fflush(stderr);
    }

    s_gles2.glBindFramebuffer(GL_FRAMEBUFFER, 0);
    s_gles2.glDisable(GL_SCISSOR_TEST);
    s_gles2.glViewport(0, 0, (GLsizei)t->width, (GLsizei)t->height);
    s_gles2.glClearColor(0.05f, 0.05f, 0.07f, 1.0f);
    s_gles2.glClear(GL_COLOR_BUFFER_BIT);

    ComposeLayer lc;
    memset(&lc, 0, sizeof(lc));
    lc.composeMode = HWC2_COMPOSITION_DEVICE;
    lc.blendMode = HWC2_BLEND_MODE_NONE;
    lc.alpha = 1.0f;
    lc.transform = p0MultiTransformForRot(t->rot);
    {
        int dx = 0, dy = 0, dw = 0, dh = 0;
        p0MultiLetterbox(t->rot, t->lastCbW, t->lastCbH, (int)t->width, (int)t->height,
                         &dx, &dy, &dw, &dh);
        lc.displayFrame.left = dx;
        lc.displayFrame.top = dy;
        lc.displayFrame.right = dx + dw;
        lc.displayFrame.bottom = dy + dh;
    }
    lc.crop.left = 0.0f;
    lc.crop.top = 0.0f;
    lc.crop.right = (float)t->lastCbW;
    lc.crop.bottom = (float)t->lastCbH;
    mTextureDraw->drawLayer(lc, (int)t->width, (int)t->height, t->lastCbW, t->lastCbH, t->lastTex,
                            std::nullopt);
    mTextureDraw->cleanupForDrawLayer();
    p0tDraw = std::chrono::steady_clock::now();
    s_egl.eglSwapBuffers(sg->mDisplay, sg->mSurface);
    const uint64_t n = ++t->presented;
    {
        static const bool s_presTiming = getenv("P0_PRESENT_TIMING") != nullptr;
        if (s_presTiming && (t->width == 1024 || t->width == 800)) {
            auto p0t1 = std::chrono::steady_clock::now();
            long long tms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                p0t1.time_since_epoch()).count();
            long long bindUs = (long long)std::chrono::duration_cast<std::chrono::microseconds>(
                p0tBind - p0t0).count();
            long long drawUs = (long long)std::chrono::duration_cast<std::chrono::microseconds>(
                p0tDraw - p0tBind).count();
            long long swapUs = (long long)std::chrono::duration_cast<std::chrono::microseconds>(
                p0t1 - p0tDraw).count();
            fprintf(stderr, "[p0-present7] repaint t=%lld w=%u n=%llu bind=%lld draw=%lld swap=%lld\n",
                    tms, t->width, (unsigned long long)n, bindUs, drawUs, swapUs);
            fflush(stderr);
        }
    }
    fprintf(stderr, "[p0-multi] repaint hwnd=%llx %ux%u tex=%u cb=%dx%d n=%llu\n",
            (unsigned long long)hwnd, t->width, t->height, (unsigned)t->lastTex,
            t->lastCbW, t->lastCbH, (unsigned long long)n);
    fflush(stderr);

    helper->teardownContext();
    if (s_egl.eglGetCurrentContext() != mainGl->getContextForShareContext() ||
        s_egl.eglGetCurrentSurface(EGL_DRAW) != mainGl->mSurface) {
        if (!s_egl.eglMakeCurrent(mainGl->mDisplay, mainGl->mSurface, mainGl->mSurface,
                                  mainGl->getContextForShareContext())) {
            fprintf(stderr, "[p0-multi] repaint restore main context failed err=0x%x\n",
                    (unsigned)s_egl.eglGetError());
            fflush(stderr);
            return false;
        }
    }
    s_gles2.glBindFramebuffer(GL_FRAMEBUFFER, 0);
    s_gles2.glViewport(0, 0, mViewportWidth, mViewportHeight);
    return true;
}

void DisplayGl::p0MultiWindowRemove(uintptr_t hwnd) {
    if (!hwnd) return;
    std::lock_guard<std::mutex> lk(mP0Mx);
    for (size_t i = 0; i < mP0MultiWindows.size(); ++i) {
        if (mP0MultiWindows[i].hwnd != hwnd) continue;
        fprintf(stderr, "[p0-multi] win remove hwnd=%llx presented=%llu\n",
                (unsigned long long)hwnd,
                (unsigned long long)mP0MultiWindows[i].presented);
        fflush(stderr);
        mP0MultiWindows.erase(mP0MultiWindows.begin() + i);
        return;
    }
}

void DisplayGl::p0PresentWindows(const Post& post) {
    std::lock_guard<std::mutex> lk(mP0Mx);
    if (mP0Windows.empty()) return;
    if (post.layers.empty() || !post.frameWidth || !post.frameHeight) return;

    /* Source = the composed frame texture (what the main window presents). */
    IColorBuffer* source = nullptr;
    for (const PostLayer& layer : post.layers) {
        if (layer.colorBuffer) { source = layer.colorBuffer; break; }
    }
    if (!source) return;
    auto* sourceGl = source->getColorBufferGl();
    if (!sourceGl) return;

    const auto* mainSurface = getBoundSurface();
    if (!mainSurface) return;
    const auto* mainGl = static_cast<const DisplaySurfaceGl*>(mainSurface->getImpl());

    /* Restoring via eglGetCurrentSurface() is not trustworthy here: the WGL
     * backend may answer EGL_NO_SURFACE, and a bad restore is exactly what makes
     * the main window take on a small window's content.  The main surface knows
     * its own display/surface/context, so restore from that instead. */
    const int frameW = (int)post.frameWidth;
    const int frameH = (int)post.frameHeight;
    bool boundExtra = false;
    const int p0Series = p0M1PngEnabled() ? p0DumpSeries() : -1;

    /* Full-frame reference dumps: the fixed trigger pairs with a window dump for
     * alignment checks, the series captures transient animation frames. */
    if (p0M1PngEnabled() && (p0WantFullDump.exchange(false) || p0Series >= 0)) {
        s_gles2.glBindFramebuffer(GL_FRAMEBUFFER, 0);
        s_gles2.glViewport(0, 0, (GLsizei)frameW, (GLsizei)frameH);
        if (p0Series >= 0) {
            char path[512];
            snprintf(path, sizeof(path),
                     "%s/m1-full-%03d.bmp", p0LogDir(), p0Series);
            p0DumpWindowBmp(path, frameW, frameH);
        } else {
            p0DumpWindowBmp(p0LogPath("m1-full.bmp").c_str(), frameW, frameH);
        }
        s_gles2.glViewport(0, 0, mViewportWidth, mViewportHeight);
    }

    for (P0WindowTarget& t : mP0Windows) {
        if (!t.hwnd || !t.width || !t.height) continue;
        bool fresh = false;
        if (!t.surface) {
            /* Creating a window surface that fails also leaks its context
             * inside DisplaySurfaceGl::createWindowSurface(), so retry a
             * bounded number of times instead of once per frame. */
            if (t.attempts >= 3) continue;
            ++t.attempts;
            if (!mP0Emulation) continue;
            t.surface = mP0Emulation->createWindowSurface(
                t.width, t.height, (EGLNativeWindowType)(uintptr_t)t.hwnd);
            if (!t.surface) {
                if (p0M1LogEnabled()) {
                    fprintf(stderr, "[p0-m1] surface create failed hwnd=%llx %ux%u\n",
                            (unsigned long long)t.hwnd, t.width, t.height);
                    fflush(stderr);
                }
                continue;
            }
            fresh = true;
        }
        const auto* sg = static_cast<const DisplaySurfaceGl*>(t.surface->getImpl());
        if (!sg->bindContext()) continue;
        boundExtra = true;
        /* Extra windows must never gate the frame: no vblank wait here.  Set
         * while the surface is current, since eglSwapInterval is per-context. */
        if (fresh) {
            if (auto* fn = p0SwapIntervalFn()) fn(sg->mDisplay, 0);
        }

        /* Replay this window's own layers instead of cropping the composed
         * frame.  The desktop frame deliberately omits app layers, so cropping
         * it would hand this window a picture of the wallpaper; replaying also
         * keeps each window's content independent of the desktop and of every
         * other window.  Layers whose displayFrame sits above cy0 (the guest's
         * caption bar) are simply not inside the content rect and get dropped. */
        s_gles2.glBindFramebuffer(GL_FRAMEBUFFER, 0);
        s_gles2.glDisable(GL_SCISSOR_TEST);
        s_gles2.glViewport(0, 0, (GLsizei)t.width, (GLsizei)t.height);
        s_gles2.glClearColor(0.05f, 0.05f, 0.07f, 1.0f);
        s_gles2.glClear(GL_COLOR_BUFFER_BIT);

        const int cx0 = (int)(t.crop[0] * (float)frameW);
        const int cy0 = (int)(t.crop[1] * (float)frameH);
        const int cx1 = (int)(t.crop[2] * (float)frameW);
        const int cy1 = (int)(t.crop[3] * (float)frameH);

        int appCount = stream_renderer_p0_app_layers(nullptr, 0);
        std::vector<P0AppLayerInfo> apps;
        if (appCount > 0) {
            apps.resize((size_t)appCount);
            appCount = stream_renderer_p0_app_layers(apps.data(), appCount);
        }
        int drawn = 0;
        for (int i = 0; i < appCount; ++i) {
            const P0AppLayerInfo& L = apps[(size_t)i];
            if (L.r <= L.l || L.b <= L.t) continue;
            /* Translate only -- never touch crop.  The caption part of the task
             * maps to a negative y after subtracting cy0, so the GPU clips it
             * outside the window; rewriting crop to clip it instead got the
             * direction wrong (HWC crop is not guaranteed top-down here) and
             * collapsed the whole window into a single stripe. */
            ComposeLayer lc;
            memset(&lc, 0, sizeof(lc));
            lc.composeMode = HWC2_COMPOSITION_DEVICE;
            lc.blendMode = drawn == 0 ? HWC2_BLEND_MODE_NONE : L.blendMode;
            lc.alpha = L.alpha > 0.0f ? L.alpha : 1.0f;
            /* A layer drawn straight into a window surface needs the same single
             * vertical flip that postLayer applies to the main window. */
            lc.transform = (hwc_transform_t)(L.transform == HWC_TRANSFORM_NONE
                                                 ? HWC_TRANSFORM_FLIP_V
                                                 : L.transform);
            lc.displayFrame.left = L.l - cx0;
            lc.displayFrame.top = L.t - cy0;
            lc.displayFrame.right = L.r - cx0;
            lc.displayFrame.bottom = L.b - cy0;
            lc.crop.left = L.cropL;
            lc.crop.top = L.cropT;
            lc.crop.right = L.cropR;
            lc.crop.bottom = L.cropB;
            mTextureDraw->drawLayer(lc, (int)t.width, (int)t.height, L.srcW, L.srcH, L.tex,
                                   post.colorTransform);
            ++drawn;
        }
        mTextureDraw->cleanupForDrawLayer();

        if (!p0DiagDone && p0M1LogEnabled()) {
            p0DiagDone = true;
            fprintf(stderr,
                    "[p0-m1] diag mainSurf=%llx winSurf=%llx winCtx=%llx apps=%d drawn=%d "
                    "rect=%d,%d,%d,%d\n",
                    (unsigned long long)(uintptr_t)mainGl->mSurface,
                    (unsigned long long)(uintptr_t)sg->mSurface,
                    (unsigned long long)(uintptr_t)sg->getContextForShareContext(),
                    appCount, drawn, cx0, cy0, cx1, cy1);
            fflush(stderr);
        }

        if (p0M1PngEnabled() && t.presented == kP0DumpFrame) {
            char path[512];
            snprintf(path, sizeof(path),
                     "%s/m1-win-%llx.bmp", p0LogDir(),
                     (unsigned long long)t.hwnd);
            p0WantFullDump.store(true);
            p0DumpWindowBmp(path, (int)t.width, (int)t.height);
        }

        s_egl.eglSwapBuffers(sg->mDisplay, sg->mSurface);

        t.presented++;
        if (p0M1LogEnabled() && (t.presented % 120) == 1) {
            fprintf(stderr, "[p0-m1] win %llx present=%llu %ux%u\n",
                    (unsigned long long)t.hwnd, (unsigned long long)t.presented,
                    t.width, t.height);
            fflush(stderr);
        }
    }

    if (boundExtra) {
        /* Hand the frame back to PostWorker exactly as we found it: its own
         * display/surface/context, default framebuffer, and the viewport it had
         * set for the main window.  Leaving any of these pointing at a small
         * window is what made the main window flicker between the desktop and a
         * stretched app. */
        if (!s_egl.eglMakeCurrent(mainGl->mDisplay, mainGl->mSurface, mainGl->mSurface,
                                  mainGl->getContextForShareContext())) {
            if (p0M1LogEnabled()) {
                fprintf(stderr, "[p0-m1] restore main context failed err=0x%x\n",
                        (unsigned)s_egl.eglGetError());
                fflush(stderr);
            }
        }
        s_gles2.glBindFramebuffer(GL_FRAMEBUFFER, 0);
        s_gles2.glViewport(0, 0, mViewportWidth, mViewportHeight);
    }
}

void DisplayGl::viewport(int width, int height) {
    mViewportWidth = width;
    mViewportHeight = height;
    s_gles2.glViewport(0, 0, mViewportWidth, mViewportHeight);
}

void DisplayGl::clear() {
    const auto* surface = getBoundSurface();
    if (!surface) {
        return;
    }
    const auto* surfaceGl = static_cast<const DisplaySurfaceGl*>(surface->getImpl());
#ifndef __linux__
    s_gles2.glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    s_egl.eglSwapBuffers(surfaceGl->mDisplay, surfaceGl->mSurface);
#else
    (void)surfaceGl;
#endif
}

}  // namespace gl
}  // namespace host
}  // namespace gfxstream
