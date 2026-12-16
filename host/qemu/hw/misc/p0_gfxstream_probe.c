/*
 * P0 移植件：把官方 emulator 的渲染后端（libgfxstream_backend.dll）在改造树里
 * 真正加载并初始化，作为阶段2/阶段3 的共同前置。
 *
 * 官方做法：QEMU 导入 libgfxstream_backend 的符号，caller 侧调 initLibrary()
 * 建立 renderer，再把 renderer 挂到 "opengles" pipe 服务（android_setOpenglesRenderer）
 * 或 virtio-gpu-3d 的 stream_renderer_* 接口上。
 */
#include "qemu/osdep.h"
#include "qemu/log.h"

#define P0_GFX_LOG "p0-gfxstream.txt"

static FILE *p0_gfx_log(void)
{
    static FILE *f;
    if (!f) {
        const char *dir = getenv("WSAREBUILD_LOG_DIR");
        char path[1024];
        if (!dir || !*dir) dir = "log";
        snprintf(path, sizeof(path), "%s/%s", dir, P0_GFX_LOG);
        f = fopen(path, "w");
    }
    return f;
}

#define P0GF(...) do { FILE *f_ = p0_gfx_log(); if (f_) { fprintf(f_, __VA_ARGS__); fflush(f_); } } while (0)

void p0_gfxstream_probe(void)
{
    HMODULE h;
    FARPROC p_init, p_setgl, p_setwin, p_sr_init, p_sr_fillcaps, p_sr_vkinfo, p_sr_teardown;
    int rc = -1;
    typedef int (*init_lib_fn)(void);
    typedef int (*sr_init_fn)(int, void *);
    typedef void (*sr_fillcaps_fn)(int);
    typedef int (*sr_vkinfo_fn)(char *);

    P0GF("[p0-gfx] probe start\n");

    h = LoadLibraryA("libgfxstream_backend.dll");
    if (!h) {
        P0GF("[p0-gfx] LoadLibrary failed err=%lu\n", GetLastError());
        return;
    }
    P0GF("[p0-gfx] LoadLibrary ok hmod=%p\n", (void *)h);

    p_init      = GetProcAddress(h, "initLibrary");
    p_setgl     = GetProcAddress(h, "android_setOpenglesRenderer");
    p_setwin    = GetProcAddress(h, "gfxstream_backend_setup_window");
    p_sr_init   = GetProcAddress(h, "stream_renderer_init");
    p_sr_fillcaps = GetProcAddress(h, "stream_renderer_fill_caps");
    p_sr_vkinfo = GetProcAddress(h, "stream_renderer_vulkan_info");
    p_sr_teardown = GetProcAddress(h, "stream_renderer_teardown");

    P0GF("[p0-gfx] exports: initLibrary=%p setOpenglesRenderer=%p setup_window=%p\n",
         (void *)p_init, (void *)p_setgl, (void *)p_setwin);
    P0GF("[p0-gfx] exports: sr_init=%p sr_fill_caps=%p sr_vulkan_info=%p sr_teardown=%p\n",
         (void *)p_sr_init, (void *)p_sr_fillcaps, (void *)p_sr_vkinfo, (void *)p_sr_teardown);

    /* 实测：initLibrary() 在无 emulator.exe 宿主环境时会在机器初始化阶段崩溃
     * （p0-s1-console.txt 0 字节），因此默认只做加载与导出寻址，真正初始化需走
     * 官方宿主环境或补 window/EGL 上下文。设置 P0_GFX_INIT=1 才尝试调用。 */
    if (p_init && getenv("P0_GFX_INIT")) {
        rc = ((init_lib_fn)p_init)();
        P0GF("[p0-gfx] initLibrary() -> %d\n", rc);
    }

    if (p_sr_vkinfo) {
        char buf[512];
        memset(buf, 0, sizeof(buf));
        rc = ((sr_vkinfo_fn)p_sr_vkinfo)(buf);
        P0GF("[p0-gfx] stream_renderer_vulkan_info -> %d, '%s'\n", rc, buf);
    }

    P0GF("[p0-gfx] probe done\n");
}
