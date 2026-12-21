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

#pragma once

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include <atomic>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "gfxstream/host/color_buffer_interface.h"
#include "gfxstream/host/display.h"
#include "gfxstream/host/display_surface.h"
#include "gfxstream/host/hwc2.h"
#include "texture_draw.h"

namespace gfxstream {
namespace host {
namespace gl {

class EmulationGl;

/* P0 M1.2: one extra on-screen target for a per-app window.  The composed
 * frame texture is already on the GPU, so a window only needs a crop rectangle
 * (normalized to the composed frame, y-down like HWC's ComposeLayer.crop) and
 * its own window surface.  Surface is created lazily on the post thread so it
 * is always created from the thread that binds it. */
struct P0WindowTarget {
    uintptr_t hwnd = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    float crop[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    std::unique_ptr<DisplaySurface> surface;
    uint64_t presented = 0;
    uint32_t attempts = 0;   /* surface creation attempts; give up after a few */
};

/* M4 route B: one full-frame target per physical display window.  Unlike the
 * M1 targets above, the source is that display's own composed color buffer,
 * drawn whole (no crop, no layer replay). */
struct P0MultiTarget {
    uintptr_t hwnd = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    std::unique_ptr<DisplaySurface> surface;
    uint64_t presented = 0;
    uint32_t attempts = 0;
    /* Host visible rotation in clockwise 90-degree steps (0/1/2/3) applied
     * when drawing the composed cb into this window. Kept in sync with the
     * guest-reported display rotation by QEMU. */
    int rot = 0;
    /* TK-S4-D: last successfully painted cb texture + dims, for on-demand
     * capture. Written on the post thread under mP0Mx (same lock as paint). */
    GLuint lastTex = 0;
    int lastCbW = 0;
    int lastCbH = 0;
};

class DisplayGl : public Display {
  public:
    DisplayGl(TextureDraw* textureDraw): mTextureDraw(textureDraw) {}
    ~DisplayGl() {}

    struct PostLayer {
        IColorBuffer* colorBuffer = nullptr;

        std::optional<ComposeLayer> layerOptions;

        // TODO: This should probably be removed and TextureDraw should
        // only use drawLayer() but this is currently needed to support
        // existing draw paths without depending on FrameBuffer directly.
        struct OverlayOptions {
            float rotation = 0.0f;
            float dx = 0.0f;
            float dy = 0.0f;
            float scaleX = 1.0f;
            float scaleY = 1.0f;
        };
      std::optional<OverlayOptions> overlayOptions;

      const std::optional<std::array<float, 16>> colorTransform;
    };

    // TODO(b/233939967): move to generic Display.
    struct Post {
      uint32_t frameWidth = 0;
      uint32_t frameHeight = 0;
      std::vector<PostLayer> layers;
      std::optional<std::array<float, 16>> colorTransform;
    };

    std::shared_future<void> post(const Post& request);

    void viewport(int width, int height);

    void clear();

    void exit();

    void setupContext();

    /* P0 M1.2: per-app windows rendered from the same composed texture.
     * All three are called off the render thread (UI thread); the vector is
     * only consumed on the post thread under mP0Mx. */
    void p0SetEmulation(EmulationGl* emulation);
    void p0WindowAdd(uintptr_t hwnd, uint32_t width, uint32_t height, const float crop[4]);
    void p0WindowUpdate(uintptr_t hwnd, const float crop[4]);
    void p0WindowRemove(uintptr_t hwnd);
    void p0WindowClear();

    /* M4: paint one display's color buffer texture whole into its window.
     * Called on the post thread from paint_multi_display_window forwarding. */
    bool p0PaintMultiDisplay(uintptr_t hwnd, uint32_t width, uint32_t height, GLuint tex,
                             int cbWidth, int cbHeight, int rotation);
    void p0MultiWindowRemove(uintptr_t hwnd);
    /* P0 P3.5: hide/minimize/close lifecycle.  Suspend drops only the EGL
     * window surface/backbuffers while keeping the last painted texture
     * reference so Repaint can redraw a static app immediately on restore
     * (without waiting for a new guest frame). */
    bool p0SuspendMultiSurface(uintptr_t hwnd);
    bool p0RepaintMultiDisplay(uintptr_t hwnd);

    /* TK-S4-D: on-demand capture of the last painted frame to a BMP file.
     * Multi: direct redraw of the stored texture on the caller thread
     * (serialized against paint by mP0Mx). Main: deferred to the next
     * post() (the main surface is only safely bound there); blocks until
     * that post dumps or a 5s timeout fires. */
    bool p0CaptureMultiDisplay(uintptr_t hwnd, const char* bmpPath);
    bool p0CaptureMain(const char* bmpPath);
    /* §42: in-process variants returning an HBITMAP (caller owns it and
     * DeleteObject()s it; GDI handles are process-wide). Skip the BMP
     * file round-trip of the path-based captures above. */
    void* p0CaptureMainBitmap();
    void* p0CaptureDisplayBitmap(uintptr_t hwnd);
    /* §48: monotonically increasing count of main-display post() calls
     * (guest frames produced), for the QEMU reveal content gate. */
    int p0MainPostCount() { return mP0MainPostCount.load(); }
    /* §48: last PRESENTED main frame's 32x18 luma signature, computed
     * in the post path while wanted (QEMU reveal content gate). */
    void p0MainSigWanted(bool wanted) { mP0SigWanted.store(wanted); }
    bool p0MainSigQuery(unsigned char* outSig576, float* outMean, int* outCounter);
    /* Drop a multi target's EGL surface so the next paint recreates it on
     * the (possibly reparented) HWND. Reparenting a WGL/EGL window across
     * top-levels orphans its old DWM redirection surface: swaps keep
     * landing in the orphan and the window freezes on its last frame. */
    bool p0ResetMultiSurface(uintptr_t hwnd);
    /* (direct main capture removed -- see member note below; deferred only) */

  protected:
    void bindToSurfaceImpl(DisplaySurface* surface) override {}
    void surfaceUpdated(DisplaySurface* surface) override {}
    void unbindFromSurfaceImpl() override {}

  private:
    int mViewportWidth = 0;
    int mViewportHeight = 0;

    TextureDraw* mTextureDraw = nullptr;

    void p0PresentWindows(const Post& post);

    EmulationGl* mP0Emulation = nullptr;
    std::mutex mP0Mx;
    std::vector<P0WindowTarget> mP0Windows;
    std::vector<P0MultiTarget> mP0MultiWindows;

    /* TK-S4-D main-capture rendezvous (all guarded by mP0Mx; the done
     * event is created lazily and never destroyed). */
    std::string mP0MainCapPath;
    bool mP0MainCapWantPixels = false; /* §42: hook also stashes pixels for the bitmap variant */
    std::vector<unsigned char> mP0MainCapPx;
    int mP0MainCapW = 0;
    int mP0MainCapH = 0;
    bool mP0MainCapOk = false;
    void* mP0MainCapDone = nullptr;  /* HANDLE */
    std::atomic<int> mP0MainPostCount{0}; /* §48: ++ per main post() */
    std::atomic<bool> mP0SigWanted{false}; /* §48: compute present signatures in post path */
    std::vector<unsigned char> mP0Sig;     /* §48: guarded by mP0Mx */
    float mP0SigMean = -1.0f;
    int mP0SigCounter = 0;
    /* Last completed main frame kept CPU-side (RGBA glReadPixels layout) as
     * a fallback when a static screen produces no further post() for the
     * deferred capture hook. Stored from post() at most every 250ms. */
    std::vector<unsigned char> mP0LastMainPx;
    int mP0LastMainW = 0;
    int mP0LastMainH = 0;
    int64_t mP0LastStoreMs = 0;
    void p0StoreLastMainFrame(uint32_t frameW, uint32_t frameH);
    /* (TK-S4-D direct main capture was tried and removed: both raw-texture
     * and postLayer-replay direct draws sampled black cross-thread; main
     * capture is deferred-only via the post() hook.) */
    void p0MainCaptureIfPending(uint32_t frameW, uint32_t frameH);
    bool p0CaptureMainCore(const char* bmpPath, bool wantPixels,
                           std::vector<unsigned char>* outPx, int* outW, int* outH);
    bool p0CaptureMultiPixels(uintptr_t hwnd, std::vector<unsigned char>& outPx, int& outW, int& outH);
};

}  // namespace gl
}  // namespace host
}  // namespace gfxstream
