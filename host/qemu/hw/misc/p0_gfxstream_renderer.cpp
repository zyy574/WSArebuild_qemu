/*
 * P0 P2: 官方 renderer 接入（改编自 android-qemu2-glue/emulation/virtio-gpu-gfxstream-renderer.cpp，
 * 源 pin：platform/external/qemu @ emu-main-dev 538bcdea5479b3857cd8885cbb9306bfec9c7247）
 *
 * 与官方原件的差异（仅三处，均因 pin 规则"以 37.4.2 DLL 导出面为准"）：
 *   1. android/utils/dll.h 不在本树 -> 用 LoadLibraryA/GetProcAddress 等价实现；
 *   2. 官方 LIST 里的 stream_renderer_set_service_ops 在 37.4.2 DLL 中不存在 -> 列为可选，不参与失败判定；
 *   3. 同一原因，不调用该项。
 */
#include "qemu/osdep.h"
#include <windows.h>

extern "C" {
#include "host-common/goldfish_pipe.h"
#define GFXSTREAM_NO_IOVEC
#include "gfxstream/virtio-gpu-gfxstream-renderer.h"
#include "gfxstream/virtio-gpu-gfxstream-renderer-goldfish.h"
#include "gfxstream/virtio-gpu-gfxstream-renderer-unstable.h"
}

#define P0_GFX_LOG2 "p0-renderer-bind.txt"

#define LIST_STREAM_RENDERER_API(f) \
    f(stream_renderer_init) \
    f(stream_renderer_teardown) \
    f(stream_renderer_resource_create) \
    f(stream_renderer_resource_unref) \
    f(stream_renderer_context_destroy) \
    f(stream_renderer_submit_cmd) \
    f(stream_renderer_transfer_read_iov) \
    f(stream_renderer_transfer_write_iov) \
    f(stream_renderer_get_cap_set) \
    f(stream_renderer_fill_caps) \
    f(stream_renderer_resource_attach_iov) \
    f(stream_renderer_resource_detach_iov) \
    f(stream_renderer_ctx_attach_resource) \
    f(stream_renderer_ctx_detach_resource) \
    f(stream_renderer_resource_get_info) \
    f(stream_renderer_flush) \
    f(stream_renderer_create_blob) \
    f(stream_renderer_export_blob) \
    f(stream_renderer_resource_map) \
    f(stream_renderer_resource_unmap) \
    f(stream_renderer_context_create) \
    f(stream_renderer_create_fence) \
    f(stream_renderer_resource_map_info) \
    f(stream_renderer_vulkan_info) \

#define FUNCTION_(api) decltype(api)* api;
struct stream_renderer_funcs { LIST_STREAM_RENDERER_API(FUNCTION_) };
#undef FUNCTION_
static struct stream_renderer_funcs s_render;

static FILE *p0_log(void)
{
    static FILE *f;
    static bool tried;
    if (!tried) {
        tried = true;
        /* 诊断默认关闭；仅在显式 P0_GFX_LOG=1 时开启。
         * 优先写到 P0_GFX_HOST_LOG 同目录；独立运行时回退到
         * WSAREBUILD_LOG_DIR（默认 log），避免任何硬编码盘符路径。 */
        const char *on = getenv("P0_GFX_LOG");
        const char *lp = getenv("P0_GFX_HOST_LOG");
        if (on && *on && strcmp(on, "0") != 0) {
            char path[1024];
            if (lp && *lp && strcmp(lp, "NUL") != 0) {
                snprintf(path, sizeof(path), "%s", lp);
                char *s1 = strrchr(path, '\\');
                char *s2 = strrchr(path, '/');
                char *s = (s1 > s2) ? s1 : s2;
                if (s) *s = '\0'; else path[0] = '\0';
                if (path[0]) {
                    size_t n = strlen(path);
                    snprintf(path + n, sizeof(path) - n, "/" P0_GFX_LOG2);
                    f = fopen(path, "w");
                }
            } else {
                const char *ld = getenv("WSAREBUILD_LOG_DIR");
                snprintf(path, sizeof(path), "%s/%s",
                         (ld && *ld) ? ld : "log", P0_GFX_LOG2);
                f = fopen(path, "w");
            }
        }
    }
    return f;
}
#define P0F(...) do { FILE *f_ = p0_log(); if (f_) { fprintf(f_, __VA_ARGS__); fflush(f_); } } while (0)

/* C-callable entry (pc_q35.c) */
extern "C" int p0_gfx_renderer_load(void)
{
    HMODULE lib;
    int bound = 0, missing = 0;

    P0F("[p0-render] load start\n");
    lib = LoadLibraryA("libgfxstream_backend.dll");
    if (!lib) {
        P0F("[p0-render] LoadLibrary failed err=%lu\n", GetLastError());
        return -1;
    }
    P0F("[p0-render] LoadLibrary ok %p\n", (void *)lib);

#define FUNCTION_(api) \
    { \
        FARPROC sym = GetProcAddress(lib, #api); \
        if (sym) { \
            s_render.api = reinterpret_cast<decltype(api)*>(sym); bound++; \
        } else { \
            P0F("[p0-render] missing %s\n", #api); missing++; \
        } \
    }
    LIST_STREAM_RENDERER_API(FUNCTION_)
#undef FUNCTION_

    P0F("[p0-render] bound=%d missing=%d\n", bound, missing);

    /* 37.4.2 DLL 无此导出，按 pin 规则列为可选 */
    {
        FARPROC opt = GetProcAddress(lib, "stream_renderer_set_service_ops");
        P0F("[p0-render] optional stream_renderer_set_service_ops = %p\n", (void *)opt);
    }
    return missing == 0 ? 0 : -2;
}

/*
 * EX5 P3: 原来这里有一层 stream_renderer_* 转发（手工从 DLL 取指针）。
 * 现在设备侧走 hw/display/virglshim，由 import lib 直接导入官方 DLL 的
 * stream_renderer_*，两者会在链接期重复，故删除转发，只保留绑定表本身
 * （p0_gfx_renderer_load 仍用于打印 bound/missing 诊断）。
 */
