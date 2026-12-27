/*
 * Copyright (C) 2017 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include "gfxstream/host/post_worker.h"

#include <string.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "gfxstream/Tracing.h"
#include "gfxstream/common/logging.h"
#include "gfxstream/host/color_buffer_interface.h"
#include "gfxstream/host/global_state.h"
#include "gfxstream/host/window_operations.h"

namespace gfxstream {
namespace host {

PostWorker::PostWorker(bool mainThreadPostingOnly, gfxstream::host::GlobalState* globalState,
                       Compositor* compositor)
    : m_globalState(globalState),
      m_compositor(compositor),
      m_mainThreadPostingOnly(mainThreadPostingOnly) {}

std::shared_future<void> PostWorker::composeImpl(const FlatComposeRequest& composeRequest) {
    std::shared_future<void> completedFuture = std::async(std::launch::deferred, [] {}).share();
    completedFuture.wait();

    if (!isComposeTargetReady(composeRequest.targetHandle)) {
        GFXSTREAM_ERROR("The last composition on the target buffer hasn't completed.");
    }

    Compositor::CompositionRequest compositorRequest = {};
    compositorRequest.displayId = composeRequest.displayId;
    auto originalTarget = m_globalState->findColorBuffer(composeRequest.targetHandle);
    if (!originalTarget) {
        GFXSTREAM_ERROR("Compose target is null (cb=0x%x).", composeRequest.targetHandle);
        return completedFuture;
    }

    // P0 H3: if this display has a logical output override (guest `wm size
    // WxH -d N`), compose into a host-only WxH color buffer instead of the
    // guest HWC swapchain buffer (physical 1280x720), and inverse-project the
    // HWC layer displayFrames back from the physical output space to the
    // logical WxH space.  SF maps logical (lx,ly) -> physical via a centered
    // aspect-fit scale s = min(physW/logW, physH/logH); we invert exactly that
    // projection so native WxH app buffers land 1:1.
    uint32_t overrideW = 0, overrideH = 0, overrideCb = 0;
    bool useOverride = false;
    if (composeRequest.displayId != 0 &&
        m_globalState->p0GetLogicalOverride(composeRequest.displayId, &overrideW, &overrideH,
                                            &overrideCb) &&
        overrideCb != 0 && overrideW >= 16 && overrideH >= 16) {
        if (auto overrideTarget = m_globalState->findColorBuffer(overrideCb)) {
            compositorRequest.target = std::move(overrideTarget);
            useOverride = true;
        }
    }
    if (!compositorRequest.target) {
        compositorRequest.target = originalTarget;
    }
    const double physW = (double)originalTarget->getWidth();
    const double physH = (double)originalTarget->getHeight();
    double invScale = 1.0;
    if (useOverride && physW > 0.0 && physH > 0.0) {
        const double fit = std::min(physW / (double)overrideW, physH / (double)overrideH);
        if (fit > 0.0) invScale = 1.0 / fit;
        static const bool s_h3Log = getenv("P0_H3_LOG") != nullptr;
        if (s_h3Log) {
            static uint32_t s_lastDisp = 0xffffffffu, s_lastW = 0, s_lastH = 0;
            if (s_lastDisp != composeRequest.displayId || s_lastW != overrideW ||
                s_lastH != overrideH) {
                s_lastDisp = composeRequest.displayId;
                s_lastW = overrideW;
                s_lastH = overrideH;
                fprintf(stderr,
                        "[p0-h3] compose disp=%u phys=%.0fx%.0f logical=%ux%u cb=%u layers=%zu\n",
                        composeRequest.displayId, physW, physH, overrideW, overrideH, overrideCb,
                        composeRequest.layers.size());
                fflush(stderr);
            }
        }
    }
    auto mapX = [&](int x) -> int {
        return (int)std::lround(((double)x - physW * 0.5) * invScale + (double)overrideW * 0.5);
    };
    auto mapY = [&](int y) -> int {
        return (int)std::lround(((double)y - physH * 0.5) * invScale + (double)overrideH * 0.5);
    };

    for (const ComposeLayer& guestLayer : composeRequest.layers) {
        if (guestLayer.composeMode == HWC2_COMPOSITION_SOLID_COLOR) {
            // HWC2_COMPOSITION_SOLID_COLOR has no colorbuffer backing.
            auto& compositorLayer = compositorRequest.layers.emplace_back();
            compositorLayer.props = guestLayer;
        } else {
            auto source = m_globalState->findColorBuffer(guestLayer.cbHandle);
            if (!source) {
                continue;
            }

            auto& compositorLayer = compositorRequest.layers.emplace_back();
            compositorLayer.props = guestLayer;
            compositorLayer.source = std::move(source);
        }
        auto& props = compositorRequest.layers.back().props;
        if (useOverride) {
            const hwc_rect_t& f = props.displayFrame;
            props.displayFrame = {
                .left = mapX(f.left),
                .top = mapY(f.top),
                .right = mapX(f.right),
                .bottom = mapY(f.bottom),
            };
        }
    }

    return m_compositor->compose(compositorRequest);
}

void PostWorker::block(std::promise<void> scheduledSignal, std::future<void> continueSignal) {
    // Do not block mainthread.
    if (m_mainThreadPostingOnly) {
        return;
    }
    // MSVC STL doesn't support not copyable std::packaged_task. As a workaround, we use the
    // copyable std::shared_ptr here.
    auto block = std::make_shared<Post::Block>(Post::Block{
        .scheduledSignal = std::move(scheduledSignal),
        .continueSignal = std::move(continueSignal),
    });
    runTask(std::packaged_task<void()>([this, block] {
        unbindContext();
        block->scheduledSignal.set_value();
        block->continueSignal.wait();
    }));
}

PostWorker::~PostWorker() {}

void PostWorker::post(IColorBuffer* cb, std::unique_ptr<Post::CompletionCallback> postCallback,
                      const std::optional<std::array<float, 16>>& colorTransform) {
    auto packagedPostCallback = std::shared_ptr<Post::CompletionCallback>(std::move(postCallback));
    runTask(std::packaged_task<void()>([cb, packagedPostCallback, this, colorTransform] {
        auto completedFuture = postImpl(cb, colorTransform);
        (*packagedPostCallback)(completedFuture);
    }));
}

void PostWorker::exit() {
    runTask(std::packaged_task<void()>([this] { exitImpl(); }));
}

void PostWorker::viewport(int width, int height) {
    runTask(std::packaged_task<void()>([width, height, this] { viewportImpl(width, height); }));
}

void PostWorker::compose(std::unique_ptr<FlatComposeRequest> composeRequest,
                         std::unique_ptr<Post::CompletionCallback> composeCallback) {
    // std::shared_ptr(std::move(...)) is WA for MSFT STL implementation bug:
    // https://developercommunity.visualstudio.com/t/unable-to-move-stdpackaged-task-into-any-stl-conta/108672
    auto packagedComposeCallback =
        std::shared_ptr<Post::CompletionCallback>(std::move(composeCallback));
    auto packagedComposeRequest = std::shared_ptr<FlatComposeRequest>(std::move(composeRequest));
    runTask(std::packaged_task<void()>([packagedComposeCallback, packagedComposeRequest, this] {
        auto completedFuture = composeImpl(*packagedComposeRequest);
        m_composeTargetToComposeFuture.emplace(packagedComposeRequest->targetHandle,
                                               completedFuture);
        (*packagedComposeCallback)(completedFuture);
    }));
}

void PostWorker::composeNoWait(std::unique_ptr<FlatComposeRequest> composeRequest) {
    auto packagedComposeRequest = std::shared_ptr<FlatComposeRequest>(std::move(composeRequest));
    runTask(std::packaged_task<void()>([packagedComposeRequest, this] {
        auto completedFuture = composeImpl(*packagedComposeRequest);
        m_composeTargetToComposeFuture.emplace(packagedComposeRequest->targetHandle,
                                               completedFuture);
    }));
}

void PostWorker::paintMultiDisplay(uint32_t displayId, uint32_t cbHandle) {
    runTask(std::packaged_task<void()>([this, displayId, cbHandle] {
        paintMultiDisplayImpl(displayId, cbHandle);
    }));
}

void PostWorker::clear() {
    runTask(std::packaged_task<void()>([this] { clearImpl(); }));
}

void PostWorker::screenshot(IColorBuffer* cb, int screenwidth, int screenheight, int skinRotation,
                            GfxstreamFormat pixelsFormat, void* outPixels, const Rect& rect,
                            const std::optional<std::array<float, 16>>& colorTransform) {
    // See b/292237104.
    m_globalState->lockGlobalState();

    m_globalState->getColorBufferScreenshot(cb, screenwidth, screenheight, skinRotation,
                                            pixelsFormat, outPixels, rect, colorTransform);

    m_globalState->unlockGlobalState();
}

namespace {

using Task = std::packaged_task<void()>;

void RunOnUiThreadTrampoline(void* data) {
    std::unique_ptr<Task> taskPtr(reinterpret_cast<Task*>(data));
    (*taskPtr)();
}

}  // namespace

void PostWorker::runTask(std::packaged_task<void()> task) {
    auto taskPtr = std::make_unique<Task>(std::move(task));
    if (m_mainThreadPostingOnly) {
        if (!get_gfxstream_window_operations().run_on_ui_thread) {
            GFXSTREAM_ERROR("m_runOnUiThread function ptr is NULL, going to crash");
        }
        get_gfxstream_window_operations().run_on_ui_thread(RunOnUiThreadTrampoline,
                                                           taskPtr.release(), false);
    } else {
        (*taskPtr)();
    }
}

bool PostWorker::isComposeTargetReady(uint32_t targetHandle) {
    // Even if the target ColorBuffer has already been destroyed, the compose future should have
    // been waited and set to the ready state.
    for (auto i = m_composeTargetToComposeFuture.begin();
         i != m_composeTargetToComposeFuture.end();) {
        auto& composeFuture = i->second;
        if (composeFuture.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            i = m_composeTargetToComposeFuture.erase(i);
        } else {
            i++;
        }
    }
    if (m_composeTargetToComposeFuture.find(targetHandle) == m_composeTargetToComposeFuture.end()) {
        return true;
    }
    return false;
}

}  // namespace host
}  // namespace gfxstream
