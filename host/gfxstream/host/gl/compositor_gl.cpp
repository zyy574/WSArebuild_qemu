// Copyright 2022 The Android Open Source Project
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

#include "compositor_gl.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <vector>

#define P0_LAYER_SINK_IMPL 1
#include "gfxstream/host/p0_layer_sink.h"

/* P0 M1: optional per-layer sink.  Registered once from the qemu host at init
 * time; the render thread only does a relaxed load.  Never called when null. */
static std::atomic<p0_layer_sink_fn> sP0LayerSink{nullptr};

extern "C" void stream_renderer_set_p0_layer_sink(p0_layer_sink_fn sink) {
    sP0LayerSink.store(sink, std::memory_order_release);
}

/* P0 M1.3: app-task rectangles that must not be drawn into the desktop frame.
 * Written from the layer-sink callback (render thread, once per compose) and
 * read at the top of the next compose.  A tiny mutex is fine here: there is no
 * contention (single writer) and the critical section is a vector swap. */
static std::mutex sP0SkipMx;
static std::vector<int32_t> sP0SkipRects;  /* 4 ints per rect: l,t,r,b */

extern "C" void stream_renderer_p0_skip_set(const int32_t* rects, int32_t count) {
    std::lock_guard<std::mutex> lk(sP0SkipMx);
    if (!rects || count <= 0) {
        sP0SkipRects.clear();
        return;
    }
    sP0SkipRects.assign(rects, rects + (size_t)count * 4);
}

/* True when the layer belongs to an app task and must stay out of the desktop
 * frame.  "Entirely inside" with a small tolerance: HWC occasionally rounds a
 * caption or a rounded-corner layer a couple of pixels outside the task rect,
 * and skipping on partial overlap would punch half a window out of the desktop. */
static bool p0LayerIsAppRect(const gfxstream::host::hwc_rect_t& f,
                             const std::vector<int32_t>& skip) {
    if (skip.empty()) return false;
    constexpr int kTol = 4;
    for (size_t i = 0; i + 3 < skip.size(); i += 4) {
        if (f.left >= skip[i] - kTol && f.top >= skip[i + 1] - kTol &&
            f.right <= skip[i + 2] + kTol && f.bottom <= skip[i + 3] + kTol) {
            return true;
        }
    }
    return false;
}

/* A layer counts as app content when it either sits inside a known task rect
 * (that is how a window is discovered) or carries a colorbuffer already known to
 * belong to an app task.  Geometry alone is not enough: animations move the
 * task out of its rect -- the shade scales the whole task and Recents shrinks it
 * into a card -- so the rect test fails mid-animation and the app flashed
 * through into the desktop frame.  Identity survives those frames. */
struct P0AppCbEntry {
    uint32_t cb;
    uint64_t lastSeenGen;
};
static std::mutex sP0AppCbMx;
static std::vector<P0AppCbEntry> sP0AppCbEntries;
static uint64_t sP0AppCbGen = 0;
constexpr uint64_t kP0AppCbTtl = 900; /* composes; ~15s at 60fps, ~15min idle */

/* P0_M1_NO_CBID=1 drops the identity rule, leaving pure geometry.  Kept so the
 * flash can be reproduced on the same binary for A/B verification. */
static bool p0CbIdEnabled() {
    static const bool enabled = getenv("P0_M1_NO_CBID") == nullptr;
    return enabled;
}

static bool p0AppCbKnown(uint32_t cb) {
    if (!cb || !p0CbIdEnabled()) return false;
    std::lock_guard<std::mutex> lk(sP0AppCbMx);
    for (const P0AppCbEntry& e : sP0AppCbEntries) {
        if (e.cb == cb) return true;
    }
    return false;
}

static void p0AppCbTouch(uint32_t cb, uint64_t gen) {
    if (!cb) return;
    std::lock_guard<std::mutex> lk(sP0AppCbMx);
    for (P0AppCbEntry& e : sP0AppCbEntries) {
        if (e.cb == cb) {
            e.lastSeenGen = gen;
            return;
        }
    }
    sP0AppCbEntries.push_back({cb, gen});
}

static void p0AppCbExpire(uint64_t gen) {
    std::lock_guard<std::mutex> lk(sP0AppCbMx);
    for (size_t i = 0; i < sP0AppCbEntries.size();) {
        if (sP0AppCbEntries[i].lastSeenGen + kP0AppCbTtl < gen) {
            sP0AppCbEntries.erase(sP0AppCbEntries.begin() + (long)i);
        } else {
            ++i;
        }
    }
}

/* P0_M1_LAYERDBG=1: name every layer that is neither inside a task rect nor a
 * known app colorbuffer yet gets drawn into the desktop frame -- that is exactly
 * the set that can flash through during an animation.  Logged once per new cb so
 * the output stays readable. */
static void p0LogSuspectLayer(uint32_t cb, const gfxstream::host::hwc_rect_t& f) {
    static const bool enabled = getenv("P0_M1_LAYERDBG") != nullptr;
    if (!enabled) return;
    static std::vector<uint32_t> seen;
    for (uint32_t s : seen) {
        if (s == cb) return;
    }
    seen.push_back(cb);
    if (seen.size() > 64) seen.erase(seen.begin());
    fprintf(stderr, "[p0-m1] suspect cb=%u frame=(%d,%d %dx%d)\n", cb, f.left, f.top,
            f.right - f.left, f.bottom - f.top);
    fflush(stderr);
}

static void p0DumpAppCbs() {
    static const bool enabled = getenv("P0_M1_LAYERDBG") != nullptr;
    if (!enabled) return;
    static std::vector<uint32_t> last;
    std::vector<uint32_t> cur;
    {
        std::lock_guard<std::mutex> lk(sP0AppCbMx);
        cur.reserve(sP0AppCbEntries.size());
        for (const P0AppCbEntry& e : sP0AppCbEntries) cur.push_back(e.cb);
    }
    if (cur == last) return;
    last = cur;
    fprintf(stderr, "[p0-m1] appcbs n=%zu:", cur.size());
    for (uint32_t cb : cur) fprintf(stderr, " %u", cb);
    fprintf(stderr, "\n");
    fflush(stderr);
}

/* App layers of the last compose, WITH their texture.  Read by DisplayGl when it
 * replays a window's own content, so a window never samples the desktop frame. */
static std::mutex sP0AppLayersMx;
static std::vector<P0AppLayerInfo> sP0AppLayers;
static uint64_t sP0AppLayersStamp = 0; /* compose gen of the last real set */

extern "C" int32_t stream_renderer_p0_app_layers(P0AppLayerInfo* out, int32_t cap) {
    std::lock_guard<std::mutex> lk(sP0AppLayersMx);
    const int32_t n = (int32_t)sP0AppLayers.size();
    if (!out || cap <= 0) return n;
    const int32_t copy = n < cap ? n : cap;
    for (int32_t i = 0; i < copy; ++i) out[i] = sP0AppLayers[(size_t)i];
    return copy;
}

static void p0RecordAppLayer(std::vector<P0AppLayerInfo>& dst,
                             const gfxstream::host::Compositor::CompositionRequestLayer& layer,
                             uint32_t srcW, uint32_t srcH, uint32_t tex) {
    P0AppLayerInfo r = {};
    const gfxstream::host::hwc_rect_t& f = layer.props.displayFrame;
    const gfxstream::host::hwc_frect_t& c = layer.props.crop;
    r.tex = tex;
    r.l = f.left; r.t = f.top; r.r = f.right; r.b = f.bottom;
    r.cropL = c.left; r.cropT = c.top; r.cropR = c.right; r.cropB = c.bottom;
    r.srcW = (int32_t)srcW; r.srcH = (int32_t)srcH;
    r.alpha = (float)layer.props.alpha;
    r.blendMode = (int32_t)layer.props.blendMode;
    r.transform = (int32_t)layer.props.transform;
    r.composeMode = (int32_t)layer.props.composeMode;
    dst.push_back(r);
}

#include "OpenGLESDispatch/DispatchTables.h"
#include "color_buffer_gl.h"
#include "debug_gl.h"
#include "display_surface_gl.h"
#include "gfxstream/common/logging.h"
#include "texture_draw.h"

namespace gfxstream {
namespace host {
namespace gl {
namespace {

std::shared_future<void> getCompletedFuture() {
    std::shared_future<void> completedFuture = std::async(std::launch::deferred, [] {}).share();
    completedFuture.wait();
    return completedFuture;
}

}  // namespace

CompositorGl::CompositorGl(TextureDraw* textureDraw) : m_textureDraw(textureDraw) {
    if(!m_textureDraw) {
        GFXSTREAM_FATAL("CompositorGl requires a valid TextureDraw object!");
    }
}

CompositorGl::~CompositorGl() {}

Compositor::CompositionFinishedWaitable CompositorGl::compose(
        const CompositionRequest& composeRequest) {
    auto targetCb = composeRequest.target;
    if (!targetCb) {
        GFXSTREAM_ERROR("CompositorGl::compose: target is null");
        return getCompletedFuture();
    }
    targetCb->invalidateForBackend(Backend::GL);
    auto targetCbGl = targetCb->getColorBufferGl();
    if (!targetCbGl) {
        GFXSTREAM_ERROR("CompositorGl::compose: target is not GL ColorBuffer");
        return getCompletedFuture();
    }

    const uint32_t targetWidth = targetCbGl->getWidth();
    const uint32_t targetHeight = targetCbGl->getHeight();

    /* P0 M1 探针 P2 文本埋点（P0_LAYER_LOG=1 才开） + M1 layer sink。
     * 两条路径共用一次遍历：未设 env 且 sink 未注册时只有一次 getenv +
     * 一次 relaxed atomic load，零分配、零日志。
     * sink 回调必须非阻塞（宿主侧只做 memcpy + PostMessage 到 UI 线程）。 */
    const char* p0LayerEnv = getenv("P0_LAYER_LOG");
    const bool p0LayerLog = p0LayerEnv && p0LayerEnv[0] == '1';
    const p0_layer_sink_fn p0Sink = sP0LayerSink.load(std::memory_order_relaxed);
    if (p0LayerLog || p0Sink) {
        static unsigned long long sP0ComposeSeq = 0;
        const unsigned long long seq = ++sP0ComposeSeq;
        std::vector<P0LayerInfo> p0Infos;
        if (p0Sink) p0Infos.reserve(composeRequest.layers.size());
        if (p0LayerLog) {
            fprintf(stderr, "[p0-layer] #%llu n=%zu target=%ux%u\n", seq,
                    composeRequest.layers.size(), targetWidth, targetHeight);
        }
        size_t idx = 0;
        for (const CompositionRequestLayer& l : composeRequest.layers) {
            const hwc_rect_t& f = l.props.displayFrame;
            const hwc_frect_t& c = l.props.crop;
            if (p0Sink) {
                P0LayerInfo info = {};
                info.cb = l.props.cbHandle;
                info.composeMode = (int32_t)l.props.composeMode;
                info.l = f.left; info.t = f.top; info.r = f.right; info.b = f.bottom;
                info.cropL = c.left; info.cropT = c.top;
                info.cropR = c.right; info.cropB = c.bottom;
                info.alpha = (float)l.props.alpha;
                info.blendMode = (int32_t)l.props.blendMode;
                info.transform = (int32_t)l.props.transform;
                p0Infos.push_back(info);
            }
            if (p0LayerLog) {
                fprintf(stderr,
                        "[p0-layer]   L[%zu] cb=%u mode=%d frame=(%d,%d %dx%d) "
                        "crop=(%.1f,%.1f %.1fx%.1f) blend=%d alpha=%.2f tf=%d\n",
                        idx, l.props.cbHandle, (int)l.props.composeMode, f.left, f.top,
                        f.right - f.left, f.bottom - f.top, c.left, c.top, c.right - c.left,
                        c.bottom - c.top, (int)l.props.blendMode, (double)l.props.alpha,
                        (int)l.props.transform);
            }
            ++idx;
        }
        if (p0Sink) {
            P0LayerFrame frame = {};
            frame.displayId = composeRequest.displayId;
            frame.width = targetWidth;
            frame.height = targetHeight;
            frame.layerCount = (uint32_t)p0Infos.size();
            frame.layers = p0Infos.data();
            p0Sink(&frame);
        }
        if (p0LayerLog) fflush(stderr);
    }

    const GLuint targetTexture = targetCbGl->getTexture();
    GL_SCOPED_DEBUG_GROUP("CompositorGl::compose() into texture:%d", targetTexture);

    GLint restoredViewport[4] = {0, 0, 0, 0};
    s_gles2.glGetIntegerv(GL_VIEWPORT, restoredViewport);

    s_gles2.glViewport(0, 0, targetWidth, targetHeight);
    if (!m_composeFbo) {
        s_gles2.glGenFramebuffers(1, &m_composeFbo);
    }
    s_gles2.glBindFramebuffer(GL_FRAMEBUFFER, m_composeFbo);
    s_gles2.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_2D,
                                   targetTexture,
                                   /*level=*/0);

    m_textureDraw->prepareForDrawLayer();

    /* Snapshot after the sink ran above, so an app window discovered in this
     * very compose already stays out of the desktop frame. */
    std::vector<int32_t> p0Skip;
    {
        std::lock_guard<std::mutex> lk(sP0SkipMx);
        if (!sP0SkipRects.empty()) p0Skip = sP0SkipRects;
    }

    std::vector<P0AppLayerInfo> p0Apps;
    const uint64_t p0Gen = ++sP0AppCbGen;
    for (const CompositionRequestLayer& layer : composeRequest.layers) {
        const uint32_t p0Cb = layer.props.cbHandle;
        const bool isApp = p0LayerIsAppRect(layer.props.displayFrame, p0Skip) ||
                           p0AppCbKnown(p0Cb);
        if (isApp && p0Cb) p0AppCbTouch(p0Cb, p0Gen);
        if (layer.props.composeMode == HWC2_COMPOSITION_DEVICE) {
            auto layerCb = layer.source;
            if (!layerCb) {
                continue;
            }
            layerCb->invalidateForBackend(Backend::GL);
            auto layerCbGl = layerCb->getColorBufferGl();
            if (!layerCbGl) {
                continue;
            }

            const GLuint layerTexture = layerCbGl->getTexture();
            if (isApp) {
                /* Keep it out of the desktop frame, but remember its texture so
                 * the app's own window can replay it. */
                p0RecordAppLayer(p0Apps, layer, layerCbGl->getWidth(), layerCbGl->getHeight(),
                                 layerTexture);
                continue;
            }
            p0LogSuspectLayer(p0Cb, layer.props.displayFrame);
            GL_SCOPED_DEBUG_GROUP("CompositorGl::compose() from layer texture:%d", layerTexture);
            m_textureDraw->drawLayer(layer.props, targetWidth, targetHeight, layerCbGl->getWidth(),
                                     layerCbGl->getHeight(), layerTexture);
        } else {
            if (isApp) continue;  /* solid app backdrop has nothing to replay */
            m_textureDraw->drawLayer(layer.props, targetWidth, targetHeight, 1, 1, 0);
        }
    }
    /* Only replace the replay set when this frame actually had separable app
     * layers.  Frames where SurfaceFlinger pre-composes the screen (shade pull,
     * Recents) contain no app layer at all; clearing the set there would blank
     * every app window, so the last real content is kept (frozen) instead. */
    {
        std::lock_guard<std::mutex> lk(sP0AppLayersMx);
        if (!p0Apps.empty()) {
            sP0AppLayers.swap(p0Apps);
            sP0AppLayersStamp = p0Gen;
        } else if (sP0AppLayersStamp + kP0AppCbTtl < p0Gen) {
            sP0AppLayers.clear();
        }
    }
    p0AppCbExpire(p0Gen);
    p0DumpAppCbs();

    s_gles2.glBindFramebuffer(GL_FRAMEBUFFER, 0);
    s_gles2.glViewport(restoredViewport[0], restoredViewport[1], restoredViewport[2],
                       restoredViewport[3]);

    m_textureDraw->cleanupForDrawLayer();

    targetCbGl->setSync();

    // Note: This should be returning a future when all work, both CPU and GPU, is
    // complete but is currently only returning a future when all CPU work is completed.
    // In the future, CompositionFinishedWaitable should be replaced with something that
    // passes along a GL fence or VK fence.
    return getCompletedFuture();
}

void CompositorGl::setScreenMask(int width, int height, const uint8_t* rgbaData) {
    m_textureDraw->setScreenMask(width, height, rgbaData);
}
void CompositorGl::setScreenBackground(int width, int height, const uint8_t* rgbaData) {
    m_textureDraw->setScreenBackground(width, height, rgbaData);
}

}  // namespace gl
}  // namespace host
}  // namespace gfxstream