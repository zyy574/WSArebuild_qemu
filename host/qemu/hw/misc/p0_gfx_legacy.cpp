/*
 * P0：用 37.4.2（官方 libgfxstream_backend.dll）时期的 Renderer 头去调虚函数。
 *
 * 为什么需要这个文件：
 *   仓库 include/gfxstream-src 的头是 emu-main-dev（d047a572）版本，Renderer 虚表
 *   里比 37.4.2 多了 addressSpaceGraphicsConsumerReloadRingConfig 和
 *   getVulkanEmulationDeviceInfo 两项；而运行期的 Renderer 对象来自官方 37.4.2
 *   DLL，虚表是旧布局。用新头直接调 setPostCallback / onGuestGraphicsProcessCreate
 *   会按错索引跳到别的虚函数上（大概率直接崩）。
 *
 * 做法：单独一个 TU，只包含 include/_gfxstream_old/render-utils/Renderer.h
 *   （42 个虚函数，与官方 emufork 里 RendererImpl.h 的 override 顺序一致），
 *   由编译器按官方布局算出虚表下标，再把 void* 当 Renderer* 调。
 */

#include "qemu/osdep.h"

#include "../../include/_gfxstream_old/render-utils/Renderer.h"

extern "C" void p0_gfx_legacy_set_post(void* renderer,
                                       gfxstream::Renderer::OnPostCallback cb,
                                       void* ctx)
{
    if (!renderer) {
        return;
    }
    static_cast<gfxstream::Renderer*>(renderer)->setPostCallback(cb, ctx, false, 0);
}

extern "C" void p0_gfx_legacy_process_create(void* renderer, unsigned long long id)
{
    if (!renderer) {
        return;
    }
    static_cast<gfxstream::Renderer*>(renderer)->onGuestGraphicsProcessCreate(
        (uint64_t)id);
}

extern "C" void p0_gfx_legacy_process_cleanup(void* renderer, unsigned long long id)
{
    if (!renderer) {
        return;
    }
    static_cast<gfxstream::Renderer*>(renderer)->cleanupProcGLObjects((uint64_t)id);
}
