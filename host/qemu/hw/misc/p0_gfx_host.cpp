/*
 * P0 P2: 宿主渲染后端 + opengles pipe 服务端（照官方实现，去掉快照/截图部分）
 *
 * 来源：
 *   - 渲染后端 = 本地 gfxstream 源码 gfxstream-src（其 render-utils 头与官方
 *     platform/hardware/google/gfxstream @ emu-main-dev d047a572 逐字节相同），
 *     已用 clang-cl 编成静态库 gfxstream-build-clangcl；
 *   - opengles pipe 协议 = 官方 platform/external/qemu @ emu-main-dev
 *     android/android-emu/android/opengl/OpenglEsPipe.cpp（本次改编）。
 * 去掉：Snapshotter/GfxstreamStreamAdapter、截图保存、GLProcessPipe、Fuchsia 模式。
 */
#include "qemu/osdep.h"
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <dbghelp.h>   /* MiniDumpWriteDump：崩溃时落 minidump 供离线分析 */
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <memory>
#include <string.h>
#include <string>
#include <imm.h>
#include <mutex>
#include <map>
#include <deque>
#include <optional>
#include <thread>
#include <vector>

#include "render-utils/RenderLib.h"   // gfxstream::RenderLib / RenderLibPtr
#include "render-utils/render_api.h"  // gfxstream::initLibrary()（静态后端，同版本）
#include "render-utils/Renderer.h"
#include "render-utils/RenderChannel.h"
#include "host-common/AndroidPipe.h"
#include "host-common/VmLock.h"
#include "host-common/address_space_device.h"
#include "host-common/goldfish_sync.h"
#include "gfxstream/host/p0_layer_sink.h"
#include "gfxstream/host/display_operations.h"  /* 多显示默认注册表 sDisplayInfos */
#include "aemu/base/system/System.h"

#ifndef P0_GFX_HOST_LOG
#define P0_GFX_HOST_LOG "p0-gfx-host.txt"
#endif

static FILE *s_p0log;
/* P0_GFX_LOG env enables hot-path diagnostics. Default OFF: every LOGF call
 * used to fopen/fprintf/fflush synchronously (and every guest GL send logged
 * send-enter/send-exit), which dominated guest sys time and stalled present.
 * Set P0_GFX_LOG=1 explicitly for debug runs. */
static bool p0_gfx_log_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("P0_GFX_LOG");
        on = (e && *e && strcmp(e, "0") != 0) ? 1 : 0;
    }
    return on != 0;
}
/* P0: 热路径 env 开关只查一次（每条 pipe 命令里多次 getenv 纯浪费）。 */
static bool p0EnvFlag(const char* name)
{
    const char* e = getenv(name);
    return e && *e && strcmp(e, "0") != 0;
}
#define P0_GFX_LOG_OPEN() do { if (!s_p0log) { const char* _lp = getenv("P0_GFX_HOST_LOG"); char _path[1024]; if (!_lp || !*_lp) { const char* _ld = getenv("WSAREBUILD_LOG_DIR"); snprintf(_path, sizeof(_path), "%s/%s", (_ld && *_ld) ? _ld : "log", P0_GFX_HOST_LOG); _lp = _path; } s_p0log = fopen(_lp, "w"); } } while (0)
/* Low-volume lines that callers/verification rely on even when hot logging is off. */
#define LOGF_ALWAYS(...) do { P0_GFX_LOG_OPEN(); if (s_p0log) { fprintf(s_p0log, __VA_ARGS__); fflush(s_p0log); } } while (0)
/* P0_GFX_HOST_LOG env overrides the compile-time path (ARM64 package runs
 * from D:\NewWSA_test where the F: path does not exist). Default unchanged. */
#define LOGF(...) do { if (p0_gfx_log_on()) { P0_GFX_LOG_OPEN(); if (s_p0log) { fprintf(s_p0log, __VA_ARGS__); fflush(s_p0log); } } } while (0)

/* 崩溃日志与 p0-gfx-host.txt 放同一目录：ARM 包在 D: 下运行时 F: 路径不存在，
 * 否则 VEH 拿不到任何崩溃现场。目录取 P0_GFX_HOST_LOG 的父目录。 */
static const char* p0_log_dir(void)
{
    static char dir[MAX_PATH] = {0};
    static bool inited = false;
    if (!inited) {
        inited = true;
        const char* lp = getenv("P0_GFX_HOST_LOG");
        if (lp && *lp) {
            snprintf(dir, sizeof(dir), "%s", lp);
            char* s1 = strrchr(dir, '\\');
            char* s2 = strrchr(dir, '/');
            char* s = (s1 > s2) ? s1 : s2;
            if (s) *s = '\0';
        }
        if (!dir[0]) {
            const char* d = getenv("WSAREBUILD_LOG_DIR");
            snprintf(dir, sizeof(dir), "%s", (d && *d) ? d : "log");
        }
    }
    return dir;
}

/* P0_PERF：最后一次"回复已可读"的 QPC 时刻（host 记录的），用于算 guest 唤醒延迟 */
static std::atomic<uint64_t> g_perfEvtQpc{0};
/* P0_PERF：最后一次 guest 命令到达宿主时的 QPC 时刻，用于算"宿主处理+回复"耗时 */
static std::atomic<uint64_t> g_perfSendQpc{0};
static std::atomic<uint64_t> g_perfRenderSumUs{0};
static std::atomic<int> g_perfRenderCnt{0};

using ChannelBuffer = gfxstream::RenderChannel::Buffer;
using gfxstream::RenderChannel;
using gfxstream::RenderChannelPtr;
using ChannelState = gfxstream::RenderChannel::State;
using IoResult = gfxstream::RenderChannel::IoResult;

namespace {
static RenderChannelPtr g_warm;
static RenderChannelPtr p0TakeWarmChannel() {
    RenderChannelPtr r;
    r.swap(g_warm);
    return r;
}
static uint64_t p0NowMs() {
    LARGE_INTEGER f, c;
    static uint64_t fq = 0;
    if (!fq) { QueryPerformanceFrequency(&f); fq = (uint64_t)f.QuadPart; }
    QueryPerformanceCounter(&c);
    return (uint64_t)(c.QuadPart * 1000 / fq);
}

/* 照官方 37.4.2：guest 显示 1280x720（hw.lcd 1280x720 / dpi160）,不是 1080x2400 */
static int g_dispW = 1280;
static int g_dispH = 720;
static int g_dispDpi = 160;

static gfxstream::RenderLibPtr sRenderLib;
static gfxstream::RendererPtr sRenderer;

/* P0 P3.5：guest gralloc 通过 refcount pipe 在 GraphicBuffer 释放时关闭 fd，
 * host 侧的 RefcountPipe 必须在最后一个引用消失时通知 gfxstream 释放 ColorBuffer。 */
extern "C" void p0_gfx_on_last_color_buffer_ref(unsigned int handle)
{
    if (!sRenderLib || handle == 0) {
        return;
    }
    gfxstream::OnLastColorBufferRef cb = sRenderLib->getOnLastColorBufferRef();
    if (cb) {
        cb(handle);
    }
}

/* 出画阶段崩溃定位：装一个只关心 0xC0000005 的向量异常处理器，把
 * 异常地址 + 所属模块 + 模块内偏移写到 log/p0-crash.txt（配合 llvm-objdump 定位）。 */
static LONG WINAPI p0_veh(EXCEPTION_POINTERS* ep)
{
    if (ep && ep->ExceptionRecord &&
        ep->ExceptionRecord->ExceptionCode == 0xC0000005) {
        /* 日志/栈扫描本身不能再触发 AV（否则原始异常现场会被二次崩溃覆盖）；
         * 重入直接放行，栈扫描前先用 VirtualQuery 限定在已提交可读区域。 */
        static volatile LONG s_inVeh = 0;
        if (InterlockedCompareExchange(&s_inVeh, 1, 0) != 0) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        struct P0VehGuard {
            ~P0VehGuard() { InterlockedExchange(&s_inVeh, 0); }
        } vehGuard;
        static int s_n = 0;
        if (s_n++ < 4) {
            void* addr = ep->ExceptionRecord->ExceptionAddress;
            char crashPath[MAX_PATH];
            snprintf(crashPath, sizeof(crashPath), "%s/p0-crash.txt", p0_log_dir());
            FILE* f = fopen(crashPath, "a");
            if (f) {
                setvbuf(f, nullptr, _IONBF, 0); /* 每行立即落盘，避免二次崩溃丢原始现场 */
                HMODULE mod = nullptr;
                char path[MAX_PATH] = {0};
                GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCSTR)addr, &mod);
                if (mod) GetModuleFileNameA(mod, path, sizeof(path));
                fprintf(f, "[p0-veh] av addr=%p fault=%p info0=%llx module=%s off=0x%llx\n", addr,
                        (void*)ep->ExceptionRecord->ExceptionInformation[1],
                        (unsigned long long)ep->ExceptionRecord->ExceptionInformation[0], path,
                        (unsigned long long)((char*)addr - (char*)mod));
                /* 走栈：扫 sp 起 2KB 范围内的字，凡是落在已加载模块映像里的都记下来
                 * （模块 + 模块内偏移），这样即便不知道符号也能看出是谁调进驱动的。 */
                CONTEXT* c = ep->ContextRecord;
                if (c) {
#if defined(_M_ARM64)
                    /* ARM64 CONTEXT: Pc/Sp (no Rip/Rsp fields).  Dump the full
                     * integer register file: for the OpenGLOn12 memcpy AV we
                     * need x0..x2 (dst/src/len), x30 (caller in OpenGLOn12),
                     * x19/x21 (state-atom index/context in st_validate_state)
                     * to tell a gfxstream state mismatch from a driver bug. */
                    uintptr_t spv = (uintptr_t)c->Sp;
                    fprintf(f, "[p0-veh] tid=%lu pc=%p sp=%p\n",
                            (unsigned long)GetCurrentThreadId(), (void*)c->Pc, (void*)c->Sp);
                    fprintf(f, "[p0-veh] regs x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx x5=%llx x6=%llx x7=%llx\n",
                            (unsigned long long)c->X[0], (unsigned long long)c->X[1],
                            (unsigned long long)c->X[2], (unsigned long long)c->X[3],
                            (unsigned long long)c->X[4], (unsigned long long)c->X[5],
                            (unsigned long long)c->X[6], (unsigned long long)c->X[7]);
                    fprintf(f, "[p0-veh] regs x8=%llx x9=%llx x10=%llx x11=%llx x12=%llx x13=%llx x14=%llx x15=%llx\n",
                            (unsigned long long)c->X[8], (unsigned long long)c->X[9],
                            (unsigned long long)c->X[10], (unsigned long long)c->X[11],
                            (unsigned long long)c->X[12], (unsigned long long)c->X[13],
                            (unsigned long long)c->X[14], (unsigned long long)c->X[15]);
                    fprintf(f, "[p0-veh] regs x16=%llx x17=%llx x18=%llx x19=%llx x20=%llx x21=%llx x22=%llx x23=%llx\n",
                            (unsigned long long)c->X[16], (unsigned long long)c->X[17],
                            (unsigned long long)c->X[18], (unsigned long long)c->X[19],
                            (unsigned long long)c->X[20], (unsigned long long)c->X[21],
                            (unsigned long long)c->X[22], (unsigned long long)c->X[23]);
                    fprintf(f, "[p0-veh] regs x24=%llx x25=%llx x26=%llx x27=%llx x28=%llx x29=%llx x30=%llx\n",
                            (unsigned long long)c->X[24], (unsigned long long)c->X[25],
                            (unsigned long long)c->X[26], (unsigned long long)c->X[27],
                            (unsigned long long)c->X[28], (unsigned long long)c->X[29],
                            (unsigned long long)c->X[30]);
#else
                    uintptr_t spv = (uintptr_t)c->Rsp;
                    fprintf(f, "[p0-veh] tid=%lu rip=%p rsp=%p\n",
                            (unsigned long)GetCurrentThreadId(), (void*)c->Rip, (void*)c->Rsp);
#endif
                    /* 只扫已提交且可读的栈页，避免越过 guard page 把 VEH 自己打崩 */
                    MEMORY_BASIC_INFORMATION smbi = {};
                    if (spv &&
                        VirtualQuery((LPCVOID)spv, &smbi, sizeof(smbi)) &&
                        smbi.State == MEM_COMMIT &&
                        !(smbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
                        uintptr_t regEnd = (uintptr_t)smbi.BaseAddress + smbi.RegionSize;
                        uintptr_t scanEnd = spv + 4096 * sizeof(uintptr_t);
                        if (scanEnd > regEnd) scanEnd = regEnd;
                        int hits = 0;
                        for (uintptr_t a = spv; a + sizeof(uintptr_t) <= scanEnd && hits < 60;
                             a += sizeof(uintptr_t)) {
                            uintptr_t v = *(uintptr_t*)a;
                            if (v < 0x10000 || v > 0x00007FFFFFFFFFFFULL) continue;
                            HMODULE m2 = nullptr;
                            char p2[MAX_PATH] = {0};
                            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                               (LPCSTR)v, &m2);
                            if (!m2) continue;
                            GetModuleFileNameA(m2, p2, sizeof(p2));
                            /* 只保留 .dll/.exe 里的代码地址，跳过纯数据指针 */
                            MEMORY_BASIC_INFORMATION mbi = {};
                            if (!VirtualQuery((LPCVOID)v, &mbi, sizeof(mbi))) continue;
                            if (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ |
                                               PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) {
                                fprintf(f, "[p0-veh]   [+%04x] %p %s+0x%llx\n",
                                        (unsigned)(a - spv), (void*)v, p2,
                                        (unsigned long long)((char*)v - (char*)m2));
                                hits++;
                            }
                        }
                    }
                }
                fclose(f);
            }
            /* P0_MINIDUMP=1：把崩溃现场写成 minidump，供离线 cdb 看
             * 「所有线程的栈」。nvoglv64 的 AV 只出现在驱动内部线程上，
             * 光靠扫当前线程栈看不出是谁把它带崩的，必须看全线程。 */
            static bool s_dumped = false;
            if (!s_dumped && getenv("P0_MINIDUMP")) {
                s_dumped = true;
                HMODULE dbg = LoadLibraryA("dbghelp.dll");
                if (dbg) {
                    typedef BOOL (WINAPI *PFN_MDWD)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                                    PMINIDUMP_EXCEPTION_INFORMATION,
                                                    PMINIDUMP_USER_STREAM_INFORMATION,
                                                    PMINIDUMP_CALLBACK_INFORMATION);
                    PFN_MDWD mdwd = (PFN_MDWD)GetProcAddress(dbg, "MiniDumpWriteDump");
                    if (mdwd) {
                        char dmpPath[MAX_PATH];
                        snprintf(dmpPath, sizeof(dmpPath), "%s/p0-crash.dmp", p0_log_dir());
                        HANDLE hf = CreateFileA(dmpPath,
                                                GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                                FILE_ATTRIBUTE_NORMAL, nullptr);
                        if (hf != INVALID_HANDLE_VALUE) {
                            MINIDUMP_EXCEPTION_INFORMATION mei = {};
                            mei.ThreadId = GetCurrentThreadId();
                            mei.ExceptionPointers = ep;
                            mei.ClientPointers = FALSE;
                            /* MiniDumpWithThreadInfo(0x1000) | MiniDumpWithUnloadedModules(0x20) */
                            mdwd(GetCurrentProcess(), GetCurrentProcessId(), hf,
                                (MINIDUMP_TYPE)(0x1020), &mei, nullptr, nullptr);
                            CloseHandle(hf);
                        }
                    }
                }
            }
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* ---- 官方语义：gfxstream 的窗口属于一个"UI 线程"，该线程必须有消息循环 ---- */
static HWND g_hwnd = nullptr;
static DWORD g_uiTid = 0;
static int g_clientW = 1280, g_clientH = 720;
/* Set by the UI thread only after the frame client has been measured/adjusted
 * and g_clientW/H are final.  p0_gfx_host_init must wait for this before
 * snapshotting the size for showOpenGLSubwindow: g_hwnd becomes non-null
 * right after CreateWindowEx, well before g_clientW/H reflect P0_DISPLAY_SIZE. */
static volatile LONG g_winReady = 0;
/* Configured single-screen content size.  WM_GETMINMAXINFO runs during
 * CreateWindowEx, before the UI thread has measured g_clientW/H; using those
 * defaults (1280x720) clamped large windows (e.g. 2560x1440) down to
 * 1280x720.  Keep the requested size here and lock min=max to it. */
static int g_mainWinW = 0, g_mainWinH = 0;

/* ---- P0 M1: per-task HWND table (P0_M1=1 only) -------------------------
 * gfxstream's layer sink runs on the render thread; it only copies the layer
 * rects here (under g_m1Mx) and pokes the UI thread with WM_APP+3.  All HWND
 * work happens on the UI thread inside p0_wndproc / p0_m1_sync_windows.
 * With P0_M1 unset, g_m1Enabled stays false and none of this runs. */
struct P0M1Group {
    int id = 0;                 /* stable across frames; USERDATA = id + 1 */
    HWND hwnd = nullptr;        /* nullptr = no HWND yet (desktop uses g_hwnd) */
    bool desktop = false;
    RECT src = {0, 0, 0, 0};    /* guest display pixels = g_postBuf coords */
    RECT applied = {0, 0, 0, 0};/* src last applied to the HWND position */
    uint64_t lastSeq = 0;       /* frame seq that last saw this group */
    int caption = 0;            /* measured caption-bar height, 0 = unknown */
    bool stale = false;         /* carried over from an inconclusive frame */
    DWORD lastSeenMs = 0;       /* wall clock of the last conclusive sighting */
};
static bool g_m1Enabled = false;
/* 熔断：分组抖动时会每帧销毁/重建 app 窗（多显示、或 SurfaceFlinger 把整屏
 * 预合成成 1 层时都出现过），UI 线程被 CreateWindowEx 拖死，用户连拖窗口都
 * 做不到。一旦 1 秒内建窗超过阈值就永久停建，只保留主窗与既有窗口。 */
static bool g_m1BuildFuse = false;
static std::mutex g_m1Mx;
static std::vector<P0M1Group> g_m1Groups;
static int g_m1NextId = 1;
static uint64_t g_m1FrameSeq = 0;
static uint64_t g_m1SinkCalls = 0;

/* ---- P0 M1.2: per-app windows are GL surfaces, not GDI blit targets ------
 * The renderer draws a cropped region of the composed frame texture straight
 * into each window surface, so nothing here touches pixels.  All we hand over
 * is the HWND, the client size and a normalized crop. */
static void p0_m1_log(const char* fmt, ...);
typedef void (*P0WinAddFn)(void* hwnd, int w, int h, float l, float t, float r, float b);
typedef void (*P0WinUpdateFn)(void* hwnd, float l, float t, float r, float b);
typedef void (*P0WinRemoveFn)(void* hwnd);
typedef void (*P0SkipSetFn)(const int32_t* rects, int32_t count);
static P0WinAddFn g_p0WinAdd = nullptr;
static P0WinUpdateFn g_p0WinUpdate = nullptr;
static P0WinRemoveFn g_p0WinRemove = nullptr;
static P0SkipSetFn g_p0SkipSet = nullptr;

/* M4 route B: one HWND per physical display (display 0 keeps the desktop
 * window g_hwnd).  paint_multi_display_window forwards the display's color
 * buffer to the renderer, which draws it whole into that HWND.  Windows are
 * tagged GWLP_USERDATA = 0x80000000|displayId so the shared wndproc never
 * GDI-paints them and handles their close itself. */
typedef int (*P0PaintMultiFn)(void* hwnd, uint32_t cbHandle, int rotation, int targetW,
                              int targetH);
typedef void (*P0MultiRemoveFn)(void* hwnd);
typedef int (*P0SuspendMultiFn)(void* hwnd);
typedef int (*P0RepaintMultiFn)(void* hwnd);
static P0PaintMultiFn g_p0PaintMulti = nullptr;
static P0MultiRemoveFn g_p0MultiRemove = nullptr;
static P0SuspendMultiFn g_p0SuspendMulti = nullptr;
static P0RepaintMultiFn g_p0RepaintMulti = nullptr;
/* TK-S4-D capture exports (stream_renderer_p0_* pattern; loaded next to
 * g_p0PaintMulti). Null on old DLLs -> CAPTURE replies capture failed. */
typedef int (*P0ResetMultiFn)(void* hwnd);
typedef int (*P0SetLogicalSizeFn)(uint32_t displayId, uint32_t width, uint32_t height);
typedef int (*P0CaptureDisplayFn)(void* hwnd, const char* bmpPath);
typedef int (*P0CaptureMainFn)(const char* bmpPath);
typedef void* (*P0CaptureMainBitmapFn)();
typedef void* (*P0CaptureDisplayBitmapFn)(void* hwnd);
typedef int (*P0MainPostCountFn)(); /* §48 */
typedef void (*P0MainSigWantedFn)(int);                 /* §48 */
typedef int (*P0MainSigQueryFn)(unsigned char*, float*, int*); /* §48 */
static P0ResetMultiFn g_p0ResetMulti = nullptr;
static P0SetLogicalSizeFn g_p0SetLogicalSize = nullptr;
static P0CaptureDisplayFn g_p0CaptureDisplay = nullptr;
static P0CaptureMainFn g_p0CaptureMain = nullptr;
static P0CaptureMainBitmapFn g_p0CaptureMainBitmap = nullptr;         /* §42 */
static P0CaptureDisplayBitmapFn g_p0CaptureDisplayBitmap = nullptr;   /* §42 */
static P0MainPostCountFn g_p0MainPostCount = nullptr;                 /* §48 */
static P0MainSigWantedFn g_p0MainSigWanted = nullptr;                 /* §48 */
static P0MainSigQueryFn g_p0MainSigQuery = nullptr;                   /* §48 */
static int p0_main_post_count_now() { return g_p0MainPostCount ? g_p0MainPostCount() : 0; }
static void p0_main_sig_wanted(bool w) { if (g_p0MainSigWanted) g_p0MainSigWanted(w ? 1 : 0); }
static bool p0_main_sig_query(unsigned char* out576, float* mean, int* counter) {
    return g_p0MainSigQuery && g_p0MainSigQuery(out576, mean, counter);
}

struct P0MultiWin {
    uint32_t displayId = 0;
    HWND hwnd = nullptr;       /* GL child window (gfxstream surface) */
    HWND frameHwnd = nullptr;  /* S4 C2: popup parent carrying the caption */
    uint32_t w = 0, h = 0;     /* host content size (rotated when portrait) */
    uint32_t poseW = 0, poseH = 0; /* guest physical pose size (1280x720) */
    bool userSized = false;    /* free-window: keep size while bound/frozen instead of pose-derived */
    uint64_t paints = 0;
    bool pending = false;  /* UI-thread creation queued, hwnd not ready yet */
};
static std::mutex g_multiMx;
static std::vector<P0MultiWin> g_multiWins;

/* ===== S4 p0ctl: manager<->QEMU named-pipe control (TK-S4-C C1) =====
 * Frozen protocol: docs\当前\S4子工单\TK-S4-C-QEMU池窗结构与标题条.md
 * (identical text in TK-S4-A). Frame: uint32 LE len + UTF-8 JSON payload.
 * The pipe thread only reads frames; every window op is posted to the
 * UI thread (main window proc, WM_P0CTL_EXEC) and executed there --
 * window ops from random threads are the historical S1 wedge source. */
#define WM_P0CTL_EXEC (WM_APP + 0x10)

struct P0AppState {
    bool hasApp = false;
    wchar_t title[128] = {};
    HICON icon = nullptr;
};
/* Freeze-screen presentation mode (task 1, 2026-12-15): false = real
 * captured frame (default), true = fixed mask (blank background + app
 * icon, no capture at all). Set by the manager via SET_FREEZE_MASK. */
/* task 2 (2026-12-15): four display slots -- slot0 main (masked/unused),
 * slot1..3 the three external displays (guest 2/3/4, gfx 6/7/8). */
#define P0_SLOT_COUNT 4
static bool g_freezeMaskMode = false;
/* task 2: main screen shield -- set by manager (SET_MAIN_SHIELD on=1):
 * slot0 never binds an app frame and stays hidden. */
static bool g_mainShielded = false;
/* Portrait adaptation (step 1): last guest-reported display rotation in
 * degrees (0/90/180/270) per slot, as reported by the manager (AmHelper v4
 * read-only TOPS). Guest rendering is untouched; later steps map this to
 * host window geometry, gfxstream transform and input coordinates. */
static std::atomic<int> g_guestRot[P0_SLOT_COUNT]; /* zero-initialized */
/* P0 H3: active host logical override per slot (0 = none).  The guest
 * `wm size WxH -d N` changes the display's logical size while the physical
 * pose stays 1280x720; host composer renders a host-only WxH target and
 * input must be normalized against that logical size, not the pose. */
static std::atomic<int> g_p0LogicalW[P0_SLOT_COUNT]; /* zero-initialized */
static std::atomic<int> g_p0LogicalH[P0_SLOT_COUNT];
/* Successful multi-display presents per slot: drag-mask release waits for
 * frames presented after the resized child/surface is armed. */
static std::atomic<unsigned> g_p0SlotPaintSeq[P0_SLOT_COUNT];

/* Single conversion from guest display rotation degrees (AmHelper v4) to
 * the host visible clockwise 90-degree step applied by gfxstream when it
 * draws that display's composed cb into the host window (the inverse
 * rotation, so the logical portrait content is upright on the host). */
static int p0_guest_to_host_visual_rot(int guestDeg) {
    int g = ((guestDeg % 360) + 360) % 360;
    return ((4 - (g / 90)) & 3);
}
/* slot: 0=main(guest0/gfx0) 1=ext1(guest2/gfx6) 2=ext2(guest3/gfx7) 3=ext3(guest4/gfx8) */
static P0AppState g_appState[P0_SLOT_COUNT];
/* S4 C2 native caption metrics per slot (computed at creation). */
static int g_capH[P0_SLOT_COUNT] = {36, 36, 36, 36};
static int g_capBtnW[P0_SLOT_COUNT] = {45, 45, 45, 45};
static int g_capDpi[P0_SLOT_COUNT] = {96, 96, 96, 96};
/* ---- Taskbar identity (per-slot/per-app AppUserModelID) + DWM frame ----
 * Pool frames are top-level APPWINDOWs; without distinct AUMIDs Windows
 * groups all of them (same exe) into one stacked taskbar button. Setting
 * PKEY_AppUserModel_ID per window gives each screen/app its own button.
 * Loaded dynamically from propsys/dwmapi to avoid new link dependencies. */
struct P0Guid {
    unsigned int d1;
    unsigned short d2, d3;
    unsigned char d4[8];
};
struct P0PropVariant {
    unsigned short vt;
    unsigned short wReserved1, wReserved2, wReserved3;
    union {
        void* pv;
        const wchar_t* pwszVal;
    } u;
};
struct P0PropertyKey {
    P0Guid fmtid;
    unsigned int pid;
};
static void p0_set_app_user_model_id(HWND hwnd, const wchar_t* id)
{
    if (!hwnd || !id || !*id) return;
    typedef HRESULT(WINAPI* P0SHGetPropertyStoreForWindow)(HWND, const P0Guid*, void**);
    static P0SHGetPropertyStoreForWindow s_fn = nullptr;
    static bool s_tried = false;
    if (!s_tried) {
        s_tried = true;
        HMODULE d = LoadLibraryW(L"propsys.dll");
        if (d) s_fn = (P0SHGetPropertyStoreForWindow)(void*)GetProcAddress(d, "SHGetPropertyStoreForWindow");
    }
    if (!s_fn) return;
    static const P0Guid kIidIPropertyStore = {0x886D8EEB, 0x8CF2, 0x4446,
                                              {0x8D, 0x02, 0xCD, 0xBA, 0x1D, 0xBD, 0xCF, 0x99}};
    static const P0PropertyKey kPkeyAppUserModelId = {
        {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}}, 2};
    void* store = nullptr;
    if (FAILED(s_fn(hwnd, &kIidIPropertyStore, &store)) || !store) return;
    typedef HRESULT(WINAPI* P0StoreSetValue)(void*, const P0PropertyKey*, const P0PropVariant*);
    typedef HRESULT(WINAPI* P0StoreCommit)(void*);
    typedef unsigned long(WINAPI* P0StoreRelease)(void*);
    void** vtbl = *(void***)store;
    P0PropVariant pv = {};
    pv.vt = 31; /* VT_LPWSTR */
    pv.u.pwszVal = id;
    ((P0StoreSetValue)vtbl[6])(store, &kPkeyAppUserModelId, &pv);
    ((P0StoreCommit)vtbl[7])(store);
    ((P0StoreRelease)vtbl[2])(store);
}

struct P0Margins {
    int cxLeftWidth, cxRightWidth, cyTopHeight, cyBottomHeight;
};
/* Framed windows (WS_CAPTION|WS_THICKFRAME + zero NC via WM_NCCALCSIZE)
 * still get native DWM border/shadow/rounded corners once the frame is
 * extended into the client area. Popup windows get none of that. */
static void p0_dwm_extend_frame(HWND hwnd)
{
    if (!hwnd) return;
    typedef HRESULT(WINAPI* P0DwmExtend)(HWND, const P0Margins*);
    static P0DwmExtend s_fn = nullptr;
    static bool s_tried = false;
    if (!s_tried) {
        s_tried = true;
        HMODULE d = LoadLibraryW(L"dwmapi.dll");
        if (d) s_fn = (P0DwmExtend)(void*)GetProcAddress(d, "DwmExtendFrameIntoClientArea");
    }
    if (!s_fn) return;
    /* NOTE: do NOT extend glass over the whole client (-1 margins): GDI
     * caption painting (MDL2 glyphs/text) does not render on a glass
     * surface -- buttons/title vanished live with -1 margins. Zero margins
     * keep the client an opaque surface (caption paint works as with the
     * old popup style) while the framed style + corner preference still
     * give DWM border/rounding duty. */
    const P0Margins m = {0, 0, 0, 0};
    s_fn(hwnd, &m);
    /* Ask DWM for rounded corners (Win11): NC-zeroed custom frames don't
     * always get the automatic rounding/shadow treatment. */
    typedef HRESULT(WINAPI* P0DwmSetAttr)(HWND, unsigned int, const void*, unsigned int);
    static P0DwmSetAttr s_setAttr = nullptr;
    static bool s_triedAttr = false;
    if (!s_triedAttr) {
        s_triedAttr = true;
        HMODULE d = LoadLibraryW(L"dwmapi.dll");
        if (d) s_setAttr = (P0DwmSetAttr)(void*)GetProcAddress(d, "DwmSetWindowAttribute");
    }
    if (s_setAttr) {
        const int round = 2; /* DWMWCP_ROUND */
        s_setAttr(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &round, sizeof(round));
    }
}
static const int kP0SlotGfx[P0_SLOT_COUNT] = {0, 6, 7, 8};
static const int kP0SlotGuest[P0_SLOT_COUNT] = {0, 2, 3, 4};
static bool p0_slot_valid(int slot) { return slot >= 0 && slot < P0_SLOT_COUNT; }

/* P0 H3: drop the host logical-size override for a display slot.
 * H3 override is per DISPLAY while app windows are per APP: binding a new
 * owner or clearing the old one must never inherit the previous owner's
 * logical size (made newly launched apps render letterboxed / grey until
 * the user dragged the window once). p0mgr re-applies the new frame's own
 * geometry after SET_APP. */
static void p0_clear_slot_logical(int slot)
{
    if (!p0_slot_valid(slot) || slot == 0) return;
    const int w = g_p0LogicalW[slot].load();
    const int h = g_p0LogicalH[slot].load();
    if (w == 0 && h == 0) return;
    if (g_p0SetLogicalSize) {
        const int ok = g_p0SetLogicalSize((uint32_t)kP0SlotGfx[slot], 0, 0);
        LOGF_ALWAYS("[p0-h3] clear logical slot=%d gfx=%d old=%dx%d ok=%d\n", slot, kP0SlotGfx[slot], w, h, ok);
    }
    g_p0LogicalW[slot].store(0);
    g_p0LogicalH[slot].store(0);
}

static int p0_slot_of_guest(int dispGuest)
{
    for (int i = 0; i < P0_SLOT_COUNT; i++) if (kP0SlotGuest[i] == dispGuest) return i;
    return -1;
}
static int p0_slot_of_gfx(int dispGfx)
{
    for (int i = 0; i < P0_SLOT_COUNT; i++) if (kP0SlotGfx[i] == dispGfx) return i;
    return -1;
}
/* Fixed virtio-multitouch dev index for a pool display: gfx6/slot1->1,
 * gfx7/slot2->2, gfx8/slot3->3 (dev 0 is the main display). Matches the
 * device creation order (local:0 main, local:1..3) and the guest
 * viewport-port association. Must NOT be derived from the sorted list
 * of currently live pool windows: per-app frames destroy a screen's GL
 * child on clear/freeze (p0_detach_gl_to_holder -> e.hwnd=nullptr), so
 * the live list shrinks and higher displays would be shifted to another
 * display's touch device (touch "lost" on windows whose screen index is
 * not contiguous from gfx6). */
static int p0_multi_touch_dev(uint32_t displayId)
{
    const int slot = p0_slot_of_gfx((int)displayId);
    return (slot > 0 && slot < P0_SLOT_COUNT) ? slot : -1;
}
static const wchar_t* p0_default_title(int slot)
{
    static const wchar_t* t[P0_SLOT_COUNT] = {L"P0 Android (gfxstream)", L"P0 Display 6", L"P0 Display 7",
                                              L"P0 Display 8"};
    return p0_slot_valid(slot) ? t[slot] : L"P0 Display";
}
static HWND p0_pool_hwnd(int slot)
{
    if (slot == 0) return g_hwnd;
    std::lock_guard<std::mutex> lk(g_multiMx);
    for (const P0MultiWin& e : g_multiWins) {
        if (e.displayId == (uint32_t)kP0SlotGfx[slot] && e.hwnd && IsWindow(e.hwnd)) return e.hwnd;
    }
    return nullptr;
}

/* P0 P3.5: drop the host-side EGL window surface/backbuffers of a hidden,
 * minimized or closed GL child.  The next paint recreates the target/surface
 * on the same HWND, so no guest-side state is lost. */
static void p0_release_multi_surface(HWND child, const char* why)
{
    if (child && IsWindow(child) && g_p0MultiRemove) {
        g_p0MultiRemove((void*)child);
        LOGF_ALWAYS("[p0-life] release surface child=%p why=%s\n", (void*)child,
                    why ? why : "?");
    }
}

/* P0 P3.5 lifecycle v2: hide/minimize suspends only the EGL window surface
 * (keeps lastTex/dims in gfxstream); show/restore repaints the cached frame
 * immediately so a static app does not stay blank until its next guest frame. */
static void p0_suspend_multi_surface(HWND child, const char* why)
{
    if (!child || !IsWindow(child)) return;
    if (g_p0SuspendMulti) {
        const int r = g_p0SuspendMulti((void*)child);
        LOGF_ALWAYS("[p0-life] suspend surface child=%p why=%s r=%d\n", (void*)child,
                    why ? why : "?", r);
    } else {
        p0_release_multi_surface(child, why);
    }
}

static void p0_repaint_multi_surface(HWND child, const char* why)
{
    if (!child || !IsWindow(child)) return;
    if (g_p0RepaintMulti) {
        const int r = g_p0RepaintMulti((void*)child);
        LOGF_ALWAYS("[p0-life] repaint surface child=%p why=%s r=%d\n", (void*)child,
                    why ? why : "?", r);
    }
}

static void p0_schedule_repaint(HWND owner)
{
    if (owner && IsWindow(owner)) SetTimer(owner, 0xA007, 30, nullptr);
}

/* ---- Per-app frames (lifecycle v2) ----
 * One host window per app, bound to the app for its whole lifetime.
 * Screen GL surfaces (main subWin + secondary children) are reparented
 * into the live app's frame; a frozen app's frame paints its captured
 * BMP under the same caption. Screen frames become invisible holders.
 * All frame manipulation runs on the UI thread (p0ctl exec + frame
 * messages), matching the existing window-thread discipline. */
struct P0CaptionUi {
    int hover = 0;    /* 0 none, 1 back, 2 min, 3 close */
    int pressed = 0;
};
struct P0AppFrame {
    std::string pkg;          /* utf8 package id (registry key) */
    HWND frame = nullptr;
    HWND glChild = nullptr;   /* bound screen GL child while live */
    int slot = -1;            /* bound/frozen screen slot (caption metrics) */
    int dispGuest = -1;
    bool frozen = false;
    bool minimized = false;   /* last reported WM_SIZE iconic state */
    bool hasApp = false;
    wchar_t title[128] = {};
    HICON icon = nullptr;
    HICON iconBig = nullptr;  /* high-res copy for the 256px mask/loading draw */
    HBITMAP bmp = nullptr;    /* frozen image */
    bool maskFrozen = false;  /* frozen in mask mode: no bmp, paint blank + icon */
    P0CaptionUi ui;
    /* Fixed geometry captured at creation. Never recomputed on bind:
     * recomputing from the dragged/minimized rect degenerated frames
     * into caption-height slivers over repeated freeze/thaw cycles. */
    int capH = 36, btnW = 45, dpi = 96;
    int frameW = 1280, frameH = 776;
    int contentW = 1280, contentH = 720;
    int nativeW = 1280, nativeH = 720; /* default pose aspect / content size */
    bool userSized = false;            /* user dragged/maximized/free-resized this frame */
    bool userGeom = false;             /* persisted/moved geometry exists for this app */
    bool maximized = false;
    int lastNormalW = 1280, lastNormalH = 776; /* last non-maximized window rect size */
    int lastLogicalW = 0, lastLogicalH = 0;   /* P0 H3 last committed logical size */
    bool inSizeMove = false;          /* WM_ENTERSIZEMOVE/WM_EXITSIZEMOVE tracking */
    bool resizeMask = false;          /* H3 drag mask: blank bg + centered app icon while resizing */
    bool resizeReleasePending = false;/* manager RESIZE_MASK_READY received; release after reload paints */
    ULONGLONG resizeExitTick = 0;     /* WM_EXITSIZEMOVE tick (safety fallback clock) */
    ULONGLONG resizeReleaseMinTick = 0;
    ULONGLONG resizeReleaseArmTick = 0;
    unsigned resizePaintBase = 0;     /* paint seq snapshot after final child size armed */
    ULONGLONG lastFreezeTick = 0;
    ULONGLONG lastBindTick = 0;
    bool revealPending = false;  /* GL child bound but hidden; frozen BMP still shown */
    bool holdReveal = false;     /* manager-launched bind: reveal only on REVEAL_APP */
    bool revealOnNextPaint = false;
    ULONGLONG revealEarliestTick = 0; /* §39: don't show GL before this tick (flush in-flight victim frame) */
    /* §48 content gate: 32x18 luma signature of the PREVIOUS owner's
     * frozen BMP captured at bind; reveal waits until the surface no
     * longer matches it (and is not blank) instead of guessing a delay. */
    std::vector<unsigned char> revealVictimSig;
    float revealVictimMean = -1.0f;
    bool revealAwaitContent = false;
    bool revealContentPassed = false; /* §48: paint glue verified the just-presented frame (slot>0) */
    ULONGLONG revealContentNextTry = 0;
    int revealPostBase = 0;       /* §48: present/post counter snapshot at bind, refreshed at REVEAL_APP exec */
    ULONGLONG revealExecTick = 0; /* §48: exec tick for the no-new-present 400ms static fallback */
    bool strokeActive = false;   /* a forwarded touch stroke is in progress */
    bool loading = false;        /* cold-boot placeholder: mask + scrolling "starting" bar */
    ULONGLONG loadStartTick = 0; /* marquee clock (timer 0xA005 only invalidates the bar band) */
    /* Flicker fix: WM_PAINT renders the whole frame into this offscreen
     * DIB and copies it with ONE BitBlt. Painting directly into the DWM
     * redirection surface let the compositor sample mid-paint (mask
     * background without icon/text/bar) -> occasional loading flicker. */
    HDC backDc = nullptr;
    HBITMAP backBmp = nullptr;
    int backW = 0, backH = 0;
};
static std::vector<P0AppFrame*> g_appFrames;
static P0AppFrame* g_pendingRevealBySlot[P0_SLOT_COUNT] = {};
static int g_pendingRevealPaints[P0_SLOT_COUNT] = {};
static P0AppFrame* g_screenOwnerFrame[P0_SLOT_COUNT] = {};

/* ---- Switch input gate (§36) ----
 * While a screen switch is in flight (manager capture -> freeze -> bind
 * -> am start -> reveal), clicks must not reach the guest: they landed
 * in the PREVIOUS app (still top in the guest, or still bound live in
 * its frame) and the "incoming" window showed/acted on the old app.
 * Two layers: a manager-held gate (INPUT_GATE, indefinite, covers the
 * pre-bind capture phase) and timed host gates armed at bind/freeze/
 * reveal/displacement. Caption buttons stay live; body input, wheel,
 * keys and touch strokes are swallowed. Stroke END (button-up) is
 * always delivered so the guest never sees a stuck pointer. */
static ULONGLONG g_slotGateUntil[P0_SLOT_COUNT] = {};
static bool g_slotGateHold[P0_SLOT_COUNT] = {};
static bool g_slotResizeMaskHold[P0_SLOT_COUNT] = {};
static bool p0_slot_input_gated(int slot)
{
    if (!p0_slot_valid(slot)) return false;
    if (g_slotGateHold[slot] || g_slotResizeMaskHold[slot]) return true;
    return GetTickCount64() < g_slotGateUntil[slot];
}
static void p0_slot_gate_arm(int slot, ULONGLONG untilMs)
{
    if (!p0_slot_valid(slot)) return;
    if (untilMs > g_slotGateUntil[slot]) g_slotGateUntil[slot] = untilMs;
}
static int p0_slot_of_frame_hwnd(HWND fh)
{
    for (auto* af : g_appFrames)
        if (af && af->frame == fh) return af->slot;
    return -1;
}
/* Slot for a P0GfxWindow-class window: tagged multi children carry
 * 0x80000000|dispGfx; the main window is slot 0; anything else -1. */
static int p0_slot_of_gfx_window(HWND h)
{
    const DWORD tag = (DWORD)(ULONG_PTR)GetWindowLongPtr(h, GWLP_USERDATA);
    if (tag & 0x80000000u) return p0_slot_of_gfx((int)(tag & 0x7fffffffu));
    return (h == g_hwnd) ? 0 : -1;
}

static P0AppFrame* p0_appframe_find(const std::string& pkg);
static bool p0_loading_create(const std::string& pkg, const std::wstring& title, const std::string& icon);
static P0AppFrame* p0_appframe_ensure(const std::string& pkg, int slot, int dispGuest);
static void p0_appframe_apply_icon(P0AppFrame* af, const std::string& iconPath);
static void p0_appframe_bind(P0AppFrame* af, int slot, int dispGuest, bool holdReveal);
static void p0_appframe_reveal(P0AppFrame* af, const char* why);
static bool p0_appframe_freeze(P0AppFrame* af, const wchar_t* bmpPathW);
static bool p0_freeze_tail(P0AppFrame* af, int slot);
static bool p0_appframe_freeze_bitmap(P0AppFrame* af, HBITMAP hb);
static bool p0_appframe_freeze_mask(P0AppFrame* af);
static void p0_appframe_clear(P0AppFrame* af);
static void p0_appframe_resize_mask_clear(P0AppFrame* af, bool revealChild, const char* why);
static bool p0_appframe_resize_mask_begin(P0AppFrame* af);
static bool p0_appframe_resize_mask_ready(P0AppFrame* af, int evW, int evH);
static void p0_apply_slot_rotation(int slot, int guestDeg);

struct P0CtlReq {
    std::string json;
    std::string reply;
    HANDLE done = nullptr;
};

/* minimal JSON field readers for the frozen protocol subset */
static void p0ctl_json_unescape(const char* s, size_t n, std::string& out)
{
    out.clear();
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '\\' && i + 1 < n) {
            char e = s[++i];
            switch (e) {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case 'r': out += '\r'; break;
            case 'u': {
                if (i + 4 < n) {
                    unsigned cp = 0;
                    bool hexok = true;
                    for (int k = 0; k < 4; k++) {
                        char h = s[i + 1 + k]; cp <<= 4;
                        if (h >= '0' && h <= '9') cp += (unsigned)(h - '0');
                        else if (h >= 'a' && h <= 'f') cp += (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp += (unsigned)(h - 'A' + 10);
                        else { hexok = false; break; }
                    }
                    if (hexok) {
                        i += 4;
                        if (cp < 0x80) out += (char)cp;
                        else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F)); }
                        else { out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F)); out += (char)(0x80 | (cp & 0x3F)); }
                    }
                }
                break;
            }
            default: out += e; break;
            }
        } else {
            out += c;
        }
    }
}
static bool p0ctl_jstr(const std::string& j, const char* key, std::string& out)
{
    std::string pat = std::string("\"") + key + "\"";
    size_t p = j.find(pat);
    if (p == std::string::npos) return false;
    p = j.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    p++;
    while (p < j.size() && (j[p] == ' ' || j[p] == '\t')) p++;
    if (p >= j.size() || j[p] != '"') return false;
    p++;
    std::string raw;
    bool closed = false;
    for (; p < j.size(); p++) {
        if (j[p] == '\\' && p + 1 < j.size()) { raw += j[p]; raw += j[p + 1]; p++; continue; }
        if (j[p] == '"') { closed = true; break; }
        raw += j[p];
    }
    if (!closed) return false;
    p0ctl_json_unescape(raw.data(), raw.size(), out);
    return true;
}
static bool p0ctl_jint(const std::string& j, const char* key, long& out)
{
    std::string pat = std::string("\"") + key + "\"";
    size_t p = j.find(pat);
    if (p == std::string::npos) return false;
    p = j.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    out = strtol(j.c_str() + p + 1, nullptr, 10);
    return true;
}
static std::wstring p0ctl_u8_to_wide(const std::string& s)
{
    std::wstring w;
    if (s.empty()) return w;
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return w;
    w.resize((size_t)n);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
static std::string p0ctl_wide_to_u8(const std::wstring& w)
{
    std::string s;
    if (w.empty()) return s;
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return s;
    s.resize((size_t)n);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
static std::string p0ctl_err(const char* e)
{
    return std::string("{\"ok\":false,\"error\":\"") + e + "\"}";
}

/* S4 C2 forward decls (definitions live with the caption helpers below). */
static HWND p0_frame_hwnd(int slot);
static void p0_caption_invalidate_slot(int slot, HWND frame, int btn);

/* runs on the UI thread (main window proc) */
static void p0ctl_exec_on_ui(P0CtlReq* req)
{
    std::string cmd;
    if (!p0ctl_jstr(req->json, "cmd", cmd)) {
        req->reply = p0ctl_err("bad json");
        SetEvent(req->done);
        return;
    }
    if (cmd == "SET_FREEZE_MASK") {
        /* task 1: global freeze presentation mode switch (manager setting).
         * 1 = fixed mask (blank bg + app icon, no capture); 0 = real frame. */
        long on = 0;
        p0ctl_jint(req->json, "on", on);
        g_freezeMaskMode = (on != 0);
        LOGF("[p0ctl] SET_FREEZE_MASK on=%d\n", g_freezeMaskMode ? 1 : 0);
        req->reply = "{\"ok\":true}";
    } else if (cmd == "SET_MAIN_SHIELD") {
        /* task 2: main screen (slot0) is masked out of the app pool --
         * never binds an app frame and stays hidden (desktop/system bars
         * remain on the guest's disp0, unseen). */
        long on = 0;
        p0ctl_jint(req->json, "on", on);
        g_mainShielded = (on != 0);
        if (g_mainShielded && g_hwnd) ShowWindow(g_hwnd, SW_HIDE);
        LOGF("[p0ctl] SET_MAIN_SHIELD on=%d\n", g_mainShielded ? 1 : 0);
        req->reply = "{\"ok\":true}";
    } else if (cmd == "SET_ROTATION") {
        /* Portrait adaptation (step 1): record the guest-reported rotation
         * only -- no geometry/transform/input change in this step. */
        long dg = -1, rot = 0;
        int slot = -1;
        if (!p0ctl_jint(req->json, "dispGuest", dg) || (slot = p0_slot_of_guest((int)dg)) < 0 ||
            !p0ctl_jint(req->json, "rotation", rot)) {
            req->reply = p0ctl_err("bad dispGuest/rotation");
        } else {
            g_guestRot[slot].store((int)rot);
            p0_apply_slot_rotation(slot, (int)rot);
            LOGF("[p0ctl] SET_ROTATION disp=%d slot=%d guest=%d hostVis=%d\n", (int)dg, slot,
                 (int)rot, p0_guest_to_host_visual_rot((int)rot));
            req->reply = "{\"ok\":true}";
        }
    } else if (cmd == "LOADING_APP") {
        /* Manager asks for an additional cold-boot loading window for an app
         * opened while the guest is still starting (the env P0_LOADING_* path
         * only covers the first launch). */
        std::string pkgStr, title, iconPath;
        p0ctl_jstr(req->json, "pkg", pkgStr);
        p0ctl_jstr(req->json, "title", title);
        p0ctl_jstr(req->json, "iconPath", iconPath);
        if (pkgStr.empty()) {
            req->reply = p0ctl_err("pkg required");
        } else {
            req->reply = p0_loading_create(pkgStr, p0ctl_u8_to_wide(title), iconPath) ? "{\"ok\":true}" : p0ctl_err("loading frame failed");
        }
    } else if (cmd == "ENUM") {
        std::string r = "{\"ok\":true,\"windows\":[";
        bool first = true;
        for (int slot = 0; slot < P0_SLOT_COUNT; slot++) {
            HWND h = p0_pool_hwnd(slot);
            if (!h) continue;
            HWND fh = p0_frame_hwnd(slot);
            RECT cr = {0, 0, 0, 0};
            GetClientRect(h, &cr);
            if (cr.right <= cr.left || cr.bottom <= cr.top) {
                /* minimized/iconic window: client rect reads 0x0, fall back
                 * to the stored creation size. */
                if (slot == 0) {
                    cr.right = g_clientW;
                    cr.bottom = g_clientH;
                } else {
                    std::lock_guard<std::mutex> lk(g_multiMx);
                    for (const P0MultiWin& e : g_multiWins) {
                        if (e.displayId == (uint32_t)kP0SlotGfx[slot]) {
                            cr.right = (LONG)e.w;
                            cr.bottom = (LONG)e.h;
                            break;
                        }
                    }
                }
            }
            long ew = cr.right - cr.left, eh = cr.bottom - cr.top;
            if (slot == 0 && eh > g_capH[0]) eh -= g_capH[0];  /* report content size, not frame client */
            bool slotHasApp = false;
            for (auto* af : g_appFrames) {
                if (af->hasApp && af->slot == slot) slotHasApp = true;
            }
            char buf[256];
            snprintf(buf, sizeof(buf),
                     "%s{\"dispGuest\":%d,\"dispGfx\":%d,\"hwnd\":\"0x%llx\",\"w\":%ld,\"h\":%ld,\"visible\":%s,\"hasApp\":%s}",
                     first ? "" : ",", kP0SlotGuest[slot], kP0SlotGfx[slot],
                     (unsigned long long)(uintptr_t)h,
                     (long)ew, (long)eh,
                     IsWindowVisible(fh ? fh : h) ? "true" : "false",
                     slotHasApp ? "true" : "false");
            r += buf;
            first = false;
        }
        r += "],\"apps\":[";
        {
            bool afirst = true;
            for (auto* af : g_appFrames) {
                if (!af->frame) continue;
                std::string safe;
                for (char c : af->pkg) {
                    if (c == '"' || c == '\\') safe += '\\';
                    safe += c;
                }
                char abuf[512];
                snprintf(abuf, sizeof(abuf),
                         "%s{\"pkg\":\"%s\",\"hwnd\":\"0x%llx\",\"dispGuest\":%d,\"frozen\":%s,\"visible\":%s,\"minimized\":%s,\"mask\":%s}",
                         afirst ? "" : ",", safe.c_str(), (unsigned long long)(uintptr_t)af->frame, af->dispGuest,
                         af->frozen ? "true" : "false", IsWindowVisible(af->frame) ? "true" : "false",
                         IsIconic(af->frame) ? "true" : "false",
                         (af->resizeMask || af->maskFrozen) ? "true" : "false");
                r += abuf;
                afirst = false;
            }
        }
        r += "]}";
        req->reply = r;
    } else if (cmd == "SET_LOGICAL_SIZE") {
        /* P0 H3: host-side logical output override for an external display.
         * p0mgr pairs this with guest `wm size WxH -d N`; w/h == 0 clears. */
        long dg = -1, w = 0, h = 0;
        int slot = -1;
        if (!p0ctl_jint(req->json, "dispGuest", dg) ||
            (slot = p0_slot_of_guest((int)dg)) < 0) {
            req->reply = p0ctl_err("bad dispGuest");
        } else if (slot == 0) {
            req->reply = p0ctl_err("main display not supported");
        } else if (!p0ctl_jint(req->json, "w", w) || !p0ctl_jint(req->json, "h", h)) {
            req->reply = p0ctl_err("w and h required");
        } else if (!g_p0SetLogicalSize) {
            req->reply = p0ctl_err("dll missing set_logical_size");
        } else {
            const int ok = g_p0SetLogicalSize((uint32_t)kP0SlotGfx[slot], (uint32_t)w,
                                              (uint32_t)h);
            LOGF_ALWAYS("[p0-h3] p0ctl SET_LOGICAL_SIZE slot=%d guest=%ld gfx=%d %ldx%ld ok=%d\n",
                        slot, dg, kP0SlotGfx[slot], w, h, ok);
            if (ok) {
                g_p0LogicalW[slot].store(w > 0 ? (int)w : 0);
                g_p0LogicalH[slot].store(h > 0 ? (int)h : 0);
            }
            req->reply = ok ? "{\"ok\":true}" : p0ctl_err("set logical failed");
        }
    } else if (cmd == "SET_APP" || cmd == "CLEAR_APP" || cmd == "SHOW" ||
               cmd == "HIDE" || cmd == "CAPTURE" || cmd == "SNAPSHOT_APP" ||
               cmd == "INPUT_GATE" || cmd == "REVEAL_APP" || cmd == "FREEZE_APP" ||
               cmd == "CANCEL_REVEAL" || cmd == "MASK_APP" ||
               cmd == "RESIZE_MASK_READY" || cmd == "RESIZE_MASK_CANCEL") { /* §38: INPUT_GATE/REVEAL_APP were missing here -- branches unreachable, held reveals fell through to the 4s timer safety */
        long dg = -1;
        int slot = -1;
        HWND h = nullptr;
        if (!p0ctl_jint(req->json, "dispGuest", dg) || (slot = p0_slot_of_guest((int)dg)) < 0) {
            req->reply = p0ctl_err("bad dispGuest");
        } else if (cmd == "CAPTURE" && slot > 0 && !(h = p0_pool_hwnd(slot))) {
            /* Only CAPTURE's direct redraw needs the slot's GL child.
             * A secondary slot has NO pool child between a freeze (child
             * destroyed, registry cleared, pending) and the next bind
             * (child recreated) -- requiring one up front blocked every
             * second bind to the slot forever (§35): the frame was never
             * created, the manager still marked the app Live from the
             * guest top, and swap-out capture then failed permanently. */
            req->reply = p0ctl_err("window not ready");
        } else if (cmd == "SET_APP") {
            std::string title, iconPath, pkgStr;
            p0ctl_jstr(req->json, "title", title);
            p0ctl_jstr(req->json, "iconPath", iconPath);
            p0ctl_jstr(req->json, "pkg", pkgStr);
            long holdReveal = 0;
            p0ctl_jint(req->json, "holdReveal", holdReveal);
            if (pkgStr.empty()) {
                req->reply = p0ctl_err("pkg required");
            } else if (slot == 0 && g_mainShielded) {
                req->reply = p0ctl_err("main screen shielded");
            } else if (P0AppFrame* af = p0_appframe_ensure(pkgStr, slot, (int)dg)) {
                /* Lifecycle v2: bind the screen's GL surface into this
                 * app's own frame (created on first use, AUMID preset). */
                af->hasApp = true;
                std::wstring wt = p0ctl_u8_to_wide(title);
                wcsncpy_s(af->title, wt.c_str(), _TRUNCATE);
                SetWindowTextW(af->frame, wt.c_str());
                if (!iconPath.empty()) p0_appframe_apply_icon(af, iconPath);
                g_appState[slot].hasApp = true;
                wcsncpy_s(g_appState[slot].title, wt.c_str(), _TRUNCATE);
                p0_appframe_bind(af, slot, (int)dg, holdReveal != 0);
                char sbuf[192];
                snprintf(sbuf, sizeof(sbuf),
                         "{\"ok\":true,\"w\":%d,\"h\":%d,\"nativeW\":%d,\"nativeH\":%d,\"userSized\":%s}",
                         af->contentW, af->contentH, af->nativeW, af->nativeH,
                         af->userSized ? "true" : "false");
                req->reply = sbuf;
            } else {
                req->reply = p0ctl_err("app frame create failed");
            }
        } else if (cmd == "CLEAR_APP") {
            std::string pkgStr;
            p0ctl_jstr(req->json, "pkg", pkgStr);
            P0AppFrame* af = !pkgStr.empty() ? p0_appframe_find(pkgStr) : g_screenOwnerFrame[slot];
            if (af) {
                int s2 = af->slot;
                p0_appframe_clear(af);
                if (p0_slot_valid(s2)) g_appState[s2].hasApp = false;
            }
            if (slot > 0) p0_clear_slot_logical(slot);
            req->reply = "{\"ok\":true}";
        } else if (cmd == "SHOW") {
            std::string pkgStr;
            p0ctl_jstr(req->json, "pkg", pkgStr);
            if (!pkgStr.empty()) {
                if (P0AppFrame* af = p0_appframe_find(pkgStr)) {
                    ShowWindow(af->frame, IsIconic(af->frame) ? SW_RESTORE : SW_SHOW);
                    InvalidateRect(af->frame, nullptr, FALSE);
                    req->reply = "{\"ok\":true}";
                } else {
                    /* The manager must learn the frame does not exist
                     * instead of believing a show-only succeed (§35). */
                    req->reply = p0ctl_err("app frame not found");
                }
            } else {
                /* §47: disp-only SHOW removed -- pool-window era entry
                 * point with no manager caller (ShowApp always sends
                 * pkg). Resurrecting a pool window here was a footgun. */
                req->reply = p0ctl_err("pkg required");
            }
        } else if (cmd == "HIDE") {
            std::string pkgStr;
            p0ctl_jstr(req->json, "pkg", pkgStr);
            if (!pkgStr.empty()) {
                if (P0AppFrame* af = p0_appframe_find(pkgStr)) {
                    p0_suspend_multi_surface(af->glChild, "cmd-hide");
                    ShowWindow(af->frame, SW_HIDE);
                }
            } else {
                HWND fh = p0_frame_hwnd(slot);
                if (!fh) fh = p0_pool_hwnd(slot);
                if (fh && IsWindow(fh)) ShowWindow(fh, SW_HIDE);
            }
            req->reply = "{\"ok\":true}";
        } else if (cmd == "SNAPSHOT_APP") {
            std::string pkgStr, bmpPath;
            p0ctl_jstr(req->json, "pkg", pkgStr);
            p0ctl_jstr(req->json, "bmpPath", bmpPath);
            P0AppFrame* af = pkgStr.empty() ? nullptr : p0_appframe_find(pkgStr);
            if (!af) {
                req->reply = p0ctl_err("app frame not found");
            } else if (bmpPath.empty()) {
                req->reply = p0ctl_err("bad bmpPath");
            } else {
                std::wstring wb = p0ctl_u8_to_wide(bmpPath);
                req->reply = p0_appframe_freeze(af, wb.c_str()) ? "{\"ok\":true}" : p0ctl_err("freeze failed");
            }
        } else if (cmd == "INPUT_GATE") {
            long on = 0;
            p0ctl_jint(req->json, "on", on);
            g_slotGateHold[slot] = (on != 0);
            LOGF("[p0ctl] INPUT_GATE slot=%d on=%ld\n", slot, on);
            req->reply = "{\"ok\":true}";
        } else if (cmd == "REVEAL_APP") {
            /* §36: the manager has confirmed via WaitTop that the guest
             * really shows this app on the display -- only now unhide
             * the GL child. Before this, paints still show the previous
             * app, and revealing early put the old app inside the new
             * app's window (and routed clicks into it). */
            std::string pkgStr;
            p0ctl_jstr(req->json, "pkg", pkgStr);
            P0AppFrame* af = pkgStr.empty() ? nullptr : p0_appframe_find(pkgStr);
            if (!af) {
                req->reply = p0ctl_err("app frame not found");
            } else {
                af->holdReveal = false;
                af->revealEarliestTick = GetTickCount64() + 100; /* §39: 100ms floor margin; §48: the content gate in reveal() is the real victim-flush mechanism (300ms was tried and reverted) */
                /* §48: snapshot present/post counters at exec -- reveal
                 * additionally requires a present after this point. */
                af->revealPostBase = (slot == 0) ? p0_main_post_count_now()
                    : (p0_slot_valid(slot) ? g_pendingRevealPaints[slot] : 0);
                af->revealExecTick = GetTickCount64();
                if (slot == 0) p0_main_sig_wanted(true); /* §48: gfxstream signs presented main frames */
                if (af->revealPending) {
                    LOGF("[p0ctl] REVEAL_APP exec tick=%llu pkg=%s slot=%d paints=%d pending=%d\n",
                         (unsigned long long)GetTickCount64(), pkgStr.c_str(), slot,
                         p0_slot_valid(slot) ? g_pendingRevealPaints[slot] : -1, af->revealPending ? 1 : 0);
                    if (slot == 0) {
                        p0_appframe_reveal(af, "direct");
                    } else if (p0_slot_valid(slot) && g_pendingRevealPaints[slot] >= 1) {
                        PostMessageW(af->frame, WM_APP + 9, 0, 0);
                    } else {
                        af->revealOnNextPaint = true;
                    }
                }
                req->reply = "{\"ok\":true}";
            }
        } else if (cmd == "CANCEL_REVEAL") {
            /* §47: manager gave up confirming this bind but preserves
             * the frozen frame (§45 Never+preserve rollback). Cancel
             * the pending reveal + safety timers so the 0xA002 timer
             * cannot later reveal the slot's (previous app) surface
             * into this frame and delete its frozen BMP. Frame, BMP
             * and hidden GL child stay exactly as they were. */
            std::string pkgStr;
            p0ctl_jstr(req->json, "pkg", pkgStr);
            P0AppFrame* af = pkgStr.empty() ? g_screenOwnerFrame[slot] : p0_appframe_find(pkgStr);
            if (!af) {
                req->reply = p0ctl_err("app frame not found");
            } else {
                af->revealPending = false;
                af->holdReveal = false;
                af->revealOnNextPaint = false;
                af->revealEarliestTick = 0;
                af->revealAwaitContent = false;
                af->revealContentPassed = false;
                if (af->slot == 0) p0_main_sig_wanted(false);
                KillTimer(af->frame, 0xA002);
                KillTimer(af->frame, 0xA003);
                if (p0_slot_valid(af->slot) && g_pendingRevealBySlot[af->slot] == af)
                    g_pendingRevealBySlot[af->slot] = nullptr;
                LOGF("[p0ctl] CANCEL_REVEAL exec pkg=%s slot=%d\n", pkgStr.c_str(), slot);
                req->reply = "{\"ok\":true}";
            }
        } else if (cmd == "FREEZE_APP") {
            /* §42: capture + freeze in-process (no BMP file round-trip).
             * Capture failure degrades to placeholder inside freeze,
             * mirroring SNAPSHOT_APP's degraded semantics.
             * task 1: in mask mode skip capture entirely (no HBITMAP at
             * all) -- the tail paints blank + icon instead. */
            std::string pkgStr;
            p0ctl_jstr(req->json, "pkg", pkgStr);
            P0AppFrame* af = pkgStr.empty() ? nullptr : p0_appframe_find(pkgStr);
            if (!af) {
                req->reply = p0ctl_err("app frame not found");
            } else if (g_freezeMaskMode) {
                req->reply = p0_appframe_freeze_mask(af) ? "{\"ok\":true}" : p0ctl_err("freeze failed");
            } else {
                HBITMAP hb = nullptr;
                if (slot == 0) {
                    if (g_p0CaptureMainBitmap) hb = (HBITMAP)g_p0CaptureMainBitmap();
                } else {
                    HWND ch = p0_pool_hwnd(slot);
                    if (ch && g_p0CaptureDisplayBitmap) hb = (HBITMAP)g_p0CaptureDisplayBitmap((void*)ch);
                }
                req->reply = p0_appframe_freeze_bitmap(af, hb) ? "{\"ok\":true}" : p0ctl_err("freeze failed");
            }
        } else if (cmd == "MASK_APP") {
            /* task 1: manager mask-mode swap-out entry -- freeze into the
             * fixed mask without ever touching capture/BMP. */
            std::string pkgStr;
            p0ctl_jstr(req->json, "pkg", pkgStr);
            P0AppFrame* af = pkgStr.empty() ? nullptr : p0_appframe_find(pkgStr);
            if (!af) {
                req->reply = p0ctl_err("app frame not found");
            } else {
                req->reply = p0_appframe_freeze_mask(af) ? "{\"ok\":true}" : p0ctl_err("freeze failed");
            }
        } else if (cmd == "RESIZE_MASK_READY" || cmd == "RESIZE_MASK_CANCEL") {
            /* H3 drag mask release handshake.  READY = guest wm size + host
             * logical override both committed; keep the mask until the resized
             * child presents fresh frames, then show it.  CANCEL = commit
             * failed / stale, drop the mask immediately. */
            std::string pkgStr;
            p0ctl_jstr(req->json, "pkg", pkgStr);
            long ew = 0, eh = 0;
            p0ctl_jint(req->json, "w", ew);
            p0ctl_jint(req->json, "h", eh);
            P0AppFrame* af = pkgStr.empty() ? g_screenOwnerFrame[slot] : p0_appframe_find(pkgStr);
            if (!af) {
                req->reply = p0ctl_err("app frame not found");
            } else if (cmd == "RESIZE_MASK_CANCEL") {
                p0_appframe_resize_mask_clear(af, true, "cancel");
                req->reply = "{\"ok\":true}";
            } else if (!af->resizeMask) {
                req->reply = "{\"ok\":true,\"mask\":false}";
            } else if (ew > 0 && eh > 0 && (ew != af->contentW || eh != af->contentH)) {
                /* A newer drag already superseded this commit; keep the mask
                 * until the matching READY arrives. */
                LOGF_ALWAYS("[p0-h3] RESIZE_MASK_READY stale pkg=%s ev=%ldx%ld cur=%dx%d\n",
                            af->pkg.c_str(), ew, eh, af->contentW, af->contentH);
                req->reply = "{\"ok\":true,\"stale\":true}";
            } else {
                const bool armed = p0_appframe_resize_mask_ready(af, (int)ew, (int)eh);
                req->reply = armed ? "{\"ok\":true}" : p0ctl_err("resize mask ready failed");
            }
        } else { /* CAPTURE (TK-S4-D): dispGuest 0 -> main deferred capture
                  * (blocks this UI-thread exec up to the DLL's 5s timeout
                  * waiting for the next post); else direct redraw by hwnd. */
            std::string bmpPath;
            p0ctl_jstr(req->json, "bmpPath", bmpPath);
            if (bmpPath.empty()) {
                req->reply = p0ctl_err("bad bmpPath");
            } else {
                int ok = 0;
                if (slot == 0) {
                    if (g_p0CaptureMain) ok = g_p0CaptureMain(bmpPath.c_str());
                } else {
                    if (g_p0CaptureDisplay) ok = g_p0CaptureDisplay((void*)h, bmpPath.c_str());
                }
                req->reply = ok ? "{\"ok\":true}" : p0ctl_err("capture failed");
            }
        }
    } else {
        req->reply = p0ctl_err("unknown cmd");
    }
    SetEvent(req->done);
}

/* ---- pipe plumbing (single pipe thread owns the handle) ----
 * All outbound frames (replies + events) go through one queue written
 * ONLY by the serve loop. A WriteFile from the UI thread while the pipe
 * thread sat blocked in ReadFile on the same handle failed with
 * ERROR_NO_DATA (232) in testing -- never write the pipe cross-thread. */
static std::mutex g_p0ctlOutMx;
static std::deque<std::string> g_p0ctlOutQ;

static void p0ctl_enqueue_frame(const std::string& json)
{
    std::lock_guard<std::mutex> lk(g_p0ctlOutMx);
    g_p0ctlOutQ.push_back(json);
}

static bool p0ctl_flush_out(HANDLE pipe)
{
    std::deque<std::string> pending;
    {
        std::lock_guard<std::mutex> lk(g_p0ctlOutMx);
        pending.swap(g_p0ctlOutQ);
    }
    for (const std::string& json : pending) {
        uint32_t len = (uint32_t)json.size();
        DWORD done = 0;
        BOOL w1 = WriteFile(pipe, &len, 4, &done, nullptr);
        DWORD e1 = GetLastError();
        DWORD done2 = 0;
        BOOL w2 = w1 ? WriteFile(pipe, json.data(), len, &done2, nullptr) : FALSE;
        DWORD e2 = GetLastError();
        if (!w1 || !w2 || done2 != len) {
            LOGF("[p0ctl] write FAILED w1=%d e1=%lu w2=%d e2=%lu done2=%lu len=%lu json=%s\n",
                 (int)w1, e1, (int)w2, e2, done2, (unsigned long)len, json.c_str());
            return false;
        }
    }
    return true;
}

static void p0ctl_notify_close_gfx(int dispGfx)
{
    int slot = p0_slot_of_gfx(dispGfx);
    if (slot < 0) return;
    char buf[128];
    snprintf(buf, sizeof(buf), "{\"event\":\"CLOSE_REQ\",\"dispGuest\":%d}", kP0SlotGuest[slot]);
    p0ctl_enqueue_frame(buf);
}

static void p0ctl_serve_client(HANDLE pipe)
{
    /* Polling loop: this thread alone touches the pipe handle, and it
     * never blocks in ReadFile (PeekNamedPipe + short sleep), so outbound
     * queue writes and inbound reads stay serialized on one thread. */
    std::string inbuf;
    for (;;) {
        if (!p0ctl_flush_out(pipe)) return;
        DWORD avail = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &avail, nullptr)) return;
        if (avail == 0) {
            Sleep(2);
            continue;
        }
        std::string chunk;
        chunk.resize(avail);
        DWORD rd = 0;
        if (!ReadFile(pipe, chunk.data(), avail, &rd, nullptr) || rd == 0) return;
        chunk.resize(rd);
        inbuf += chunk;
        for (;;) {
            if (inbuf.size() < 4) break;
            uint32_t len = 0;
            memcpy(&len, inbuf.data(), 4);
            if (len == 0 || len > 1024 * 1024) return;
            if (inbuf.size() < 4u + len) break;
            std::string payload = inbuf.substr(4, len);
            inbuf.erase(0, 4u + len);
            P0CtlReq* req = new P0CtlReq();
            req->json = payload;
            req->done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            bool posted = false;
            if (g_hwnd) {
                posted = PostMessageW(g_hwnd, WM_P0CTL_EXEC, 0, (LPARAM)(uintptr_t)req);
            }
            if (!posted) {
                req->reply = "{\"ok\":false,\"error\":\"no window yet\"}";
                SetEvent(req->done);
            }
            DWORD wr = WaitForSingleObject(req->done, 10000);
            if (wr != WAIT_OBJECT_0) {
                LOGF("[p0ctl] exec timeout (leaking req) json=%s\n", payload.c_str());
                CloseHandle(req->done);
                p0ctl_enqueue_frame("{\"ok\":false,\"error\":\"exec timeout\"}");
            } else {
                p0ctl_enqueue_frame(req->reply);
                CloseHandle(req->done);
                delete req;
            }
            if (!p0ctl_flush_out(pipe)) return;
        }
    }
}

static void p0ctl_thread_main()
{
    for (;;) {
        HANDLE pipe = CreateNamedPipeW(L"\\\\.\\pipe\\p0ctl",
                                       PIPE_ACCESS_DUPLEX,
                                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                       1, 65536, 65536, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            LOGF("[p0ctl] CreateNamedPipe failed err=%lu\n", GetLastError());
            Sleep(1000);
            continue;
        }
        LOGF("[p0ctl] listening\n");
        BOOL ok = ConnectNamedPipe(pipe, nullptr);
        if (!ok && GetLastError() != ERROR_PIPE_CONNECTED) {
            CloseHandle(pipe);
            continue;
        }
        LOGF("[p0ctl] client connected\n");
        p0ctl_serve_client(pipe);
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
        LOGF("[p0ctl] client gone, relisten\n");
    }
}

static std::once_flag g_p0ctlOnce;
static void p0ctl_start_once()
{
    std::call_once(g_p0ctlOnce, []() {
        std::thread(p0ctl_thread_main).detach();
    });
}
static gfxstream_multi_display_ops g_dispOps = {};
static bool g_dispOpsSet = false;

/* Android 12 freeform adds a caption bar (decor) on top of every app task.  Its
 * height is a property of the guest's decor, not of our windows, so it is a
 * constant here; P0_M1_CAPTION overrides it without a rebuild.  All three places
 * that care -- window client size, published crop, and am task resize -- must
 * use this one value or the picture will drift from the frame. */
static int p0_m1_caption_h()
{
    static int h = -1;
    if (h >= 0) return h;
    const char* e = getenv("P0_M1_CAPTION");
    h = e ? atoi(e) : 40;
    if (h < 0) h = 0;
    if (h > 120) h = 120;
    return h;
}

/* Historical note (do NOT call this for M1 app windows):
 * gfxstream's WinEngine::checkWindowPixelFormatMatch() implements the check by
 * calling SetPixelFormat(win_dc, cfg->configId(), cfg->desc()) itself.  Windows
 * allows SetPixelFormat only once per window, so pre-setting a pixel format
 * here makes that call fail and eglCreateWindowSurface() returns
 * EGL_NO_SURFACE.  The desktop *sub*window is a different case: gfxstream's
 * own createSubWindow() never sets a format, so QEMU patches it afterwards. */
[[maybe_unused]] static void p0_ensure_pixel_format(HWND h)
{
    if (!h) return;
    HDC dc = GetDC(h);
    if (!dc) return;
    if (GetPixelFormat(dc) <= 0) {
        /* The guest EGL config is tied to the desktop window's pixel format:
         * eglCreateWindowSurface() rejects any window whose format does not
         * match cfg->nativeFormat() (checkWindowPixelFormatMatch ->
         * EGL_NO_SURFACE).  So reuse the desktop format verbatim instead of
         * choosing an arbitrary one. */
        int srcPf = 0;
        if (g_hwnd) {
            HDC pdc = GetDC(g_hwnd);
            if (pdc) {
                srcPf = GetPixelFormat(pdc);
                ReleaseDC(g_hwnd, pdc);
            }
        }
        PIXELFORMATDESCRIPTOR pfd = {};
        pfd.nSize = sizeof(pfd);
        pfd.nVersion = 1;
        bool reused = srcPf > 0;
        if (reused) {
            DescribePixelFormat(dc, srcPf, sizeof(pfd), &pfd);
        } else {
            pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
            pfd.iPixelType = PFD_TYPE_RGBA;
            pfd.cColorBits = 32;
            pfd.cAlphaBits = 8;
            pfd.cDepthBits = 24;
            pfd.cStencilBits = 8;
            srcPf = ChoosePixelFormat(dc, &pfd);
        }
        if (srcPf > 0 && !SetPixelFormat(dc, srcPf, &pfd)) {
            p0_m1_log("SetPixelFormat failed hwnd=%p pf=%d err=%lu\n", (void*)h, srcPf,
                      GetLastError());
        } else {
            p0_m1_log("win pf hwnd=%p pf=%d reused_desktop=%d\n", (void*)h, srcPf, (int)reused);
        }
    }
    ReleaseDC(h, dc);
}

/* UI thread: publish one group's crop to the renderer.  frameW/H come from the
 * desktop group, which always covers the whole composed frame.
 * The surface is sized from the *measured* client rect, not from the requested
 * guest rect: any mismatch makes DWM rescale the window bitmap and the result
 * looks blurry (the "double DPI scale" symptom). */
static void p0_m1_publish_crop(HWND h, const RECT& src, int frameW, int frameH, int capIn)
{
    if (!h || !g_p0WinAdd || frameW <= 0 || frameH <= 0) return;
    /* src is the whole task (caption included); the window shows only the app
     * content below the guest's caption bar. */
    RECT content = src;
    const int cap = capIn > 0 ? capIn : p0_m1_caption_h();
    if (cap > 0 && (src.bottom - src.top) > cap + 16) content.top += cap;
    RECT cr = {0, 0, 0, 0};
    GetClientRect(h, &cr);
    int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
    if (cw <= 0 || ch <= 0) {
        cw = content.right - content.left;
        ch = content.bottom - content.top;
    }
    const float fw = (float)frameW, fh = (float)frameH;
    g_p0WinAdd((void*)h, cw, ch, content.left / fw, content.top / fh, content.right / fw,
               content.bottom / fh);
}

static void p0_m1_log(const char* fmt, ...)
{
    if (!getenv("P0_M1_LOG")) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    LOGF("[p0-m1] %s\n", buf);
}

static bool p0_rect_near(const RECT& a, const RECT& b, int tol = 2)
{
    return abs(a.left - b.left) <= tol && abs(a.top - b.top) <= tol &&
           abs(a.right - b.right) <= tol && abs(a.bottom - b.bottom) <= tol;
}

static bool p0_rect_contains(const RECT& outer, const RECT& inner)
{
    return inner.left >= outer.left - 2 && inner.top >= outer.top - 2 &&
           inner.right <= outer.right + 2 && inner.bottom <= outer.bottom + 2;
}

/* Group one compose frame into windows.  M1.1 only needs the exact-rectangle
 * branch: a non-fullscreen layer whose rect is (or is contained in) a task
 * bounds becomes one window.  Fullscreen layers and the status bar stay on
 * the desktop window; SOLID_COLOR layers without a cb are window backing and
 * are represented by the content layer that covers them.
 * Called with g_m1Mx held, from the render thread's sink callback. */
static void p0_m1_regroup(const P0LayerFrame* f)
{
    if (!f || f->layerCount == 0 || !f->layers) return;
    const int W = (int)f->width, H = (int)f->height;
    const uint64_t seq = g_m1FrameSeq;
    const DWORD nowMs = (DWORD)GetTickCount64();

    /* P0_M1_DUMP_LAYERS=1: print one full layer list per distinct layer count.
     * Diagnostic only; used to map a wrong HWND rect back to its source layer. */
    static uint32_t sLastDumpN = 0;
    if (getenv("P0_M1_DUMP_LAYERS") && f->layerCount != sLastDumpN) {
        sLastDumpN = f->layerCount;
        for (uint32_t i = 0; i < f->layerCount; ++i) {
            const P0LayerInfo& L = f->layers[i];
            p0_m1_log("LAYER[%u] cb=%u mode=%d frame=(%d,%d %dx%d) "
                      "crop=(%.0f,%.0f %.0fx%.0f)\n",
                      i, L.cb, L.composeMode, L.l, L.t, L.r - L.l, L.b - L.t,
                      L.cropL, L.cropT, L.cropR - L.cropL, L.cropB - L.cropT);
        }
    }

    /* candidates = non-shell layers, largest first so a caption (330x56)
     * is absorbed by the content layer (330x616) instead of becoming a
     * window of its own. */
    struct Cand { RECT r; int idx; int area; };
    std::vector<Cand> cand;
    for (uint32_t i = 0; i < f->layerCount; ++i) {
        const P0LayerInfo& L = f->layers[i];
        const bool full = L.l <= 2 && L.t <= 2 && L.r >= W - 2 && L.b >= H - 2;
        const bool status = L.t <= 4 && (L.b - L.t) <= 40 && (L.r - L.l) >= W - 2;
        if (full || status) continue;                 /* shell / wallpaper */
        if (L.composeMode == 3 && L.cb == 0) continue; /* solid backing */
        if (L.r <= L.l || L.b <= L.t) continue;
        RECT r = {L.l, L.t, L.r, L.b};
        cand.push_back({r, (int)i, (L.r - L.l) * (L.b - L.t)});
    }
    std::stable_sort(cand.begin(), cand.end(),
                     [](const Cand& a, const Cand& b) { return a.area > b.area; });

    std::vector<P0M1Group> next;
    {   /* group 0 = desktop, always present, hwnd = g_hwnd */
        P0M1Group d;
        d.id = 0; d.desktop = true; d.hwnd = g_hwnd;
        d.src = {0, 0, W, H}; d.applied = d.src; d.lastSeq = seq;
        next.push_back(d);
    }
    for (const Cand& c : cand) {
        bool found = false;
        for (size_t k = 1; k < next.size(); ++k) {
            if (p0_rect_near(next[k].src, c.r) || p0_rect_contains(next[k].src, c.r)) {
                next[k].lastSeq = seq;
                next[k].lastSeenMs = nowMs;
                /* Freeform caption bar: a full-width strip flush with the task's
                 * top edge.  Taking its real pixel height here keeps the crop
                 * correct across DPI/density changes instead of assuming a
                 * constant.  Falls back to p0_m1_caption_h() when the guest
                 * renders the caption inside the content layer. */
                const int ch = c.r.bottom - c.r.top;
                const int th = next[k].src.bottom - next[k].src.top;
                if (c.r.left <= next[k].src.left + 2 && c.r.right >= next[k].src.right - 2 &&
                    abs(c.r.top - next[k].src.top) <= 2 && ch >= 16 && ch <= 96 &&
                    ch * 4 <= th) {
                    next[k].caption = ch;
                }
                found = true;
                break;
            }
        }
        if (found) continue;
        if (next.size() >= 5) break;   /* desktop + max 4 app windows */

        P0M1Group g;
        g.src = c.r; g.lastSeq = seq; g.lastSeenMs = nowMs;
        /* reuse id + HWND from the previous frame when the rect matches */
        for (const P0M1Group& old : g_m1Groups) {
            if (!old.desktop && p0_rect_near(old.src, c.r)) {
                g.id = old.id; g.hwnd = old.hwnd; g.applied = old.applied;
                break;
            }
        }
        if (!g.id) g.id = g_m1NextId++;
        next.push_back(g);
    }
    /* A frame with one or two layers means SurfaceFlinger pre-composed the whole
     * screen (pulling the shade down, the Recents animation).  In that frame the
     * task colourbuffer is baked into a full-screen buffer, so "no candidate"
     * says nothing about whether the task still exists.  Destroying the window
     * here is what made it flash away and come back on every shade pull, so
     * carry the previous groups over instead and let the renderer freeze their
     * last content.  A conclusive frame (normal desktop structure) that lacks a
     * group still drops it, which is how a closed app's window goes away. */
    const bool inconclusive = f->layerCount <= 2;
    if (inconclusive) {
        const DWORD kMaxFreezeMs = 120000;
        for (const P0M1Group& old : g_m1Groups) {
            if (old.desktop) continue;
            bool present = false;
            for (const P0M1Group& g : next) {
                if (g.id == old.id) { present = true; break; }
            }
            if (present) continue;
            if (old.lastSeenMs && nowMs - old.lastSeenMs > kMaxFreezeMs) continue;
            if (next.size() >= 5) break;
            P0M1Group carry = old;
            carry.stale = true;
            next.push_back(carry);
        }
    }

    /* keep desktop identity; drop groups not present this frame */
    for (P0M1Group& g : next) {
        if (g.desktop) continue;
        for (const P0M1Group& old : g_m1Groups) {
            if (old.id == g.id) { g.hwnd = old.hwnd; g.applied = old.applied; break; }
        }
    }
    bool changed = next.size() != g_m1Groups.size();
    if (!changed && !g_m1Groups.empty() && !next.empty())
        changed = !p0_rect_near(next.back().src, g_m1Groups.back().src);
    if (changed) {
        p0_m1_log("regroup n=%zu (layers=%u) seq=%llu\n",
                  next.size() - 1, f->layerCount, (unsigned long long)seq);
    }
    g_m1Groups.swap(next);
}

/* Render-thread sink: copy only, never touch HWND or block. */
static void p0_m1_layer_sink(const P0LayerFrame* f)
{
    if (!g_m1Enabled || !f) return;
    /* 主窗的"桌面 + app 小窗"模型只针对 display 0。display 1 的层如果混进来，
     * regroup 每帧都会看到一套不同的矩形，于是不停 destroy/create 小窗 ——
     * 用户看到的就是"疯狂闪"。 */
    if (f->displayId != 0) return;
    {
        std::lock_guard<std::mutex> lk(g_m1Mx);
        ++g_m1SinkCalls;
        g_m1FrameSeq++;
        p0_m1_regroup(f);
    }
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP + 3, 0, 0);
    p0_m1_log("sink #%llu layers=%u\n",
              (unsigned long long)g_m1SinkCalls,
              f ? f->layerCount : 0);
}

struct P0UiTask {
    void (*fn)(void*);
    void* arg;
};
static std::mutex g_uiMx;
static std::vector<P0UiTask> g_uiTasks;

struct P0SyncTask {
    void (*fn)(void*);
    void* arg;
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
};

extern "C" void p0_goldfish_touch(int x, int y, int down);
/* 官方 -InputTablet 下 guest 的触摸设备是 virtio-tablet（dumpsys input：Device 4
 * "QEMU Virtio Tablet"，viewport 1280x720）。窗口鼠标必须喂给它，否则点不到 guest
 * （实测往 goldfish events 发 ABS 时 guest 里根本没有该输入节点）。 */
/* 触摸注入走 C 封装：qom/object.h 的 `typename` 参数名在 C++ 里是关键字 */
extern "C" void p0_input_touch(int ax, int ay, int down);
extern "C" void p0_input_touch_multi(int dev, int ax, int ay, int down);
extern "C" void p0_input_wheel(int dev, int ax, int ay0, int span, int axis, int totalPx);
extern "C" void p0_input_key(int linuxCode, int down);
extern "C" bool p0_input_dev_exists(void);
/* ASG / 内存映射（hw/misc/p0_address_space_vmops.c 的 C 实现） */
extern "C" void *p0_physical_memory_get_addr(uint64_t gpa);
extern "C" void p0_map_user_backed_ram(uint64_t gpa, void *hva, uint64_t size);
extern "C" void p0_unmap_user_backed_ram(uint64_t gpa, uint64_t size);

/* 把客户区像素坐标映射成 goldfish-events 的 ABS 范围（0..0x7fff），
 * 单点触摸：ABS_X/ABS_Y/BTN_TOUCH + SYN，和官方 goldfish_evdev_put_mouse 的序列一致。 */
static void p0_window_touch_xy(int x, int y, int down)
{
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= g_clientW) x = g_clientW - 1;
    if (y >= g_clientH) y = g_clientH - 1;
    int ax = g_clientW > 1 ? (int)((long long)x * 0x7fff / (g_clientW - 1)) : 0;
    int ay = g_clientH > 1 ? (int)((long long)y * 0x7fff / (g_clientH - 1)) : 0;
    if (p0_input_dev_exists()) {
        p0_input_touch(ax, ay, down);
    } else {
        p0_goldfish_touch(ax, ay, down);
    }
}

/* Main window: user clicks arrive at the parent P0GfxWindow (g_hwnd) because
 * the gfxstream GL subwindow is WS_DISABLED, and lp is in frame-client coords
 * whose (0,0) is the TOP of the caption strip.  p0_window_touch/_xy expect
 * content coords (0,0 = top of guest framebuffer, height g_clientH), so the
 * strip height must be subtracted or every tap lands one caption height too
 * low.  App frames already do this before forwarding to their glChild. */
static LPARAM p0_main_content_lp(HWND h, LPARAM lp)
{
    if (h != g_hwnd) return lp;
    const int x = (int)(short)LOWORD((uintptr_t)lp);
    const int y = (int)(short)HIWORD((uintptr_t)lp) - g_capH[0];
    return MAKELPARAM((short)x, (short)y);
}

static void p0_window_touch(LPARAM lp, int down)
{
    const int x = (int)(short)LOWORD((uintptr_t)lp);
    const int y = (int)(short)HIWORD((uintptr_t)lp);
    /* The desktop window does not draw app tasks any more (their layers are
     * skipped), so a click there lands on bare wallpaper.  The guest still has
     * the task at that spot, and injecting the click would hit the app instead
     * of the desktop -- so drop it.  Clicks on a small window take the path
     * below (p0_m1_window_touch) and are unaffected. */
    if (g_m1Enabled) {
        std::lock_guard<std::mutex> lk(g_m1Mx);
        for (const P0M1Group& g : g_m1Groups) {
            if (g.desktop) continue;
            if (x >= g.src.left && x < g.src.right && y >= g.src.top && y < g.src.bottom) {
                return;
            }
        }
    }
    p0_window_touch_xy(x, y, down);
}

/* M1 app window: client (x,y) -> guest display = src origin + client offset.
 * Verified by P3: two-point taps hit the correct task after resize. */
static void p0_m1_window_touch(HWND h, LPARAM lp, int down)
{
    int x = (int)(short)LOWORD((uintptr_t)lp);
    int y = (int)(short)HIWORD((uintptr_t)lp);
    int ox = 0, oy = 0;
    if (g_m1Enabled) {
        const DWORD tag = (DWORD)(ULONG_PTR)GetWindowLongPtr(h, GWLP_USERDATA);
        if (tag) {
            std::lock_guard<std::mutex> lk(g_m1Mx);
            for (const P0M1Group& g : g_m1Groups) {
                if (g.id + 1 == (int)tag) {
                    ox = g.src.left; oy = g.src.top;
                    break;
                }
            }
        }
    }
    p0_window_touch_xy(x + ox, y + oy, down);
}

/* Register a P0GfxWindow for direct WM_TOUCH delivery.  Without this the
 * window only receives mouse messages promoted by DefWindowProc from the
 * touch digitizer (delayed/coalesced and occasionally dropped/consumed as a
 * gesture), which showed up as intermittent/laggy finger scrolling.  Keep
 * TWF_FINETOUCH so moves are not coalesced; palm rejection stays enabled by
 * default (P0_TOUCH_WANTPALM=1 opts into TWF_WANTPALM for latency tests).
 * Must be called on the thread that owns hwnd (all creation sites are on the
 * UI thread).  Mouse input still arrives through WM_MOUSE* unchanged. */
static void p0_touch_register_window(HWND h, const char* where)
{
    if (!h || !IsWindow(h)) return;
    UINT flags = TWF_FINETOUCH;
    const char* e = getenv("P0_TOUCH_WANTPALM");
    if (e && atoi(e)) flags |= TWF_WANTPALM;
    BOOL ok = RegisterTouchWindow(h, flags);
    if (!ok) {
        const DWORD err = GetLastError();
        ok = RegisterTouchWindow(h, 0);
        LOGF_ALWAYS("[p0-touch] RegisterTouchWindow hwnd=%p flags=0x%x where=%s -> 0 err=%lu (fallback 0 -> %d)\n",
                    (void*)h, flags, where ? where : "?", (unsigned long)err, (int)ok);
    } else {
        LOGF_ALWAYS("[p0-touch] RegisterTouchWindow hwnd=%p flags=0x%x where=%s -> 1\n",
                    (void*)h, flags, where ? where : "?");
    }
}

/* S3 scheme A: route a multi-display window's mouse to that display's own
 * virtio-multitouch device (guest-side association by viewport port does
 * the rest). Host index is fixed per display: 0 = main display;
 * gfx6/slot1 -> 1, gfx7/slot2 -> 2, gfx8/slot3 -> 3, matching the guest
 * port order 0/1/2/3 and the host device creation order. It does not
 * depend on which other pool windows are currently live. Fixed-size
 * windows make client px == guest px, so normalization is exact 1:1. */
/* Host window -> guest raw touch panel mapping for rotated portrait apps.
 * The guest panel keeps its physical pose (e.g. 1280x720); the host window
 * shows that source color buffer rotated clockwise by hostRot*90 into a
 * host-sized target (720x1280 for hostRot=1).  Touch/wheel coordinates in
 * host client pixels therefore have to be mapped back into the unrotated
 * guest panel coordinates before normalization. */
static int p0_window_host_rot(HWND h)
{
    const int slot = p0_slot_of_gfx_window(h);
    if (!p0_slot_valid(slot)) return 0;
    return p0_guest_to_host_visual_rot(g_guestRot[slot].load());
}

static void p0_window_raw_dims(HWND h, int cw, int ch, int hostRot, int* rw, int* rh)
{
    uint32_t pw = 0, ph = 0;
    const DWORD tag = (DWORD)(ULONG_PTR)GetWindowLongPtr(h, GWLP_USERDATA);
    if (tag & 0x80000000u) {
        const uint32_t did = tag & 0x7fffffffu;
        std::lock_guard<std::mutex> lk(g_multiMx);
        for (const P0MultiWin& e : g_multiWins) {
            if (e.displayId == did && e.poseW && e.poseH) {
                pw = e.poseW;
                ph = e.poseH;
                break;
            }
        }
    }
    if (pw >= 16 && ph >= 16) {
        *rw = (int)pw;
        *rh = (int)ph;
    } else if (hostRot & 1) {
        *rw = ch;
        *rh = cw;
    } else {
        *rw = cw;
        *rh = ch;
    }
}

/* Inverse of the visual CW rotation used by p0PaintMultiDisplay:
 * 0: dst(x,y)=src(x,y)
 * 1: dst(x,y)=src(y, H-1-x)
 * 2: dst(x,y)=src(W-1-x, H-1-y)
 * 3: dst(x,y)=src(W-1-y, x) */
static void p0_window_host_to_raw(int hx, int hy, int cw, int ch,
                                  int rw, int rh, int hostRot,
                                  int* rx, int* ry)
{
    if (hx < 0) hx = 0;
    if (hy < 0) hy = 0;
    if (hx >= cw) hx = cw - 1;
    if (hy >= ch) hy = ch - 1;
    switch (hostRot & 3) {
    case 1:
        *rx = hy;
        *ry = rh - 1 - hx;
        break;
    case 2:
        *rx = rw - 1 - hx;
        *ry = rh - 1 - hy;
        break;
    case 3:
        *rx = rw - 1 - hy;
        *ry = hx;
        break;
    default:
        *rx = hx;
        *ry = hy;
        break;
    }
    if (*rx < 0) *rx = 0;
    if (*ry < 0) *ry = 0;
    if (*rx >= rw) *rx = rw - 1;
    if (*ry >= rh) *ry = rh - 1;
}

/* Free-window input mapping: the GL child may be a different size from the
 * guest pose, and gfxstream letterboxes the rotated frame inside it.  Fit
 * the visual source rect into (cw,ch), clamp into the content area, then
 * map visual coords back through the inverse rotation to raw pose coords.
 * At 1:1 this is identical to p0_window_host_to_raw above. */
static void p0_window_map_point(int hx, int hy, int cw, int ch,
                                int rw, int rh, int hostRot,
                                int* rx, int* ry)
{
    if (hx < 0) hx = 0;
    if (hy < 0) hy = 0;
    if (hx >= cw) hx = cw - 1;
    if (hy >= ch) hy = ch - 1;
    static const bool s_noLetterbox = getenv("P0_MULTI_NO_LETTERBOX") != nullptr;
    if (s_noLetterbox) {
        p0_window_host_to_raw(hx, hy, cw, ch, rw, rh, hostRot, rx, ry);
        return;
    }
    const int rot = hostRot & 3;
    const int sw = (rot & 1) ? rh : rw; /* visual source width */
    const int sh = (rot & 1) ? rw : rh; /* visual source height */
    if (sw <= 0 || sh <= 0) { *rx = 0; *ry = 0; return; }
    const double sx = (double)cw / (double)sw;
    const double sy = (double)ch / (double)sh;
    const double sc = sx < sy ? sx : sy;
    int dw = (int)((double)sw * sc + 0.5);
    int dh = (int)((double)sh * sc + 0.5);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    if (dw > cw) dw = cw;
    if (dh > ch) dh = ch;
    const int dx = (cw - dw) / 2;
    const int dy = (ch - dh) / 2;
    if (hx < dx) hx = dx;
    if (hy < dy) hy = dy;
    if (hx >= dx + dw) hx = dx + dw - 1;
    if (hy >= dy + dh) hy = dy + dh - 1;
    const int vx = dw > 1 ? (int)((long long)(hx - dx) * (sw - 1) / (dw - 1)) : 0;
    const int vy = dh > 1 ? (int)((long long)(hy - dy) * (sh - 1) / (dh - 1)) : 0;
    switch (rot) {
    case 1:
        *rx = vy;
        *ry = rh - 1 - vx;
        break;
    case 2:
        *rx = rw - 1 - vx;
        *ry = rh - 1 - vy;
        break;
    case 3:
        *rx = rw - 1 - vy;
        *ry = vx;
        break;
    default:
        *rx = vx;
        *ry = vy;
        break;
    }
    if (*rx < 0) *rx = 0;
    if (*ry < 0) *ry = 0;
    if (*rx >= rw) *rx = rw - 1;
    if (*ry >= rh) *ry = rh - 1;
}

/* Host window (x,y) -> guest touch panel raw coords (rw,rh = pose).
 * Non-H3: gfxstream letterboxes the pose frame in the host window, so fit
 * text/visual coords back through the letterbox + inverse rotation.
 * H3 logical size WxH: host presents the logical frame 1:1, while Android
 * InputReader's Viewport on the 1280x720 touch panel reports a centered
 * physicalFrame of WxH fitted into the pose (dumpsys input:
 * 600x1000 -> physicalFrame=[424,0][856,720]). Map content -> logical ->
 * that centered physicalFrame so InputReader lands exactly on the logical
 * pixel; this is also valid when the host window is not yet at WxH. */
static void p0_window_map_for_hwnd(HWND h, int x, int y, int cw, int ch, int hostRot,
                                   int rw, int rh, int* rx, int* ry)
{
    const int slot = p0_slot_of_gfx_window(h);
    const int lw = p0_slot_valid(slot) ? g_p0LogicalW[slot].load() : 0;
    const int lh = p0_slot_valid(slot) ? g_p0LogicalH[slot].load() : 0;
    if (lw >= 16 && lh >= 16 && hostRot == 0 && rw > 1 && rh > 1 && cw > 0 && ch > 0) {
        const double fitX = (double)rw / (double)lw;
        const double fitY = (double)rh / (double)lh;
        const double fit = fitX < fitY ? fitX : fitY;
        const double physW = (double)lw * fit;
        const double physH = (double)lh * fit;
        const double offX = ((double)rw - physW) * 0.5;
        const double offY = ((double)rh - physH) * 0.5;
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if (x >= cw) x = cw - 1;
        if (y >= ch) y = ch - 1;
        double lx = ((double)x + 0.5) * (double)lw / (double)cw - 0.5;
        double ly = ((double)y + 0.5) * (double)lh / (double)ch - 0.5;
        if (lx < 0) lx = 0;
        if (ly < 0) ly = 0;
        if (lx > lw - 1) lx = lw - 1;
        if (ly > lh - 1) ly = lh - 1;
        double drx = offX + lx * fit;
        double dry = offY + ly * fit;
        int irx = (int)(drx + 0.5);
        int iry = (int)(dry + 0.5);
        if (irx < 0) irx = 0;
        if (iry < 0) iry = 0;
        if (irx >= rw) irx = rw - 1;
        if (iry >= rh) iry = rh - 1;
        *rx = irx;
        *ry = iry;
        return;
    }
    p0_window_map_point(x, y, cw, ch, rw, rh, hostRot, rx, ry);
}

static void p0_multi_window_touch(HWND h, LPARAM lp, int down)
{
    const DWORD tag = (DWORD)(ULONG_PTR)GetWindowLongPtr(h, GWLP_USERDATA);
    if (!(tag & 0x80000000u)) return;
    const uint32_t did = tag & 0x7fffffffu;
    /* §36 funnel gate: swallow stroke starts during a switch (button-up
     * with down==0 still flows through to end any earlier stroke). */
    if (down && p0_slot_input_gated(p0_slot_of_gfx((int)did))) return;
    const int dev = p0_multi_touch_dev(did);
    if (dev < 0) return;
    RECT cr = {0, 0, 0, 0};
    GetClientRect(h, &cr);
    const int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
    if (cw <= 1 || ch <= 1) return;
    const int hostRot = p0_window_host_rot(h);
    int rw = cw, rh = ch;
    p0_window_raw_dims(h, cw, ch, hostRot, &rw, &rh);
    if (rw <= 1 || rh <= 1) return;
    int x = (int)(short)LOWORD((uintptr_t)lp);
    int y = (int)(short)HIWORD((uintptr_t)lp);
    int rx = x, ry = y;
    p0_window_map_for_hwnd(h, x, y, cw, ch, hostRot, rw, rh, &rx, &ry);
    const int ax = (int)((long long)rx * 0x7fff / (rw - 1));
    const int ay = (int)((long long)ry * 0x7fff / (rh - 1));
    p0_input_touch_multi(dev, ax, ay, down);
    /* No per-event logging here: this is the mouse-move hot path and a
     * fprintf per move visibly stutters scrolling. Routing evidence is
     * in the bridge/hid logs (down/up transitions only). */
}

/* Win32 VK -> Linux evdev keycode (subset: letters/digits/punct/nav/mods). */
static int p0_vk_to_linux(WPARAM vk)
{
    if (vk >= 'A' && vk <= 'Z') {
        static const int map[26] = {30,48,46,32,18,33,34,35,23,36,37,38,50,49,24,25,16,19,31,20,22,47,17,45,21,44};
        return map[vk - 'A'];
    }
    if (vk >= '0' && vk <= '9') {
        static const int map[10] = {11,2,3,4,5,6,7,8,9,10};
        return map[vk - '0'];
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        static const int map[10] = {82,79,80,81,75,76,77,71,72,73};
        return map[vk - VK_NUMPAD0];
    }
    switch (vk) {
    case VK_SPACE: return 57;
    case VK_RETURN: return 28;
    case VK_BACK: return 14;
    case VK_TAB: return 15;
    case VK_ESCAPE: return 1;
    case VK_LSHIFT: return 42;
    case VK_RSHIFT: return 54;
    case VK_LCONTROL: return 29;
    case VK_RCONTROL: return 97;
    case VK_LMENU: return 56;
    case VK_RMENU: return 100;
    case VK_LWIN: return 125;
    case VK_RWIN: return 126;
    case VK_CAPITAL: return 58;
    case VK_HOME: return 102;
    case VK_END: return 107;
    case VK_PRIOR: return 104;
    case VK_NEXT: return 109;
    case VK_LEFT: return 105;
    case VK_UP: return 103;
    case VK_RIGHT: return 106;
    case VK_DOWN: return 108;
    case VK_INSERT: return 110;
    case VK_DELETE: return 111;
    case VK_SNAPSHOT: return 99;
    case VK_F1: return 59; case VK_F2: return 60; case VK_F3: return 61; case VK_F4: return 62;
    case VK_F5: return 63; case VK_F6: return 64; case VK_F7: return 65; case VK_F8: return 66;
    case VK_F9: return 67; case VK_F10: return 68; case VK_F11: return 87; case VK_F12: return 88;
    case VK_OEM_MINUS: return 12;
    case VK_OEM_PLUS: return 13;
    case VK_OEM_1: return 39;
    case VK_OEM_2: return 53;
    case VK_OEM_3: return 41;
    case VK_OEM_4: return 26;
    case VK_OEM_5: return 43;
    case VK_OEM_6: return 27;
    case VK_OEM_7: return 40;
    case VK_OEM_COMMA: return 51;
    case VK_OEM_PERIOD: return 52;
    case VK_MULTIPLY: return 55;
    case VK_ADD: return 78;
    case VK_SUBTRACT: return 74;
    case VK_DECIMAL: return 83;
    case VK_DIVIDE: return 98;
    default: return -1;
    }
}

static int p0_multi_dev_index(HWND h)
{
    const DWORD tag = (DWORD)(ULONG_PTR)GetWindowLongPtr(h, GWLP_USERDATA);
    if (!(tag & 0x80000000u)) return -1;
    /* Same fixed display->dev mapping as p0_multi_window_touch (mirror
     * display 90 / unknown ids have no touch device -> -1). */
    return p0_multi_touch_dev(tag & 0x7fffffffu);
}

/* S3 wheel: synthesized touch swipe paced by the bridge BH drain
 * (p0_input_wheel accumulates distance; the drain emits paced steps
 * with a ramp-up/taper velocity profile and one continuous gesture
 * per roll session). The earlier UI-thread WM_TIMER version starved
 * under paint load (timer coalescing -> burst release "stuck then
 * twitch"), and per-notch DOWN..UP gestures grab/released repeatedly
 * during continuous rolling. Wheel-up drags down (Windows direction).
 * kWheelPxPerNotch is the total drag distance per notch in guest px
 * (hand-feel tuning: 5 read as a tap, 60 instant flung to the end,
 * 120 ease-out was short/weak, 180 current). */
static const int kWheelPxPerNotch = 150;
static const int kWheelPxPerTick = 10; /* (dead P0WheelAnim tick below still references it) */
static const UINT_PTR kWheelTimerId = 0xBEEF;

struct P0WheelAnim {
    HWND hwnd = nullptr;
    int dev = -1;
    int cw = 0, ch = 0;
    int x = 0, curY = 0;
    int remain = 0;
    bool down = false;
};
static P0WheelAnim s_wheelAnims[8];

static P0WheelAnim* p0_wheel_anim_for(HWND h, bool create)
{
    P0WheelAnim* empty = nullptr;
    for (P0WheelAnim& a : s_wheelAnims) {
        if (a.hwnd == h) return &a;
        if (!a.hwnd && !empty) empty = &a;
    }
    if (create && empty) {
        empty->hwnd = h;
        empty->down = false;
        empty->remain = 0;
        empty->dev = -1;
        return empty;
    }
    return nullptr;
}

static void p0_wheel_tick(HWND h)
{
    P0WheelAnim* a = p0_wheel_anim_for(h, false);
    if (!a) return;
    const int ax = (int)((long long)a->x * 0x7fff / (a->cw - 1));
    auto ay_of = [&](int cy) {
        return (int)((long long)cy * 0x7fff / (a->ch - 1));
    };
    if (a->remain == 0) {
        if (a->down) {
            p0_input_touch_multi(a->dev, ax, ay_of(a->curY), 0);
        }
        KillTimer(h, kWheelTimerId);
        a->hwnd = nullptr;
        a->down = false;
        return;
    }
    const int mag = a->remain > 0 ? a->remain : -a->remain;
    int stepMag = mag / 3;
    if (stepMag < 2) stepMag = 2;
    if (stepMag > kWheelPxPerTick) stepMag = kWheelPxPerTick;
    if (stepMag > mag) stepMag = mag;
    const int step = a->remain > 0 ? stepMag : -stepMag;
    if (!a->down) {
        p0_input_touch_multi(a->dev, ax, ay_of(a->curY), 1);
        a->down = true;
    }
    a->curY += step;
    if (a->curY < 0) a->curY = 0;
    if (a->curY >= a->ch) a->curY = a->ch - 1;
    a->remain -= step;
    p0_input_touch_multi(a->dev, ax, ay_of(a->curY), 1);
    if (a->remain == 0) {
        p0_input_touch_multi(a->dev, ax, ay_of(a->curY), 0);
        a->down = false;
        KillTimer(h, kWheelTimerId);
        a->hwnd = nullptr;
    }
}

static void p0_window_wheel_touch(HWND h, int dev, int cw, int ch, int x, int y, int delta)
{
    if (dev < 0 || dev > 3 || cw <= 1 || ch <= 1) return;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= cw) x = cw - 1;
    if (y >= ch) y = ch - 1;
    int notches = delta / 120;
    if (notches == 0) notches = delta > 0 ? 1 : -1;
    if (notches > 3) notches = 3;
    if (notches < -3) notches = -3;
    const int hostRot = p0_window_host_rot(h);
    int rw = cw, rh = ch;
    p0_window_raw_dims(h, cw, ch, hostRot, &rw, &rh);
    if (rw <= 1 || rh <= 1) return;
    int rx = 0, ry = 0;
    p0_window_map_for_hwnd(h, x, y, cw, ch, hostRot, rw, rh, &rx, &ry);
    const int ax = (int)((long long)rx * 0x7fff / (rw - 1));
    const int ay0 = (int)((long long)ry * 0x7fff / (rh - 1));
    /* Wheel-up drags the finger down on the host screen (+host Y).  Under a
     * 90-degree visual rotation that is +raw X (k=1) or -raw X (k=3); under
     * 180 it is -raw Y.  p0_input_wheel synthesizes the swipe along `axis`
     * (0=Y, 1=X) with pixel span `span`. */
    const int axis = hostRot & 1;
    const int dir = (hostRot & 2) ? -1 : 1;
    const int span = axis ? rw : rh;
    const int totalPx = notches * kWheelPxPerNotch * dir;
    p0_input_wheel(dev, ax, ay0, span, axis, totalPx);
}

/* ---- P0 HostIME: Windows IME composition -> guest IME app over TCP ----
 * Guest side (output/p0/hostime, com.p0.hostime.P0HostIme) connects to
 * 127.0.0.1:P0_HOSTIME_PORT (default 17001) through the slirp host
 * alias 10.0.2.2 and commitText()s every frame. Frame format matches
 * the guest reader: uint32 little-endian length + UTF-8 payload.
 * Enabled with P0_HOSTIME=1; when off, every hook below is a no-op
 * and keyboard forwarding is unchanged. While a composition is active
 * on a window its keystrokes are consumed by the Windows IME, so the
 * WM_KEYDOWN forwarders below suppress forwarding for that window. */
static bool p0_hostime_enabled()
{
    static int s_enabled = -1;
    if (s_enabled < 0) {
        const char* e = getenv("P0_HOSTIME");
        s_enabled = (e && atoi(e)) ? 1 : 0;
    }
    return s_enabled > 0;
}

static void p0_post_ui(void (*fn)(void*), void* arg); /* defined below */
static void p0_hostime_ui_event(void* arg);

static std::mutex g_hostimeMx;
static SOCKET g_hostimeClient = INVALID_SOCKET;

/* S1 touch-input support: guest -> host control messages on the same
 * HostIME TCP connection (reverse direction, same 4B LE length + UTF-8
 * framing as host -> guest text commits):
 *   FOCUS 1 <inputType> / FOCUS 0 0
 *   ANCHOR x1 y1 x2 y2   (normalized 0..1 coarse editor rect, sent once)
 * A reader thread owns the guest->host side; UI tidying (OSK, candidate
 * anchoring) is posted to the UI thread because HWND/COM/IMM are UI-bound. */
struct P0HostimeShared {
    bool textFocused = false;
    int inputType = 0;
    bool hasAnchor = false;
    float ax1 = 0, ay1 = 0, ax2 = 0, ay2 = 1;
    ULONGLONG anchorTick = 0;
};
static P0HostimeShared g_hostimeShared;
static std::mutex g_hostimeStateMx;

/* UI-thread-only touch context: a guest text focus only auto-opens the
 * Windows touch keyboard when it follows a recent non-caption touch. */
static ULONGLONG g_hostimeLastTouchTick = 0;
static POINT g_hostimeLastTouchScreen = {0, 0};
static HWND g_hostimeLastTouchRoot = nullptr;
/* Coarse touch point that produced the current guest text focus.  Used to
 * decide whether a later tap in the same area may re-open a manually closed
 * touch keyboard while the guest field is still focused. */
static POINT g_hostimeFocusTouchScreen = {0, 0};
static bool g_hostimeFocusTouchValid = false;
static HWND g_hostimeFocusTouchRoot = nullptr;

static void p0_hostime_note_touch(HWND h, POINT screenPt, bool caption)
{
    if (!p0_hostime_enabled() || caption || !h) return;
    g_hostimeLastTouchTick = GetTickCount64();
    g_hostimeLastTouchScreen = screenPt;
    HWND root = GetAncestor(h, GA_ROOT);
    g_hostimeLastTouchRoot = root ? root : h;
}

static void p0_hostime_handle_guest_msg(const std::string& rawIn)
{
    std::string msg = rawIn;
    while (!msg.empty() && (msg.back() == '\r' || msg.back() == '\n' ||
                            msg.back() == ' ' || msg.back() == '\t')) {
        msg.pop_back();
    }
    if (msg.empty()) return;
    if (msg.rfind("FOCUS ", 0) == 0) {
        int on = 0, it = 0;
        if (sscanf(msg.c_str(), "FOCUS %d %d", &on, &it) < 1) return;
        {
            std::lock_guard<std::mutex> lk(g_hostimeStateMx);
            if (on) {
                if (!g_hostimeShared.textFocused) {
                    g_hostimeShared.hasAnchor = false;
                    g_hostimeShared.anchorTick = 0;
                }
                g_hostimeShared.textFocused = true;
                g_hostimeShared.inputType = it;
            } else {
                g_hostimeShared.textFocused = false;
                g_hostimeShared.hasAnchor = false;
                g_hostimeShared.anchorTick = 0;
            }
        }
        LOGF_ALWAYS("[p0-hostime] guest focus=%d inputType=0x%x\n", on ? 1 : 0,
                    on ? it : 0);
        p0_post_ui(p0_hostime_ui_event, (void*)(intptr_t)(on ? 1 : 2));
    } else if (msg.rfind("ANCHOR ", 0) == 0) {
        float x1 = 0, y1 = 0, x2 = 0, y2 = 0;
        if (sscanf(msg.c_str(), "ANCHOR %f %f %f %f", &x1, &y1, &x2, &y2) != 4) return;
        if (!std::isfinite(x1) || !std::isfinite(y1) || !std::isfinite(x2) ||
            !std::isfinite(y2)) return;
        auto clamp01 = [](float v) { return v < 0.f ? 0.f : (v > 1.f ? 1.f : v); };
        x1 = clamp01(x1); y1 = clamp01(y1); x2 = clamp01(x2); y2 = clamp01(y2);
        if (x2 < x1) std::swap(x1, x2);
        if (y2 < y1) std::swap(y1, y2);
        if (x2 - x1 < 0.002f) x2 = std::min(1.f, x1 + 0.002f);
        if (y2 - y1 < 0.004f) y2 = std::min(1.f, y1 + 0.004f);
        bool accepted = false;
        {
            std::lock_guard<std::mutex> lk(g_hostimeStateMx);
            if (g_hostimeShared.textFocused) {
                g_hostimeShared.ax1 = x1;
                g_hostimeShared.ay1 = y1;
                g_hostimeShared.ax2 = x2;
                g_hostimeShared.ay2 = y2;
                g_hostimeShared.hasAnchor = true;
                g_hostimeShared.anchorTick = GetTickCount64();
                accepted = true;
            }
        }
        LOGF_ALWAYS("[p0-hostime] guest anchor %.4f,%.4f %.4f,%.4f%s\n",
                    x1, y1, x2, y2, accepted ? "" : " (ignored: no text focus)");
        if (accepted) p0_post_ui(p0_hostime_ui_event, (void*)(intptr_t)3);
    } else {
        LOGF("[p0-hostime] guest msg ignored: %s\n", msg.c_str());
    }
}

static bool p0_hostime_send_all(SOCKET s, const char* data, int len)
{
    int sent = 0;
    while (sent < len) {
        int r = send(s, data + sent, len - sent, 0);
        if (r <= 0) {
            return false;
        }
        sent += r;
    }
    return true;
}

static void p0_hostime_send(const char* utf8, int len)
{
    std::lock_guard<std::mutex> lk(g_hostimeMx);
    SOCKET s = g_hostimeClient;
    if (s == INVALID_SOCKET || len <= 0) {
        return;
    }
    uint32_t hdr = (uint32_t)len;
    bool ok = p0_hostime_send_all(s, (const char*)&hdr, 4) &&
              p0_hostime_send_all(s, utf8, len);
    if (!ok) {
        closesocket(s);
        g_hostimeClient = INVALID_SOCKET;
        LOGF("[p0-hostime] send failed, dropped guest client\n");
    }
}

static void p0_hostime_listen_thread()
{
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    const char* env = getenv("P0_HOSTIME_PORT");
    const int port = env ? atoi(env) : 17001;
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) {
        LOGF("[p0-hostime] socket failed err=%d\n", WSAGetLastError());
        return;
    }
    BOOL yes = TRUE;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((u_short)port);
    if (bind(ls, (sockaddr*)&a, sizeof(a)) != 0 || listen(ls, 4) != 0) {
        LOGF("[p0-hostime] listen 127.0.0.1:%d failed err=%d\n", port,
             WSAGetLastError());
        closesocket(ls);
        return;
    }
    LOGF("[p0-hostime] listening on 127.0.0.1:%d\n", port);
    for (;;) {
        SOCKET c = accept(ls, nullptr, nullptr);
        if (c == INVALID_SOCKET) {
            continue;
        }
        BOOL nodelay = TRUE;
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay,
                   sizeof(nodelay));
        {
            std::lock_guard<std::mutex> lk(g_hostimeMx);
            if (g_hostimeClient != INVALID_SOCKET) {
                shutdown(g_hostimeClient, SD_BOTH);
                closesocket(g_hostimeClient);
            }
            g_hostimeClient = c;
        }
        LOGF_ALWAYS("[p0-hostime] guest IME connected\n");
        std::thread([](SOCKET s) {
            std::vector<char> buf;
            buf.reserve(256);
            char tmp[512];
            bool bad = false;
            while (!bad) {
                int r = recv(s, tmp, sizeof(tmp), 0);
                if (r <= 0) break;
                buf.insert(buf.end(), tmp, tmp + r);
                size_t off = 0;
                while (buf.size() - off >= 4) {
                    const unsigned char* p = (const unsigned char*)buf.data() + off;
                    uint32_t len = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                                   ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
                    if (len == 0 || len > 4096) {
                        LOGF_ALWAYS("[p0-hostime] bad guest frame len=%u\n", len);
                        bad = true;
                        break;
                    }
                    if (buf.size() - off < 4 + (size_t)len) break;
                    std::string msg(buf.data() + off + 4, len);
                    off += 4 + (size_t)len;
                    p0_hostime_handle_guest_msg(msg);
                }
                if (off) buf.erase(buf.begin(), buf.begin() + (ptrdiff_t)off);
            }
            {
                std::lock_guard<std::mutex> lk(g_hostimeMx);
                if (g_hostimeClient == s) g_hostimeClient = INVALID_SOCKET;
            }
            closesocket(s);
            LOGF_ALWAYS("[p0-hostime] guest reader closed\n");
        }, c).detach();
    }
}

static void p0_hostime_start()
{
    if (!p0_hostime_enabled()) {
        return;
    }
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        std::thread(p0_hostime_listen_thread).detach();
    });
}

/* imm32 is resolved dynamically so no extra link dependency is needed. */
struct P0Imm {
    HIMC (WINAPI* getContext)(HWND) = nullptr;
    BOOL (WINAPI* releaseContext)(HWND, HIMC) = nullptr;
    LONG (WINAPI* getComp)(HIMC, DWORD, LPVOID, DWORD) = nullptr;
    BOOL (WINAPI* setCandidate)(HIMC, LPCANDIDATEFORM) = nullptr;
    BOOL (WINAPI* setComposition)(HIMC, LPCOMPOSITIONFORM) = nullptr;
    bool ok = false;
};

static const P0Imm& p0_imm()
{
    static P0Imm imm;
    static bool tried = false;
    if (!tried) {
        tried = true;
        HMODULE h = LoadLibraryW(L"imm32.dll");
        if (h) {
            imm.getContext = reinterpret_cast<HIMC (WINAPI*)(HWND)>(
                GetProcAddress(h, "ImmGetContext"));
            imm.releaseContext = reinterpret_cast<BOOL (WINAPI*)(HWND, HIMC)>(
                GetProcAddress(h, "ImmReleaseContext"));
            imm.getComp = reinterpret_cast<LONG (WINAPI*)(HIMC, DWORD, LPVOID, DWORD)>(
                GetProcAddress(h, "ImmGetCompositionStringW"));
            imm.setCandidate = reinterpret_cast<BOOL (WINAPI*)(HIMC, LPCANDIDATEFORM)>(
                GetProcAddress(h, "ImmSetCandidateWindow"));
            imm.setComposition = reinterpret_cast<BOOL (WINAPI*)(HIMC, LPCOMPOSITIONFORM)>(
                GetProcAddress(h, "ImmSetCompositionWindow"));
            imm.ok = imm.getContext && imm.releaseContext && imm.getComp &&
                     imm.setCandidate;
        }
        if (!imm.ok) {
            LOGF("[p0-hostime] imm32 resolve failed\n");
        }
    }
    return imm;
}

/* ---- Host auto touch keyboard (Windows OSK) -----------------------------
 * ITipInvocation::Toggle is what Explorer's taskbar button uses; it works
 * even when the touch keyboard process is already running hidden.  COM /
 * HWND calls happen on the UI thread only (via p0_post_ui). */
struct P0ITipInvocation : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Toggle(HWND wnd) = 0;
};
static const GUID kP0CLSID_UIHostNoLaunch = {
    0x4ce576fa, 0x83dc, 0x4f88, {0x95, 0x1c, 0x9d, 0x07, 0x82, 0xb4, 0xe3, 0x76}};
static const GUID kP0IID_ITipInvocation = {
    0x37c994e7, 0x432b, 0x4834, {0xa2, 0xf7, 0xdc, 0xe1, 0xf1, 0x3b, 0x83, 0x4b}};

/* Win11's touch keyboard (TextInputHost) keeps a full-screen CoreWindow that
 * stays IsWindowVisible==true even while hidden; hiding/showing is done via
 * DWM cloaking.  The old IPTip_Main_Window check therefore reported "hidden"
 * while the keyboard was actually on screen, so every new FOCUS toggled it
 * back off.  Detect both the legacy IPTip window and the real Win11
 * TextInputHost/TabTip CoreWindow (visible + uncloaked + sized). */
struct P0HostimeOskEnumCtx {
    bool found;
    RECT rect;
};

static bool p0_hostime_proc_is_osk(DWORD pid)
{
    if (!pid) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t path[600] = {};
    DWORD cap = 600;
    BOOL ok = QueryFullProcessImageNameW(h, 0, path, &cap);
    CloseHandle(h);
    if (!ok) return false;
    const wchar_t* base = wcsrchr(path, L'\\');
    base = base ? base + 1 : path;
    return _wcsicmp(base, L"TextInputHost.exe") == 0 ||
           _wcsicmp(base, L"TabTip.exe") == 0 ||
           _wcsicmp(base, L"osk.exe") == 0;
}

static int p0_hostime_dwm_cloaked(HWND w)
{
    typedef HRESULT(WINAPI* P0DwmGetWindowAttribute)(HWND, DWORD, PVOID, DWORD);
    static P0DwmGetWindowAttribute s_fn = nullptr;
    static bool s_tried = false;
    if (!s_tried) {
        s_tried = true;
        HMODULE d = LoadLibraryW(L"dwmapi.dll");
        if (d) {
            s_fn = (P0DwmGetWindowAttribute)(void*)GetProcAddress(
                d, "DwmGetWindowAttribute");
        }
    }
    if (!s_fn) return 0;
    int cloaked = 0;
    /* DWMWA_CLOAKED = 14 */
    if (FAILED(s_fn(w, 14, &cloaked, sizeof(cloaked)))) return 0;
    return cloaked;
}

static BOOL CALLBACK p0_hostime_osk_enum_cb(HWND w, LPARAM lp)
{
    P0HostimeOskEnumCtx* ctx = (P0HostimeOskEnumCtx*)lp;
    if (!ctx || !IsWindowVisible(w)) return TRUE;
    RECT r{};
    if (!GetWindowRect(w, &r)) return TRUE;
    const int ww = r.right - r.left;
    const int hh = r.bottom - r.top;
    if (ww < 80 || hh < 80) return TRUE;
    wchar_t cls[64] = {};
    GetClassNameW(w, cls, 64);
    if (wcscmp(cls, L"IPTip_Main_Window") == 0) {
        ctx->found = true;
        ctx->rect = r;
        return FALSE;
    }
    if (wcscmp(cls, L"Windows.UI.Core.CoreWindow") != 0) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (!p0_hostime_proc_is_osk(pid)) return TRUE;
    if (p0_hostime_dwm_cloaked(w) != 0) return TRUE;
    ctx->found = true;
    ctx->rect = r;
    return FALSE;
}

static bool p0_hostime_osk_rect(RECT* out)
{
    P0HostimeOskEnumCtx ctx{};
    EnumWindows(p0_hostime_osk_enum_cb, (LPARAM)&ctx);
    if (!ctx.found) return false;
    if (out) *out = ctx.rect;
    return true;
}

static bool p0_hostime_osk_visible()
{
    return p0_hostime_osk_rect(nullptr);
}

static bool p0_hostime_tip_toggle()
{
    static bool s_comInited = false;
    if (!s_comInited) {
        s_comInited = true;
        HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        LOGF_ALWAYS("[p0-hostime] CoInitializeEx -> 0x%08lx\n", (unsigned long)hrInit);
    }
    P0ITipInvocation* tip = nullptr;
    HRESULT hr = CoCreateInstance(kP0CLSID_UIHostNoLaunch, nullptr,
                                  CLSCTX_INPROC_HANDLER | CLSCTX_LOCAL_SERVER,
                                  kP0IID_ITipInvocation, (void**)&tip);
    if (FAILED(hr) || !tip) {
        LOGF_ALWAYS("[p0-hostime] ITipInvocation CoCreateInstance failed hr=0x%08lx\n",
                    (unsigned long)hr);
        return false;
    }
    HRESULT hrToggle = tip->Toggle(GetDesktopWindow());
    tip->Release();
    LOGF_ALWAYS("[p0-hostime] ITipInvocation Toggle hr=0x%08lx\n", (unsigned long)hrToggle);
    return SUCCEEDED(hrToggle);
}

/* A freshly-toggled-on touch keyboard can take a few hundred ms to uncloak;
 * don't issue a second Toggle (which would close it again) while the first
 * show is still animating in. */
static ULONGLONG g_hostimeOskShowTick = 0;

static void p0_hostime_osk_show(const char* why)
{
    if (p0_hostime_osk_visible()) {
        LOGF_ALWAYS("[p0-hostime] osk already visible (%s)\n", why ? why : "?");
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (g_hostimeOskShowTick && now - g_hostimeOskShowTick < 900) {
        LOGF_ALWAYS("[p0-hostime] osk show pending (%s, age=%llums)\n",
                    why ? why : "?", (unsigned long long)(now - g_hostimeOskShowTick));
        return;
    }
    bool ok = p0_hostime_tip_toggle();
    g_hostimeOskShowTick = ok ? GetTickCount64() : 0;
    if (!ok) {
        wchar_t path[MAX_PATH] = {};
        ExpandEnvironmentStringsW(
            L"%CommonProgramFiles%\\microsoft shared\\ink\\TabTip.exe", path, MAX_PATH);
        HINSTANCE hi = ShellExecuteW(nullptr, L"open", path, nullptr, nullptr, SW_SHOWNORMAL);
        LOGF_ALWAYS("[p0-hostime] osk TabTip fallback path=%ls hr=%p\n", path, (void*)hi);
    }
    LOGF_ALWAYS("[p0-hostime] osk show why=%s toggle_ok=%d vis_after=%d\n",
                why ? why : "?", ok ? 1 : 0, p0_hostime_osk_visible() ? 1 : 0);
}

static void p0_hostime_osk_hide(const char* why)
{
    if (!p0_hostime_osk_visible()) {
        g_hostimeOskShowTick = 0;
        return;
    }
    bool ok = p0_hostime_tip_toggle();
    if (ok) g_hostimeOskShowTick = 0;
    if (!ok) {
        HWND w = FindWindowW(L"IPTip_Main_Window", nullptr);
        if (w) PostMessageW(w, WM_SYSCOMMAND, SC_CLOSE, 0);
    }
    LOGF_ALWAYS("[p0-hostime] osk hide why=%s toggle_ok=%d vis_after=%d\n",
                why ? why : "?", ok ? 1 : 0, p0_hostime_osk_visible() ? 1 : 0);
}

/* Window currently composing (UI thread only; only the focused window
 * can be composing at a time). */
static HWND s_hostimeComposing = nullptr;
static bool s_hostimeCandidateFromAnchor = false;

static int p0_hostime_dpi(HWND h)
{
    typedef UINT (WINAPI* GetDpiForWindowFn)(HWND);
    static GetDpiForWindowFn fn = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        HMODULE u = GetModuleHandleA("user32.dll");
        fn = u ? (GetDpiForWindowFn)(void*)GetProcAddress(u, "GetDpiForWindow") : nullptr;
    }
    UINT dpi = (fn && h) ? fn(h) : 0;
    return dpi >= 48 ? (int)dpi : 96;
}

/* Content rectangle of the root window (screen coords).  P0AppFrame and the
 * main window have a caption strip at the top; GL child content starts below
 * it and is exactly contentW x contentH. */
static bool p0_hostime_root_content_screen(HWND h, RECT* out)
{
    if (!h || !out) return false;
    HWND root = GetAncestor(h, GA_ROOT);
    if (!root) root = h;
    RECT cr{};
    if (!GetClientRect(root, &cr)) return false;
    POINT tl{cr.left, cr.top}, br{cr.right, cr.bottom};
    ClientToScreen(root, &tl);
    ClientToScreen(root, &br);
    RECT r{tl.x, tl.y, br.x, br.y};
    wchar_t cls[32] = {};
    GetClassNameW(root, cls, 32);
    if (wcscmp(cls, L"P0AppFrame") == 0) {
        for (P0AppFrame* af : g_appFrames) {
            if (!af || af->frame != root) continue;
            const int cap = af->capH > 0 ? af->capH : 36;
            const int cw = af->contentW > 0 ? af->contentW : (r.right - r.left);
            const int ch = af->contentH > 0 ? af->contentH : (r.bottom - r.top - cap);
            if (cw > 0 && ch > 0) {
                r.left = tl.x;
                r.top = tl.y + cap;
                r.right = r.left + cw;
                r.bottom = r.top + ch;
            }
            break;
        }
    } else if (root == g_hwnd) {
        const int cap = g_capH[0] > 0 ? g_capH[0] : 36;
        const int cw = g_clientW > 0 ? g_clientW : (r.right - r.left);
        const int ch = g_clientH > 0 ? g_clientH : (r.bottom - r.top - cap);
        if (cw > 0 && ch > 0) {
            r.left = tl.x;
            r.top = tl.y + cap;
            r.right = r.left + cw;
            r.bottom = r.top + ch;
        }
    } else if (wcscmp(cls, L"P0GfxFrame") == 0) {
        const int slot = (int)(LONG_PTR)GetWindowLongPtr(root, GWLP_USERDATA) - 1;
        if (p0_slot_valid(slot)) {
            const int cap = g_capH[slot] > 0 ? g_capH[slot] : 36;
            if (r.bottom - r.top > cap + 1) r.top = tl.y + cap;
        }
    }
    if (r.right <= r.left || r.bottom <= r.top) return false;
    *out = r;
    return true;
}

/* Stable candidate anchor for this composition: prefer the one-shot coarse
 * guest editor rect, fall back to the last touch point / cursor.  The point
 * is placed just below the rect, flipped above when space is short (or the
 * touch keyboard occupies the bottom), and clamped inside the app content. */
static void p0_hostime_candidate_point(HWND h, POINT* outClient,
                                       RECT* outAnchorScreen, bool* outFromAnchor)
{
    RECT cont{};
    const bool hasCont = p0_hostime_root_content_screen(h, &cont);
    RECT ar{};
    bool fromAnchor = false;
    {
        std::lock_guard<std::mutex> lk(g_hostimeStateMx);
        if (g_hostimeShared.hasAnchor && hasCont) {
            const int cw = cont.right - cont.left;
            const int ch = cont.bottom - cont.top;
            ar.left = cont.left + (int)lroundf(g_hostimeShared.ax1 * (float)cw);
            ar.top = cont.top + (int)lroundf(g_hostimeShared.ay1 * (float)ch);
            ar.right = cont.left + (int)lroundf(g_hostimeShared.ax2 * (float)cw);
            ar.bottom = cont.top + (int)lroundf(g_hostimeShared.ay2 * (float)ch);
            fromAnchor = true;
        }
    }
    if (fromAnchor) {
        ar.left = std::max(cont.left, std::min(cont.right - 1, ar.left));
        ar.right = std::max(cont.left + 1, std::min(cont.right, ar.right));
        ar.top = std::max(cont.top, std::min(cont.bottom - 1, ar.top));
        ar.bottom = std::max(cont.top + 1, std::min(cont.bottom, ar.bottom));
        if (ar.right <= ar.left) ar.right = std::min(cont.right, ar.left + 2);
        if (ar.bottom <= ar.top) ar.bottom = std::min(cont.bottom, ar.top + 2);
    } else {
        POINT p{};
        if (g_hostimeLastTouchTick) p = g_hostimeLastTouchScreen;
        else GetCursorPos(&p);
        if (hasCont) {
            p.x = std::max(cont.left, std::min(cont.right - 1, p.x));
            p.y = std::max(cont.top, std::min(cont.bottom - 1, p.y));
        }
        ar = {p.x - 1, p.y - 1, p.x + 1, p.y + 1};
    }
    RECT area = hasCont ? cont : ar;
    const int dpi = p0_hostime_dpi(h);
    const float scale = (float)dpi / 96.0f;
    const int margin = std::max(8, (int)lroundf(10.0f * scale));
    const int gap = std::max(4, (int)lroundf(8.0f * scale));
    const int estW = (int)lroundf(340.0f * scale);
    const int estH = (int)lroundf(220.0f * scale);
    int safeTop = area.top + margin;
    int safeBottom = area.bottom - margin;
    RECT kr{};
    if (p0_hostime_osk_rect(&kr)) {
        const bool overlapsX = kr.left < area.right && kr.right > area.left;
        if (overlapsX && kr.top > area.top && kr.top < area.bottom)
            safeBottom = std::min(safeBottom, (int)kr.top - margin);
    }
    if (safeBottom < safeTop + estH / 2) safeBottom = area.bottom - margin;
    const int estWc = std::min(estW, std::max(40, (int)(area.right - area.left) - 2 * margin));
    int x = ar.left;
    if (x + estWc > area.right - margin) x = area.right - margin - estWc;
    if (x < area.left + margin) x = area.left + margin;
    const int yBelow = ar.bottom + gap;
    int y;
    if (yBelow + estH <= safeBottom) {
        y = yBelow;
    } else {
        const int yAbove = ar.top - gap - estH;
        if (yAbove >= safeTop) {
            y = yAbove;
        } else {
            y = safeBottom - estH;
            if (y < safeTop) y = safeTop;
        }
    }
    if (y + estH > area.bottom - margin) y = area.bottom - margin - estH;
    if (y < area.top + margin) y = area.top + margin;
    POINT pt{x, y};
    ScreenToClient(h, &pt);
    *outClient = pt;
    *outAnchorScreen = ar;
    *outFromAnchor = fromAnchor;
}

static void p0_hostime_apply_candidate(HWND h)
{
    const P0Imm& imm = p0_imm();
    if (!imm.ok || !h || !IsWindow(h)) return;
    HIMC himc = imm.getContext(h);
    if (!himc) return;
    POINT cpt{};
    RECT ar{};
    bool fromAnchor = false;
    p0_hostime_candidate_point(h, &cpt, &ar, &fromAnchor);
    CANDIDATEFORM cf{};
    cf.dwStyle = CFS_POINT;
    cf.dwIndex = 0;
    cf.ptCurrentPos = cpt;
    BOOL okCand = imm.setCandidate(himc, &cf);
    BOOL okComp = TRUE;
    if (imm.setComposition) {
        COMPOSITIONFORM comp{};
        comp.dwStyle = CFS_POINT;
        comp.ptCurrentPos = cpt;
        okComp = imm.setComposition(himc, &comp);
    }
    imm.releaseContext(h, himc);
    s_hostimeCandidateFromAnchor = fromAnchor;
    LOGF_ALWAYS("[p0-hostime] candidate src=%s client=%d,%d anchor_screen=%d,%d,%d,%d setCand=%d setComp=%d\n",
                fromAnchor ? "guest-rect" : "fallback-touch", cpt.x, cpt.y,
                ar.left, ar.top, ar.right, ar.bottom, okCand ? 1 : 0, okComp ? 1 : 0);
}

static void p0_hostime_ui_event(void* arg)
{
    const int ev = (int)(intptr_t)arg;
    if (!p0_hostime_enabled()) return;
    if (ev == 1) {
        const ULONGLONG now = GetTickCount64();
        const bool hasTouch = g_hostimeLastTouchTick != 0;
        const ULONGLONG age = hasTouch ? now - g_hostimeLastTouchTick : 0;
        const bool recentTouch = hasTouch && age <= 5000;
        HWND fg = GetForegroundWindow();
        DWORD fgPid = 0;
        if (fg) GetWindowThreadProcessId(fg, &fgPid);
        const bool ours = fg && fgPid == GetCurrentProcessId();
        LOGF_ALWAYS("[p0-hostime] ui focus=1 touch_age_ms=%lld recent_touch=%d fg_ours=%d\n",
                    hasTouch ? (long long)age : -1LL, recentTouch ? 1 : 0, ours ? 1 : 0);
        if (recentTouch && (ours || p0_hostime_osk_visible())) {
            g_hostimeFocusTouchScreen = g_hostimeLastTouchScreen;
            g_hostimeFocusTouchRoot = g_hostimeLastTouchRoot;
            g_hostimeFocusTouchValid = (g_hostimeLastTouchRoot != nullptr);
            p0_hostime_osk_show("guest-text-focus");
        } else {
            g_hostimeFocusTouchValid = false;
            g_hostimeFocusTouchRoot = nullptr;
            LOGF_ALWAYS("[p0-hostime] ui focus=1 skip osk (need recent touch in foreground)\n");
        }
    } else if (ev == 2) {
        LOGF_ALWAYS("[p0-hostime] ui focus=0\n");
        g_hostimeFocusTouchValid = false;
        g_hostimeFocusTouchRoot = nullptr;
        p0_hostime_osk_hide("guest-text-unfocus");
    } else if (ev == 3) {
        if (s_hostimeComposing && !s_hostimeCandidateFromAnchor) {
            LOGF_ALWAYS("[p0-hostime] ui anchor arrived, reposition composition once\n");
            p0_hostime_apply_candidate(s_hostimeComposing);
        }
    } else if (ev == 4) {
        bool focused = false;
        {
            std::lock_guard<std::mutex> lk(g_hostimeStateMx);
            focused = g_hostimeShared.textFocused;
        }
        if (!focused) return;
        const ULONGLONG now = GetTickCount64();
        const bool recentTouch =
            g_hostimeLastTouchTick && now - g_hostimeLastTouchTick <= 2000;
        if (!recentTouch) return;
        if (!g_hostimeFocusTouchValid || !g_hostimeFocusTouchRoot) {
            LOGF_ALWAYS("[p0-hostime] ui retap skip osk (no focus touch)\n");
            return;
        }
        if (g_hostimeLastTouchRoot != g_hostimeFocusTouchRoot) {
            LOGF_ALWAYS("[p0-hostime] ui retap skip osk (different window)\n");
            return;
        }
        const int dpi = p0_hostime_dpi(g_hostimeFocusTouchRoot);
        const float scale = (float)dpi / 96.0f;
        const int dx = abs((int)g_hostimeLastTouchScreen.x -
                           (int)g_hostimeFocusTouchScreen.x);
        const int dy = abs((int)g_hostimeLastTouchScreen.y -
                           (int)g_hostimeFocusTouchScreen.y);
        const int maxDx = (int)lroundf(260.0f * scale);
        const int maxDy = (int)lroundf(110.0f * scale);
        if (dx > maxDx || dy > maxDy) {
            LOGF_ALWAYS("[p0-hostime] ui retap skip osk (away dx=%d dy=%d max=%d,%d)\n",
                        dx, dy, maxDx, maxDy);
            return;
        }
        if (p0_hostime_osk_visible()) {
            LOGF_ALWAYS("[p0-hostime] osk already visible (guest-retap)\n");
            return;
        }
        p0_hostime_osk_show("guest-retap");
    }
}

static void p0_hostime_note_tap(HWND h)
{
    if (!p0_hostime_enabled() || !h) return;
    bool focused = false;
    {
        std::lock_guard<std::mutex> lk(g_hostimeStateMx);
        focused = g_hostimeShared.textFocused;
    }
    if (!focused) return;
    HWND root = GetAncestor(h, GA_ROOT);
    if (root) g_hostimeLastTouchRoot = root;
    p0_post_ui(p0_hostime_ui_event, (void*)(intptr_t)4);
}

static bool p0_hostime_is_composing(HWND h)
{
    return p0_hostime_enabled() && s_hostimeComposing == h;
}

/* Returns true when the message was consumed by the HostIME layer. */
static bool p0_hostime_on_ime(HWND h, UINT msg, WPARAM /*wp*/, LPARAM lp)
{
    if (!p0_hostime_enabled()) {
        return false;
    }
    const P0Imm& imm = p0_imm();
    if (!imm.ok) {
        return false;
    }
    switch (msg) {
    case WM_IME_STARTCOMPOSITION: {
        s_hostimeComposing = h;
        s_hostimeCandidateFromAnchor = false;
        p0_hostime_apply_candidate(h);
        LOGF_ALWAYS("[p0-hostime] composition start hwnd=%p\n", (void*)h);
        return true;
    }
    case WM_IME_COMPOSITION: {
        if (lp & GCS_RESULTSTR) {
            HIMC himc = imm.getContext(h);
            if (himc) {
                LONG bytes = imm.getComp(himc, GCS_RESULTSTR, nullptr, 0);
                if (bytes > 0) {
                    std::vector<wchar_t> buf(bytes / sizeof(wchar_t) + 1);
                    LONG got = imm.getComp(himc, GCS_RESULTSTR, buf.data(), bytes);
                    if (got > 0) {
                        int wlen = (int)(got / sizeof(wchar_t));
                        int need = WideCharToMultiByte(CP_UTF8, 0, buf.data(),
                                                       wlen, nullptr, 0,
                                                       nullptr, nullptr);
                        if (need > 0) {
                            std::string u((size_t)need, '\0');
                            WideCharToMultiByte(CP_UTF8, 0, buf.data(), wlen,
                                                &u[0], need, nullptr, nullptr);
                            p0_hostime_send(u.data(), need);
                            LOGF("[p0-hostime] commit %d wchar -> %d utf8 bytes\n",
                                 wlen, need);
                        }
                    }
                }
                imm.releaseContext(h, himc);
            }
        }
        return true;
    }
    case WM_IME_ENDCOMPOSITION:
        if (s_hostimeComposing == h) {
            s_hostimeComposing = nullptr;
            s_hostimeCandidateFromAnchor = false;
        }
        LOGF_ALWAYS("[p0-hostime] composition end hwnd=%p\n", (void*)h);
        return true;
    default:
        return false;
    }
}

/* ---- 照官方 aemu-gl-bridge 的"拉帧"呈现：onPost 拿到 RGBA 帧后进内存双缓冲，
 * WM_PAINT 里 StretchDIBits 贴到窗口。官方 gpu_frame.cpp 就是这套（回调里拷帧，
 * UI 线程贴图），不依赖子窗口 repaint。 ---- */
static std::mutex g_postMx;
static unsigned char* g_postBuf = nullptr;
static int g_postW = 0, g_postH = 0;
static LONG g_postSeq = 0, g_postShown = 0;

/* 鼠标事件的真正落点是 gfxstream 建的子窗口（native_sub_window_win32 里的 subWin，
 * WS_CHILD 覆盖整个客户区），父窗口的 WndProc 根本收不到点击（实测按下鼠标时
 * guest 的 "Last Raw Touch: pointerCount" 一直是 0）。所以建完子窗口后把它
 * subclass 掉，鼠标消息直接转成触摸。 */
static WNDPROC s_subOldProc = nullptr;
static HWND s_subWnd = nullptr;
static LRESULT CALLBACK p0_subproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    static const bool touchLog = p0EnvFlag("P0_TOUCH_LOG");
    if (touchLog && msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) {
        LOGF("[p0-touch] sub msg=0x%x wp=0x%llx lp=0x%llx\n", msg,
             (unsigned long long)wp, (unsigned long long)lp);
    }
    /* §36 switch gate: this subwindow may sit inside the incoming app's
     * frame while the guest display still shows the previous app (or
     * inside the victim's frame during capture). Swallow stroke starts,
     * moves, wheel and keys; button-up below still ends any stroke. */
    const bool gated = p0_slot_input_gated(p0_slot_of_frame_hwnd(GetParent(h)));
    switch (msg) {
    case WM_MOUSEWHEEL: {
        if (gated) return 0;
        POINT pt = {(int)(short)LOWORD((uintptr_t)lp), (int)(short)HIWORD((uintptr_t)lp)};
        ScreenToClient(h, &pt);
        const int delta = (int)(short)HIWORD((uintptr_t)wp);
        p0_window_wheel_touch(h, 0, g_clientW, g_clientH, pt.x, pt.y, delta);
        return 0;
    }
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
    case WM_IME_ENDCOMPOSITION:
        if (p0_hostime_on_ime(h, msg, wp, lp)) return 0;
        break;
    case WM_KEYDOWN:
    case WM_KEYUP: {
        if (p0_hostime_is_composing(h)) return 0;
        if (gated) return 0;
        const int lc = p0_vk_to_linux(wp);
        if (lc >= 0) {
            p0_input_key(lc, msg == WM_KEYDOWN);
        }
        return 0;
    }
    case WM_LBUTTONDOWN:
        if (gated) return 0;
        SetCapture(h);
        p0_window_touch(lp, 1);
        return 0;
    case WM_MOUSEMOVE:
        if (!gated && (wp & MK_LBUTTON)) p0_window_touch(lp, 1);
        return 0;
    case WM_LBUTTONUP:
        p0_window_touch(lp, 0);
        ReleaseCapture();
        return 0;
    default:
        break;
    }
    return s_subOldProc ? CallWindowProc(s_subOldProc, h, msg, wp, lp) : 0;
}
static BOOL CALLBACK p0_sub_is_subwindow(HWND h, LPARAM)
{
    s_subWnd = h;
    s_subOldProc = (WNDPROC)SetWindowLongPtr(h, GWLP_WNDPROC, (LONG_PTR)p0_subproc);
    return FALSE;   /* 只处理第一个子窗口 */
}
static void p0_subclass_gfx_child(HWND parent)
{
    if (!parent || s_subWnd) return;
    EnumChildWindows(parent, p0_sub_is_subwindow, 0);
    LOGF("[p0-touch] subclass gfx subwindow hwnd=%p oldproc=%p\n",
         (void*)s_subWnd, (void*)s_subOldProc);
}

/* UI-thread only: materialize the group table into HWNDs.  Called from
 * WM_APP+3 (posted by the render-thread sink).  Since M1.2 these windows carry
 * a GL surface of their own; the renderer presents into them directly. */
static std::vector<HWND> g_m1Known;   /* UI thread only, no lock needed */

struct P0M1WinAction {
    HWND hwnd = nullptr;
    RECT src = {0, 0, 0, 0};
    int frameW = 0, frameH = 0;
    int caption = 0;
    bool isNew = false;
    bool destroy = false;
};

static void p0_m1_sync_windows()
{
    if (!g_m1Enabled) return;
    POINT org = {0, 0};
    if (g_hwnd) ClientToScreen(g_hwnd, &org);

    /* Collect under the lock, but never call into the renderer while holding
     * it: p0WindowAdd may wait for the post thread, and the post thread needs
     * g_m1Mx on the next compose. */
    std::vector<P0M1WinAction> actions;
    std::vector<HWND> active;
    std::vector<int32_t> skipRects;  /* app task rects the desktop must not draw */
    {
        std::lock_guard<std::mutex> lk(g_m1Mx);
        int frameW = 1280, frameH = 720;
        if (!g_m1Groups.empty()) {
            frameW = g_m1Groups[0].src.right;
            frameH = g_m1Groups[0].src.bottom;
        }
        for (P0M1Group& g : g_m1Groups) {
            if (g.desktop) continue;
            /* The window shows the app content only: the guest's freeform caption
             * bar (a fixed height) is cropped away at the top, both in the client
             * size and in the published crop, so the two can never disagree. */
            /* Prefer the height measured from the layer table; the constant is
             * only a fallback for guests that draw the caption inside the app
             * layer, where it cannot be separated. */
            const int cap = g.caption > 0 ? g.caption : p0_m1_caption_h();
            const int w = g.src.right - g.src.left;
            int h = g.src.bottom - g.src.top;
            int cy = g.src.top;
            if (cap > 0 && h > cap + 16) {
                h -= cap;
                cy += cap;
            }
            if (w <= 0 || h <= 0) continue;
            RECT adj = {0, 0, w, h};
            AdjustWindowRectEx(&adj, WS_OVERLAPPEDWINDOW, FALSE, 0);
            const int ow = adj.right - adj.left, oh = adj.bottom - adj.top;
            /* g.src is where the app's *client area* must land.  CreateWindowEx
             * and SetWindowPos take the frame origin, and for WS_OVERLAPPEDWINDOW
             * the client area sits down/right of it by the caption and border
             * (adj.left/top are negative).  Without adding adj the whole app
             * picture is shifted down by the caption height and right by the
             * border, so it never lines up with the same task in the desktop
             * window. */
            const int x = org.x + g.src.left + adj.left;
            const int y = org.y + cy + adj.top;
            bool isNew = false;
            if (!g.hwnd || !IsWindow(g.hwnd)) {
                /* 建窗前先过熔断：正常场景 1 秒最多建几个窗，抖动时会到几百。 */
                {
                    static DWORD s_winStart = 0;
                    static int s_winCount = 0;
                    const DWORD now = GetTickCount();
                    if (now - s_winStart > 1000) { s_winStart = now; s_winCount = 0; }
                    ++s_winCount;
                    const char* lim = getenv("P0_M1_MAXCREATE");
                    const int limit = lim ? atoi(lim) : 8;
                    if (!g_m1BuildFuse && limit > 0 && s_winCount > limit) {
                        g_m1BuildFuse = true;
                        p0_m1_log("FUSE window-create burst %d/s (limit=%d) -> "
                                  "stop creating app windows\n", s_winCount, limit);
                        LOGF("[p0-m1] FUSE window-create burst %d/s\n", s_winCount);
                    }
                }
                if (g_m1BuildFuse) continue;   /* 只保留主窗，杜绝拖死 UI */
                g.hwnd = CreateWindowExW(0, L"P0GfxWindow", L"P0 App",
                                         WS_OVERLAPPEDWINDOW, x, y, ow, oh,
                                         nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
                if (!g.hwnd) {
                    p0_m1_log("CreateWindowEx failed err=%lu\n", GetLastError());
                    continue;
                }
                SetWindowLongPtr(g.hwnd, GWLP_USERDATA, (LONG_PTR)(g.id + 1));
                p0_touch_register_window(g.hwnd, "m1");
                /* Client area must be exactly w x h in physical pixels: a 1px
                 * mismatch makes DWM rescale the whole window bitmap, which is
                 * the "blurry / wrong aspect" symptom.  Same fix-up the desktop
                 * window already does. */
                {
                    RECT cr = {0, 0, 0, 0};
                    GetClientRect(g.hwnd, &cr);
                    const int cw = cr.right - cr.left, ch2 = cr.bottom - cr.top;
                    if (cw != w || ch2 != h) {
                        SetWindowPos(g.hwnd, nullptr, 0, 0, ow + (w - cw), oh + (h - ch2),
                                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                        p0_m1_log("client fix id=%d %dx%d -> %dx%d\n", g.id, cw, ch2, w, h);
                    }
                }
                g.applied = {0, 0, 0, 0};
                ShowWindow(g.hwnd, SW_SHOWNOACTIVATE);
                p0_m1_log("create id=%d src=(%d,%d %dx%d) hwnd=%p\n", g.id,
                          g.src.left, g.src.top, w, h, (void*)g.hwnd);
                isNew = true;
            }
            if (!p0_rect_near(g.applied, g.src)) {
                SetWindowPos(g.hwnd, nullptr, x, y, ow, oh,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                g.applied = g.src;
                p0_m1_log("move id=%d src=(%d,%d %dx%d)\n", g.id,
                          g.src.left, g.src.top, w, h);
            }
            P0M1WinAction a;
            a.hwnd = g.hwnd;
            a.src = g.src;
            a.frameW = frameW;
            a.frameH = frameH;
            a.caption = cap;
            a.isNew = isNew;
            actions.push_back(a);
            active.push_back(g.hwnd);
            /* Full task rect (caption included): the whole thing must vanish from
             * the desktop frame, otherwise the caption stays behind as a stripe. */
            skipRects.push_back((int32_t)g.src.left);
            skipRects.push_back((int32_t)g.src.top);
            skipRects.push_back((int32_t)g.src.right);
            skipRects.push_back((int32_t)g.src.bottom);
        }
        if (!g_m1BuildFuse)
        for (HWND h : g_m1Known) {
            if (h && IsWindow(h) &&
                std::find(active.begin(), active.end(), h) == active.end()) {
                P0M1WinAction a;
                a.hwnd = h;
                a.destroy = true;
                actions.push_back(a);
            }
        }
        g_m1Known = active;
    }

    for (const P0M1WinAction& a : actions) {
        if (a.destroy) {
            p0_m1_log("destroy stale hwnd=%p\n", (void*)a.hwnd);
            /* Drop the renderer surface before the window it refers to. */
            if (g_p0WinRemove) g_p0WinRemove((void*)a.hwnd);
            DestroyWindow(a.hwnd);
            continue;
        }
        if (a.isNew) {
            /* Intentionally no SetPixelFormat here: gfxstream sets it itself
             * while creating the window surface (see the note above). */
            p0_m1_log("win new hwnd=%p %dx%d cap=%d\n", (void*)a.hwnd,
                      a.src.right - a.src.left, a.src.bottom - a.src.top - a.caption,
                      a.caption);
        }
        p0_m1_publish_crop(a.hwnd, a.src, a.frameW, a.frameH, a.caption);
    }

    /* Publish the app rectangles to the renderer: from now on the desktop window
     * stops drawing those layers, so app content lives only in its own window. */
    if (g_p0SkipSet) {
        g_p0SkipSet(skipRects.empty() ? nullptr : skipRects.data(),
                    (int32_t)(skipRects.size() / 4));
    }

    if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
}

/* ===== S4 C2: pool window frames + custom caption (TK-S4-C) =====
 * Structure per pool window: popup parent (this code paints a 36px
 * caption strip at the top of its client area: back button, app icon,
 * title, min/close) + GL child window below the strip at the exact
 * guest size. The child HWND, class, proc and tag are unchanged, so
 * gfxstream surface creation and touch routing see no difference.
 * Popup (not WS_CAPTION) avoids a double title bar; WS_EX_APPWINDOW
 * keeps taskbar/Alt-Tab presence. Plan deviation from the ticket's
 * WS_CAPTION style list, functional spec identical. */
/* Native-matching metrics (user direction 2026-12-14): caption height
 * 32 DIP, caption buttons 45 DIP wide, corner radius 8 DIP, icon 18 DIP,
 * all scaled by the window's DPI; colors follow the system light/dark
 * theme. Per-slot values are computed at creation (g_capH/g_capBtnW). */
static void p0_caption_compute(int slot, POINT pt)
{
    UINT dpi = 96;
    HMONITOR hm = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    if (hm) {
        typedef HRESULT(WINAPI* GetDpiMonFn)(HMONITOR, int, UINT*, UINT*);
        HMODULE u = LoadLibraryA("shcore.dll");  /* GetDpiForMonitor lives here, not user32 */
        auto fn = (GetDpiMonFn)(u ? (void*)GetProcAddress(u, "GetDpiForMonitor") : nullptr);
        UINT dx = 96, dy = 96;
        if (fn && SUCCEEDED(fn(hm, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy)) && dy > 0) dpi = dy;
    }
    g_capDpi[slot] = (int)dpi;
    g_capH[slot] = MulDiv(32, (int)dpi, 96);
    g_capBtnW[slot] = MulDiv(45, (int)dpi, 96);
}

static bool p0_caption_dark()
{
    DWORD val = 1;
    DWORD sz = sizeof(val);
    LSTATUS st = RegGetValueW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &sz);
    return st == ERROR_SUCCESS && val == 0;
}

static void p0_caption_invalidate_all(int slot, HWND frame)
{
    RECT cr = {};
    GetClientRect(frame, &cr);
    RECT r = {0, 0, cr.right, cr.bottom};  /* whole client: border ring color is theme-dependent too */
    InvalidateRect(frame, &r, FALSE);
}

/* P0CaptionUi is defined with the per-app frame structs near the top. */
static P0CaptionUi g_capUi[P0_SLOT_COUNT];

static HWND p0_frame_hwnd(int slot)
{
    if (slot == 0) return g_hwnd;
    if (!p0_slot_valid(slot)) return nullptr;
    std::lock_guard<std::mutex> lk(g_multiMx);
    for (const P0MultiWin& e : g_multiWins) {
        if (e.displayId == (uint32_t)kP0SlotGfx[slot] && e.frameHwnd && IsWindow(e.frameHwnd)) return e.frameHwnd;
    }
    return nullptr;
}

static void p0_pool_close(HWND frame, int dispGfx)
{
    if (!frame) return;
    const int slot = p0_slot_of_gfx(dispGfx);
    if (slot > 0) p0_suspend_multi_surface(p0_pool_hwnd(slot), "pool-close");
    ShowWindow(frame, SW_HIDE);
    p0ctl_notify_close_gfx(dispGfx);
    LOGF("[p0ctl] pool close -> hide display=%d frame=%p\n", dispGfx, (void*)frame);
}

static int p0_caption_btn_at(int capH, int btnW, int x, int y, int clientW)
{
    if (y < 0 || y >= capH || clientW <= 0) return 0;
    if (x >= 0 && x < capH) return 1;
    if (x >= clientW - 3 * btnW && x < clientW - 2 * btnW) return 2;
    /* button 4 = maximize/restore (app frames act on it; fixed main/pool frames ignore it). */
    if (x >= clientW - 2 * btnW && x < clientW - btnW) return 4;
    if (x >= clientW - btnW && x < clientW) return 3;
    return 0;
}

static int p0_caption_btn_at_pt(int slot, int x, int y, int clientW)
{
    return p0_caption_btn_at(g_capH[slot], g_capBtnW[slot], x, y, clientW);
}

static void p0_caption_invalidate_rect(HWND frame, int capH, int btnW, int btn)
{
    RECT cr = {};
    GetClientRect(frame, &cr);
    RECT r = {0, 0, cr.right, capH};
    if (btn == 1) r = {0, 0, capH, capH};
    else if (btn == 2) r = {cr.right - 3 * btnW, 0, cr.right - 2 * btnW, capH};
    else if (btn == 4) r = {cr.right - 2 * btnW, 0, cr.right - btnW, capH};
    else if (btn == 3) r = {cr.right - btnW, 0, cr.right, capH};
    if (r.right > r.left) InvalidateRect(frame, &r, FALSE);
}

static void p0_caption_invalidate_slot(int slot, HWND frame, int btn)
{
    p0_caption_invalidate_rect(frame, g_capH[slot], g_capBtnW[slot], btn);
}

static void p0_paint_caption_ex(HWND frame, const wchar_t* title, const wchar_t* defTitle,
                                HICON icon, bool hasApp, int capH, int btnW, int dpi,
                                const P0CaptionUi& ui, HDC dc)
{
    RECT cr = {};
    GetClientRect(frame, &cr);
    const int W = cr.right;
    if (W <= 0) return;
    const bool dark = p0_caption_dark();
    const COLORREF cBg = dark ? RGB(0x20, 0x20, 0x20) : RGB(0xf3, 0xf3, 0xf3);
    const COLORREF cSep = dark ? RGB(0x3a, 0x3a, 0x3a) : RGB(0xe0, 0xe0, 0xe0);
    const COLORREF cText = dark ? RGB(0xf0, 0xf0, 0xf0) : RGB(0x00, 0x00, 0x00);
    const COLORREF cGlyphDis = dark ? RGB(0x55, 0x55, 0x55) : RGB(0x9a, 0x9a, 0x9a);
    const COLORREF cHover = dark ? RGB(0x33, 0x33, 0x33) : RGB(0xe5, 0xe5, 0xe5);
    const COLORREF cPressed = dark ? RGB(0x40, 0x40, 0x40) : RGB(0xd8, 0xd8, 0xd8);
    /* Border/shadow/rounded corners come from DWM (framed style + extended
     * frame); this paint only draws the caption strip itself. */
    HBRUSH bg = CreateSolidBrush(cBg);
    RECT strip = {0, 0, W, capH};
    FillRect(dc, &strip, bg);
    DeleteObject(bg);
    {
        HPEN pen = CreatePen(PS_SOLID, 1, cSep);
        HGDIOBJ oldPen = SelectObject(dc, pen);
        MoveToEx(dc, 0, capH - 1, nullptr);
        LineTo(dc, W, capH - 1);
        SelectObject(dc, oldPen);
        DeleteObject(pen);
    }

    /* ui/title/icon/hasApp come from the caller (slot state or app frame) */
    HFONT gf = CreateFontW(-MulDiv(11, dpi, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           DEFAULT_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe MDL2 Assets");
    HGDIOBJ ogf = SelectObject(dc, gf);
    SetBkMode(dc, TRANSPARENT);
    /* back button (leftmost, the only nav affordance) */
    {
        RECT br = {0, 0, capH, capH};
        if (ui.hover == 1 || ui.pressed == 1) {
            HBRUSH hb = CreateSolidBrush(ui.pressed == 1 ? cPressed : cHover);
            FillRect(dc, &br, hb);
            DeleteObject(hb);
        }
        /* Native Win11 caption glyphs (Segoe MDL2 Assets) instead of
         * hand-drawn aliased pen lines: back/min/max/close codepoints. */
        COLORREF col = hasApp ? cText : cGlyphDis;
        SetTextColor(dc, col);
        const wchar_t backGlyph[2] = {0xE72B, 0};
        /* E72B at the shared glyph size runs small/high/left optically
         * (advance centering != optical centering): size it to match the
         * other glyphs' optical height, nudged to the shared center. */
        HFONT bf = CreateFontW(-MulDiv(14, dpi, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               DEFAULT_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe MDL2 Assets");
        HGDIOBJ obf = SelectObject(dc, bf);
        RECT abr = br;
        abr.left += MulDiv(2, dpi, 96);
        abr.right += MulDiv(2, dpi, 96);
        abr.top -= MulDiv(1, dpi, 96);
        abr.bottom -= MulDiv(1, dpi, 96);
        DrawTextW(dc, backGlyph, 1, &abr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, obf);
        DeleteObject(bf);
    }
    /* app icon (18 DIP, native title-bar icon size) */
    const int iconSz = MulDiv(18, dpi, 96);
    const int iconX = capH + MulDiv(8, dpi, 96);
    if (icon) DrawIconEx(dc, iconX, (capH - iconSz) / 2, icon, iconSz, iconSz, 0, nullptr, DI_NORMAL);
    /* title */
    {
        HFONT f = CreateFontW(-MulDiv(12, dpi, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              DEFAULT_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        HGDIOBJ of = SelectObject(dc, f);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, cText);
        RECT tr = {iconX + iconSz + MulDiv(8, dpi, 96), 0, W - 3 * btnW - MulDiv(4, dpi, 96), capH};
        const wchar_t* txt = title[0] ? title : defTitle;
        DrawTextW(dc, txt, -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_LEFT);
        SelectObject(dc, of);
        DeleteObject(f);
    }
    /* minimize button */
    {
        RECT br = {W - 3 * btnW, 0, W - 2 * btnW, capH};
        if (ui.hover == 2 || ui.pressed == 2) {
            HBRUSH hb = CreateSolidBrush(ui.pressed == 2 ? cPressed : cHover);
            FillRect(dc, &br, hb);
            DeleteObject(hb);
        }
        SetTextColor(dc, cText);
        const wchar_t minGlyph[2] = {0xE921, 0};
        DrawTextW(dc, minGlyph, 1, &br, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    /* maximize/restore button */
    {
        RECT br = {W - 2 * btnW, 0, W - btnW, capH};
        if (ui.hover == 4 || ui.pressed == 4) {
            HBRUSH hb = CreateSolidBrush(ui.pressed == 4 ? cPressed : cHover);
            FillRect(dc, &br, hb);
            DeleteObject(hb);
        }
        SetTextColor(dc, cText);
        const wchar_t maxGlyph[2] = {(wchar_t)(IsZoomed(frame) ? 0xE923 : 0xE922), 0};
        DrawTextW(dc, maxGlyph, 1, &br, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    /* close button */
    {
        RECT br = {W - btnW, 0, W, capH};
        if (ui.hover == 3 || ui.pressed == 3) {
            HBRUSH hb = CreateSolidBrush(ui.pressed == 3 ? RGB(0xc5, 0x0f, 0x1f) : RGB(0xe8, 0x11, 0x23));
            FillRect(dc, &br, hb);
            DeleteObject(hb);
        }
        /* Normal state uses the text color (the old code always drew white,
         * invisible on the light caption); white only on the red hover fill. */
        const bool hot = (ui.hover == 3 || ui.pressed == 3);
        SetTextColor(dc, hot ? RGB(0xff, 0xff, 0xff) : cText);
        const wchar_t closeGlyph[2] = {0xE8BB, 0};
        DrawTextW(dc, closeGlyph, 1, &br, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    SelectObject(dc, ogf);
    DeleteObject(gf);
}

static void p0_paint_caption(HWND frame, int slot, HDC dc)
{
    if (!p0_slot_valid(slot)) return;
    p0_paint_caption_ex(frame, g_appState[slot].title, p0_default_title(slot),
                        g_appState[slot].icon, g_appState[slot].hasApp,
                        g_capH[slot], g_capBtnW[slot], g_capDpi[slot], g_capUi[slot], dc);
}

/* Reserved resize border band (future resize round): today it only
 * proves the hit zone exists (HTBORDER, inert because the style has no
 * THICKFRAME and WM_GETMINMAXINFO clamps to the creation size). Future
 * round: return HTLEFT/HTRIGHT/HTTOP/HTBOTTOM/HTTOPLEFT... here, drop
 * the min/max clamp, and make maximize (caption button 4) functional --
 * client size then tracks the content size by moving the GL child. */
static bool p0_resize_reserved(int slot, int x, int y, int clientW, int clientH)
{
    const int g = MulDiv(8, g_capDpi[slot], 96);
    const int band = g > 4 ? g : 4;
    return x < band || y < band || x >= clientW - band || y >= clientH - band;
}

/* Real hit-test for free-size P0AppFrame: edges/corners -> HT* resize codes. */
static LRESULT p0_resize_hittest(int slot, int x, int y, int clientW, int clientH)
{
    const int dpi = p0_slot_valid(slot) ? g_capDpi[slot] : 96;
    const int g = MulDiv(6, dpi, 96);
    const int b = g > 4 ? g : 4;
    const bool left = x < b;
    const bool right = x >= clientW - b;
    const bool top = y < b;
    const bool bottom = y >= clientH - b;
    if (left && top) return HTTOPLEFT;
    if (right && top) return HTTOPRIGHT;
    if (left && bottom) return HTBOTTOMLEFT;
    if (right && bottom) return HTBOTTOMRIGHT;
    if (left) return HTLEFT;
    if (right) return HTRIGHT;
    if (top) return HTTOP;
    if (bottom) return HTBOTTOM;
    return 0;
}

static void p0_caption_mouse_move_ex(HWND frame, int capH, int btnW, P0CaptionUi& ui, POINT pt)
{
    RECT cr = {};
    GetClientRect(frame, &cr);
    int btn = p0_caption_btn_at(capH, btnW, pt.x, pt.y, cr.right);
    if (btn != ui.hover) {
        int old = ui.hover;
        ui.hover = btn;
        p0_caption_invalidate_rect(frame, capH, btnW, old);
        p0_caption_invalidate_rect(frame, capH, btnW, btn);
    }
    TRACKMOUSEEVENT tme = {};
    tme.cbSize = sizeof(tme);
    tme.hwndTrack = frame;
    tme.dwFlags = TME_LEAVE;
    TrackMouseEvent(&tme);
}

static void p0_caption_mouse_move(int slot, HWND frame, POINT pt)
{
    p0_caption_mouse_move_ex(frame, g_capH[slot], g_capBtnW[slot], g_capUi[slot], pt);
}

static void p0_caption_mouse_leave_ex(HWND frame, int capH, int btnW, P0CaptionUi& ui)
{
    if (ui.hover) {
        int old = ui.hover;
        ui.hover = 0;
        p0_caption_invalidate_rect(frame, capH, btnW, old);
    }
}

static void p0_caption_mouse_leave(int slot, HWND frame)
{
    p0_caption_mouse_leave_ex(frame, g_capH[slot], g_capBtnW[slot], g_capUi[slot]);
}

static void p0_caption_button_down_ex(HWND frame, int capH, int btnW, P0CaptionUi& ui, bool hasApp, POINT pt)
{
    RECT cr = {};
    GetClientRect(frame, &cr);
    int btn = p0_caption_btn_at(capH, btnW, pt.x, pt.y, cr.right);
    ui.pressed = btn;
    if (btn) {
        SetCapture(frame);
        /* Back key (evdev KEY_BACK=158) goes down with the button and up
         * on release -- same guest key lane the keyboard uses; the guest
         * routes it to the focused display (ticket probe P-K1). */
        if (btn == 1 && hasApp) p0_input_key(158, 1);
        p0_caption_invalidate_rect(frame, capH, btnW, btn);
    }
}

static void p0_caption_button_down(int slot, HWND frame, POINT pt)
{
    p0_caption_button_down_ex(frame, g_capH[slot], g_capBtnW[slot], g_capUi[slot],
                              g_appState[slot].hasApp, pt);
}

static void p0_caption_button_up_ex(HWND frame, int capH, int btnW, P0CaptionUi& ui, bool hasApp, POINT pt)
{
    RECT cr = {};
    GetClientRect(frame, &cr);
    int btn = p0_caption_btn_at(capH, btnW, pt.x, pt.y, cr.right);
    int pressed = ui.pressed;
    ui.pressed = 0;
    if (pressed == 1 && hasApp) p0_input_key(158, 0);
    if (pressed && pressed == btn) {
        if (pressed == 2) {
            ShowWindow(frame, SW_MINIMIZE);
        } else if (pressed == 4) {
            PostMessageW(frame, WM_APP + 10, 0, 0); /* app frame: toggle maximize/restore */
        } else if (pressed == 3) {
            PostMessageW(frame, WM_CLOSE, 0, 0);
        }
    }
    if (pressed) p0_caption_invalidate_rect(frame, capH, btnW, pressed);
    if (btn && btn != pressed) p0_caption_invalidate_rect(frame, capH, btnW, btn);
    ReleaseCapture();
}

static void p0_caption_button_up(int slot, HWND frame, POINT pt)
{
    p0_caption_button_up_ex(frame, g_capH[slot], g_capBtnW[slot], g_capUi[slot],
                            g_appState[slot].hasApp, pt);
}

/* Secondary-display frame proc: caption strip on top, everything else
 * forwarded to the GL child so there is exactly one input handler. */
static LRESULT CALLBACK p0_frame_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    /* WM_NCCALCSIZE arrives during CreateWindowExW, before USERDATA (slot)
     * is set -- it must be handled ahead of the slot guard below. */
    if (msg == WM_NCCALCSIZE) {
        if (wp) {
            /* Client covers the whole window (zero non-client).  Leave
             * rgrc[0] (the proposed NEW window rect) untouched: copying
             * rgrc[1] (the OLD window rect) pins the client to the previous
             * size on every resize, which made a resized GL child report a
             * transposed stale client rect to EGL. */
            return 0;
        }
        return 0;
    }
    const int slot = (int)(LONG_PTR)GetWindowLongPtr(h, GWLP_USERDATA) - 1;
    if (!p0_slot_valid(slot)) return DefWindowProcW(h, msg, wp, lp);
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_SHOWWINDOW:
        if (!wp) p0_suspend_multi_surface(p0_pool_hwnd(slot), "pool-hide");
        else if (!IsIconic(h)) p0_schedule_repaint(h);
        break;
    case WM_SIZE:
        if (wp == SIZE_MINIMIZED) p0_suspend_multi_surface(p0_pool_hwnd(slot), "pool-min");
        else if (wp == SIZE_RESTORED && !IsIconic(h)) p0_schedule_repaint(h);
        break;
    case WM_TIMER:
        if (wp == 0xA007) {
            KillTimer(h, 0xA007);
            p0_repaint_multi_surface(p0_pool_hwnd(slot), "pool-show");
            return 0;
        }
        break;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        p0_paint_caption(h, slot, ps.hdc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_NCHITTEST: {
        POINT pt = {(int)(short)LOWORD((uintptr_t)lp), (int)(short)HIWORD((uintptr_t)lp)};
        ScreenToClient(h, &pt);
        RECT ccr = {};
        GetClientRect(h, &ccr);
        if (pt.y >= 0 && pt.y < g_capH[slot] && p0_caption_btn_at_pt(slot, pt.x, pt.y, ccr.right)) return HTCLIENT;
        if (p0_resize_reserved(slot, pt.x, pt.y, ccr.right, ccr.bottom)) return HTBORDER;
        if (pt.y >= 0 && pt.y < g_capH[slot]) return HTCAPTION;
        break;
    }
    case WM_LBUTTONDOWN: {
        POINT pt = {(int)(short)LOWORD((uintptr_t)lp), (int)(short)HIWORD((uintptr_t)lp)};
        if (pt.y >= 0 && pt.y < g_capH[slot]) p0_caption_button_down(slot, h, pt);
        return 0;
    }
    case WM_LBUTTONUP: {
        POINT pt = {(int)(short)LOWORD((uintptr_t)lp), (int)(short)HIWORD((uintptr_t)lp)};
        if (g_capUi[slot].pressed) p0_caption_button_up(slot, h, pt);
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT pt = {(int)(short)LOWORD((uintptr_t)lp), (int)(short)HIWORD((uintptr_t)lp)};
        if (pt.y >= 0 && pt.y < g_capH[slot]) p0_caption_mouse_move(slot, h, pt);
        return 0;
    }
    case WM_MOUSELEAVE:
        p0_caption_mouse_leave(slot, h);
        break;
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
    case WM_IME_ENDCOMPOSITION: {
        /* Pool frame is the focused HWND; handle HostIME with its HIMC
         * before forwarding to the GL child. */
        if (p0_hostime_on_ime(h, msg, wp, lp)) return 0;
        HWND child = p0_pool_hwnd(slot);
        if (child && child != h) PostMessageW(child, msg, wp, lp);
        return 0;
    }
    case WM_KEYDOWN:
    case WM_KEYUP: {
        if (p0_hostime_is_composing(h)) return 0;
        HWND child = p0_pool_hwnd(slot);
        if (child && child != h) PostMessageW(child, msg, wp, lp);
        return 0;
    }
    case WM_MOUSEWHEEL: {
        HWND child = p0_pool_hwnd(slot);
        if (child && child != h) PostMessageW(child, msg, wp, lp);
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (lp && _wcsicmp((const wchar_t*)lp, L"ImmersiveColorSet") == 0) {
            p0_caption_invalidate_all(slot, h);
        }
        break;
    case WM_CLOSE:
        p0_pool_close(h, kP0SlotGfx[slot]);
        return 0;
    case WM_DESTROY:
        LOGF("[p0ctl] WARNING pool frame WM_DESTROY slot=%d hwnd=%p\n", slot, (void*)h);
        break;
    case WM_SYSCOMMAND:
        if ((wp & 0xFFF0) == SC_MAXIMIZE || (wp & 0xFFF0) == SC_SIZE) return 0;
        break;
    case WM_GETMINMAXINFO: {
        RECT wr = {};
        if (GetWindowRect(h, &wr) && wr.right > wr.left) {
            auto* mmi = (MINMAXINFO*)lp;
            /* TODO(resize round): drop this clamp when maximize/resize land. */
            mmi->ptMaxSize.x = mmi->ptMaxTrackSize.x = wr.right - wr.left;
            mmi->ptMaxSize.y = mmi->ptMaxTrackSize.y = wr.bottom - wr.top;
            mmi->ptMinTrackSize.x = wr.right - wr.left;
            mmi->ptMinTrackSize.y = wr.bottom - wr.top;
        }
        break;
    }
    default:
        break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ---- Direct touch input (WM_TOUCH) -------------------------------------
 * p0_wndproc previously only handled WM_LBUTTONxxx / WM_MOUSEMOVE.  Windows
 * promotes unregistered touch contacts to mouse messages via DefWindowProc;
 * on this ARM device that path is delayed/coalesced and intermittently drops
 * or swallows contacts (finger scrolling appeared far slower/laggy than
 * scripted mouse drags, which reached 120fps through the same bridge).
 * Every P0GfxWindow is now registered with RegisterTouchWindow(TWF_FINETOUCH)
 * and WM_TOUCH feeds the same p0_window_touch / p0_m1_window_touch /
 * p0_multi_window_touch routing as mouse input.  Mouse messages stay intact.
 * Caption strip touches on the main window are routed to the caption buttons
 * instead of the guest.  The state map is UI-thread only (all WM_TOUCH
 * delivery and window creation run on the owning UI thread). */
struct P0TouchState {
    bool active = false;
    bool caption = false;
    DWORD id = 0;
    int lastX = 0;
    int lastY = 0;
    int downX = 0;
    int downY = 0;
    ULONGLONG downTick = 0;
    ULONGLONG lastTick = 0;
    unsigned moves = 0;
    unsigned msgs = 0;
};
static std::map<HWND, P0TouchState> g_wmTouch;

static void p0_wm_touch_route(HWND h, int x, int y, int down, bool isMove)
{
    const LPARAM lp = MAKELPARAM((short)x, (short)y);
    /* Mirror WM_LBUTTONDOWN/WM_MOUSEMOVE switch gate: swallow stroke starts
     * and moves during a switch, but always deliver UP so the guest never
     * stays stuck down. */
    if (down || isMove) {
        if (p0_slot_input_gated(p0_slot_of_gfx_window(h))) return;
    }
    const DWORD tag = (DWORD)(ULONG_PTR)GetWindowLongPtr(h, GWLP_USERDATA);
    if (tag & 0x80000000u) {
        p0_multi_window_touch(h, lp, down);
        return;
    }
    if (g_m1Enabled && GetWindowLongPtr(h, GWLP_USERDATA))
        p0_m1_window_touch(h, lp, down);
    else
        p0_window_touch(p0_main_content_lp(h, lp), down);
}

static void p0_wm_touch_release(HWND h, P0TouchState& st, const char* why)
{
    if (!st.active) return;
    /* Snapshot + clear before callbacks: caption up can synchronously hide or
     * minimize the window, which re-enters p0_wm_touch_reset and erases the
     * map entry this state may have come from.  Do not touch st after here. */
    const bool caption = st.caption;
    const int lx = st.lastX, ly = st.lastY;
    const int downX = st.downX, downY = st.downY;
    const DWORD id = st.id;
    const unsigned moves = st.moves, msgs = st.msgs;
    const ULONGLONG downTick = st.downTick;
    st.active = false;
    if (caption) {
        POINT pt = {lx, ly};
        p0_caption_button_up(0, h, pt);
    } else {
        p0_wm_touch_route(h, lx, ly, 0, false);
        const ULONGLONG dur = GetTickCount64() - downTick;
        const bool smallMove = abs(lx - downX) <= 32 && abs(ly - downY) <= 32;
        const bool normalUp = why && (strcmp(why, "up") == 0 || strcmp(why, "tap") == 0);
        if (normalUp && dur <= 350 && smallMove) p0_hostime_note_tap(h);
    }
    LOGF_ALWAYS("[p0-touch] wm_touch up hwnd=%p id=%u moves=%u msgs=%u dur_ms=%llu caption=%d why=%s\n",
                (void*)h, (unsigned)id, moves, msgs,
                (unsigned long long)(GetTickCount64() - downTick),
                (int)caption, why ? why : "?");
}

static void p0_wm_touch_reset(HWND h, const char* why)
{
    if (!h) return;
    auto it = g_wmTouch.find(h);
    if (it == g_wmTouch.end()) return;
    P0TouchState st = it->second;      /* erase first: release can re-enter */
    g_wmTouch.erase(it);
    p0_wm_touch_release(h, st, why);
}

static LRESULT p0_wm_touch(HWND h, WPARAM wp, LPARAM lp)
{
    const UINT n = LOWORD(wp);
    if (n == 0) {
        CloseTouchInputHandle((HTOUCHINPUT)lp);
        return 0;
    }
    std::vector<TOUCHINPUT> inputs(n);
    if (!GetTouchInputInfo((HTOUCHINPUT)lp, n, inputs.data(), sizeof(TOUCHINPUT))) {
        /* Let DefWindowProc close/invalidate the touch handle on failure. */
        return DefWindowProcW(h, WM_TOUCH, wp, lp);
    }

    P0TouchState st;
    {
        auto it = g_wmTouch.find(h);
        if (it != g_wmTouch.end()) st = it->second;
    }
    const TOUCHINPUT* pick = nullptr;
    if (st.active) {
        for (const TOUCHINPUT& ti : inputs) {
            if (ti.dwID == st.id) { pick = &ti; break; }
        }
        if (!pick) {
            /* Tracked contact absent.  A primary DOWN means a fresh sequence
             * started (recover if the previous UP was lost); otherwise this
             * is a second finger / stray contact -- ignore it. */
            for (const TOUCHINPUT& ti : inputs) {
                if ((ti.dwFlags & (TOUCHEVENTF_DOWN | TOUCHEVENTF_PRIMARY)) ==
                    (TOUCHEVENTF_DOWN | TOUCHEVENTF_PRIMARY)) {
                    pick = &ti;
                    break;
                }
            }
        }
    } else {
        /* Prefer a primary DOWN; otherwise any DOWN.  Ignore MOVE/UP with no
         * active sequence (e.g. a touch that began before window activation). */
        for (const TOUCHINPUT& ti : inputs) {
            if (ti.dwFlags & TOUCHEVENTF_DOWN) {
                if (!pick || (ti.dwFlags & TOUCHEVENTF_PRIMARY)) pick = &ti;
                if (ti.dwFlags & TOUCHEVENTF_PRIMARY) break;
            }
        }
    }
    if (!pick) {
        CloseTouchInputHandle((HTOUCHINPUT)lp);
        return 0;
    }

    const DWORD f = pick->dwFlags;
    const bool isDown = (f & TOUCHEVENTF_DOWN) != 0;
    const bool isUp = (f & TOUCHEVENTF_UP) != 0;
    const bool isMove = (f & TOUCHEVENTF_MOVE) != 0;
    POINT pt = {(int)TOUCH_COORD_TO_PIXEL(pick->x), (int)TOUCH_COORD_TO_PIXEL(pick->y)};
    ScreenToClient(h, &pt);
    const ULONGLONG now = GetTickCount64();
    /* Detach state for the duration of callbacks (window hide/minimize during
     * caption-button up re-enters p0_wm_touch_reset); commit at the end. */
    g_wmTouch.erase(h);

    if (isDown && (!st.active || pick->dwID != st.id)) {
        /* Never leave a stale guest stroke if a new contact starts before the
         * previous UP arrived (lost/coalesced event, hidden window, etc.). */
        p0_wm_touch_release(h, st, "replaced");
        /* If releasing a stale caption touch minimized the main window, do
         * not arm a new stroke on a hidden/iconic window. */
        if (!IsWindow(h) || (h == g_hwnd && IsIconic(h))) {
            g_wmTouch.erase(h);
            CloseTouchInputHandle((HTOUCHINPUT)lp);
            return 0;
        }
        st = P0TouchState{};
        st.active = true;
        st.id = pick->dwID;
        st.lastX = pt.x;
        st.lastY = pt.y;
        st.downX = pt.x;
        st.downY = pt.y;
        st.downTick = now;
        st.lastTick = now;
        st.msgs = 1;
        st.caption = (h == g_hwnd && pt.y >= 0 && pt.y < g_capH[0]);
        if (st.caption) {
            POINT cp = {pt.x, pt.y};
            p0_caption_button_down(0, h, cp);
        } else {
            POINT spt = pt;
            ClientToScreen(h, &spt);
            p0_hostime_note_touch(h, spt, false);
            p0_wm_touch_route(h, pt.x, pt.y, 1, false);
        }
        LOGF_ALWAYS("[p0-touch] wm_touch down hwnd=%p id=%u x=%d y=%d caption=%d\n",
                    (void*)h, (unsigned)st.id, pt.x, pt.y, (int)st.caption);
        if (isUp) p0_wm_touch_release(h, st, "tap");
    } else if (st.active && pick->dwID == st.id) {
        st.lastTick = now;
        st.lastX = pt.x;
        st.lastY = pt.y;
        st.msgs++;
        if (isMove && !isUp) {
            st.moves++;
            if (st.caption) {
                POINT cp = {pt.x, pt.y};
                p0_caption_mouse_move(0, h, cp);
            } else {
                POINT spt = pt;
                ClientToScreen(h, &spt);
                p0_hostime_note_touch(h, spt, false);
                p0_wm_touch_route(h, pt.x, pt.y, 1, true);
            }
        }
        if (isUp) p0_wm_touch_release(h, st, "up");
    }
    if (st.active) g_wmTouch[h] = st;
    else g_wmTouch.erase(h);
    CloseTouchInputHandle((HTOUCHINPUT)lp);
    return 0;
}

static LRESULT CALLBACK p0_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    static const bool touchLog = p0EnvFlag("P0_TOUCH_LOG");
    if (touchLog && msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) {
        LOGF("[p0-touch] parent msg=0x%x wp=0x%llx lp=0x%llx\n", msg,
             (unsigned long long)wp, (unsigned long long)lp);
    }
    switch (msg) {
    /* 这个窗口的像素完全由 gfxstream 的 PostWorker 用 GL 直接 blit 上来，
     * 绝不能让 DefWindowProc 用 GDI 再刷一遍：GDI 画笔与 GL swap 在同一 HWND 上
     * 抢绘制会让 NVIDIA 驱动在 nvoglv64.dll+0xb97523 处 AV（表现为窗口留黑壳）。 */
    case WM_ERASEBKGND:
        return 1;
    case WM_NCCALCSIZE:
        /* Framed style (WS_CAPTION|WS_THICKFRAME) with zero non-client
         * area: DWM still draws the native border/shadow/rounded corners
         * for such windows once the frame is extended into the client.
         * Keep rgrc[0] as proposed (new window rect) -- copying rgrc[1]
         * would leave the client at the old size after any resize. */
        if (wp) {
            return 0;
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        /* M1.2: app windows are GL surfaces now.  The renderer already drew the
         * cropped frame into them; painting here would fight the GL swap -- the
         * exact combination that triggered nvoglv64+0xb97523 before.  Desktop
         * (tag==0) keeps the original onPost+GDI path untouched. */
        /* Any tagged window (M1 app, M4 multi-display) is GL-drawn; only the
         * untagged desktop window takes the GDI path below. */
        const DWORD tag = (DWORD)(ULONG_PTR)GetWindowLongPtr(h, GWLP_USERDATA);
        if (tag) {
            EndPaint(h, &ps);
            return 0;
        }
        if (h == g_hwnd) {
            /* S4 C2: main strip is our caption (the GL subwindow covers
             * the rest); clip the GDI fallback blit out of the strip. */
            p0_paint_caption(h, 0, ps.hdc);
            RECT ccr = {};
            GetClientRect(h, &ccr);
            ExcludeClipRect(ps.hdc, 0, 0, ccr.right, g_capH[0]);
        }
        RECT src = {0, 0, g_postW, g_postH};
        {
            std::lock_guard<std::mutex> lk(g_postMx);
            if (g_postBuf && g_postW > 0 && g_postH > 0) {
                BITMAPINFO bi = {};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = g_postW;
                bi.bmiHeader.biHeight = -g_postH;   /* top-down */
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;
                RECT cr = {};
                GetClientRect(h, &cr);
                const int sw = src.right - src.left, sh = src.bottom - src.top;
                /* Main frame: blit only into the content rect (below the
                 * caption strip, inside the border ring). */
                const int dx = 0;
                const int dy = (h == g_hwnd) ? g_capH[0] : 0;
                const int dw = (h == g_hwnd) ? g_clientW : cr.right;
                const int dh = (h == g_hwnd) ? g_clientH : cr.bottom;
                StretchDIBits(ps.hdc, dx, dy, dw, dh,
                              src.left, src.top, sw > 0 ? sw : g_postW,
                              sh > 0 ? sh : g_postH, g_postBuf, &bi, DIB_RGB_COLORS, SRCCOPY);
                InterlockedExchange(&g_postShown, g_postSeq);
            }
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_APP + 2:
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_APP + 3:
        p0_m1_sync_windows();
        if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
        return 0;
    case WM_P0CTL_EXEC:
        /* p0ctl pipe commands land here on the UI thread (TK-S4-C C1). */
        p0ctl_exec_on_ui((P0CtlReq*)(uintptr_t)lp);
        return 0;
    case WM_TOUCH:
        return p0_wm_touch(h, wp, lp);
    case WM_CANCELMODE:
        p0_wm_touch_reset(h, "cancelmode");
        break;
    case WM_SHOWWINDOW:
        if (!wp) p0_wm_touch_reset(h, "hide");
        break;
    case WM_DESTROY: {
        p0_wm_touch_reset(h, "destroy");
        /* Pool windows must never reach destroy via WM_CLOSE (intercepted
         * above). A destroy here means an explicit DestroyWindow raced us;
         * log loudly -- the paint path may recreate, state may drift. */
        const DWORD t = (DWORD)(ULONG_PTR)GetWindowLongPtr(h, GWLP_USERDATA);
        if ((t & 0x80000000u) || h == g_hwnd) {
            LOGF("[p0ctl] WARNING pool window WM_DESTROY hwnd=%p tag=0x%x\n", (void*)h, t);
        }
        break;
    }
    case WM_CLOSE: {
        /* S4 pool windows (main + multi externals): close means HIDE +
         * notify the manager (p0ctl CLOSE_REQ); the window object lives on
         * (pool persistence, TK-S4-C C1). Never DestroyWindow a pool window
         * here: recreation churn on the GL path is the historical
         * flicker/AV source. M1 app windows keep the ignore behavior below. */
        const DWORD mtag = (DWORD)(ULONG_PTR)GetWindowLongPtr(h, GWLP_USERDATA);
        if (mtag & 0x80000000u) {
            const int did = (int)(mtag & 0x7fffffffu);
            const int slot = p0_slot_of_gfx(did);
            HWND frame = slot >= 0 ? p0_frame_hwnd(slot) : nullptr;
            p0_pool_close(frame ? frame : h, did);
            return 0;
        }
        if (h == g_hwnd && !g_m1Enabled) {
            p0_pool_close(h, 0);
            return 0;
        }
        /* M1 app windows: WM_CLOSE is handled in a later sub-step once the
         * ser0 control channel can issue `am force-stop`.  Ignore for now so
         * an accidental click cannot orphan the guest task. */
        if (g_m1Enabled) {
            const DWORD t = (DWORD)(ULONG_PTR)GetWindowLongPtr(h, GWLP_USERDATA);
            if (t) return 0;
        }
        break;
    }
    case WM_NCHITTEST: {
        /* S4 C2: main window caption strip (the GL subwindow owns the
         * rest; parent only ever gets NCHITTEST over strip/borders). */
        POINT pt = {(int)(short)LOWORD((uintptr_t)lp), (int)(short)HIWORD((uintptr_t)lp)};
        if (h == g_hwnd) {
            ScreenToClient(h, &pt);
            RECT ccr = {};
            GetClientRect(h, &ccr);
            if (pt.y >= 0 && pt.y < g_capH[0] && p0_caption_btn_at_pt(0, pt.x, pt.y, ccr.right)) return HTCLIENT;
            if (p0_resize_reserved(0, pt.x, pt.y, ccr.right, ccr.bottom)) return HTBORDER;
            if (pt.y >= 0 && pt.y < g_capH[0]) return HTCAPTION;
        } else {
            /* H3 free-size app frame: the GL child covers the whole body
             * (including the reserved resize band), so it must forward the
             * edge/corner hit test to the P0AppFrame's frame-relative rect;
             * otherwise real mouse drags never reach the parent's HT* codes. */
            const DWORD tag = (DWORD)(ULONG_PTR)GetWindowLongPtr(h, GWLP_USERDATA);
            if (tag & 0x80000000u) {
                const int slot = p0_slot_of_gfx((int)(tag & 0x7fffffffu));
                HWND parent = GetParent(h);
                if (p0_slot_valid(slot) && slot > 0 && parent) {
                    wchar_t cn[32] = {};
                    GetClassNameW(parent, cn, 32);
                    if (wcscmp(cn, L"P0AppFrame") == 0) {
                        POINT fp = pt;
                        ScreenToClient(parent, &fp);
                        RECT ccr = {};
                        GetClientRect(parent, &ccr);
                        /* Return HTTRANSPARENT (not HTBOTTOMRIGHT) so the
                         * hit test falls through to the parent P0AppFrame:
                         * DefWindowProc then starts sizing the top-level
                         * frame, not the child GL window. */
                        if (p0_resize_hittest(slot, fp.x, fp.y, ccr.right, ccr.bottom)) return HTTRANSPARENT;
                    }
                }
            }
        }
        break;
    }
    case WM_SETTINGCHANGE:
        if (h == g_hwnd && lp && _wcsicmp((const wchar_t*)lp, L"ImmersiveColorSet") == 0) {
            p0_caption_invalidate_all(0, h);
        }
        break;
    case WM_MOUSELEAVE:
        if (h == g_hwnd) p0_caption_mouse_leave(0, h);
        break;
    case WM_GETMINMAXINFO: {
        if (h == g_hwnd) {
            auto* mmi = (MINMAXINFO*)lp;
            /* 固定窗口尺寸必须来自建窗时的内容尺寸，不能读当前 GetWindowRect：
             * 最小化时当前 rect 是 iconic 小矩形（约 158x26），若据此夹 min/max，
             * 从任务栏恢复后整个主窗口会被缩成 caption 细条（单屏测试没有副屏
             * 窗可看，表现就是“最小化把屏幕弄没了”）。app frame 已按此修复，
             * 主窗此前漏掉同一处。 */
            int ww = g_mainWinW > 0 ? g_mainWinW : (g_clientW > 0 ? g_clientW : (g_dispW > 0 ? g_dispW : 1280));
            int wh = (g_mainWinH > 0 ? g_mainWinH : (g_clientH > 0 ? g_clientH : (g_dispH > 0 ? g_dispH : 720))) + g_capH[0];
            mmi->ptMaxSize.x = mmi->ptMaxTrackSize.x = ww;
            mmi->ptMaxSize.y = mmi->ptMaxTrackSize.y = wh;
            mmi->ptMinTrackSize.x = ww;
            mmi->ptMinTrackSize.y = wh;
        }
        break;
    }
    case WM_SIZE: {
        /* 从最小化恢复时 Windows 可能拿 iconic rect 走 WM_NCCALCSIZE，把 client
         * 压成 caption 细条；与 app frame 同样按存档内容尺寸修复一次。 */
        if (h == g_hwnd && !IsIconic(h) && g_clientW > 0 && g_clientH > 0) {
            RECT cr{};
            GetClientRect(h, &cr);
            const int cw = cr.right - cr.left;
            const int chh = cr.bottom - cr.top;
            const int ww = g_clientW;
            const int wh = g_clientH + g_capH[0];
            if (cw != ww || chh != wh) {
                LOGF("[p0-gfx] main WM_SIZE repair %dx%d -> %dx%d\n", cw, chh, ww, wh);
                SetWindowPos(h, nullptr, 0, 0, ww, wh,
                             SWP_NOMOVE | SWP_NOZORDER | SWP_FRAMECHANGED);
            }
        }
        break;
    }
    case WM_MOUSEWHEEL: {
        if (p0_slot_input_gated(p0_slot_of_gfx_window(h))) return 0; /* §36 switch gate */
        POINT pt = {(int)(short)LOWORD((uintptr_t)lp), (int)(short)HIWORD((uintptr_t)lp)};
        ScreenToClient(h, &pt);
        const int delta = (int)(short)HIWORD((uintptr_t)wp);
        const int dev = p0_multi_dev_index(h);
        if (dev >= 0) {
            RECT cr = {0, 0, 0, 0};
            GetClientRect(h, &cr);
            p0_window_wheel_touch(h, dev, cr.right - cr.left, cr.bottom - cr.top, pt.x, pt.y, delta);
            return 0;
        }
        if (!(g_m1Enabled && GetWindowLongPtr(h, GWLP_USERDATA))) {
            /* Main window: route to dev0 like manual touch does.  Wheel
             * messages arrive at this parent proc (the subwindow subclass
             * on the old child surface never sees them in the current
             * window setup), so without this the main display wheel was
             * silently dropped to DefWindowProc. */
            RECT cr = {0, 0, 0, 0};
            GetClientRect(h, &cr);
            int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
            if (h == g_hwnd) {
                /* frame-client -> content coords (see p0_main_content_lp) */
                pt.y -= g_capH[0];
                if (g_clientW > 0) cw = g_clientW;
                if (g_clientH > 0) ch = g_clientH;
            }
            p0_window_wheel_touch(h, 0, cw, ch, pt.x, pt.y, delta);
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
    case WM_IME_ENDCOMPOSITION:
        if (p0_hostime_on_ime(h, msg, wp, lp)) return 0;
        break;
    case WM_KEYDOWN:
    case WM_KEYUP: {
        if (p0_hostime_is_composing(h)) return 0;
        if (p0_slot_input_gated(p0_slot_of_gfx_window(h))) return 0; /* §36 switch gate */
        {
            static int s_kt = -1;
            if (s_kt < 0) {
                const char* e = getenv("P0_KEY_TIMING");
                s_kt = (e && atoi(e)) ? 1 : 0;
            }
            if (s_kt) {
                LONG64 now = (LONG64)GetTickCount64();
                LOGF("[p0-keymsg] t=%lld msg=%x vk=%x queue_ms=%lld\n",
                     now, msg, (unsigned)wp,
                     (long long)(now - (LONG64)GetMessageTime()));
            }
        }
        const int lc = p0_vk_to_linux(wp);
        if (lc >= 0) {
            p0_input_key(lc, msg == WM_KEYDOWN);
        }
        return 0;
    }
    case WM_LBUTTONDOWN:
        if (h == g_hwnd) {
            /* S4 C2: caption strip clicks never reach guest touch. */
            POINT cpt = {(int)(short)LOWORD((uintptr_t)lp), (int)(short)HIWORD((uintptr_t)lp)};
            if (cpt.y >= 0 && cpt.y < g_capH[0]) {
                p0_caption_button_down(0, h, cpt);
                return 0;
            }
        }
        if (p0_slot_input_gated(p0_slot_of_gfx_window(h))) return 0; /* §36: swallow stroke start */
        if ((DWORD)(ULONG_PTR)GetWindowLongPtr(h, GWLP_USERDATA) & 0x80000000u) {
            SetCapture(h);
            p0_multi_window_touch(h, lp, 1);
            return 0;  /* S3: routed to this display's multitouch device */
        }
        SetCapture(h);
        if (g_m1Enabled && GetWindowLongPtr(h, GWLP_USERDATA))
            p0_m1_window_touch(h, lp, 1);
        else
            p0_window_touch(p0_main_content_lp(h, lp), 1);
        return 0;
    case WM_MOUSEMOVE:
        if (p0_slot_input_gated(p0_slot_of_gfx_window(h))) return 0; /* §36 switch gate */
        if (h == g_hwnd) {
            POINT cpt = {(int)(short)LOWORD((uintptr_t)lp), (int)(short)HIWORD((uintptr_t)lp)};
            if (cpt.y >= 0 && cpt.y < g_capH[0]) {
                p0_caption_mouse_move(0, h, cpt);
                return 0;
            }
        }
        if ((DWORD)(ULONG_PTR)GetWindowLongPtr(h, GWLP_USERDATA) & 0x80000000u) {
            if (wp & MK_LBUTTON) {
                p0_multi_window_touch(h, lp, 1);
            }
            return 0;  /* S3: routed to this display's multitouch device */
        }
        if (wp & MK_LBUTTON) {
            if (g_m1Enabled && GetWindowLongPtr(h, GWLP_USERDATA))
                p0_m1_window_touch(h, lp, 1);
            else
                p0_window_touch(p0_main_content_lp(h, lp), 1);
        }
        return 0;
    case WM_LBUTTONUP:
        if (h == g_hwnd && g_capUi[0].pressed) {
            POINT cpt = {(int)(short)LOWORD((uintptr_t)lp), (int)(short)HIWORD((uintptr_t)lp)};
            p0_caption_button_up(0, h, cpt);
            return 0;
        }
        if ((DWORD)(ULONG_PTR)GetWindowLongPtr(h, GWLP_USERDATA) & 0x80000000u) {
            p0_multi_window_touch(h, lp, 0);
            ReleaseCapture();
            return 0;  /* S3: routed to this display's multitouch device */
        }
        if (g_m1Enabled && GetWindowLongPtr(h, GWLP_USERDATA))
            p0_m1_window_touch(h, lp, 0);
        else
            p0_window_touch(p0_main_content_lp(h, lp), 0);
        ReleaseCapture();
        return 0;
    default:
        break;
    }
    if (msg == WM_APP + 1) {
        std::vector<P0UiTask> tasks;
        {
            std::lock_guard<std::mutex> lk(g_uiMx);
            tasks.swap(g_uiTasks);
        }
        for (auto& t : tasks) {
            if (!t.fn) continue;
            t.fn(t.arg);
            if (auto* s = (P0SyncTask*)t.arg) {
                /* 同步任务：t.fn 是壳，真正的 arg 在里面 */
                (void)s;
            }
        }
        return 0;
    }
    if (msg == WM_ERASEBKGND) return 1;
    return DefWindowProcW(h, msg, wp, lp);
}

/* P0_FPS_TITLE=1：把宿主观测到的 fence 速率写进窗口标题，肉眼可读（滑动时对照手感）。
 * 调用方是 sync glue 的 1s 统计线程，跟 UI 不同线程，SetWindowTextA 是跨线程安全的。 */
extern "C" void p0_update_title_fps(double fps)
{
    if (!getenv("P0_FPS_TITLE")) return;
    if (!g_hwnd) return;
    char buf[160];
    snprintf(buf, sizeof(buf), "P0 Android (gfxstream)  %.0f fence/s", fps);
    SetWindowTextA(g_hwnd, buf);
}

static void p0_post_ui(void (*fn)(void*), void* arg)
{
    if (!g_hwnd) { if (fn) fn(arg); return; }
    if (GetCurrentThreadId() == g_uiTid) { if (fn) fn(arg); return; }
    {
        std::lock_guard<std::mutex> lk(g_uiMx);
        g_uiTasks.push_back({fn, arg});
    }
    PostMessageW(g_hwnd, WM_APP + 1, 0, 0);
}

/* 同步版：在 UI 线程执行并等它完成（对应官方 run_on_ui_thread 的 wait 语义） */
static void p0_run_ui_sync(void (*fn)(void*), void* arg)
{
    if (!g_hwnd || GetCurrentThreadId() == g_uiTid) { if (fn) fn(arg); return; }
    P0SyncTask st;
    st.fn = fn;
    st.arg = arg;
    {
        std::lock_guard<std::mutex> lk(g_uiMx);
        g_uiTasks.push_back({[](void* p) {
            auto* s = (P0SyncTask*)p;
            if (s->fn) s->fn(s->arg);
            {
                std::lock_guard<std::mutex> lk2(s->m);
                s->done = true;
            }
            s->cv.notify_all();
        }, &st});
    }
    PostMessageW(g_hwnd, WM_APP + 1, 0, 0);
    std::unique_lock<std::mutex> lk(st.m);
    st.cv.wait_for(lk, std::chrono::seconds(10), [&] { return st.done; });
}

/* ---- M4 route B: second physical display window --------------------------
 * paint_multi_display_window runs on the gfxstream post thread, so HWND
 * creation is queued to the UI thread (async, pending flag in the registry);
 * all actual pixels are drawn by the renderer into the HWND's GL surface. */
/* Heap task for p0_post_ui: ownership passes to the UI thread, which deletes
 * it.  The post thread never touches it after queueing (the synchronous
 * p0_run_ui_sync it replaces could abandon a stack task on timeout and leave
 * the UI thread dereferencing dead stack -- wedged/crashed at first paint). */
struct P0MultiCreateTask {
    uint32_t displayId = 0;
    uint32_t w = 800, h = 600;
    HWND oldHwnd = nullptr;  /* stale window (resize/recreate) to destroy first */
};

static void p0_multi_create_win(void* arg)  /* UI thread only */
{
    P0MultiCreateTask* t = (P0MultiCreateTask*)arg;
    LOGF("[p0-multi] ui create begin display=%u %ux%u old=%p\n",
         t->displayId, t->w, t->h, (void*)t->oldHwnd);
    if (t->oldHwnd) {
        if (g_p0MultiRemove) g_p0MultiRemove((void*)t->oldHwnd);
        /* S4 C2: destroying the GL child alone would orphan its frame;
         * destroy the frame instead (child goes with it). */
        HWND destroyMe = t->oldHwnd;
        {
            std::lock_guard<std::mutex> lk(g_multiMx);
            for (const P0MultiWin& e : g_multiWins) {
                if (e.hwnd == t->oldHwnd && e.frameHwnd && IsWindow(e.frameHwnd)) destroyMe = e.frameHwnd;
            }
        }
        if (IsWindow(destroyMe)) DestroyWindow(destroyMe);
    }
    /* S2: fixed-size window. The guest display mode is boot-fixed (a
     * `wm size` override does not change the framebuffer) and the renderer
     * surface stays at pose size, so a user-resizable frame would stretch
     * the cb and break 1:1. Movable only: resize is neutralized by the
     * fixed-size WM_GETMINMAXINFO clamp (THICKFRAME only exists so DWM
     * draws the native border/shadow/rounded corners; see NCCALCSIZE).
     * No MAXIMIZEBOX. */
    const DWORD kStyle = WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_CLIPSIBLINGS;
    const int capSlot = p0_slot_of_gfx((int)t->displayId);
    if (capSlot >= 0) p0_caption_compute(capSlot, {80, 80});
    const int capH0 = capSlot >= 0 ? g_capH[capSlot] : 36;
    /* Zero NC area => window rect == client rect; size it directly. */
    const int ow = (int)t->w, oh = (int)t->h + capH0;
    RECT adj = {0, 0, ow, oh};
    int cx = 80, cy = 80;
    RECT mw = {0, 0, 0, 0};
    const bool haveMain = g_hwnd && GetWindowRect(g_hwnd, &mw);
    if (haveMain) { cx = mw.right + 12; cy = mw.top; }
    const int scrW = GetSystemMetrics(SM_CXSCREEN);
    const int scrH = GetSystemMetrics(SM_CYSCREEN);
    /* Tile extra display windows: each subsequent one steps right of the
     * previous, wrapping to a new row under the first slot when off-screen.
     * Kept fully on screen by the clamp below. */
    int idx = 0;
    {
        std::lock_guard<std::mutex> lk(g_multiMx);
        for (const P0MultiWin& e : g_multiWins) {
            if (e.hwnd && IsWindow(e.hwnd)) ++idx;
        }
    }
    if (idx > 0) {
        const int baseX = cx, baseY = cy;
        cx = baseX + idx * (ow + 12);
        cy = baseY;
        if (cx + ow > scrW) { cx = baseX; cy = baseY + idx * (oh + 12); }
    }
    if (haveMain && cx + ow > scrW && idx == 0) cx = mw.left - ow - 12;
    if (haveMain && cy + oh > scrH && idx == 0) cy = mw.top - oh - 12;
    /* Clamp the *actual* placement: CreateWindowEx receives cx/cy offset
     * by adj (negative frame/caption), so clamping cx/cy alone leaves the
     * caption off-screen (observed window top=-22 at cy=30). */
    int px = cx + adj.left, py = cy + adj.top;
    if (px < 0) px = 0;
    if (py < 0) py = 0;
    if (px + ow > scrW) px = scrW > ow ? scrW - ow : 0;
    if (py + oh > scrH) py = scrH > oh ? scrH - oh : 0;
    wchar_t title[64] = {};
    if (t->displayId == 90) {
        /* Mirror pseudo-display (P0_MIRROR_MAIN diagnostic): output-only
         * window showing the main display's frames via the same path. */
        _snwprintf_s(title, 64, _TRUNCATE, L"P0 Mirror(main)");
    } else {
        _snwprintf_s(title, 64, _TRUNCATE, L"P0 Display %u", t->displayId);
    }
    /* S4 C2: register frame class once (UI thread), create popup parent,
     * then the GL child (existing class/proc/tag) below the strip. */
    {
        static bool s_frameClassReg = false;
        if (!s_frameClassReg) {
            s_frameClassReg = true;
            WNDCLASSEXW fwc = {};
            fwc.cbSize = sizeof(fwc);
            fwc.lpfnWndProc = p0_frame_wndproc;
            fwc.hInstance = GetModuleHandleW(nullptr);
            fwc.lpszClassName = L"P0GfxFrame";
            fwc.hbrBackground = nullptr;
            RegisterClassExW(&fwc);
        }
    }
    HWND frame = CreateWindowExW(WS_EX_APPWINDOW, L"P0GfxFrame", title, kStyle,
                                 px, py, ow, oh,
                                 nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!frame) {
        LOGF("[p0-multi] frame CreateWindowEx failed display=%u err=%lu\n",
             t->displayId, GetLastError());
        {
            std::lock_guard<std::mutex> lk(g_multiMx);
            for (P0MultiWin& e : g_multiWins) {
                if (e.displayId == t->displayId) e.pending = false;
            }
        }
        delete t;
        return;
    }
    {
        const int fslot = p0_slot_of_gfx((int)t->displayId);
        SetWindowLongPtr(frame, GWLP_USERDATA, (LONG_PTR)(fslot + 1));
    }
    p0_dwm_extend_frame(frame);
    {
        wchar_t aid[64] = {};
        const int fslot2 = capSlot >= 0 ? capSlot : 0;
        _snwprintf_s(aid, 64, _TRUNCATE, L"P0.%ld", (long)kP0SlotGuest[fslot2]);
        p0_set_app_user_model_id(frame, aid);
    }
    HWND h = CreateWindowExW(0, L"P0GfxWindow", title,
                             WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                             0, capH0, (int)t->w, (int)t->h,
                             frame, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!h) {
        LOGF("[p0-multi] CreateWindowEx failed display=%u err=%lu\n",
             t->displayId, GetLastError());
        DestroyWindow(frame);
        {
            std::lock_guard<std::mutex> lk(g_multiMx);
            for (P0MultiWin& e : g_multiWins) {
                if (e.displayId == t->displayId) e.pending = false;
            }
        }
        delete t;
        return;
    }
    SetWindowLongPtr(h, GWLP_USERDATA,
                     (LONG_PTR)(ULONG_PTR)(0x80000000u | t->displayId));
    p0_touch_register_window(h, "pool");
    p0_hostime_start(); p0ctl_start_once();
    /* GL child client area must be exactly the display size. */
    RECT cr = {0, 0, 0, 0};
    GetClientRect(h, &cr);
    const int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
    if (cw != (int)t->w || ch != (int)t->h) {
        SetWindowPos(h, nullptr, 0, capH0, (int)t->w, (int)t->h,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (!getenv("P0_POOL_HIDE_AT_BOOT")) {
        ShowWindow(frame, SW_SHOWNOACTIVATE);
    }
    LOGF("[p0-multi] create display=%u hwnd=%p client=%ux%u at=(%d,%d)\n",
         t->displayId, (void*)h, t->w, t->h, px, py);
    {
        std::lock_guard<std::mutex> lk(g_multiMx);
        bool filled = false;
        for (P0MultiWin& e : g_multiWins) {
            if (e.displayId == t->displayId) {
                e.hwnd = h;
                e.frameHwnd = frame;
                e.w = t->w;
                e.h = t->h;
                e.pending = false;
                filled = true;
                break;
            }
        }
        if (!filled) {
            P0MultiWin e;
            e.displayId = t->displayId;
            e.hwnd = h;
            e.frameHwnd = frame;
            e.w = t->w;
            e.h = t->h;
            g_multiWins.push_back(e);
        }
    }
    delete t;
}

/* ---- Per-app frames: implementation (UI thread only) ---- */

static bool p0_screen_content_size(int slot, int* w, int* h)
{
    if (slot == 0) {
        *w = g_clientW;
        *h = g_clientH;
        return *w > 0 && *h > 0;
    }
    std::lock_guard<std::mutex> lk(g_multiMx);
    for (const P0MultiWin& e : g_multiWins) {
        if (e.displayId == (uint32_t)kP0SlotGfx[slot]) {
            if (e.w > 0 && e.h > 0) {
                *w = (int)e.w;
                *h = (int)e.h;
                return true;
            }
            break;
        }
    }
    /* No pool entry yet: derive the host content size from the default
     * guest pose rotated by the reported rotation. */
    {
        int pw = g_dispW, ph = g_dispH;
        if (p0_guest_to_host_visual_rot(g_guestRot[slot].load()) & 1) {
            int t = pw; pw = ph; ph = t;
        }
        *w = pw;
        *h = ph;
        return *w > 0 && *h > 0;
    }
}

/* Default content size of a slot from the guest physical pose rotated to the
 * current host visual orientation (never from the user's free-window size). */
static bool p0_screen_native_size(int slot, int* w, int* h)
{
    if (!p0_slot_valid(slot)) return false;
    int pw = g_dispW, ph = g_dispH;
    if (slot > 0) {
        std::lock_guard<std::mutex> lk(g_multiMx);
        for (const P0MultiWin& e : g_multiWins) {
            if (e.displayId == (uint32_t)kP0SlotGfx[slot] && e.poseW >= 16 && e.poseH >= 16) {
                pw = (int)e.poseW;
                ph = (int)e.poseH;
                break;
            }
        }
    }
    if (pw <= 0 || ph <= 0) { pw = g_dispW; ph = g_dispH; }
    if (p0_guest_to_host_visual_rot(g_guestRot[slot].load()) & 1) {
        const int t = pw; pw = ph; ph = t;
    }
    *w = pw;
    *h = ph;
    return *w > 0 && *h > 0;
}

/* Publish a live app frame's current content size / userSized flag into the
 * paint glue's per-display registry (kept under g_multiMx for cross-thread reads). */
static void p0_multi_note_slot_size(int slot, int w, int h, bool userSized)
{
    if (!p0_slot_valid(slot) || slot == 0) return;
    std::lock_guard<std::mutex> lk(g_multiMx);
    for (P0MultiWin& e : g_multiWins) {
        if (e.displayId == (uint32_t)kP0SlotGfx[slot]) {
            e.w = (uint32_t)w;
            e.h = (uint32_t)h;
            e.userSized = userSized;
            break;
        }
    }
}

/* Free-window live resize helper (UI thread): propagate a new window client
 * size into the GL child, the paint-glue registry, and repaint the frame. */
static void p0_appframe_apply_size(P0AppFrame* af, int W, int H)
{
    if (!af || !af->frame || W <= 0 || H <= 0) return;
    const int capH = af->capH > 0 ? af->capH : 36;
    if (H <= capH) return;
    af->frameW = W;
    af->frameH = H;
    af->contentW = W;
    af->contentH = H - capH;
    if (af->maximized) {
        /* keep lastNormalW/H as the restore geometry */
    } else {
        af->lastNormalW = W;
        af->lastNormalH = H;
    }
    /* During a drag mask the GL child stays at its pre-drag rect hidden
     * under the mask; the final content size is applied once at commit so
     * intermediate drag sizes do not rebuild EGL surfaces. */
    if (!af->resizeMask) {
        if (af->glChild && IsWindow(af->glChild)) {
            SetWindowPos(af->glChild, nullptr, 0, capH, af->contentW, af->contentH,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        p0_multi_note_slot_size(af->slot, af->contentW, af->contentH, af->userSized);
    }
    InvalidateRect(af->frame, nullptr, FALSE);
}

static HWND p0_screen_gl_child(int slot)
{
    if (slot == 0) return (s_subWnd && IsWindow(s_subWnd)) ? s_subWnd : nullptr;
    return p0_pool_hwnd(slot);
}

/* BMP file -> bottom-up DIBSection (handles top-down sources). */
static HBITMAP p0_load_bmp_hbitmap(const wchar_t* pathW)
{
    HANDLE hf = CreateFileW(pathW, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        LOGF("[p0-appframe] bmp load open failed err=%lu path=%ls\n", (unsigned long)GetLastError(), pathW);
        return nullptr;
    }
    LARGE_INTEGER sz{};
    std::string blob;
    bool ok = GetFileSizeEx(hf, &sz) && sz.QuadPart > 54 && sz.QuadPart < 64 * 1024 * 1024;
    if (ok) {
        blob.resize((size_t)sz.QuadPart);
        DWORD done = 0;
        ok = ReadFile(hf, blob.data(), (DWORD)blob.size(), &done, nullptr) && done == blob.size();
    }
    CloseHandle(hf);
    if (!ok || blob.size() < 54) return nullptr;
    BITMAPFILEHEADER* bf = (BITMAPFILEHEADER*)blob.data();
    BITMAPINFOHEADER* bih = (BITMAPINFOHEADER*)(blob.data() + sizeof(BITMAPFILEHEADER));
    LONG bw = bih->biWidth;
    LONG bhRaw = bih->biHeight;
    int bpp = bih->biBitCount;
    if (bw <= 0 || bhRaw == 0 || (bpp != 24 && bpp != 32)) {
        LOGF("[p0-appframe] bmp load rejected %ldx%ld bpp=%d\n", (long)bw, (long)bhRaw, bpp);
        return nullptr;
    }
    bool topDown = bhRaw < 0;
    LONG bh = topDown ? -bhRaw : bhRaw;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = bw;
    bi.bmiHeader.biHeight = bh;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = (WORD)bpp;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC screen = GetDC(nullptr);
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, nullptr, nullptr, 0);
    if (!bmp) {
        LOGF("[p0-appframe] bmp CreateDIBSection failed err=%lu\n", (unsigned long)GetLastError());
        ReleaseDC(nullptr, screen);
        return nullptr;
    }
    const unsigned char* src = (const unsigned char*)blob.data() + bf->bfOffBits;
    const int stride = (int)(((long long)bw * bpp + 31) / 32) * 4;
    if (!topDown) {
        SetDIBits(screen, bmp, 0, (UINT)bh, src, &bi, DIB_RGB_COLORS);
    } else if ((size_t)stride * bh <= blob.size()) {
        std::string flipped;
        flipped.resize((size_t)stride * bh);
        for (LONG y = 0; y < bh; ++y)
            memcpy(&flipped[(size_t)stride * y], src + (size_t)stride * (bh - 1 - y), stride);
        SetDIBits(screen, bmp, 0, (UINT)bh, flipped.data(), &bi, DIB_RGB_COLORS);
    }
    ReleaseDC(nullptr, screen);
    return bmp;
}

/* Dark placeholder for a degraded freeze (capture unavailable -- the
 * app was never bound, or its surface produced no BMP). The frame still
 * freezes and frees its screen slot; failing the swap instead wedged
 * the whole pool behind one un-capturable victim (§35). */
static HBITMAP p0_placeholder_bmp(int w, int h)
{
    if (w <= 0) w = 1280;
    if (h <= 0) h = 720;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h; /* top-down */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC screen = GetDC(nullptr);
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (!bmp || !bits) return nullptr;
    uint32_t* px = (uint32_t*)bits;
    const uint32_t fill = 0xFF282828; /* RGB(40,40,40) */
    const long n = (long)w * (long)h;
    for (long i = 0; i < n; ++i) px[i] = fill;
    return bmp;
}

/* Secondary screens: destroy + recreate the GL child inside the new
 * app's frame on every bind. Reparenting a WGL/EGL window across
 * top-levels orphans its DWM redirection surface (content shrunk into a
 * corner / frozen despite surface resets -- the recreated surface binds
 * to the DC whose redirection DWM still associates with the old parent
 * chain). A fresh HWND+DC+surface under the right parent is clean.
 * Registry is switched to the new child BEFORE the old one is removed,
 * and pending=true makes paint glue skip frames during the gap. */
static HWND p0_recreate_secondary_child(int slot, HWND newParent, int capH, int cw, int ch)
{
    const uint32_t dispId = (uint32_t)kP0SlotGfx[slot];
    HWND oldChild = p0_pool_hwnd(slot);
    wchar_t title[64] = {};
    _snwprintf_s(title, 64, _TRUNCATE, L"P0 Display %u", dispId);
    HWND nc = CreateWindowExW(0, L"P0GfxWindow", title, WS_CHILD | WS_CLIPSIBLINGS, 0, capH, cw, ch, newParent,
                              nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!nc) {
        LOGF("[p0-appframe] secondary child recreate failed slot=%d err=%lu\n", slot,
             (unsigned long)GetLastError());
        return nullptr;
    }
    SetWindowLongPtr(nc, GWLP_USERDATA, (LONG_PTR)(ULONG_PTR)(0x80000000u | dispId));
    p0_touch_register_window(nc, "secondary");
    {
        std::lock_guard<std::mutex> lk(g_multiMx);
        for (P0MultiWin& e : g_multiWins) {
            if (e.displayId == dispId) {
                e.hwnd = nc;
                e.w = (uint32_t)cw;
                e.h = (uint32_t)ch;
                e.pending = false;
            }
        }
    }
    if (oldChild && oldChild != nc && IsWindow(oldChild)) {
        if (g_p0MultiRemove) g_p0MultiRemove((void*)oldChild);
        DestroyWindow(oldChild);
    }
    LOGF("[p0-appframe] recreated secondary child slot=%d old=%p new=%p\n", slot, (void*)oldChild, (void*)nc);
    return nc;
}

/* Portrait adaptation: apply a host content-size change for one managed
 * slot. Live (unfrozen) app frames follow the reported guest orientation:
 * 90/270-degree guest rotation -> 720x1280 host content (frame stays
 * 720x(1280+capH), caption NOT rotated, top-left stays put; child GL HWND
 * resized + surface reset so gfxstream rebuilds at the new size). A frozen
 * frame keeps its own captured geometry. With no live owner the pool
 * holder window/child are resized in place. Runs on the UI thread only. */
static void p0_apply_slot_rotation(int slot, int guestDeg)
{
    if (!p0_slot_valid(slot) || slot == 0) return;
    const int hostRot = p0_guest_to_host_visual_rot(guestDeg);
    int baseW = g_dispW, baseH = g_dispH;
    {
        std::lock_guard<std::mutex> lk(g_multiMx);
        for (const P0MultiWin& e : g_multiWins) {
            if (e.displayId == (uint32_t)kP0SlotGfx[slot] && e.poseW > 0 && e.poseH > 0) {
                baseW = (int)e.poseW;
                baseH = (int)e.poseH;
                break;
            }
        }
    }
    int cw = baseW, ch = baseH;
    if (hostRot & 1) {
        cw = baseH;
        ch = baseW;
    }
    P0AppFrame* owner = g_screenOwnerFrame[slot];
    P0AppFrame* live = (owner && !owner->frozen) ? owner : nullptr;
    HWND resetChild = nullptr;
    if (live && IsWindow(live->frame)) {
        live->nativeW = cw;
        live->nativeH = ch;
    }
    if (live && IsWindow(live->frame) && !live->userSized &&
        (live->contentW != cw || live->contentH != ch)) {
        live->contentW = cw;
        live->contentH = ch;
        live->frameW = cw;
        live->frameH = ch + live->capH;
        RECT wr{};
        GetWindowRect(live->frame, &wr);
        if (!IsIconic(live->frame)) {
            SetWindowPos(live->frame, nullptr, wr.left, wr.top, live->frameW, live->frameH,
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
            live->lastNormalW = live->frameW;
            live->lastNormalH = live->frameH;
        }
        if (live->glChild && IsWindow(live->glChild)) {
            SetWindowPos(live->glChild, nullptr, 0, live->capH, cw, ch,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            resetChild = live->glChild;
        }
        InvalidateRect(live->frame, nullptr, FALSE);
        LOGF("[p0-rot] slot=%d live pkg=%s -> %dx%d hostVis=%d\n", slot, live->pkg.c_str(), cw, ch,
             hostRot);
    } else if (live && live->userSized) {
        /* Free-window size is owned by the user: keep it; gfxstream letterboxes
         * the new orientation and input mapping follows the same fit. */
        if (live->glChild && IsWindow(live->glChild)) resetChild = live->glChild;
        LOGF("[p0-rot] slot=%d live pkg=%s userSized keep=%dx%d native=%dx%d hostVis=%d\n", slot,
             live->pkg.c_str(), live->contentW, live->contentH, cw, ch, hostRot);
    }
    HWND poolFrame = nullptr, poolChild = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_multiMx);
        for (P0MultiWin& e : g_multiWins) {
            if (e.displayId != (uint32_t)kP0SlotGfx[slot]) continue;
            if (e.poseW == 0 || e.poseH == 0) {
                e.poseW = (uint32_t)baseW;
                e.poseH = (uint32_t)baseH;
            }
            if (live && live->userSized) {
                e.w = (uint32_t)live->contentW;
                e.h = (uint32_t)live->contentH;
                e.userSized = true;
            } else {
                e.w = (uint32_t)cw;
                e.h = (uint32_t)ch;
                e.userSized = false;
            }
            if (!live && e.hwnd && IsWindow(e.hwnd)) {
                poolChild = e.hwnd;
                poolFrame = e.frameHwnd;
            }
            break;
        }
    }
    if (resetChild && g_p0ResetMulti) g_p0ResetMulti((void*)resetChild);
    if (poolChild && poolFrame && IsWindow(poolFrame)) {
        SetWindowPos(poolFrame, nullptr, 0, 0, cw, ch + g_capH[slot],
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        SetWindowPos(poolChild, nullptr, 0, g_capH[slot], cw, ch, SWP_NOZORDER | SWP_NOACTIVATE);
        if (g_p0ResetMulti) g_p0ResetMulti((void*)poolChild);
        LOGF("[p0-rot] slot=%d pool holder -> %dx%d hostVis=%d\n", slot, cw, ch, hostRot);
    }
}

static void p0_detach_gl_to_holder(int slot, HWND child)
{
    if (!child || !IsWindow(child) || !p0_slot_valid(slot)) return;
    if (slot > 0) {
        /* Destroy instead of reparenting back: the next bind recreates
         * the child in the new app's frame. pending=true stops the paint
         * glue from resurrecting a holder child in the gap. */
        if (g_p0MultiRemove) g_p0MultiRemove((void*)child);
        {
            std::lock_guard<std::mutex> lk(g_multiMx);
            for (P0MultiWin& e : g_multiWins) {
                if (e.hwnd == child) {
                    e.hwnd = nullptr;
                    e.pending = true;
                }
            }
        }
        DestroyWindow(child);
        LOGF("[p0-appframe] GL child destroyed slot=%d child=%p (recreated on next bind)\n", slot, (void*)child);
        return;
    }
    HWND holder = p0_frame_hwnd(slot);
    if (!holder) return;
    int w = 1280, h = 720;
    p0_screen_content_size(slot, &w, &h);
    SetParent(child, holder);
    SetWindowPos(child, HWND_TOP, 0, g_capH[slot], w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    /* Reparenting orphans the EGL surface's DWM redirection: force the
     * renderer to recreate it on the next paint (no-op for main subWin,
     * which is not a multi target). */
    if (g_p0ResetMulti) g_p0ResetMulti((void*)child);
    LOGF("[p0-appframe] GL child detached slot=%d child=%p -> holder=%p\n", slot, (void*)child, (void*)holder);
}

static LRESULT CALLBACK p0_appframe_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp);

static P0AppFrame* p0_appframe_find(const std::string& pkg)
{
    for (auto* af : g_appFrames) {
        if (af->pkg == pkg) return af;
    }
    return nullptr;
}

/* Load the caption icon (32px) plus a high-res copy (256px) used by the
 * fixed mask and cold-boot loading screen. */
static void p0_appframe_apply_icon(P0AppFrame* af, const std::string& iconPath)
{
    if (!af || iconPath.empty()) return;
    std::wstring wp = p0ctl_u8_to_wide(iconPath);
    HICON hi = (HICON)LoadImageW(nullptr, wp.c_str(), IMAGE_ICON, 32, 32, LR_LOADFROMFILE);
    if (hi) {
        if (af->icon) DestroyIcon(af->icon);
        af->icon = hi;
        if (af->frame) {
            SendMessageW(af->frame, WM_SETICON, ICON_SMALL, (LPARAM)hi);
            SendMessageW(af->frame, WM_SETICON, ICON_BIG, (LPARAM)hi);
        }
    } else {
        LOGF("[p0ctl] icon load failed pkg=%s err=%lu\n", af->pkg.c_str(), (unsigned long)GetLastError());
    }
    HICON hb = (HICON)LoadImageW(nullptr, wp.c_str(), IMAGE_ICON, 256, 256, LR_LOADFROMFILE);
    if (hb) {
        if (af->iconBig) DestroyIcon(af->iconBig);
        af->iconBig = hb;
    }
}

/* ---- H3 per-app window geometry memory --------------------------------
 * Persisted per package in a small tab-separated text file.  We store the
 * normal frame top-left, content size, caption height and the work area it
 * was saved against, so a saved layout scales proportionally when the host
 * display resolution changes.  Defaults (no entry) are a 9:16 portrait
 * window sized from the current work area and cascade-offset per window. */
struct P0WinGeomState {
    int x = 0, y = 0;      /* frame top-left in screen pixels */
    int cw = 0, ch = 0;    /* content size (frameH = ch + capH) */
    int capH = 0;
    int wx = 0, wy = 0, ww = 0, wh = 0; /* work area when saved */
};
static std::map<std::string, P0WinGeomState> g_winGeomStates;
static bool g_winGeomLoaded = false;
static int g_cascadeIndex = 0;

static std::string p0_win_state_path()
{
    const char* env = getenv("P0_WINDOW_STATE");
    if (env && *env) return std::string(env);
    char buf[MAX_PATH] = {};
    _snprintf(buf, sizeof(buf) - 1, "%s/window-state.txt", p0_log_dir());
    return std::string(buf);
}

static void p0_win_state_load()
{
    if (g_winGeomLoaded) return;
    g_winGeomLoaded = true;
    FILE* f = fopen(p0_win_state_path().c_str(), "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        char pkg[256] = {};
        P0WinGeomState s;
        if (sscanf(line, "%255s %d %d %d %d %d %d %d %d %d", pkg, &s.x, &s.y, &s.cw, &s.ch,
                   &s.capH, &s.wx, &s.wy, &s.ww, &s.wh) == 10 && pkg[0] && s.cw >= 120 &&
            s.ch >= 120 && s.ww > 0 && s.wh > 0) {
            g_winGeomStates[std::string(pkg)] = s;
        }
    }
    fclose(f);
}

static void p0_win_state_save()
{
    const std::string path = p0_win_state_path();
    const std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "w");
    if (!f) return;
    fprintf(f, "# p0 window geometry: pkg x y contentW contentH capH workX workY workW workH\n");
    for (const auto& kv : g_winGeomStates) {
        const P0WinGeomState& s = kv.second;
        fprintf(f, "%s %d %d %d %d %d %d %d %d %d\n", kv.first.c_str(), s.x, s.y, s.cw, s.ch,
                s.capH, s.wx, s.wy, s.ww, s.wh);
    }
    fclose(f);
    MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

static void p0_work_area_primary(RECT* out)
{
    out->left = 0;
    out->top = 0;
    out->right = 1280;
    out->bottom = 720;
    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) *out = mi.rcWork;
}

static void p0_work_area_at(POINT pt, RECT* out)
{
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        *out = mi.rcWork;
        return;
    }
    p0_work_area_primary(out);
}

static void p0_default_portrait_geom(const RECT& wa, int capH, int* x, int* y, int* cw, int* ch)
{
    const int waW = std::max(1, (int)(wa.right - wa.left));
    const int waH = std::max(1, (int)(wa.bottom - wa.top));
    double h = (double)waH * 0.80;
    double w = h * 9.0 / 16.0;
    if (w > (double)waW * 0.46) {
        w = (double)waW * 0.46;
        h = w * 16.0 / 9.0;
    }
    int nw = (int)lround(w);
    int nh = (int)lround(h);
    nw = std::max(320, std::min(nw, waW));
    nh = std::max(240, std::min(nh, std::max(240, waH - capH)));
    const int frameH = nh + capH;
    const int baseX = wa.left + (waW - nw) / 2;
    const int baseY = wa.top + (waH - frameH) / 2;
    const int idx = g_cascadeIndex++ % 8;
    int fx = baseX + idx * 36;
    int fy = baseY + idx * 32;
    if (fx + nw > wa.right) fx = wa.left + ((idx * 36) % std::max(1, waW - nw));
    if (fy + frameH > wa.bottom) fy = wa.top + ((idx * 32) % std::max(1, waH - frameH));
    fx = std::max((int)wa.left, std::min(fx, (int)wa.right - nw));
    fy = std::max((int)wa.top, std::min(fy, (int)wa.bottom - frameH));
    *x = fx;
    *y = fy;
    *cw = nw;
    *ch = nh;
}

static void p0_saved_geom_adapt(const P0WinGeomState& s, const RECT& wa, int capH, int* x, int* y,
                                int* cw, int* ch)
{
    const int waW = std::max(1, (int)(wa.right - wa.left));
    const int waH = std::max(1, (int)(wa.bottom - wa.top));
    const double sx = (double)waW / (double)s.ww;
    const double sy = (double)waH / (double)s.wh;
    const double sc = std::min(sx, sy);
    int nw = std::max(320, (int)lround((double)s.cw * sc));
    int nh = std::max(240, (int)lround((double)s.ch * sc));
    nw = std::min(nw, waW);
    nh = std::min(nh, std::max(240, waH - capH));
    const int frameH = nh + capH;
    const double oldFrameH = (double)s.ch + (s.capH > 0 ? s.capH : capH);
    const double cx = ((double)s.x + (double)s.cw * 0.5 - (double)s.wx) / (double)s.ww;
    const double cy = ((double)s.y + oldFrameH * 0.5 - (double)s.wy) / (double)s.wh;
    int fx = wa.left + (int)lround(cx * (double)waW) - nw / 2;
    int fy = wa.top + (int)lround(cy * (double)waH) - frameH / 2;
    fx = std::max((int)wa.left, std::min(fx, (int)wa.right - nw));
    fy = std::max((int)wa.top, std::min(fy, (int)wa.bottom - frameH));
    *x = fx;
    *y = fy;
    *cw = nw;
    *ch = nh;
}

static void p0_appframe_save_geom(P0AppFrame* af)
{
    if (!af || !af->frame || af->pkg.empty()) return;
    if (!af->userGeom) return;
    if (af->loading) return;
    int cw = af->contentW;
    int ch = af->contentH;
    int x = 0, y = 0;
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (GetWindowPlacement(af->frame, &wp)) {
        x = wp.rcNormalPosition.left;
        y = wp.rcNormalPosition.top;
        if (af->maximized) {
            cw = af->lastNormalW;
            ch = af->lastNormalH - af->capH;
        } else if (!af->inSizeMove && !IsIconic(af->frame)) {
            RECT wr{};
            if (GetWindowRect(af->frame, &wr)) {
                x = wr.left;
                y = wr.top;
            }
        }
    }
    if (cw < 120 || ch < 120) return;
    const int capH = af->capH > 0 ? af->capH : 36;
    RECT wa{};
    POINT center{x + cw / 2, y + ch / 2};
    p0_work_area_at(center, &wa);
    P0WinGeomState s;
    s.x = x;
    s.y = y;
    s.cw = cw;
    s.ch = ch;
    s.capH = capH;
    s.wx = wa.left;
    s.wy = wa.top;
    s.ww = wa.right - wa.left;
    s.wh = wa.bottom - wa.top;
    g_winGeomStates[af->pkg] = s;
    af->userGeom = true;
    p0_win_state_save();
    LOGF_ALWAYS("[p0-freewin] geom save pkg=%s x=%d y=%d content=%dx%d work=%dx%d\n",
                af->pkg.c_str(), x, y, cw, ch, s.ww, s.wh);
}

static P0AppFrame* p0_appframe_ensure(const std::string& pkg, int slot, int dispGuest)
{
    if (P0AppFrame* af = p0_appframe_find(pkg)) return af;
    int cw = 1280, ch = 720;
    p0_screen_native_size(slot, &cw, &ch);
    p0_win_state_load();
    const int capSlot = p0_slot_valid(slot) ? slot : 1;
    RECT wa{};
    p0_work_area_primary(&wa);
    int x = 60, y = 60;
    bool restored = false;
    auto sit = g_winGeomStates.find(pkg);
    if (sit != g_winGeomStates.end() && sit->second.ww > 0 && sit->second.wh > 0) {
        const P0WinGeomState& s = sit->second;
        POINT savedCenter{s.x + s.cw / 2, s.y + s.ch / 2};
        p0_work_area_at(savedCenter, &wa);
    }
    POINT capAnchor{wa.left + (wa.right - wa.left) / 2, wa.top + (wa.bottom - wa.top) / 2};
    p0_caption_compute(capSlot, capAnchor);
    const int capH = g_capH[capSlot] > 0 ? g_capH[capSlot] : 36;
    if (sit != g_winGeomStates.end() && sit->second.ww > 0 && sit->second.wh > 0) {
        p0_saved_geom_adapt(sit->second, wa, capH, &x, &y, &cw, &ch);
        restored = true;
    } else {
        p0_default_portrait_geom(wa, capH, &x, &y, &cw, &ch);
    }
    /* Recompute caption metrics for the final monitor/position. */
    POINT at{x, y};
    p0_caption_compute(capSlot, at);
    const int finalCapH = g_capH[capSlot] > 0 ? g_capH[capSlot] : capH;
    {
        static bool s_reg = false;
        if (!s_reg) {
            s_reg = true;
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.style = CS_DBLCLKS;
            wc.lpfnWndProc = p0_appframe_wndproc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"P0AppFrame";
            wc.hbrBackground = nullptr;
            RegisterClassExW(&wc);
        }
    }
    auto* af = new P0AppFrame();
    af->pkg = pkg;
    af->slot = slot;
    af->dispGuest = dispGuest;
    af->capH = finalCapH;
    af->btnW = g_capBtnW[capSlot];
    af->dpi = g_capDpi[capSlot];
    af->contentW = cw;
    af->contentH = ch;
    af->nativeW = cw;
    af->nativeH = ch;
    af->frameW = cw;
    af->frameH = ch + finalCapH;
    af->lastNormalW = af->frameW;
    af->lastNormalH = af->frameH;
    /* Portrait default / remembered geometry is a non-native logical size;
     * expose it as user-sized so p0mgr's H3 bind syncs wm size before start. */
    af->userSized = true;
    af->userGeom = restored;
    HWND f = CreateWindowExW(WS_EX_APPWINDOW, L"P0AppFrame", L"",
                             WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX |
                                 WS_CLIPSIBLINGS | WS_CLIPCHILDREN, x, y,
                             cw, ch + finalCapH, nullptr, nullptr, GetModuleHandleW(nullptr), af);
    if (!f) {
        LOGF("[p0-appframe] create failed pkg=%s err=%lu\n", pkg.c_str(), (unsigned long)GetLastError());
        delete af;
        return nullptr;
    }
    af->frame = f;
    SetWindowLongPtr(f, GWLP_USERDATA, (LONG_PTR)af);
    p0_dwm_extend_frame(f);
    {
        /* Preset BEFORE first show: the taskbar button is born with this
         * app's identity and never regroups later. */
        wchar_t aid[300] = {};
        _snwprintf_s(aid, 300, _TRUNCATE, L"P0.app.%s", p0ctl_u8_to_wide(pkg).c_str());
        p0_set_app_user_model_id(f, aid);
    }
    ShowWindow(f, SW_HIDE);
    g_appFrames.push_back(af);
    LOGF("[p0-appframe] create pkg=%s hwnd=%p slot=%d\n", pkg.c_str(), (void*)f, slot);
    return af;
}

/* §48: 32x18 luma-grid signature helpers for the reveal content gate.
 * The gate replaces guessing delays: reveal only once the surface no
 * longer shows the victim's last frame (signature captured at bind
 * from the previous owner's frozen BMP) and is not a blank/clear frame. */
static bool p0_sig_from_pixels(const unsigned char* px, int w, int h, int stride, bool isBgra,
                               std::vector<unsigned char>& sig, float& mean)
{
    if (!px || w < 32 || h < 18) return false;
    sig.assign(32 * 18, 0);
    double sum = 0;
    for (int gy = 0; gy < 18; ++gy) {
        int y = (gy * 2 + 1) * h / 36;
        const unsigned char* row = px + (size_t)y * (size_t)stride;
        for (int gx = 0; gx < 32; ++gx) {
            int x = (gx * 2 + 1) * w / 64;
            const unsigned char* p = row + (size_t)x * 4;
            int r = isBgra ? p[2] : p[0];
            int gg = p[1];
            int b = isBgra ? p[0] : p[2];
            int luma = (299 * r + 587 * gg + 114 * b) / 1000;
            sig[gy * 32 + gx] = (unsigned char)luma;
            sum += luma;
        }
    }
    mean = (float)(sum / (32 * 18));
    return true;
}

static bool p0_sig_from_hbitmap(HBITMAP hb, std::vector<unsigned char>& sig, float& mean)
{
    if (!hb) return false;
    BITMAP bm{};
    if (!GetObjectW(hb, sizeof(bm), &bm) || bm.bmWidth < 32 || bm.bmHeight < 18) return false;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = 32;
    bi.bmiHeader.biHeight = -18; /* top-down dest */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    std::vector<unsigned char> bits(32 * 18 * 4);
    HDC dc = GetDC(nullptr);
    int got = GetDIBits(dc, hb, 0, 18, bits.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, dc);
    if (got != 18) return false;
    return p0_sig_from_pixels(bits.data(), 32, 18, 32 * 4, true, sig, mean);
}

/* §48: shared acceptance test for a captured/presented signature. */
static bool p0_sig_ready(const std::vector<unsigned char>& sig, float mean, P0AppFrame* af)
{
    if (!af->revealVictimSig.empty() && af->revealVictimSig.size() == sig.size()) {
        double diff = 0;
        for (size_t i = 0; i < sig.size(); ++i) {
            int d = (int)sig[i] - (int)af->revealVictimSig[i];
            diff += d < 0 ? -d : d;
        }
        diff /= (double)sig.size();
        if (diff < 6.0) return false; /* still showing the victim's last frame */
    }
    if (mean < 8.0f && (af->revealVictimSig.empty() || af->revealVictimMean >= 8.0f))
        return false; /* clear/black transition frame */
    return true;
}

static bool p0_reveal_content_ready(P0AppFrame* af)
{
    std::vector<unsigned char> sig;
    float mean = -1.0f;
    bool ok = false;
    if (af->slot == 0) {
        /* Main surface: in-process capture (deferred post hook/stored
         * frame). NOTE: g_postBuf/p0_on_post is NOT a substitute -- the
         * callback is only registered under P0_POST_CB, so the buffer
         * stays empty in the shipped configuration (§48 slot0 fix). */
        if (g_p0CaptureMainBitmap) {
            HBITMAP hb = (HBITMAP)g_p0CaptureMainBitmap();
            if (hb) {
                ok = p0_sig_from_hbitmap(hb, sig, mean);
                DeleteObject(hb);
            }
        }
    } else if (af->glChild && g_p0CaptureDisplayBitmap) {
        HBITMAP hb = (HBITMAP)g_p0CaptureDisplayBitmap((void*)af->glChild);
        if (hb) {
            ok = p0_sig_from_hbitmap(hb, sig, mean);
            DeleteObject(hb);
        }
    }
    if (!ok) return false;
    return p0_sig_ready(sig, mean, af);
}

static void p0_appframe_reveal(P0AppFrame* af, const char* why)
{
    if (!af || !af->revealPending) return;
    /* §47: surface stolen by a later bind (reconcile promoted the
     * victim) or already detached -- cancel quietly instead of
     * revealing over a null/other child and deleting the frozen BMP
     * this snapshot frame still needs. */
    if (!af->glChild || (p0_slot_valid(af->slot) && g_screenOwnerFrame[af->slot] &&
                         g_screenOwnerFrame[af->slot] != af)) {
        af->revealPending = false;
        KillTimer(af->frame, 0xA002);
        KillTimer(af->frame, 0xA003);
        if (p0_slot_valid(af->slot) && g_pendingRevealBySlot[af->slot] == af)
            g_pendingRevealBySlot[af->slot] = nullptr;
        LOGF("[p0-appframe] reveal skipped (surface gone) pkg=%s via=%s\n", af->pkg.c_str(),
             why ? why : "?");
        return;
    }
    if (af->holdReveal) return; /* manager-launched bind waits for REVEAL_APP */
    /* §39: REVEAL_APP confirms the guest top switched, but one in-flight
     * victim frame can still present on the fresh surface right after.
     * Hold the reveal until the §48 grace deadline (set at REVEAL_APP)
     * has passed (timer 0xA003 re-arms for the remainder). */
    {
        ULONGLONG now = GetTickCount64();
        if (af->revealEarliestTick && now < af->revealEarliestTick) {
            ULONGLONG remain = af->revealEarliestTick - now;
            SetTimer(af->frame, 0xA003, (UINT)(remain > 100 ? 100 : remain), nullptr);
            return;
        }
    }
    /* §48 content gate: the 100ms floor above cannot know when the
     * victim's in-flight frame actually flushes (burst-captured:
     * victim frame, then a black clear frame, then the real one).
     * Wait until the surface verifiably shows post-flip content.
     * The 0xA002 safety timer ("timer") bypasses after 12s. */
    if (af->revealAwaitContent && !(why && std::string(why) == "timer")) {
        ULONGLONG now = GetTickCount64();
        if (now < af->revealContentNextTry) {
            SetTimer(af->frame, 0xA003, 30, nullptr);
            return;
        }
        af->revealContentNextTry = now + 30;
        /* §48: captured guest-latest content can be ahead of what the
         * surface actually presents (present-queue lag), so acceptance
         * is based on the PRESENTED frame: paint glue verifies it for
         * slot>0 (revealContentPassed), gfxstream signs it for slot 0.
         * Static fallback after 400ms: presented == guest-latest. */
        bool ready = false;
        if (af->slot > 0) {
            ready = af->revealContentPassed;
        } else {
            unsigned char buf[576];
            float mean = -1.0f;
            int counter = 0;
            if (p0_main_sig_query(buf, &mean, &counter) && counter > af->revealPostBase) {
                std::vector<unsigned char> sig(buf, buf + 576);
                ready = p0_sig_ready(sig, mean, af);
            }
        }
        if (!ready && af->revealExecTick && now - af->revealExecTick >= 400)
            ready = p0_reveal_content_ready(af);
        if (!ready) {
            SetTimer(af->frame, 0xA003, 50, nullptr);
            return;
        }
        LOGF("[p0-appframe] reveal content-ready pkg=%s via=%s\n", af->pkg.c_str(), why ? why : "?");
    }
    af->revealAwaitContent = false;
    af->revealContentPassed = false;
    if (af->slot == 0) p0_main_sig_wanted(false);
    af->revealPending = false;
    af->revealOnNextPaint = false;
    KillTimer(af->frame, 0xA002);
    if (p0_slot_valid(af->slot) && g_pendingRevealBySlot[af->slot] == af)
        g_pendingRevealBySlot[af->slot] = nullptr;
    if (af->glChild && IsWindow(af->glChild)) ShowWindow(af->glChild, SW_SHOW);
    if (af->loading) {
        af->loading = false;
        af->loadStartTick = 0;
        KillTimer(af->frame, 0xA005);
    }
    /* The frozen BMP stayed up under the caption until this moment
     * (bind no longer deletes it -- deleting at bind painted the dark
     * placeholder fill for the whole reveal window, the §36 black
     * flash). Drop it only now that the live child covers the body. */
    if (af->bmp) {
        DeleteObject(af->bmp);
        af->bmp = nullptr;
    }
    if (p0_slot_valid(af->slot)) p0_slot_gate_arm(af->slot, GetTickCount64() + 300);
    InvalidateRect(af->frame, nullptr, FALSE);
    LOGF("[p0-appframe] reveal pkg=%s paints=%d tick=%llu via=%s bind_age=%llu\n", af->pkg.c_str(),
         p0_slot_valid(af->slot) ? g_pendingRevealPaints[af->slot] : -1,
         (unsigned long long)GetTickCount64(), why ? why : "?",
         (unsigned long long)(GetTickCount64() - af->lastBindTick));
}

static void p0_appframe_bind(P0AppFrame* af, int slot, int dispGuest, bool holdReveal)
{
    if (!af || !af->frame || !p0_slot_valid(slot)) return;
    if (slot == 0 && g_mainShielded) return; /* task 2: main screen never binds an app */
    if (slot > 0) p0_clear_slot_logical(slot); /* H3 override is per display, never inherit old owner */
    HWND child = p0_screen_gl_child(slot);
    if (P0AppFrame* prev = g_screenOwnerFrame[slot]) {
        if (prev != af) {
            /* §48: fingerprint the outgoing frame's frozen BMP (if it
             * has one -- manager swap-outs froze it moments ago) so
             * reveal() can wait until the surface stops showing it. */
            af->revealVictimSig.clear();
            af->revealVictimMean = -1.0f;
            if (prev->bmp) p0_sig_from_hbitmap(prev->bmp, af->revealVictimSig, af->revealVictimMean);
            prev->glChild = nullptr;
            if (!prev->frozen) prev->frozen = true;
            /* In-guest displacement: swallow input on this slot while
             * the manager's reconcile catches up (§36). */
            p0_slot_gate_arm(slot, GetTickCount64() + 2500);
        } else {
            af->revealVictimSig.clear();
            af->revealVictimMean = -1.0f;
        }
    } else {
        af->revealVictimSig.clear();
        af->revealVictimMean = -1.0f;
    }
    af->slot = slot;
    af->dispGuest = dispGuest;
    /* Free-size preserve geometry */
    {
        int nw = af->nativeW, nh = af->nativeH;
        if (p0_screen_native_size(slot, &nw, &nh)) {
            af->nativeW = nw;
            af->nativeH = nh;
            if (!af->userSized) {
                af->contentW = nw;
                af->contentH = nh;
            }
        }
        af->frameW = af->contentW;
        af->frameH = af->contentH + af->capH;
        if (!af->maximized) {
            af->lastNormalW = af->frameW;
            af->lastNormalH = af->frameH;
        }
    }
    p0_appframe_resize_mask_clear(af, false, "bind");
    af->frozen = false;
    af->maskFrozen = false;
    af->lastBindTick = GetTickCount64();
    af->lastLogicalW = 0;
    af->lastLogicalH = 0;
    af->hasApp = true;
    /* Keep the frozen BMP: WM_PAINT draws it while revealPending, so
     * the frame shows the last image instead of flashing dark (§36).
     * reveal() deletes it once the live child is shown. */
    af->holdReveal = holdReveal;
    af->revealOnNextPaint = false;
    af->revealEarliestTick = 0;
    af->glChild = child;
    g_screenOwnerFrame[slot] = af;
    /* Restore FIRST if minimized: sizing against the iconic rect (or a
     * GETMINMAXINFO clamp that read it) degenerates the frame. Sizes come
     * from the frame's own creation geometry, never recomputed here.
     * §47: SW_SHOWNOACTIVATE, not SW_RESTORE -- bind must not steal
     * foreground (§37); explicit activation paths (manager ActivateApp,
     * user click) foreground afterwards. SW_SHOWNOACTIVATE still
     * un-iconicifies for the size check below. */
    if (IsIconic(af->frame)) ShowWindow(af->frame, SW_SHOWNOACTIVATE);
    {
        /* Reassert size with FRAMECHANGED only when the client rect is
         * actually wrong (poisoned by a minimize/restore cycle -- see
         * WM_SIZE note): a healthy frame needs no resize at all, and
         * resizing on every bind flickered the DWM surface. */
        RECT cr{};
        GetClientRect(af->frame, &cr);
        if (cr.right - cr.left != af->frameW || cr.bottom - cr.top != af->frameH)
            SetWindowPos(af->frame, nullptr, 0, 0, af->frameW, af->frameH,
                         SWP_NOMOVE | SWP_NOZORDER | SWP_FRAMECHANGED);
    }
    if (slot > 0) {
        /* Fresh child HWND+DC+surface under this frame (see recreate
         * note): created hidden, revealed after first paints. */
        HWND nc = p0_recreate_secondary_child(slot, af->frame, af->capH, af->contentW, af->contentH);
        if (nc) {
            child = nc;
            af->glChild = nc;
        }
        p0_multi_note_slot_size(slot, af->contentW, af->contentH, af->userSized);
    }
    if (child) {
        if (slot == 0) {
            /* Main subWin tolerates reparenting; hide atomically with the
             * move so no previous-app frame flashes for one frame. */
            SetParent(child, af->frame);
            SetWindowPos(child, HWND_TOP, 0, af->capH, af->contentW, af->contentH,
                         SWP_NOACTIVATE | SWP_HIDEWINDOW);
            if (g_p0ResetMulti) g_p0ResetMulti((void*)child);
        }
        /* Keep showing the frozen BMP until the new target is truly on
         * screen: GL child hidden for now; second painted frame (paint
         * glue posts WM_APP+9) or the 450ms timer reveals it. */
        af->revealPending = true;
        af->revealAwaitContent = true; /* §48: gate reveal on surface content, not just time */
        af->revealContentPassed = false;
        af->revealContentNextTry = 0;
        af->revealPostBase = (slot == 0) ? p0_main_post_count_now() : 0; /* §48: paints counter resets below for slot>0 */
        af->revealExecTick = af->lastBindTick;
        g_pendingRevealBySlot[slot] = af;
        g_pendingRevealPaints[slot] = 0;
        SetTimer(af->frame, 0xA002, 450, nullptr);
    }
    /* Gate body input from bind until reveal+settle (§36). Auto-reveal
     * paths finish inside this window; held reveals are covered by the
     * manager's INPUT_GATE hold plus reveal()'s own settle arm. */
    p0_slot_gate_arm(slot, GetTickCount64() + 800);
    /* §37: bind shows without activating; foreground ownership stays
     * with the explicit paths (user click/taskbar activation, manager
     * ActivateApp) so reconcile-driven binds cannot yank foreground. */
    ShowWindow(af->frame, SW_SHOWNOACTIVATE);
    InvalidateRect(af->frame, nullptr, FALSE);
    LOGF("[p0-appframe] bind pkg=%s slot=%d child=%p tick=%llu hold=%d\n", af->pkg.c_str(), slot, (void*)child,
         (unsigned long long)GetTickCount64(), holdReveal ? 1 : 0);
}

static bool p0_appframe_freeze(P0AppFrame* af, const wchar_t* bmpPathW)
{
    LOGF("[p0-appframe] freeze enter pkg=%s path=%ls mask=%d\n", af ? af->pkg.c_str() : "(null)", bmpPathW,
         g_freezeMaskMode ? 1 : 0);
    if (!af || !af->frame) return false;
    int slot = af->slot;
    if (g_freezeMaskMode) {
        /* task 1: mask mode skips BMP load entirely and drops the stale
         * file the manager may have left behind. */
        if (bmpPathW && bmpPathW[0]) DeleteFileW(bmpPathW);
        af->lastFreezeTick = GetTickCount64();
        return p0_freeze_tail(af, slot);
    }
    HBITMAP loaded = p0_load_bmp_hbitmap(bmpPathW);
    af->lastFreezeTick = GetTickCount64();
    if (loaded) {
        if (af->bmp) DeleteObject(af->bmp);
        af->bmp = loaded;
    } else if (!af->bmp) {
        /* Degraded freeze: keep the frame frozen with a dark
         * placeholder and free the slot anyway (§35). */
        af->bmp = p0_placeholder_bmp(af->contentW, af->contentH);
        LOGF("[p0-appframe] freeze DEGRADED pkg=%s placeholder=%p\n", af->pkg.c_str(), (void*)af->bmp);
    } else {
        LOGF("[p0-appframe] freeze keep previous bmp pkg=%s\n", af->pkg.c_str());
    }
    if (!af->bmp) return false;  /* only if even the placeholder failed */
    return p0_freeze_tail(af, slot);
}

/* §42: freeze from an in-process captured HBITMAP (ownership transfers;
 * nullptr degrades exactly like the BMP-load failure path above). */
static bool p0_appframe_freeze_bitmap(P0AppFrame* af, HBITMAP hb)
{
    if (!af || !af->frame) {
        if (hb) DeleteObject(hb);
        return false;
    }
    int slot = af->slot;
    af->lastFreezeTick = GetTickCount64();
    if (g_freezeMaskMode) {
        if (hb) DeleteObject(hb);
        return p0_freeze_tail(af, slot);
    }
    if (hb) {
        if (af->bmp) DeleteObject(af->bmp);
        af->bmp = hb;
    } else if (!af->bmp) {
        af->bmp = p0_placeholder_bmp(af->contentW, af->contentH);
        LOGF("[p0-appframe] freeze DEGRADED(direct) pkg=%s placeholder=%p\n", af->pkg.c_str(), (void*)af->bmp);
    } else {
        LOGF("[p0-appframe] freeze keep previous bmp (direct) pkg=%s\n", af->pkg.c_str());
    }
    if (!af->bmp) return false;
    return p0_freeze_tail(af, slot);
}

/* task 1: mask-mode freeze entry (no capture, no BMP). The tail deletes
 * any previous frozen bitmap and flips maskFrozen on. */
static bool p0_appframe_freeze_mask(P0AppFrame* af)
{
    if (!af || !af->frame) return false;
    af->lastFreezeTick = GetTickCount64();
    LOGF("[p0-appframe] freeze enter pkg=%s path=(mask)\n", af->pkg.c_str());
    return p0_freeze_tail(af, af->slot);
}

/* P0 H3 drag mask: reuse the existing fixed-mask presentation (blank body +
 * centered app icon, same as freeze-mask/loading) while the user resizes an
 * app frame.  The GL child is hidden at pre-drag size; after p0mgr commits
 * `wm size` + SET_LOGICAL_SIZE it calls RESIZE_MASK_READY, we resize the
 * hidden child to the final content size and wait for 2 fresh presents
 * before clearing the mask.  CANCEL / no-manager fallback releases directly. */
static bool p0_appframe_resize_mask_begin(P0AppFrame* af)
{
    if (!af || !af->frame) return false;
    if (!af->hasApp || af->frozen || af->loading || af->revealPending || af->slot <= 0) return false;
    if (!af->glChild || !IsWindow(af->glChild)) return false;
    if (af->resizeMask) {
        /* A new drag started while the previous commit/release was pending:
         * keep the mask up, drop the pending release and wait for the new READY.
         * Subsequent WM_SIZE ticks of the SAME drag have no pending release
         * and need no work (avoid log/timer churn per OS size tick). */
        if (af->resizeReleasePending || af->resizeExitTick) {
            af->resizeReleasePending = false;
            af->resizeExitTick = 0;
            SetTimer(af->frame, 0xA006, 100, nullptr);
            InvalidateRect(af->frame, nullptr, FALSE);
            LOGF_ALWAYS("[p0-h3] resize-mask rearm pkg=%s slot=%d\n", af->pkg.c_str(), af->slot);
        }
        return true;
    }
    if (!IsWindowVisible(af->glChild)) return false;
    af->resizeMask = true;
    af->resizeReleasePending = false;
    af->resizeExitTick = 0;
    af->resizeReleaseMinTick = 0;
    af->resizeReleaseArmTick = 0;
    af->resizePaintBase = 0;
    if (p0_slot_valid(af->slot)) g_slotResizeMaskHold[af->slot] = true;
    ShowWindow(af->glChild, SW_HIDE);
    SetTimer(af->frame, 0xA006, 100, nullptr);
    InvalidateRect(af->frame, nullptr, FALSE);
    LOGF_ALWAYS("[p0-h3] resize-mask begin pkg=%s slot=%d content=%dx%d\n", af->pkg.c_str(),
                af->slot, af->contentW, af->contentH);
    return true;
}

static void p0_appframe_resize_mask_clear(P0AppFrame* af, bool revealChild, const char* why)
{
    if (!af || !af->frame) return;
    const bool had = af->resizeMask || af->resizeReleasePending;
    const int slot = af->slot;
    const int contentW = af->contentW, contentH = af->contentH;
    af->resizeMask = false;
    af->resizeReleasePending = false;
    af->resizeExitTick = 0;
    af->resizeReleaseMinTick = 0;
    af->resizeReleaseArmTick = 0;
    af->resizePaintBase = 0;
    KillTimer(af->frame, 0xA006);
    if (p0_slot_valid(slot)) {
        g_slotResizeMaskHold[slot] = false;
        p0_slot_gate_arm(slot, GetTickCount64() + 180);
    }
    if (!had) return;
    if (revealChild && !af->frozen && !af->loading && !af->revealPending && af->glChild &&
        IsWindow(af->glChild)) {
        const int capH = af->capH > 0 ? af->capH : 36;
        SetWindowPos(af->glChild, nullptr, 0, capH, contentW, contentH,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        p0_multi_note_slot_size(slot, contentW, contentH, af->userSized);
        ShowWindow(af->glChild, SW_SHOW);
    }
    InvalidateRect(af->frame, nullptr, FALSE);
    LOGF_ALWAYS("[p0-h3] resize-mask release pkg=%s slot=%d via=%s content=%dx%d\n",
                af->pkg.c_str(), slot, why ? why : "?", contentW, contentH);
}

static bool p0_appframe_resize_mask_ready(P0AppFrame* af, int evW, int evH)
{
    if (!af || !af->frame || !af->resizeMask) return false;
    const int slot = af->slot;
    if (af->glChild && IsWindow(af->glChild) && !af->frozen && !af->loading && !af->revealPending) {
        /* Arm the final child size now: the next presents rebuild the EGL
         * surface at the new logical WxH instead of an intermediate drag size. */
        const int capH = af->capH > 0 ? af->capH : 36;
        SetWindowPos(af->glChild, nullptr, 0, capH, af->contentW, af->contentH,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        p0_multi_note_slot_size(slot, af->contentW, af->contentH, af->userSized);
    }
    const ULONGLONG now = GetTickCount64();
    af->resizeReleasePending = true;
    af->resizeReleaseArmTick = now;
    af->resizeReleaseMinTick = now + 160;
    af->resizePaintBase = p0_slot_valid(slot) ? g_p0SlotPaintSeq[slot].load() : 0;
    SetTimer(af->frame, 0xA006, 25, nullptr);
    LOGF_ALWAYS("[p0-h3] resize-mask ready pkg=%s slot=%d ev=%dx%d content=%dx%d base=%u\n",
                af->pkg.c_str(), slot, evW, evH, af->contentW, af->contentH, af->resizePaintBase);
    return true;
}

static bool p0_freeze_tail(P0AppFrame* af, int slot)
{
    p0_appframe_resize_mask_clear(af, false, "freeze");
    /* task 1: mask mode never keeps a frozen bitmap; the paint branch
     * draws the blank background + app icon instead. */
    if (g_freezeMaskMode) {
        if (af->bmp) {
            DeleteObject(af->bmp);
            af->bmp = nullptr;
        }
        af->maskFrozen = true;
    } else {
        af->maskFrozen = false;
    }
    af->revealPending = false;
    af->revealAwaitContent = false;
    af->revealContentPassed = false;
    if (af->loading) {
        af->loading = false;
        af->loadStartTick = 0;
        KillTimer(af->frame, 0xA005);
    }
    if (af->slot == 0) p0_main_sig_wanted(false);
    af->revealVictimSig.clear();
    af->revealVictimMean = -1.0f;
    KillTimer(af->frame, 0xA002);
    if (p0_slot_valid(slot) && g_pendingRevealBySlot[slot] == af) g_pendingRevealBySlot[slot] = nullptr;
    if (p0_slot_valid(slot) && af->glChild) {
        p0_detach_gl_to_holder(slot, af->glChild);
        af->glChild = nullptr;
        if (g_screenOwnerFrame[slot] == af) g_screenOwnerFrame[slot] = nullptr;
    }
    af->frozen = true;
    af->holdReveal = false;
    af->revealOnNextPaint = false;
    af->revealEarliestTick = 0;
    /* Swallow input briefly after freeze: clicks meant for the incoming
     * app must not thaw-bounce this frame back (§36). */
    if (p0_slot_valid(slot)) p0_slot_gate_arm(slot, GetTickCount64() + 1500);
    /* §37: freezing must not ACTIVATE the victim window. SW_SHOW and
     * SW_RESTORE activate -- the victim stole foreground mid-thaw,
     * which then satisfied other frozen windows' activation timers
     * and cascaded pop-to-front thaws (click A raised B and C).
     * Show without activating.
     * §46: an iconic frame here was minimized BY THE USER (freeze
     * never minimizes) -- the old code SW_RESTOREd it (then put the
     * previous foreground back), which popped the user's minimized
     * window back up whenever another app's thaw evicted it. Keep it
     * minimized: the frozen BMP paints on a later restore, and
     * taskbar activation still thaws via the WM_ACTIVATE timer. */
    if (!IsIconic(af->frame)) {
        ShowWindow(af->frame, SW_SHOWNOACTIVATE);
    }
    InvalidateRect(af->frame, nullptr, FALSE);
    LOGF("[p0-appframe] freeze pkg=%s bmp=%p mask=%d\n", af->pkg.c_str(), (void*)af->bmp,
         af->maskFrozen ? 1 : 0);
    return af->maskFrozen || af->bmp != nullptr;
}

static void p0_appframe_clear(P0AppFrame* af)
{
    if (!af || !af->frame) return;
    p0_appframe_save_geom(af);
    p0_appframe_resize_mask_clear(af, false, "clear");
    af->revealPending = false;
    af->holdReveal = false;
    af->revealOnNextPaint = false;
    af->revealEarliestTick = 0;
    af->revealAwaitContent = false;
    af->revealContentPassed = false;
    if (af->slot == 0) p0_main_sig_wanted(false);
    af->revealVictimSig.clear();
    af->revealVictimMean = -1.0f;
    KillTimer(af->frame, 0xA002);
    if (p0_slot_valid(af->slot) && g_pendingRevealBySlot[af->slot] == af)
        g_pendingRevealBySlot[af->slot] = nullptr;
    if (af->glChild && p0_slot_valid(af->slot)) {
        p0_detach_gl_to_holder(af->slot, af->glChild);
        af->glChild = nullptr;
        if (g_screenOwnerFrame[af->slot] == af) g_screenOwnerFrame[af->slot] = nullptr;
    }
    if (p0_slot_valid(af->slot)) p0_clear_slot_logical(af->slot);
    af->hasApp = false;
    af->frozen = false;
    af->maskFrozen = false;
    af->lastLogicalW = 0;
    af->lastLogicalH = 0;
    if (af->loading) {
        af->loading = false;
        af->loadStartTick = 0;
        KillTimer(af->frame, 0xA005);
    }
    if (af->bmp) {
        DeleteObject(af->bmp);
        af->bmp = nullptr;
    }
    ShowWindow(af->frame, SW_HIDE);
    LOGF("[p0-appframe] clear pkg=%s\n", af->pkg.c_str());
}

static void p0ctl_notify_app_event(P0AppFrame* af, const char* ev)
{
    if (!af) return;
    std::string safe;
    for (char c : af->pkg) {
        if (c == '"' || c == '\\') safe += '\\';
        safe += c;
    }
    char buf[384];
    snprintf(buf, sizeof(buf), "{\"event\":\"%s\",\"dispGuest\":%d,\"pkg\":\"%s\"}", ev, af->dispGuest,
             safe.c_str());
    p0ctl_enqueue_frame(buf);
}

static void p0ctl_notify_close_app(P0AppFrame* af)
{
    p0ctl_notify_app_event(af, "CLOSE_REQ");
}

/* P0 H3: app frame committed a new content size (drag end / maximize /
 * programmatic resize).  p0mgr pairs this with guest `wm size WxH -d N` and
 * host SET_LOGICAL_SIZE so the app reflows natively at window size. */
static bool p0ctl_notify_app_resized(P0AppFrame* af, int w, int h)
{
    if (!af || w <= 0 || h <= 0) return false;
    if (af->lastLogicalW == w && af->lastLogicalH == h) return false;
    af->lastLogicalW = w;
    af->lastLogicalH = h;
    std::string safe;
    for (char c : af->pkg) {
        if (c == '"' || c == '\\') safe += '\\';
        safe += c;
    }
    char buf[448];
    snprintf(buf, sizeof(buf),
             "{\"event\":\"APP_RESIZED\",\"dispGuest\":%d,\"pkg\":\"%s\",\"w\":%d,\"h\":%d}",
             af->dispGuest, safe.c_str(), w, h);
    p0ctl_enqueue_frame(buf);
    LOGF("[p0-h3] APP_RESIZED pkg=%s disp=%d %dx%d\n", af->pkg.c_str(), af->dispGuest, w,
         h);
    return true;
}

/* task 4: cold-boot loading layout (shared by paint + timer invalidation).
 * Compact/refined: smaller icon, quiet label, slim 4 DIP pill track with
 * a smooth gliding indicator instead of the old 8 DIP block bar. */
struct P0LoadingLayout {
    int isz, ix, iy;
    int textTop, textH;
    int tx, ty, tw, th, pw;
};
static P0LoadingLayout p0_loading_layout(const RECT& body, int dpi)
{
    P0LoadingLayout L{};
    const int bw = body.right - body.left, bh = body.bottom - body.top;
    int isz = MulDiv(104, dpi, 96);
    if (isz > bw / 4) isz = bw / 4;
    if (isz > bh / 4) isz = bh / 4;
    if (isz < 48) isz = 48;
    L.isz = isz;
    L.ix = body.left + (bw - isz) / 2;
    L.iy = body.top + bh * 38 / 100 - isz / 2;
    L.textTop = L.iy + isz + MulDiv(22, dpi, 96);
    L.textH = MulDiv(30, dpi, 96);
    int tw = MulDiv(168, dpi, 96);
    const int maxTw = bw - MulDiv(64, dpi, 96);
    if (tw > maxTw) tw = maxTw;
    if (tw < MulDiv(64, dpi, 96)) tw = MulDiv(64, dpi, 96);
    int th = MulDiv(4, dpi, 96);
    if (th < 2) th = 2;
    int pw = tw * 30 / 100;
    if (pw < MulDiv(22, dpi, 96)) pw = MulDiv(22, dpi, 96);
    if (pw > tw) pw = tw;
    L.tw = tw;
    L.th = th;
    L.pw = pw;
    L.tx = body.left + (bw - tw) / 2;
    L.ty = L.textTop + L.textH + MulDiv(18, dpi, 96);
    return L;
}

static void p0_fill_pill(HDC dc, int x, int y, int w, int h, COLORREF c)
{
    if (w <= 0 || h <= 0) return;
    HBRUSH b = CreateSolidBrush(c);
    HGDIOBJ ob = SelectObject(dc, b);
    HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
    RoundRect(dc, x, y, x + w, y + h, h, h);
    SelectObject(dc, op);
    SelectObject(dc, ob);
    DeleteObject(b);
}

/* Flicker-free backbuffer (one DIB per frame, recreated on size change). */
static HDC p0_frame_backbuf(P0AppFrame* af, int w, int h)
{
    if (!af || w <= 0 || h <= 0) return nullptr;
    if (af->backDc && af->backW == w && af->backH == h) return af->backDc;
    if (af->backDc) {
        DeleteDC(af->backDc);
        af->backDc = nullptr;
    }
    if (af->backBmp) {
        DeleteObject(af->backBmp);
        af->backBmp = nullptr;
    }
    af->backW = af->backH = 0;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC screen = GetDC(nullptr);
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (!bmp) return nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) {
        DeleteObject(bmp);
        return nullptr;
    }
    SelectObject(dc, bmp);
    af->backDc = dc;
    af->backBmp = bmp;
    af->backW = w;
    af->backH = h;
    return dc;
}

static RECT p0_loading_band_rect(const RECT& cr, int capH, int dpi)
{
    RECT body{0, capH, cr.right, cr.bottom};
    const P0LoadingLayout L = p0_loading_layout(body, dpi);
    const int pad = MulDiv(4, dpi, 96);
    RECT r{L.tx - pad, L.ty - pad, L.tx + L.tw + pad, L.ty + L.th + pad};
    return r;
}

/* task 2: cold-boot loading screen: mask background + big icon +
 * "正在启动中..." text + slim gliding pill track. */
static void p0_paint_loading(P0AppFrame* af, HDC dc, const RECT& body, int dpi)
{
    const bool dark = p0_caption_dark();
    const COLORREF bg = dark ? RGB(0x20, 0x20, 0x20) : RGB(0xF3, 0xF3, 0xF3);
    const COLORREF fg = dark ? RGB(0xE6, 0xE6, 0xE6) : RGB(0x1C, 0x1C, 0x1C);
    const COLORREF track = dark ? RGB(0x3C, 0x3C, 0x3C) : RGB(0xDC, 0xDC, 0xDC);
    const COLORREF accent = dark ? RGB(0x60, 0xCD, 0xFF) : RGB(0x00, 0x5F, 0xB8);
    HBRUSH b = CreateSolidBrush(bg);
    FillRect(dc, &body, b);
    DeleteObject(b);
    const int bw = body.right - body.left, bh = body.bottom - body.top;
    if (bw <= 0 || bh <= 0) return;
    const P0LoadingLayout L = p0_loading_layout(body, dpi);
    if (af->icon || af->iconBig) {
        SetStretchBltMode(dc, HALFTONE);
        SetBrushOrgEx(dc, 0, 0, nullptr);
        DrawIconEx(dc, L.ix, L.iy, af->iconBig ? af->iconBig : af->icon, L.isz, L.isz, 0, nullptr, DI_NORMAL);
    }
    HFONT fn = CreateFontW(-MulDiv(20, dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                           CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    HGDIOBJ of = fn ? SelectObject(dc, fn) : nullptr;
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, fg);
    RECT tr = {body.left, L.textTop, body.right, L.textTop + L.textH};
    DrawTextW(dc, L"正在启动中...", -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (of) SelectObject(dc, of);
    if (fn) DeleteObject(fn);
    /* Slim rounded track + pill scrolling right continuously (wraps off the
     * right edge and re-enters from the left; clipped to the capsule so the
     * pill never spills outside the track). Phase is computed from elapsed
     * time so a missed 16ms tick never changes the animation speed. */
    p0_fill_pill(dc, L.tx, L.ty, L.tw, L.th, track);
    const double elapsed = (double)(GetTickCount64() - af->loadStartTick);
    const double speed = (double)MulDiv(150, dpi, 96); /* physical px per second */
    const int span = L.tw + L.pw;
    const int pos = (int)(fmod(elapsed * speed / 1000.0, (double)span)) - L.pw;
    HRGN rgn = CreateRoundRectRgn(L.tx, L.ty, L.tx + L.tw + 1, L.ty + L.th + 1, L.th, L.th);
    if (rgn) {
        const int saved = SaveDC(dc);
        ExtSelectClipRgn(dc, rgn, RGN_AND);
        p0_fill_pill(dc, L.tx + pos, L.ty, L.pw, L.th, accent);
        if (saved) RestoreDC(dc, saved);
        DeleteObject(rgn);
    } else {
        p0_fill_pill(dc, L.tx + pos, L.ty, L.pw, L.th, accent);
    }
}

/* Create an app frame showing the cold-boot loading screen (mask + icon +
 * scrolling "starting" bar) before the guest is up.  The later SET_APP(pkg)
 * binds this same window; it keeps painting the loading screen (loading stays
 * true) until reveal() clears it atomically with showing the live GL child --
 * so there is no dark gap.  Multiple apps opened during one cold boot each get
 * their own frame (cascaded so they do not sit exactly on top of each other). */
static bool p0_loading_create(const std::string& pkg, const std::wstring& title, const std::string& icon)
{
    if (pkg.empty()) return false;
    if (P0AppFrame* existing = p0_appframe_find(pkg)) {
        return existing->frame != nullptr;  /* already created (env or earlier request) */
    }
    P0AppFrame* af = p0_appframe_ensure(pkg, 1, -1);
    if (!af || !af->frame) return false;
    af->slot = -1; /* not bound to any screen yet */
    af->loading = true;
    af->hasApp = true;
    std::wstring wt = title.empty() ? p0ctl_u8_to_wide(pkg) : title;
    wcsncpy_s(af->title, wt.c_str(), _TRUNCATE);
    SetWindowTextW(af->frame, wt.c_str());
    p0_appframe_apply_icon(af, icon.c_str());
    /* p0_appframe_ensure already applied remembered/default geometry
     * (position + portrait size); loading must not re-center and discard
     * the saved position. */
    RECT wr{};
    if (!GetWindowRect(af->frame, &wr)) {
        RECT wa{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        wr.left = wa.left + ((wa.right - wa.left) - af->frameW) / 2;
        wr.top = wa.top + ((wa.bottom - wa.top) - af->frameH) / 2;
        wr.right = wr.left + af->frameW;
        wr.bottom = wr.top + af->frameH;
    }
    const int x = wr.left;
    const int y = wr.top;
    af->loadStartTick = GetTickCount64();
    /* Position while still hidden, then show + paint synchronously so the
     * very first composited frame is already the complete loading screen
     * (no blank first frame). */
    SetWindowPos(af->frame, HWND_TOP, x, y, af->frameW, af->frameH, SWP_NOACTIVATE | SWP_NOREDRAW);
    InvalidateRect(af->frame, nullptr, FALSE);
    ShowWindow(af->frame, SW_SHOW);
    UpdateWindow(af->frame);
    SetForegroundWindow(af->frame);
    SetTimer(af->frame, 0xA005, 16, nullptr);
    LOGF("[p0-appframe] loading shown pkg=%s hwnd=%p title=%ls icon=%s at=(%d,%d)\n", pkg.c_str(),
         (void*)af->frame, wt.c_str(), icon.c_str(), x, y);
    return true;
}

/* P0_LOADING_* (set by the manager for a cold shortcut launch): create the
 * first app's loading frame from the environment.  p0mgr writes these with
 * SetEnvironmentVariableW; reading them through narrow getenv() converts to
 * the ANSI code page (GBK) and then decoding as UTF-8 garbles Chinese titles.
 * Read wide and pass the title straight through as UTF-16. */
static std::wstring p0ctl_get_env_w(const wchar_t* name)
{
    DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    if (n == 0) return std::wstring();
    std::wstring s(n, L'\0');
    DWORD got = GetEnvironmentVariableW(name, s.data(), n);
    if (got == 0 || got >= n) return std::wstring();
    s.resize(got);
    return s;
}
static void p0_loading_create_from_env()
{
    const std::wstring pkgW = p0ctl_get_env_w(L"P0_LOADING_PKG");
    if (pkgW.empty()) return;
    const std::wstring titleW = p0ctl_get_env_w(L"P0_LOADING_TITLE");
    const std::wstring iconW = p0ctl_get_env_w(L"P0_LOADING_ICON");
    p0_loading_create(p0ctl_wide_to_u8(pkgW), titleW, p0ctl_wide_to_u8(iconW));
}

/* Shared fixed-mask body: blank theme background + centered app icon.
 * Used by freeze-mask, held reveals in mask mode, and H3 drag resize mask. */
static void p0_paint_mask_body(P0AppFrame* af, HDC dc, const RECT& body, int dpi)
{
    HBRUSH mb = CreateSolidBrush(p0_caption_dark() ? RGB(0x20, 0x20, 0x20) : RGB(0xF3, 0xF3, 0xF3));
    FillRect(dc, &body, mb);
    DeleteObject(mb);
    if (af->icon || af->iconBig) {
        const int bw = body.right - body.left;
        const int bh = body.bottom - body.top;
        int sz = MulDiv(128, dpi, 96);
        if (sz > bw / 3) sz = bw / 3;
        if (sz > bh / 3) sz = bh / 3;
        if (sz < 24) sz = 24;
        const int ix = body.left + (bw - sz) / 2;
        const int iy = body.top + (bh - sz) / 2;
        SetStretchBltMode(dc, HALFTONE);
        SetBrushOrgEx(dc, 0, 0, nullptr);
        DrawIconEx(dc, ix, iy, af->iconBig ? af->iconBig : af->icon, sz, sz, 0, nullptr, DI_NORMAL);
    }
}

static LRESULT CALLBACK p0_appframe_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_NCCALCSIZE) {
        if (wp) {
            /* Zero non-client: keep the proposed NEW window rect in
             * rgrc[0] (do not copy the old rect from rgrc[1]). */
            return 0;
        }
        return 0;
    }
    auto* af = (P0AppFrame*)GetWindowLongPtr(h, GWLP_USERDATA);
    if (!af) return DefWindowProcW(h, msg, wp, lp);
    const int slot = af->slot;
    const int capH = af->capH > 0 ? af->capH : 36;
    const int btnW = af->btnW > 0 ? af->btnW : 45;
    const int dpi = af->dpi > 0 ? af->dpi : 96;
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_SHOWWINDOW:
        if (!wp) p0_suspend_multi_surface(af->glChild, "app-hide");
        else if (!IsIconic(h)) p0_schedule_repaint(h);
        break;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        RECT cr{};
        GetClientRect(h, &cr);
        const int W = cr.right - cr.left;
        const int H = cr.bottom - cr.top;
        if (W <= 0 || H <= 0) {
            EndPaint(h, &ps);
            return 0;
        }
        /* Flicker fix: paint into the offscreen DIB, then copy the dirty
         * region in one BitBlt. Direct GDI painting on the DWM surface let
         * the compositor sample intermediate states (bg filled, icon/text/
         * bar not yet drawn) -> sporadic loading-screen flicker. */
        const bool childShown = af->glChild && IsWindow(af->glChild) && IsWindowVisible(af->glChild);
        const bool bodyMode = af->loading || af->resizeMask || af->frozen || af->revealPending || !childShown;
        HDC bdc = p0_frame_backbuf(af, W, H);
        HDC dc = bdc ? bdc : ps.hdc;
        p0_paint_caption_ex(h, af->title, L"", af->icon, af->hasApp, capH, btnW, dpi, af->ui, dc);
        if (af->loading) {
            RECT body{0, capH, W, H};
            p0_paint_loading(af, dc, body, dpi);
        } else if (af->resizeMask) {
            RECT body{0, capH, W, H};
            p0_paint_mask_body(af, dc, body, dpi);
        } else if (af->frozen || af->revealPending) {
            RECT body{0, capH, W, H};
            if (af->maskFrozen || (af->revealPending && g_freezeMaskMode)) {
                /* task 1: fixed mask = blank background + centered app icon
                 * (reuses the caption HICON cached by SET_APP). No BMP.
                 * burst fix: bind() resets maskFrozen and mask mode has no
                 * frozen BMP, so the held-reveal window used to fall through
                 * to the dark placeholder fill (8 solid #282828 frames,
                 * ~0.32s, verified by rotation burst). In mask mode the
                 * reveal hold must paint the same mask, never the dark fill. */
                p0_paint_mask_body(af, dc, body, dpi);
            } else if (af->bmp) {
                HDC mem = CreateCompatibleDC(dc);
                HGDIOBJ ob = SelectObject(mem, af->bmp);
                BITMAP bm{};
                GetObjectW(af->bmp, sizeof(bm), &bm);
                const int bw = body.right - body.left;
                const int bh = body.bottom - body.top;
                /* Keep the frozen capture aspect on a free-resized window. */
                int dw = bw, dh = bh;
                if (bm.bmWidth > 0 && bm.bmHeight > 0 && bw > 0 && bh > 0) {
                    if ((long long)bw * bm.bmHeight > (long long)bh * bm.bmWidth) {
                        dw = (int)((long long)bh * bm.bmWidth / bm.bmHeight);
                    } else {
                        dh = (int)((long long)bw * bm.bmHeight / bm.bmWidth);
                    }
                    if (dw < 1) dw = 1;
                    if (dh < 1) dh = 1;
                }
                const int dx = body.left + (bw - dw) / 2;
                const int dy = body.top + (bh - dh) / 2;
                if (dw != bw || dh != bh) {
                    HBRUSH kb = CreateSolidBrush(RGB(0x05, 0x05, 0x0c));
                    FillRect(dc, &body, kb);
                    DeleteObject(kb);
                }
                SetStretchBltMode(dc, HALFTONE);
                StretchBlt(dc, dx, dy, dw, dh, mem, 0, 0, bm.bmWidth, bm.bmHeight, SRCCOPY);
                SelectObject(mem, ob);
                DeleteDC(mem);
            } else {
                HBRUSH b = CreateSolidBrush(RGB(0x28, 0x28, 0x28));
                FillRect(dc, &body, b);
                DeleteObject(b);
            }
        } else if (bodyMode) {
            /* No live child on screen (e.g. just after clear): draw the
             * mask instead of leaving stale pixels in the body. */
            RECT body{0, capH, W, H};
            p0_paint_mask_body(af, dc, body, dpi);
        }
        if (bdc) {
            RECT src = ps.rcPaint;
            if (!bodyMode && src.bottom > capH) src.bottom = capH; /* never blit over the live child */
            if (src.right > src.left && src.bottom > src.top) {
                BitBlt(ps.hdc, src.left, src.top, src.right - src.left, src.bottom - src.top, bdc, src.left,
                       src.top, SRCCOPY);
            }
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_NCHITTEST: {
        POINT pt = {(int)(short)LOWORD((uintptr_t)lp), (int)(short)HIWORD((uintptr_t)lp)};
        ScreenToClient(h, &pt);
        RECT ccr{};
        GetClientRect(h, &ccr);
        if (pt.y >= 0 && pt.y < capH && p0_caption_btn_at(capH, btnW, pt.x, pt.y, ccr.right)) return HTCLIENT;
        const LRESULT resizeHt = p0_resize_hittest(slot, pt.x, pt.y, ccr.right, ccr.bottom);
        if (resizeHt) return resizeHt;
        if (pt.y >= 0 && pt.y < capH) return HTCAPTION;
        return HTCLIENT;
    }
    case WM_NCLBUTTONDBLCLK: {
        /* Native caption double-click on our zero-NC frame: toggle maximize/restore. */
        POINT pt = {(int)(short)LOWORD((uintptr_t)lp), (int)(short)HIWORD((uintptr_t)lp)};
        ScreenToClient(h, &pt);
        RECT ccr{};
        GetClientRect(h, &ccr);
        if (pt.y >= 0 && pt.y < capH && !p0_caption_btn_at(capH, btnW, pt.x, pt.y, ccr.right)) {
            ShowWindow(h, IsZoomed(h) ? SW_RESTORE : SW_MAXIMIZE);
            return 0;
        }
        break;
    }
    case WM_LBUTTONDBLCLK: {
        POINT pt = {(int)(short)LOWORD((uintptr_t)lp), (int)(short)HIWORD((uintptr_t)lp)};
        RECT ccr{};
        GetClientRect(h, &ccr);
        if (pt.y >= 0 && pt.y < capH && !p0_caption_btn_at(capH, btnW, pt.x, pt.y, ccr.right)) {
            ShowWindow(h, IsZoomed(h) ? SW_RESTORE : SW_MAXIMIZE);
            return 0;
        }
        break;
    }
    case WM_APP + 10:
        ShowWindow(h, IsZoomed(h) ? SW_RESTORE : SW_MAXIMIZE);
        return 0;
    case WM_ENTERSIZEMOVE:
        af->inSizeMove = true;
        /* Mask starts on the first WM_SIZE within the modal loop: a drag
         * that actually changes size shows the mask; a click on the caption
         * with no resize never flashes it. */
        return 0;
    case WM_EXITSIZEMOVE: {
        af->inSizeMove = false;
        if (!IsZoomed(h)) {
            af->userSized = true;
            af->userGeom = true;
        }
        bool notified = false;
        if (af->resizeMask) af->resizeExitTick = GetTickCount64();
        if (slot > 0 && af->hasApp && af->contentW >= 320 && af->contentH >= 240)
            notified = p0ctl_notify_app_resized(af, af->contentW, af->contentH);
        if (af->resizeMask && !notified) {
            /* No logical size change (click-like drag) or nothing to commit:
             * release the mask right away. */
            p0_appframe_resize_mask_clear(af, true, "no-size-change");
        }
        /* Persist user move/resize only after the modal loop commits it. */
        p0_appframe_save_geom(af);
        LOGF("[p0-freewin] exit-size pkg=%s frame=%dx%d content=%dx%d userSized=%d\n",
             af->pkg.c_str(), af->frameW, af->frameH, af->contentW, af->contentH,
             af->userSized ? 1 : 0);
        return 0;
    }
    case WM_SIZING: {
        RECT* r = (RECT*)lp;
        const int minW = 320;
        const int minH = 240 + capH;
        if (r) {
            if (r->right - r->left < minW) r->right = r->left + minW;
            if (r->bottom - r->top < minH) r->bottom = r->top + minH;
        }
        break;
    }
    case WM_LBUTTONDOWN: {
        POINT pt = {(int)(short)LOWORD((uintptr_t)lp), (int)(short)HIWORD((uintptr_t)lp)};
        if (pt.y >= 0 && pt.y < capH) {
            p0_caption_button_down_ex(h, capH, btnW, af->ui, af->hasApp, pt);
            /* Back button: down_ex already sent evdev KEY_BACK to the guest;
             * also tell the manager (p0ctl event BACK_KEY) so reconcile can
             * tell "user pressed back to exit" from a transient top gap. */
            if (af->ui.pressed == 1 && af->hasApp) p0ctl_notify_app_event(af, "BACK_KEY");
        } else if (af->frozen) {
            /* Frozen window body click = thaw request (the gesture the old
             * manager snapshot windows had). Manager relaunches the app;
             * it rebinds live in this same frame. During a switch the
             * slot is gated: swallow instead of thaw-bouncing (§36). */
            if (!p0_slot_input_gated(slot)) {
                KillTimer(h, 0xA001);
                p0ctl_notify_app_event(af, "SNAPSHOT_CLICK");
            }
        } else if (af->glChild && IsWindow(af->glChild)) {
            /* The main GL subwindow is hit-test transparent, so clicks on
             * the content area land HERE, not on the child. Forward them
             * with frame-client coords converted to child-client coords
             * (y minus caption height) or the guest taps 56px low.
             * Gated during switches: the guest display may still show
             * the previous app (§36). */
            if (!p0_slot_input_gated(slot)) {
                POINT cpt = pt;
                cpt.y -= capH;
                af->strokeActive = true;
                PostMessageW(af->glChild, msg, wp, MAKELPARAM((short)cpt.x, (short)cpt.y));
            }
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        POINT pt = {(int)(short)LOWORD((uintptr_t)lp), (int)(short)HIWORD((uintptr_t)lp)};
        if (af->ui.pressed) {
            p0_caption_button_up_ex(h, capH, btnW, af->ui, af->hasApp, pt);
        } else if (!af->frozen && af->glChild && IsWindow(af->glChild) &&
                   (!p0_slot_input_gated(slot) || af->strokeActive)) {
            /* Stroke end is always forwarded, even if the gate armed
             * mid-stroke, so the guest never sees a stuck pointer. */
            POINT cpt = pt;
            cpt.y -= capH;
            af->strokeActive = false;
            PostMessageW(af->glChild, msg, wp, MAKELPARAM((short)cpt.x, (short)cpt.y));
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT pt = {(int)(short)LOWORD((uintptr_t)lp), (int)(short)HIWORD((uintptr_t)lp)};
        if (pt.y >= 0 && pt.y < capH) {
            p0_caption_mouse_move_ex(h, capH, btnW, af->ui, pt);
        } else if (!af->frozen && af->glChild && IsWindow(af->glChild) && (wp & MK_LBUTTON) &&
                   !p0_slot_input_gated(slot)) {
            POINT cpt = pt;
            cpt.y -= capH;
            PostMessageW(af->glChild, msg, wp, MAKELPARAM((short)cpt.x, (short)cpt.y));
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        p0_caption_mouse_leave_ex(h, capH, btnW, af->ui);
        break;
    case WM_APP + 9:
        p0_appframe_reveal(af, "msg");
        return 0;
    case WM_ACTIVATE:
        /* Thaw on SUSTAINED foreground activation of THIS window
         * (taskbar / Alt-Tab): arm an 800ms timer; deactivation cancels
         * it. Swap sequences bounce activation through this frame for
         * only a few ms, which this filters out (the earlier instant
         * version ping-ponged). The 1.5s freeze/bind guard additionally
         * covers slow swaps.
         * §37: per-window WM_ACTIVATE, not WM_ACTIVATEAPP -- the latter
         * is process-wide, so activating any QEMU window armed timers
         * on EVERY frozen frame; combined with freeze()s activating
         * ShowWindow stealing foreground mid-thaw, siblings cascaded
         * to the front when one window was clicked. */
        if ((wp == WA_ACTIVE || wp == 2 /* WA_CLICKACTIVATE */) && af->frozen) {
            SetTimer(h, 0xA001, 800, nullptr);
        } else if (wp == WA_INACTIVE) {
            KillTimer(h, 0xA001);
        }
        break;
    case WM_TIMER:
        if (wp == 0xA005) { /* task 2: loading pill animation (invalidates only the bar band) */
            if (af->loading) {
                RECT cr{};
                GetClientRect(h, &cr);
                RECT band = p0_loading_band_rect(cr, capH, dpi);
                InvalidateRect(h, &band, FALSE);
            } else {
                KillTimer(h, 0xA005);
            }
            return 0;
        }
        if (wp == 0xA003) { /* §39 reveal-margin timer */
            KillTimer(h, 0xA003);
            p0_appframe_reveal(af, "timer+100");
            return 0;
        }
        if (wp == 0xA002) {
            KillTimer(h, 0xA002);
            if ((af->holdReveal || af->revealAwaitContent) && GetTickCount64() - af->lastBindTick < 12000) { /* §47: was 4000 -- fired mid-startup-retry (§45) revealing the previous app; §48: content gate also holds the safety reveal (its "timer" bypass is the 12s last resort) */
                /* Manager reveal still pending; re-arm as a safety net
                 * so a dead manager cannot leave the window dark. */
                SetTimer(h, 0xA002, 450, nullptr);
            } else {
                af->holdReveal = false;
                p0_appframe_reveal(af, "timer");
            }
            return 0;
        }
        if (wp == 0xA007) {
            KillTimer(h, 0xA007);
            p0_repaint_multi_surface(af->glChild, "app-show");
            return 0;
        }
        if (wp == 0xA006) {
            /* H3 drag mask release gate + no-manager fallback. */
            if (!af->resizeMask) {
                KillTimer(h, 0xA006);
                return 0;
            }
            const ULONGLONG now = GetTickCount64();
            if (!af->resizeReleasePending) {
                if (af->resizeExitTick && now - af->resizeExitTick >= 5000) {
                    p0_appframe_resize_mask_clear(af, true, "fallback");
                } else {
                    SetTimer(h, 0xA006, 100, nullptr);
                }
                return 0;
            }
            const unsigned paints =
                p0_slot_valid(slot) ? g_p0SlotPaintSeq[slot].load() - af->resizePaintBase : 0;
            if (now >= af->resizeReleaseMinTick &&
                (paints >= 2 || now - af->resizeReleaseArmTick >= 1000)) {
                char why[64];
                _snprintf_s(why, sizeof(why), _TRUNCATE, paints >= 2 ? "commit+paints" : "commit+timeout");
                p0_appframe_resize_mask_clear(af, true, why);
            } else {
                SetTimer(h, 0xA006, 25, nullptr);
            }
            return 0;
        }
        if (wp == 0xA001) {
            KillTimer(h, 0xA001);
            ULONGLONG now = GetTickCount64();
            if (af->frozen && GetForegroundWindow() == h && now - af->lastFreezeTick > 1500 &&
                now - af->lastBindTick > 1500 && !p0_slot_input_gated(slot))
                p0ctl_notify_app_event(af, "SNAPSHOT_CLICK");
            return 0;
        }
        break;
    case WM_SIZE:
        /* Report iconify/restore so the manager can power the guest display
         * off while minimized (no compositor/GPU/present work for a hidden
         * window) and power it back on immediately on restore. */
        {
            const bool nowMin = IsIconic(h) != FALSE;
            if (nowMin != af->minimized) {
                af->minimized = nowMin;
                if (nowMin) {
                    p0_suspend_multi_surface(af->glChild, "app-min");
                } else {
                    p0_schedule_repaint(h);
                }
                if (af->hasApp && af->dispGuest >= 0)
                    p0ctl_notify_app_event(af, nowMin ? "APP_MINIMIZED" : "APP_RESTORED");
            }
            if (nowMin) break;
        }
        {
            RECT cr{};
            GetClientRect(h, &cr);
            const int W = cr.right - cr.left;
            const int H = cr.bottom - cr.top;
            const int minW = 320;
            const int minH = 240 + capH;
            if (W < minW || H < minH) {
                /* Repair a poisoned client rect (iconic restore / bad NCCALCSIZE):
                 * never accept the degenerate size as the user geometry. */
                if (af->frameW >= minW && af->frameH >= minH &&
                    (W != af->frameW || H != af->frameH))
                    SetWindowPos(h, nullptr, 0, 0, af->frameW, af->frameH,
                                 SWP_NOMOVE | SWP_NOZORDER | SWP_FRAMECHANGED);
                break;
            }
            if (W == af->frameW && H == af->frameH) break;
            const bool nowMax = IsZoomed(h) != FALSE;
            const bool wasMax = af->maximized;
            af->maximized = nowMax;
            if (nowMax && !wasMax) {
                /* Maximize: fit the monitor work area, remember restore size. */
            } else if (!nowMax) {
                if (W != af->lastNormalW || H != af->lastNormalH) af->userSized = true;
            }
            if (af->inSizeMove) p0_appframe_resize_mask_begin(af);
            p0_appframe_apply_size(af, W, H);
            if (!af->inSizeMove && slot > 0 && af->hasApp && (af->userSized || af->maximized) &&
                af->contentW >= 320 && af->contentH >= 240)
                p0ctl_notify_app_resized(af, af->contentW, af->contentH);
            LOGF("[p0-freewin] WM_SIZE pkg=%s frame=%dx%d content=%dx%d userSized=%d max=%d\n",
                 af->pkg.c_str(), af->frameW, af->frameH, af->contentW, af->contentH,
                 af->userSized ? 1 : 0, af->maximized ? 1 : 0);
        }
        break;
    case WM_CLOSE:
        /* Same window keeps its identity: hide + tell the manager (which
         * force-stops and clears). The frame object lives on. */
        p0_appframe_save_geom(af);
        p0ctl_notify_close_app(af);
        p0_release_multi_surface(af->glChild, "app-close");
        ShowWindow(h, SW_HIDE);
        return 0;
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
    case WM_IME_ENDCOMPOSITION: {
        /* The app frame is the focused top-level HWND (content clicks are
         * forwarded to the hit-test-transparent glChild), so Windows IME
         * composition messages arrive here with this frame's HIMC.  Handle
         * HostIME on the frame first; only forward when HostIME is not
         * active (e.g. fallback path).  Forwarding blindly made the child
         * read an empty HIMC, so host Chinese IME commits were lost. */
        if (p0_slot_input_gated(slot)) return 0; /* §36 switch gate */
        if (p0_hostime_on_ime(h, msg, wp, lp)) return 0;
        if (af->glChild && IsWindow(af->glChild)) PostMessageW(af->glChild, msg, wp, lp);
        return 0;
    }
    case WM_KEYDOWN:
    case WM_KEYUP: {
        if (p0_hostime_is_composing(h)) return 0;
        if (p0_slot_input_gated(slot)) return 0; /* §36 switch gate */
        if (af->glChild && IsWindow(af->glChild)) PostMessageW(af->glChild, msg, wp, lp);
        return 0;
    }
    case WM_MOUSEWHEEL: {
        if (p0_slot_input_gated(slot)) return 0; /* §36 switch gate */
        if (af->glChild && IsWindow(af->glChild)) PostMessageW(af->glChild, msg, wp, lp);
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (lp && _wcsicmp((const wchar_t*)lp, L"ImmersiveColorSet") == 0) InvalidateRect(h, nullptr, FALSE);
        break;
    case WM_SYSCOMMAND:
        /* Allow SC_MAXIMIZE / SC_RESTORE / SC_SIZE (free-size frames). */
        break;
    case WM_GETMINMAXINFO: {
        auto* mmi = (MINMAXINFO*)lp;
        HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (mon && GetMonitorInfoW(mon, &mi)) {
            const int workW = mi.rcWork.right - mi.rcWork.left;
            const int workH = mi.rcWork.bottom - mi.rcWork.top;
            mmi->ptMaxPosition.x = mi.rcWork.left - mi.rcMonitor.left;
            mmi->ptMaxPosition.y = mi.rcWork.top - mi.rcMonitor.top;
            mmi->ptMaxSize.x = workW > 0 ? workW : 1280;
            mmi->ptMaxSize.y = workH > 0 ? workH : 720;
            mmi->ptMaxTrackSize.x = mmi->ptMaxSize.x;
            mmi->ptMaxTrackSize.y = mmi->ptMaxSize.y;
        } else {
            mmi->ptMaxTrackSize.x = 4096;
            mmi->ptMaxTrackSize.y = 4096;
        }
        mmi->ptMinTrackSize.x = 320;
        mmi->ptMinTrackSize.y = 240 + capH;
        break;
    }
    case WM_DESTROY:
        LOGF("[p0-appframe] WARNING app frame WM_DESTROY pkg=%s (frames must persist)\n", af->pkg.c_str());
        if (af->backDc) {
            DeleteDC(af->backDc);
            af->backDc = nullptr;
        }
        if (af->backBmp) {
            DeleteObject(af->backBmp);
            af->backBmp = nullptr;
        }
        af->backW = af->backH = 0;
        break;
    default:
        break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* Post-thread side of window creation: return the display's HWND if ready,
 * otherwise queue exactly one UI-thread creation (pending flag) and return
 * nullptr -- this frame's paint for that display is simply skipped.  No
 * synchronous wait, no cross-thread CreateWindowEx, no duplicate windows. */
static HWND p0_multi_lookup_or_queue(uint32_t displayId, uint32_t poseW, uint32_t poseH,
                                     uint32_t w, uint32_t h)
{
    HWND oldHwnd = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_multiMx);
        for (P0MultiWin& e : g_multiWins) {
            if (e.displayId != displayId) continue;
            if (e.hwnd && IsWindow(e.hwnd) && e.w == w && e.h == h) {
                e.poseW = poseW;
                e.poseH = poseH;
                return e.hwnd;
            }
            if (e.pending && e.w == w && e.h == h) {
                e.poseW = poseW;
                e.poseH = poseH;
                return nullptr;
            }
            oldHwnd = e.hwnd;
            e.hwnd = nullptr;
            e.w = w;
            e.h = h;
            e.poseW = poseW;
            e.poseH = poseH;
            e.pending = true;
            break;
        }
        if (!oldHwnd) {
            bool queued = false;
            for (const P0MultiWin& e : g_multiWins) {
                if (e.displayId == displayId) { queued = true; break; }
            }
            if (!queued) {
                P0MultiWin e;
                e.displayId = displayId;
                e.w = w;
                e.h = h;
                e.poseW = poseW;
                e.poseH = poseH;
                e.pending = true;
                g_multiWins.push_back(e);
            }
        }
    }
    P0MultiCreateTask* t = new P0MultiCreateTask();
    t->displayId = displayId;
    t->w = w;
    t->h = h;
    t->oldHwnd = oldHwnd;
    LOGF("[p0-multi] queue create display=%u %ux%u old=%p\n",
         displayId, w, h, (void*)oldHwnd);
    p0_post_ui(p0_multi_create_win, t);
    return nullptr;
}

/* P0 actual on-screen present accounting for external displays (P0_PRESENT_LOG).
 * DisplayGl::post logs disp=0 itself; external displays are painted here via
 * g_p0PaintMulti -> eglSwapBuffers, so counting only DisplayGl::post misses
 * (or mixes) external screens.  One line per active display per second:
 *   [p0-present] disp=6 guest=2 presents/s=120.0 gap_avg=8.33ms ...
 * `presents/s` is real host swaps completed (ok != 0 and window visible),
 * not guest-side frame counts. */
struct P0PresDisp {
    uint64_t total = 0;
    uint64_t prev = 0;
    long long gapSumNs = 0;
    uint64_t gapCnt = 0;
    long long lastNs = 0;
    long long paintSumUs = 0;
    long long paintMaxUs = 0;
    uint64_t paintCnt = 0;
};
static std::mutex g_p0PresMx;
static std::map<uint32_t, P0PresDisp> g_p0Pres;
static std::atomic<bool> g_p0PresThreadStarted{false};

static bool p0_present_log_on()
{
    static const bool on = getenv("P0_PRESENT_LOG") != nullptr;
    return on;
}

static uint32_t p0_present_guest_disp(uint32_t hostDisp)
{
    const int slot = p0_slot_of_gfx((int)hostDisp);
    if (p0_slot_valid(slot)) return (uint32_t)kP0SlotGuest[slot];
    return hostDisp;
}

static void p0_present_disp_thread()
{
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        struct Row {
            uint32_t disp, guest;
            double rate, gapMs, paintAvgUs;
            long long paintMaxUs;
            uint64_t total;
        };
        std::vector<Row> rows;
        {
            std::lock_guard<std::mutex> lk(g_p0PresMx);
            for (auto& kv : g_p0Pres) {
                P0PresDisp& s = kv.second;
                Row r{};
                r.disp = kv.first;
                r.guest = p0_present_guest_disp(kv.first);
                r.rate = (double)(s.total - s.prev);
                s.prev = s.total;
                r.gapMs = s.gapCnt ? (double)s.gapSumNs / (double)s.gapCnt / 1e6 : 0.0;
                r.paintAvgUs = s.paintCnt ? (double)s.paintSumUs / (double)s.paintCnt : 0.0;
                r.paintMaxUs = s.paintMaxUs;
                r.total = s.total;
                s.gapSumNs = 0;
                s.gapCnt = 0;
                s.paintSumUs = 0;
                s.paintMaxUs = 0;
                s.paintCnt = 0;
                rows.push_back(r);
            }
        }
        for (const Row& r : rows) {
            fprintf(stderr,
                    "[p0-present] disp=%u guest=%u presents/s=%.1f gap_avg=%.2fms "
                    "swap_avg=%.1fus swap_max=%lldus total=%llu\n",
                    r.disp, r.guest, r.rate, r.gapMs, r.paintAvgUs, r.paintMaxUs, r.total);
        }
        if (!rows.empty()) fflush(stderr);
    }
}

static void p0_present_disp_tick(uint32_t displayId, long long paintUs)
{
    if (!p0_present_log_on()) return;
    auto nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                     std::chrono::steady_clock::now().time_since_epoch())
                     .count();
    {
        std::lock_guard<std::mutex> lk(g_p0PresMx);
        P0PresDisp& s = g_p0Pres[displayId];
        s.total++;
        if (s.lastNs && nowNs > s.lastNs && (nowNs - s.lastNs) < 100 * 1000LL * 1000LL) {
            s.gapSumNs += (nowNs - s.lastNs);
            s.gapCnt++;
        }
        s.lastNs = nowNs;
        s.paintSumUs += paintUs;
        s.paintCnt++;
        if (paintUs > s.paintMaxUs) s.paintMaxUs = paintUs;
    }
    if (!g_p0PresThreadStarted.exchange(true)) {
        std::thread(p0_present_disp_thread).detach();
    }
}

static bool p0_paint_multi_display(uint32_t displayId, uint32_t cbHandle)
{
    auto p0t0 = std::chrono::steady_clock::now();
    if (displayId == 0 || cbHandle == 0) return false;
    static const bool multiPaint = p0EnvFlag("P0_MULTI_PAINT");
    if (!multiPaint) return false;
    uint32_t w = 0, h = 0;
    if (displayId == 90) {
        /* Mirror pseudo-display: same creation/paint path as the real
         * external displays, source is the main display's color buffer
         * (fed per main post when P0_MIRROR_MAIN=1). */
        w = (uint32_t)g_dispW;
        h = (uint32_t)g_dispH;
    } else if (g_dispOpsSet && g_dispOps.get_display_pose) {
        int32_t px = 0, py = 0;
        uint32_t pw = 0, ph = 0;
        const int r = g_dispOps.get_display_pose(displayId, &px, &py, &pw, &ph);
        if (r == 0 && pw >= 16 && pw <= 4096 && ph >= 16 && ph <= 4096) {
            w = pw; h = ph;
        }
    }
    if (!w || !h) {
        /* No sane pose -> not a real physical display (observed: host ids
         * 2 with pose 3670072x0, 6 developer-range).  Never invent a size
         * and never build a window for it; skipping is throttled in the log. */
        static std::atomic<uint64_t> s_skip{0};
        const uint64_t n = s_skip.fetch_add(1) + 1;
        if (n == 1 || (n % 600) == 0) {
            LOGF("[p0-multi] skip display=%u cb=%u no sane pose n=%llu\n",
                 displayId, cbHandle, (unsigned long long)n);
        }
        return false;
    }
    {
        static std::atomic<uint64_t> s_enter{0};
        const uint64_t n = s_enter.fetch_add(1) + 1;
        if (n == 1 || (n % 600) == 0) {
            LOGF("[p0-multi] enter display=%u cb=%u pose=%ux%u n=%llu\n",
                 displayId, cbHandle, w, h, (unsigned long long)n);
        }
    }
    HWND hwnd = nullptr;
    uint32_t hostW = w, hostH = h;
    int hostRot = 0;
    {
        const int rslot = p0_slot_of_gfx((int)displayId);
        if (p0_slot_valid(rslot)) {
            hostRot = p0_guest_to_host_visual_rot(g_guestRot[rslot].load());
            if (hostRot & 1) {
                hostW = h;
                hostH = w;
            }
            /* Free-size frame: the GL child's current client size is the
             * target size (gfxstream letterboxes the pose frame in it), so
             * the paint glue must not recreate the child back to pose size. */
            std::lock_guard<std::mutex> lk(g_multiMx);
            for (const P0MultiWin& e : g_multiWins) {
                if (e.displayId == displayId && e.userSized && e.w >= 16 && e.h >= 16) {
                    hostW = e.w;
                    hostH = e.h;
                    break;
                }
            }
        }
    }
    /* Pool/child windows are sized for the HOST content (e.g. 720x1280 for
     * a portrait-adapted app); w,h above stay the guest physical pose. */
    hwnd = p0_multi_lookup_or_queue(displayId, w, h, hostW, hostH);
    if (!hwnd) return false;  /* creation queued on UI thread; skip this frame */
    if (!g_p0PaintMulti) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            LOGF("[p0-multi] DLL export stream_renderer_p0_paint_multi_display missing (old DLL)\n");
        }
        return false;
    }
    /* Never paint an iconified/hidden app frame: the swap would be thrown
     * away by DWM while still costing a full guest-texture draw + swap. */
    {
        HWND parent = GetParent(hwnd);
        if (parent && GetParent(parent) == nullptr && (IsIconic(parent) || !IsWindowVisible(parent))) {
            return false;
        }
    }
    auto p0t1 = std::chrono::steady_clock::now();
    const int ok = g_p0PaintMulti((void*)hwnd, cbHandle, hostRot, (int)hostW, (int)hostH);
    auto p0t2 = std::chrono::steady_clock::now();
    /* Actual on-screen accounting: only successful visible-window swaps count. */
    if (ok != 0 && IsWindowVisible(hwnd)) {
        long long paintUs = (long long)std::chrono::duration_cast<std::chrono::microseconds>(
                                p0t2 - p0t1)
                                .count();
        p0_present_disp_tick(displayId, paintUs);
    }
    uint64_t n = 0;
    {
        std::lock_guard<std::mutex> lk(g_multiMx);
        for (P0MultiWin& e : g_multiWins) {
            if (e.displayId == displayId && e.hwnd == hwnd) { n = ++e.paints; break; }
        }
    }
    {
        static const bool s_presTiming = getenv("P0_PRESENT_TIMING") != nullptr;
        if (s_presTiming && displayId == 7) {
            long long tms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                p0t0.time_since_epoch()).count();
            long long preUs = (long long)std::chrono::duration_cast<std::chrono::microseconds>(
                p0t1 - p0t0).count();
            long long dllUs = (long long)std::chrono::duration_cast<std::chrono::microseconds>(
                p0t2 - p0t1).count();
            LOGF("[p0-presstage] t=%lld stage=qemu disp=%u pre=%lld dll=%lld\n",
                 tms, displayId, preUs, dllUs);
        }
    }
    if (n == 1 || (n % 600) == 0) {
        LOGF("[p0-multi] paint display=%u cb=%u hwnd=%p ok=%d pose=%ux%u n=%llu\n",
             displayId, cbHandle, (void*)hwnd, ok, w, h, (unsigned long long)n);
    }
    if (ok != 0) {
        const int rslot = p0_slot_of_gfx((int)displayId);
        if (p0_slot_valid(rslot)) g_p0SlotPaintSeq[rslot].fetch_add(1);
        /* Reveal only after the SECOND painted frame post-bind: the first
         * paint after a surface reset can present the clear color (the
         * grey-black flash), the second is real content. The frozen BMP
         * stays up until then (or the 450ms timer, whichever first). */
        if (p0_slot_valid(rslot)) {
            P0AppFrame* raf = g_pendingRevealBySlot[rslot];
            if (raf && raf->revealPending && raf->glChild == hwnd && raf->frame) {
                const int c = ++g_pendingRevealPaints[rslot];
                if (c == 1 || raf->revealOnNextPaint)
                    LOGF("[p0-appframe] paint#%d tick=%llu pkg=%s hold=%d onNext=%d\n", c,
                         (unsigned long long)GetTickCount64(), raf->pkg.c_str(), raf->holdReveal ? 1 : 0,
                         raf->revealOnNextPaint ? 1 : 0);
                /* Held reveals (manager-launched binds) wait for
                 * REVEAL_APP: early paints still show the previous app
                 * because bind precedes am start (§36). */
                /* §48: verify the frame THIS paint just presented --
                 * the capture reads the texture this paint consumed,
                 * on this (post) thread, so presented == captured. */
                if (raf->revealAwaitContent && !raf->holdReveal && !raf->revealContentPassed &&
                    raf->revealEarliestTick && GetTickCount64() >= raf->revealEarliestTick) {
                    ULONGLONG now = GetTickCount64();
                    if (now >= raf->revealContentNextTry) {
                        raf->revealContentNextTry = now + 30;
                        if (p0_reveal_content_ready(raf)) {
                            raf->revealContentPassed = true;
                            LOGF("[p0-appframe] reveal presented-content-ok pkg=%s paint=%d\n",
                                 raf->pkg.c_str(), c);
                        }
                    }
                }
                if (!raf->holdReveal && (c >= 2 || raf->revealOnNextPaint || raf->revealAwaitContent))
                    PostMessageW(raf->frame, WM_APP + 9, 0, 0); /* §48: also kick reveal()'s content gate on every paint (throttled there) */
            }
        }
    }
    return ok != 0;
}

/* 官方 multitouch-port.c 的 OnPostFunc 等价物：guest 每 post 一帧就回调一次，
 * 像素是 RGBA8、ydir=-1（自底向上）。这里落 PPM 到 log/frames/ 作为"上屏"证据。 */
/* P0 诊断：把 aemu 的 sync 实现包一层，确认官方渲染库（DLL）内部是否真的回调到宿主侧。
 * 官方链路：rcTriggerWait -> SyncThread::triggerWait -> doSyncWait(onComplete)
 *          -> gfxstream_sync_timeline_inc(...)（= 我们传进 setSyncDevice 的指针） */
extern "C" {
static uint64_t p0_wrap_create_timeline(void) {
    uint64_t r = goldfish_sync_create_timeline();
    LOGF("[p0-syncop] create_timeline -> 0x%llx\n", (unsigned long long)r);
    return r;
}
static int p0_wrap_create_fence(uint64_t timeline, uint32_t pt) {
    int r = goldfish_sync_create_fence(timeline, pt);
    LOGF("[p0-syncop] create_fence tl=0x%llx -> %d\n", (unsigned long long)timeline, r);
    return r;
}
static void p0_wrap_timeline_inc(uint64_t timeline, uint32_t howmuch) {
    static int n = 0;
    static LARGE_INTEGER t0, freq, tprev;
    static int prevn = 0;
    int k = ++n;
    if (k == 1) { QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&t0); tprev = t0; }
    if (k <= 5 || (k % 50) == 0) {
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        double el = (double)(now.QuadPart - t0.QuadPart) / (double)freq.QuadPart;
        double win = (double)(now.QuadPart - tprev.QuadPart) / (double)freq.QuadPart;
        double rate = win > 0 ? (double)(k - prevn) / win : 0.0;
        LOGF("[p0-syncop] timeline_inc #%d tl=0x%llx n=%u  elapsed=%.1fs rate=%.1f/s\n", k,
             (unsigned long long)timeline, howmuch, el, rate);
        tprev = now; prevn = k;
    }
    goldfish_sync_timeline_inc(timeline, howmuch);
}
static void p0_wrap_destroy_timeline(uint64_t timeline) {
    goldfish_sync_destroy_timeline(timeline);
}
}


/* ---- 实现见文件上方（WM_PAINT 之前）的全局声明 ---- */

static void p0_on_post(void* ctx, uint32_t displayId, int width, int height,
                       int ydir, int format, int type, unsigned char* pixels)
{
    (void)ctx;
    static std::atomic<int> s_frame{0};
    int n = s_frame.fetch_add(1) + 1;
    static const bool postVerbose = p0EnvFlag("P0_POST_VERBOSE");

    /* 多显示：主窗只吃 display 0 的帧。其余 display 的合成结果由
     * paint_multi_display_window() 各自绘制；若放它们进来，会和主屏抢同一块
     * g_postBuf，表现为画面在两块屏之间反复跳（S0-B 实测）。 */
    if (displayId != 0) {
        if (postVerbose) {
            LOGF("[p0-post] skip display=%u %dx%d (not main)\n", displayId, width, height);
        }
        return;
    }

    /* 极简呈现路径：只拷内存 + 通知 UI 线程，不做任何文件 IO（先验证不崩） */
    if (!pixels || width <= 0 || height <= 0 || width > 4096 || height > 4096) return;
    {
        std::lock_guard<std::mutex> lk(g_postMx);
        size_t need = (size_t)width * (size_t)height * 4;
        if (!g_postBuf || g_postW != width || g_postH != height) {
            free(g_postBuf);
            g_postBuf = (unsigned char*)malloc(need);
            g_postW = width; g_postH = height;
        }
        if (g_postBuf) {
            if (ydir >= 0) {
                memcpy(g_postBuf, pixels, need);
            } else {
                for (int y = 0; y < height; ++y)
                    memcpy(g_postBuf + (size_t)y * width * 4,
                           pixels + (size_t)(height - 1 - y) * width * 4,
                           (size_t)width * 4);
            }
        }
    }
    InterlockedIncrement(&g_postSeq);
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP + 2, 0, 0);
    if (!postVerbose) return;

    /* P0_PERF：宿主真正"收到一帧"的时间戳序列，用来和 guest gfxinfo 对齐。
     * 宿主若也是 7 帧/s → 帧到宿主就慢了；宿主 50+ 而 guest 7 → guest 在等同步。 */
    if (getenv("P0_PERF")) {
        static LARGE_INTEGER freq, prev;
        static int buckets[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        static int cnt = 0;
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        if (prev.QuadPart == 0) {
            QueryPerformanceFrequency(&freq);
            prev = now;
        } else {
            double ms = (double)(now.QuadPart - prev.QuadPart) * 1000.0 / (double)freq.QuadPart;
            prev = now;
            int idx = ms < 8 ? 0 : ms < 17 ? 1 : ms < 34 ? 2 : ms < 50 ? 3
                          : ms < 100 ? 4 : ms < 200 ? 5 : ms < 500 ? 6 : 7;
            buckets[idx]++;
            if (++cnt % 20 == 0) {
                LOGF("[p0-perf] post intervals(<8/17/34/50/100/200/500/>500ms) = "
                     "%d/%d/%d/%d/%d/%d/%d/%d\n",
                     buckets[0], buckets[1], buckets[2], buckets[3],
                     buckets[4], buckets[5], buckets[6], buckets[7]);
            }
        }
    }
    LOGF("[p0-post] #%d display=%u %dx%d ydir=%d fmt=0x%x type=0x%x\n",
         n, displayId, width, height, ydir, format, type);
    if (!pixels || width <= 0 || height <= 0) return;
    if (n > 8 && !getenv("P0_POST_ALL")) return;
    const char* dir = getenv("P0_POST_DIR");
    if (!dir || !*dir) { char dirbuf[1024]; snprintf(dirbuf, sizeof(dirbuf), "%s/frames", p0_log_dir()); dir = dirbuf; }
    CreateDirectoryA(dir, nullptr);
    char path[600];
    snprintf(path, sizeof(path), "%s/frame-%04d.ppm", dir, n);
    FILE* f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", width, height);
    for (int y = 0; y < height; ++y) {
        int sy = (ydir >= 0) ? y : (height - 1 - y);
        const unsigned char* row = pixels + (size_t)sy * (size_t)width * 4;
        for (int x = 0; x < width; ++x) {
            unsigned char rgb[3];
            if (format == 0x80E1) {           /* GL_BGRA */
                rgb[0] = row[x*4+2]; rgb[1] = row[x*4+1]; rgb[2] = row[x*4+0];
            } else {                          /* GL_RGBA */
                rgb[0] = row[x*4+0]; rgb[1] = row[x*4+1]; rgb[2] = row[x*4+2];
            }
            fwrite(rgb, 1, 3, f);
        }
    }
    fclose(f);
    LOGF("[p0-post] wrote %s\n", path);
}

/* 单显示模型：display 0 的当前 color buffer */
static uint32_t g_cb[1] = {0};
static uint32_t g_cb_disp = 0;

/* ------------------------------------------------------------------------
 * qemud:adb —— 照官方 AdbGuestPipe：guest 的 adbd 打开 "qemud:adb" 服务，
 * 我们把它和宿主 127.0.0.1:<P0_ADB_PORT> 上的一条 TCP 连接对接起来，
 * 这样宿主的 `adb connect 127.0.0.1:<port>` 就能直接和 adbd 通话。
 * 全部非阻塞 + 在 guest poll 时推进，不额外起线程。
 * --------------------------------------------------------------------- */
#define P0_ADB_DEFAULT_PORT 5560
#define P0_ADB_MAX_RX (256 * 1024)

/* 全局唯一监听口（adbd 只有一个传输） */
static SOCKET gAdbListen = INVALID_SOCKET;

class AdbPipe : public android::AndroidPipe {
public:
    class Service : public android::AndroidPipe::Service {
    public:
        Service() : android::AndroidPipe::Service("qemud:adb") {}
        android::AndroidPipe* create(void* hwPipe, const char* args,
                                     AndroidPipeFlags flags) override {
            LOGF("[p0-adb] qemud:adb create args=%s\n", args ? args : "(null)");
            return new AdbPipe(hwPipe, this);
        }
    };

    AdbPipe(void* hwPipe, Service* service)
        : android::AndroidPipe(hwPipe, service) {
        ensureListen();
        LOGF("[p0-adb] pipe ready (listen=%s)\n",
             gAdbListen != INVALID_SOCKET ? "ok" : "fail");
    }

    ~AdbPipe() override {
        if (mSock != INVALID_SOCKET) {
            closesocket(mSock);
            mSock = INVALID_SOCKET;
        }
    }

    unsigned onGuestPoll() const override {
        auto* self = const_cast<AdbPipe*>(this);
        self->tryAccept();
        self->fillFromHost();
        unsigned ret = PIPE_POLL_OUT;
        if (mRxLen > mRxOff) {
            ret |= PIPE_POLL_IN;
        }
        if (mSock == INVALID_SOCKET) {
            ret |= PIPE_POLL_HUP;
        }
        return ret;
    }

    int onGuestSend(const AndroidPipeBuffer* buffers, int numBuffers,
                    void** newPipePtr) override {
        (void)newPipePtr;
        tryAccept();
        if (mSock == INVALID_SOCKET) {
            return PIPE_ERROR_AGAIN;
        }
        int total = 0;
        for (int n = 0; n < numBuffers; ++n) {
            total += sendAll(buffers[n].data, (int)buffers[n].size);
        }
        return total > 0 ? total : PIPE_ERROR_AGAIN;
    }

    int onGuestRecv(AndroidPipeBuffer* buffers, int numBuffers) override {
        tryAccept();
        if (mSock == INVALID_SOCKET) {
            return PIPE_ERROR_AGAIN;
        }
        if (mRxLen == mRxOff) {
            fillFromHost();
            if (mRxLen == mRxOff) {
                return PIPE_ERROR_AGAIN;
            }
        }
        size_t avail = mRxLen - mRxOff;
        int done = 0;
        for (int n = 0; n < numBuffers && avail > 0; ++n) {
            size_t take = buffers[n].size < avail ? buffers[n].size : avail;
            memcpy(buffers[n].data, mRx + mRxOff, take);
            mRxOff += take;
            avail -= take;
            done += (int)take;
        }
        if (mRxOff == mRxLen) {
            mRxOff = mRxLen = 0;
        }
        return done;
    }

    void onGuestWantWakeOn(int flags) override { (void)flags; }

    void onGuestClose(PipeCloseReason reason) override {
        (void)reason;
        if (mSock != INVALID_SOCKET) {
            closesocket(mSock);
            mSock = INVALID_SOCKET;
        }
    }

private:
    void ensureListen() {
        if (gAdbListen != INVALID_SOCKET) return;
        const char* env = getenv("P0_ADB_PORT");
        const int port = env ? atoi(env) : P0_ADB_DEFAULT_PORT;
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons((u_short)port);
        if (bind(s, (sockaddr*)&a, sizeof(a)) != 0) {
            closesocket(s);
            LOGF("[p0-adb] bind %d failed: %d\n", port, WSAGetLastError());
            return;
        }
        if (listen(s, 1) != 0) {
            closesocket(s);
            return;
        }
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);
        gAdbListen = s;
        LOGF("[p0-adb] listening on 127.0.0.1:%d\n", port);
    }

    void tryAccept() {
        ensureListen();
        if (mSock != INVALID_SOCKET || gAdbListen == INVALID_SOCKET) return;
        SOCKET c = accept(gAdbListen, nullptr, nullptr);
        if (c == INVALID_SOCKET) return;
        u_long nb = 1;
        ioctlsocket(c, FIONBIO, &nb);
        mSock = c;
        LOGF("[p0-adb] adb client connected\n");
    }

    void fillFromHost() {
        if (mSock == INVALID_SOCKET) return;
        if (mRxLen - mRxOff > P0_ADB_MAX_RX / 2) return;
        if (mRxOff > 0 && mRxOff == mRxLen) mRxOff = mRxLen = 0;
        int r = recv(mSock, mRx + mRxLen, (int)(P0_ADB_MAX_RX - mRxLen), 0);
        if (r > 0) {
            mRxLen += (size_t)r;
        } else if (r == 0) {
            closesocket(mSock);
            mSock = INVALID_SOCKET;
        }
    }

    int sendAll(const void* data, int len) {
        const char* p = (const char*)data;
        int sent = 0;
        while (sent < len) {
            int r = send(mSock, p + sent, len - sent, 0);
            if (r <= 0) {
                if (WSAGetLastError() == WSAEWOULDBLOCK) {
                    Sleep(1);
                    continue;
                }
                break;
            }
            sent += r;
        }
        return sent;
    }

    SOCKET mSock = INVALID_SOCKET;
    char mRx[P0_ADB_MAX_RX];
    size_t mRxLen = 0;
    size_t mRxOff = 0;
};


class EmuglPipe : public android::AndroidPipe {
public:
    class Service : public android::AndroidPipe::Service {
    public:
        Service() : android::AndroidPipe::Service("opengles") {}
        AndroidPipe* create(void* hwPipe, const char* args,
                                     AndroidPipeFlags flags) override {
            return createPipe(hwPipe, this, args, flags);
        }
    private:
        static AndroidPipe* createPipe(void* hwPipe, Service* service,
                                                const char* args,
                                                AndroidPipeFlags flags) {
            if (!sRenderer) {
                LOGF("[p0-gfx] opengles pipe open but renderer is null\n");
                return nullptr;
            }
            /* 照官方 OpenglEsPipe::createPipe：把 flags 传进构造函数，
             * virtio-gpu 管道的 context id 由 hwPipe 指针编码得到。 */
            auto pipe = new EmuglPipe(hwPipe, service, flags);
            if (!pipe->mIsWorking) {
                delete pipe;
                return nullptr;
            }
            return pipe;
        }
    };

    EmuglPipe(void* hwPipe, Service* service, AndroidPipeFlags flags)
        : android::AndroidPipe(hwPipe, service) {
        mFlags = flags;
        mIsWorking = true;
        mSendPending.reserve(65536);
        LOGF("[p0-gfx] opengles pipe flags=0x%x hwpipe=%p (0x1=VIRTIO_GPU_BIT)\n",
             (unsigned)(int)flags, hwPipe);
        if (!getenv("P0_GFX_LAZY")) {
            ensureChannel();
            if (!mChannel) return;
        }
        if (getenv("P0_GFX_AUTOPROBE")) {
            unsigned char seq[28] = {
                0x00,0x00,0x00,0x00,
                0x55,0x27,0x00,0x00, 0x10,0x00,0x00,0x00, 0x00,0x04,0x00,0x00, 0x00,0x04,0x00,0x00,
                0x10,0x27,0x00,0x00, 0x08,0x00,0x00,0x00,
            };
            size_t probeLen = getenv("P0_GFX_AUTOPROBE4") ? 4u : 28u;
            int probeDelay = getenv("P0_GFX_AUTOPROBE_DELAY") ? atoi(getenv("P0_GFX_AUTOPROBE_DELAY")) : 0;
            LOGF("[p0-gfx] autoprobe len=%zu delay=%dms\n", probeLen, probeDelay);
            RenderChannelPtr selfCh = mChannel;
            std::thread([selfCh, seq, probeLen, probeDelay]() mutable {
                Sleep(probeDelay);
                ChannelBuffer pb;
                pb.resize_noinit(probeLen);
                memcpy(pb.data(), seq, probeLen);
                auto wr = selfCh->tryWrite(std::move(pb));
                LOGF("[p0-gfx] autoprobe write=%d len=%zu state=%d\n", (int)wr, probeLen, (int)selfCh->state());
                for (int i = 0; i < 40; ++i) {
                    ChannelBuffer out;
                    auto rd = selfCh->tryRead(&out);
                    if (rd == IoResult::Ok) {
                        LOGF("[p0-gfx] autoprobe reply #%d size=%zu first=%02x\n", i, out.size(),
                             out.size() ? (unsigned char)out.data()[0] : 0);
                        break;
                    }
                    Sleep(10);
                }
                LOGF("[p0-gfx] autoprobe done state=%d\n", (int)selfCh->state());
            }).detach();
        }
        LOGF("[p0-gfx t=%llu] opengles pipe created hwpipe=%p channel=%p\n", (unsigned long long)p0NowMs(), hwPipe, (void*)mChannel.get());
    }

    void ensureChannel() {
        if (mChannel) return;
        /* 照官方：每条 pipe 现建 channel，不再复用/预热。virtio-gpu 管道用
         * hwPipe 指针编码的 context id（ANDROID_PIPE_VIRTIO_GPU_BIT）。 */
        uint32_t virtioGpuContextId = (uint32_t)-1;
        if (((int)mFlags & (int)ANDROID_PIPE_VIRTIO_GPU_BIT) != 0) {
            virtioGpuContextId = (uint32_t)(uintptr_t)mHwPipe;
        }
        mChannel = sRenderer->createRenderChannel(nullptr, virtioGpuContextId);
        if (!mChannel) {
            LOGF("[p0-gfx] createRenderChannel failed\n");
            mIsWorking = false;
            return;
        }
        mChannel->setEventCallback([this](ChannelState events) { onChannelHostEvent(events); });
    }

    void onGuestClose(PipeCloseReason reason) override {
        LOGF("[p0-gfx t=%llu] pipe closed reason=%d\n", (unsigned long long)p0NowMs(), (int)reason);
        mIsWorking = false;
        mSendPending.clear();
        if (mChannel) mChannel->stop();
        delete this;
    }

    unsigned onGuestPoll() const override {
        unsigned ret = 0;
        if (mDataForReadingLeft > 0) ret |= PIPE_POLL_IN;
        if (!mChannel) return ret | PIPE_POLL_OUT;
        ChannelState state = mChannel->state();
        static const bool pollLog = p0EnvFlag("P0_GFX_VERBOSE");
        if (pollLog) {
            static std::atomic<int> s_poll{0};
            int pi = s_poll.fetch_add(1);
            if (pi < 60) LOGF("[p0-gfx] poll #%d state=%d\n", pi, (int)state);
        }
        if (((int)state & (int)ChannelState::CanRead) != 0) ret |= PIPE_POLL_IN;
        if (((int)state & (int)ChannelState::CanWrite) != 0) ret |= PIPE_POLL_OUT;
        if (((int)state & (int)ChannelState::Stopped) != 0) ret |= PIPE_POLL_HUP;
        return ret;
    }

    int onGuestRecv(AndroidPipeBuffer* buffers, int numBuffers) override {
        if (!mChannel) return PIPE_ERROR_AGAIN;
        /* Fallback safety: a guest that waits for a reply while some bytes are
         * still held incomplete must not deadlock -- flush them as old code did. */
        if (!mSendPending.empty()) flushPendingSend(true);
        /* 照官方 OpenglEsPipe::onGuestRecv（RecvMode::VirtioGpu 分支）：
         * 没有数据时用 readBefore(now + 10ms) 等一小会儿，而不是自旋或
         * 提前 arm wantedEvents。是否被唤醒由 onGuestWantWakeOn 负责。 */
        int len = 0;
        size_t buffOffset = 0;
        auto buff = buffers;
        const auto buffEnd = buff + numBuffers;
        while (buff != buffEnd) {
            if (mDataForReadingLeft == 0) {
                if (len > 0) return len;
                /* P0：这里**不能**照官方的 readBefore(+10ms) 阻塞等待。
                 * 官方那颗 OpenglEsPipe 的 onGuestRecv 跑在 guest 自己的读线程上，
                 * 阻塞 10ms 只是该 guest 线程的事；而我们的 vsock 管道是宿主主动
                 * 从主循环 BH 里 drain（p0_pipe_recv），一旦队列暂时为空就在主循环里
                 * 阻塞满 10ms —— 会把 virtio_notify 和其它设备处理一起拖后，
                 * 实测就是 gfx 每命令往返 ~19ms（= 两次 10ms 超时）的来源。
                 * 所以这里改成非阻塞 tryPop。 */
                const uint64_t nowUs = android::base::getUnixTimeUs();
                static const bool recvBlock = p0EnvFlag("P0_RECV_BLOCK");
                const uint64_t deadlineUs = recvBlock ? (nowUs + 10000) : nowUs;
                auto result = mChannel->readBefore(&mDataForReading, deadlineUs);
                if (p0_gfx_log_on()) {
                    static std::atomic<int> s_rd{0};
                    int ri = s_rd.fetch_add(1);
                    if (ri < 60) LOGF("[p0-gfx-rd] #%d result=%d\n", ri, (int)result);
                }
                if (p0_gfx_log_on() && result == IoResult::Ok) {
                    static std::atomic<int> s_rdh{0};
                    int hi = s_rdh.fetch_add(1);
                    if (hi < 30) {
                        size_t n = mDataForReading.size();
                        char hx[3 * 24 + 1]; int p = 0;
                        for (size_t i = 0; i < n && i < 24; ++i)
                            p += snprintf(hx + p, sizeof(hx) - p, "%02x ", (unsigned char)mDataForReading.data()[i]);
                        LOGF("[p0-gfx-rdh] #%d size=%zu hex=[%s]\n", hi, n, hx);
                    }
                }
                /* 传输层差异补偿：我们的 guest 走 virtio-vsock 管道
                 * （vsock 有数据到达即唤醒），不会发 PIPE_WAKE_ON，
                 * 所以宿主必须自己 arm CanRead，否则 RenderThread 写完回复
                 * 时 notifyStateChangeLocked 因 mWantedEvents 为空而不回调，
                 * 回复永远留在 channel 里送不到 guest。 */
                if (result != IoResult::Ok) {
                    mChannel->setWantedEvents(ChannelState::CanRead);
                    if (result == IoResult::Error) return PIPE_ERROR_IO;
                    return PIPE_ERROR_AGAIN;
                }
                /* 即使这次读到了数据，也要保持 CanRead armed：channel 里可能
                 * 已经排着第 2、3 个回复（一次 readBefore 只取一个 buffer），
                 * 不 arm 的话后续回复到达时不会回调 → guest 永远等不到。 */
                mChannel->setWantedEvents(ChannelState::CanRead);
                mDataForReadingLeft = mDataForReading.size();
            }
            const size_t curSize = std::min<size_t>(buff->size - buffOffset, mDataForReadingLeft);
            memcpy(buff->data + buffOffset,
                   mDataForReading.data() + (mDataForReading.size() - mDataForReadingLeft),
                   curSize);
            len += curSize;
            mDataForReadingLeft -= curSize;
            buffOffset += curSize;
            if (buffOffset == buff->size) { ++buff; buffOffset = 0; }
        }
        return len;
    }

    void waitGuestRecv() const override { mChannel->waitUntilReadable(); }

    int onGuestSend(const AndroidPipeBuffer* buffers, int numBuffers,
                    void** newPipePtr) override {
        if (!mIsWorking) return PIPE_ERROR_IO;
        ensureChannel();
        if (!mChannel) return PIPE_ERROR_IO;
        int count = 0;
        for (int n = 0; n < numBuffers; ++n) count += buffers[n].size;
        if (p0_gfx_log_on()) {
            static std::atomic<int> s_sendCalls{0};
            int si = s_sendCalls.fetch_add(1);
            if (si < 40) {
                unsigned op = 0, sz = 0;
                size_t avail = 0;
                for (int n = 0; n < numBuffers; ++n) avail += buffers[n].size;
                if (numBuffers > 0 && avail >= 8 && buffers[0].size >= 8) {
                    memcpy(&op, buffers[0].data, 4);
                    memcpy(&sz, buffers[0].data + 4, 4);
                }
                LOGF("[p0-gfx] onGuestSend #%d nb=%d bytes=%d op=%u hdrsz=%u ch=%p\n",
                     si, numBuffers, count, op, sz, (void*)mChannel.get());
            }
        }
        /* P0 R57 diagnostic: per-call entry/exit markers (LOGF fflushes).
         * Entry without matching exit = death inside tryWrite/backend. */
        int sendSeq = -1;
        if (p0_gfx_log_on()) {
            static std::atomic<int> s_sendSeqE{0};
            sendSeq = s_sendSeqE.fetch_add(1);
            LOGF("[p0-gfx] send-enter #%d bytes=%d\n", sendSeq, count);
        }
        IoResult result = IoResult::Ok;
        static const bool noCoalesce = p0EnvFlag("P0_NO_COALESCE");
        if (noCoalesce) {
            ChannelBuffer outBuffer;
            outBuffer.resize_noinit(count);
            auto ptr = outBuffer.data();
            for (int n = 0; n < numBuffers; ++n) {
                memcpy(ptr, buffers[n].data, buffers[n].size);
                ptr += buffers[n].size;
            }
            result = mChannel->tryWrite(std::move(outBuffer));
        } else {
            /* P0: the guest stream encoder splits some commands across several
             * pipe writes (glTexSubImage2D/BufferSubData: flush(header), 4-byte
             * payload size, pixels). Forwarding each tiny write separately wakes
             * the host render thread 3x per upload and feeds it partial records;
             * the stream bench (96 uploads + 32 buffer updates/frame) spent ~10ms
             * per frame in that path. Accumulate bytes here and forward only
             * whole gfxstream records (8-byte op,size header; size includes the
             * header), so each command reaches RenderChannel once. If the header
             * is not a plausible record, force-flush unchanged as a safe fallback. */
            const size_t oldSize = mSendPending.size();
            /* resize_noinit: std::vector::resize would zero-fill every pixel
             * upload before we immediately overwrite it (1MB memset per
             * glTexImage2D, measured as a large part of load_phase texture). */
            mSendPending.resize_noinit(oldSize + (size_t)count);
            uint8_t* dst = (uint8_t*)mSendPending.data() + oldSize;
            for (int n = 0; n < numBuffers; ++n) {
                memcpy(dst, buffers[n].data, buffers[n].size);
                dst += buffers[n].size;
            }
            result = flushPendingSend(false);
            if (result == IoResult::Ok && mSendPending.size() > (16u << 20)) {
                result = flushPendingSend(true);
            }
        }
        if (sendSeq >= 0) LOGF("[p0-gfx] send-exit #%d result=%d\n", sendSeq, (int)result);
        static const bool perfOn = p0EnvFlag("P0_PERF");
        if (perfOn) {
            /* 1) 上次"回复可读"事件 → 本次 guest 命令到达 的延迟（guest 唤醒延迟）
             * 2) tryWrite 自身耗时（host 侧写通道） */
            static LARGE_INTEGER freq, prev;
            static int cnt = 0;
            static double sumMs = 0, sumWake = 0;
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            g_perfSendQpc.store((uint64_t)now.QuadPart);
            if (prev.QuadPart == 0) {
                QueryPerformanceFrequency(&freq);
                prev = now;
            } else {
                double ms = (double)(now.QuadPart - prev.QuadPart) * 1000.0 / (double)freq.QuadPart;
                prev = now;
                sumMs += ms;
                uint64_t ev = g_perfEvtQpc.exchange(0);
                if (ev) {
                    sumWake += (double)((uint64_t)now.QuadPart - ev) * 1000.0 / (double)freq.QuadPart;
                }
                if (++cnt % 200 == 0) {
                    int rc = g_perfRenderCnt.exchange(0);
                    uint64_t rs = g_perfRenderSumUs.exchange(0);
                    LOGF("[p0-perf-send] n=%d avg_interval=%.2fms avg_wake=%.2fms "
                         "avg_render=%.2fms bytes=%d\n",
                         cnt, sumMs / 200.0, sumWake / 200.0,
                         rc ? (double)rs / 1000.0 / rc : -1.0, count);
                    sumMs = 0; sumWake = 0;
                }
            }
        }
        if (result != IoResult::Ok) {
            mSendPending.clear();
            LOGF("[p0-gfx] tryWrite FAILED result=%d count=%d state=%d\n", (int)result, count, (int)mChannel->state());
            return result == IoResult::Error ? PIPE_ERROR_IO : PIPE_ERROR_AGAIN;
        }
        /* 同 onGuestRecv：vsock 管道没有 PIPE_WAKE_ON，宿主自己 arm，
         * 回复到达时才能通过 onChannelHostEvent → signalWake 推给 guest。
         * 注：2026-12-22 曾试过去掉这里的无条件 arm（仅等待时 arm），离电实测
         * legacy jank 38%→62~67%、p50 6→9ms，明显退化，已回滚。 */
        mChannel->setWantedEvents(ChannelState::CanRead);
        /* P0：逐 op 打印在正常运行时是纯开销（每帧几十条 fprintf），
         * 只在 P0_GFX_VERBOSE 下打，默认静默，避免把性能测成"卡顿"。 */
        static const bool verboseOn = p0EnvFlag("P0_GFX_VERBOSE");
        if (verboseOn) {
            if (count > 0 && count <= 64) {
                char hex[3 * 64 + 1];
                int p = 0;
                for (int i = 0; i < count && i < 64; ++i) {
                    p += snprintf(hex + p, sizeof(hex) - p, "%02x ", (unsigned char)buffers[0].data[i]);
                }
                LOGF("[p0-gfx t=%llu] send %d bytes state=%d hex=[%s]\n", (unsigned long long)p0NowMs(), count, (int)mChannel->state(), hex);
            } else {
                LOGF("[p0-gfx t=%llu] send %d bytes to host (state=%d)\n", (unsigned long long)p0NowMs(), count, (int)mChannel->state());
            }
        }
        static const bool opLogOn = p0EnvFlag("P0_GFX_OP_LOG");
        if (opLogOn && count >= 4) {
            static int s_opSeen[4096];
            unsigned op = *(const unsigned *)buffers[0].data;
            if (op < 4096 && s_opSeen[op] < 3) {
                s_opSeen[op]++;
                LOGF("[p0-gfx-op] guest->host op=0x%x len=%d\n", op, count);
            }
        }
        return count;
    }

    void waitGuestSend() const override { mChannel->waitUntilWritable(); }

    void onGuestWantWakeOn(int flags) override {
        LOGF("[p0-gfx] onGuestWantWakeOn flags=%d state=%d\n", flags, (int)mChannel->state());
        ChannelState wanted = ChannelState::Empty;
        if (flags & PIPE_WAKE_READ) wanted = (ChannelState)((int)wanted | (int)ChannelState::CanRead);
        if (flags & PIPE_WAKE_WRITE) wanted = (ChannelState)((int)wanted | (int)ChannelState::CanWrite);
        ChannelState state = mChannel->state();
        ChannelState available = (ChannelState)((int)state & (int)wanted);
        if (available != ChannelState::Empty) {
            signalState(available);
            wanted = (ChannelState)((int)wanted & ~(int)available);
        }
        if (wanted != ChannelState::Empty) mChannel->setWantedEvents(wanted);
    }

private:
    void signalState(ChannelState state) {
        int wakeFlags = 0;
        if (((int)state & (int)ChannelState::CanRead) != 0) wakeFlags |= PIPE_WAKE_READ;
        if (((int)state & (int)ChannelState::CanWrite) != 0) wakeFlags |= PIPE_WAKE_WRITE;
        if (wakeFlags != 0) {
            int wi = -1;
            if (p0_gfx_log_on()) {
                static std::atomic<int> s_wk{0};
                wi = s_wk.fetch_add(1);
                if (wi < 60) LOGF("[p0-gfx-wk] #%d in flags=%d\n", wi, wakeFlags);
            }
            this->signalWake(wakeFlags);
            if (wi >= 0 && wi < 60) LOGF("[p0-gfx-wk] #%d out\n", wi);
        }
    }

    void onChannelHostEvent(ChannelState state) {
        if (p0_gfx_log_on()) {
            static std::atomic<int> s_evt{0};
            int ei = s_evt.fetch_add(1);
            if (ei < 60) LOGF("[p0-gfx-evt] #%d state=%d working=%d ch=%p\n",
                              ei, (int)state, (int)mIsWorking, (void*)mChannel.get());
        }
        static const bool verboseOn = p0EnvFlag("P0_GFX_VERBOSE");
        if (verboseOn)
            LOGF("[p0-gfx] channel host event state=%d\n", (int)state);
        static const bool perfOn = p0EnvFlag("P0_PERF");
        if (perfOn && ((int)state & (int)ChannelState::CanRead) != 0) {
            /* 记录"回复已可读"的时刻，用在 onGuestSend 里算 guest 唤醒延迟 */
            LARGE_INTEGER q; QueryPerformanceCounter(&q);
            g_perfEvtQpc.store((uint64_t)q.QuadPart);
            uint64_t s = g_perfSendQpc.exchange(0);
            if (s) {
                LARGE_INTEGER f;
                static uint64_t fq;
                if (!fq) { QueryPerformanceFrequency(&f); fq = (uint64_t)f.QuadPart; }
                /* 累积"命令到达宿主 → 回复可读"的耗时（微秒） */
                g_perfRenderSumUs.fetch_add((uint64_t)((q.QuadPart - (LONGLONG)s) * 1000000 / (LONGLONG)fq));
                g_perfRenderCnt.fetch_add(1);
            }
        }
        if (!mIsWorking) return;
        if (((int)state & (int)ChannelState::Stopped) != 0) { this->closeFromHost(); return; }
        signalState(state);
    }

    /* Forward the longest prefix of mSendPending that consists of complete
     * gfxstream records (4-byte op, 4-byte total size including header). When
     * forceAll is true (recv wait / oversized backlog / disable path), send all
     * bytes even if the tail looks incomplete. */
    IoResult flushPendingSend(bool forceAll) {
        if (!mChannel) return IoResult::Error;
        if (mSendPending.empty()) return IoResult::Ok;
        const size_t n = mSendPending.size();
        const uint8_t* base = (const uint8_t*)mSendPending.data();
        size_t off = 0;
        if (forceAll) {
            off = n;
        } else {
            while (off + 8 <= n) {
                uint32_t recSize = 0;
                memcpy(&recSize, base + off + 4, 4);
                if (recSize < 8 || recSize > (1024u << 20)) {
                    /* Not a recognizable record header: keep old passthrough
                     * behavior instead of stalling the guest forever. */
                    off = n;
                    break;
                }
                if (n - off < recSize) break;
                off += recSize;
            }
        }
        if (off == 0) return IoResult::Ok;
        if (off == n) {
            /* Whole pending buffer is complete records (the common case for
             * large texture/buffer uploads). Move it into the channel instead
             * of allocating a second 1MB+ buffer and memcpy'ing it again. */
            ChannelBuffer out = std::move(mSendPending);
            auto result = mChannel->tryWrite(std::move(out));
            if (result != IoResult::Ok) {
                /* Preserve bytes if tryWrite did not consume the buffer. */
                if (!out.empty()) mSendPending = std::move(out);
            } else {
                mSendPending.clear();
            }
            return result;
        }
        ChannelBuffer out;
        out.resize_noinit((int)off);
        memcpy(out.data(), base, off);
        auto result = mChannel->tryWrite(std::move(out));
        if (result == IoResult::Ok) {
            const size_t left = n - off;
            memmove(mSendPending.data(), base + off, left);
            mSendPending.resize(left);
        }
        return result;
    }

    RenderChannelPtr mChannel;
    bool mIsWorking = false;
    uint32_t mDataForReadingLeft = 0;
    ChannelBuffer mDataForReading;
    ChannelBuffer mSendPending;

    DISALLOW_COPY_ASSIGN_AND_MOVE(EmuglPipe);
};

}  // namespace

/* P0 R57 diagnostic: atexit marker distinguishes internal exit() from
 * external termination. Handler runs on CRT exit() from any thread;
 * thread id identifies the exiting thread. */
static void p0_atexit_marker(void)
{
    fprintf(stderr, "[p0-atexit] CRT exit() invoked, thread=%lu\n",
            (unsigned long)GetCurrentThreadId());
    fflush(stderr);
}

extern "C" int p0_gfx_host_init(void)
{
#ifdef _WIN32
    /* P0: 默认不改进程优先级（沿用启动方式继承的值）。
     * 2026-12-23 离电 A/B：把 QEMU 显式提到 Normal 后，B 站 HD scroll14
     * legacy jank 从 ~40% 退化到 51–67%、p50 6–7ms→9ms（同 exe 仅运行时
     * 切回 BelowNormal 即恢复 40–41%/p50 7ms），故默认不再覆盖；需要时可用
     * P0_QEMU_PRIO=normal|belownormal 显式指定。 */
    {
        const char* wp = getenv("P0_QEMU_PRIO");
        DWORD oldc = GetPriorityClass(GetCurrentProcess());
        DWORD want = 0;
        if (wp && (strcmp(wp, "normal") == 0)) want = NORMAL_PRIORITY_CLASS;
        else if (wp && (strcmp(wp, "belownormal") == 0 || strcmp(wp, "below") == 0))
            want = BELOW_NORMAL_PRIORITY_CLASS;
        if (want && oldc != want) {
            SetPriorityClass(GetCurrentProcess(), want);
        }
        DWORD newc = GetPriorityClass(GetCurrentProcess());
        fprintf(stderr, "[p0-proc-prio] class=0x%lx -> 0x%lx (env=%s)\n",
                (unsigned long)oldc, (unsigned long)newc, wp ? wp : "unset");
        fflush(stderr);
    }
#endif
    if (sRenderer) {
        LOGF("[p0-gfx] already initialized\n");
        return 0;
    }
    LOGF("[p0-gfx] init start\n");
    if (const char* ds = getenv("P0_DISPLAY_SIZE")) {
        int w = 0, h = 0;
        if (sscanf(ds, "%dx%d", &w, &h) == 2 && w >= 320 && h >= 240 && w <= 4096 && h <= 4096) {
            g_dispW = w;
            g_dispH = h;
            LOGF("[p0-gfx] P0_DISPLAY_SIZE=%s -> %dx%d\n", ds, g_dispW, g_dispH);
        } else {
            LOGF("[p0-gfx] invalid P0_DISPLAY_SIZE=%s (keep %dx%d)\n", ds, g_dispW, g_dispH);
        }
    }
    /* 官方模拟器是 per-monitor DPI aware：客户区尺寸就是物理像素，
     * 否则 Windows 缩放(125%/150%)会让 1280x720 的 blit 被再次拉伸。 */
    {
        typedef BOOL (WINAPI* SetDpiCtxFn)(int);
        HMODULE u = GetModuleHandleA("user32.dll");
        SetDpiCtxFn fn = u ? (SetDpiCtxFn)(void*)GetProcAddress(u, "SetProcessDpiAwarenessContext") : nullptr;
        if (fn) LOGF("[p0-gfx] SetProcessDpiAwarenessContext(PER_MONITOR_AWARE_V2) -> %d\n",
                     (int)fn(-4 /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */));
    }
    AddVectoredExceptionHandler(1, p0_veh);
    atexit(p0_atexit_marker);  /* P0 R57 diagnostic, see above */

    /* 收口：渲染实现只保留一份 —— 我们自己用 gfxstream-src 编出来的
     * libgfxstream_backend.dll（与 exe 头文件同版本）。历史上“exe 内再静态链一份”
     * 会和 DLL 里的 EglGlobalInfo / 全局开关分家（静态那份 shader 编译失败、
     * DLL 那份正常），所以静态分支默认关闭，只留 P0_STATIC_LIB=1 做对照。 */
    if (!getenv("P0_STATIC_LIB")) {
        HMODULE gs = LoadLibraryA("libgfxstream_backend.dll");
        if (!gs) {
            LOGF("[p0-gfx] LoadLibrary(libgfxstream_backend.dll) failed err=%lu\n", GetLastError());
            return -1;
        }
        typedef gfxstream::RenderLibPtr (*InitLibraryFn)(void);
        InitLibraryFn initLibrary = (InitLibraryFn)(void*)GetProcAddress(gs, "initLibrary");
        if (!initLibrary) {
            LOGF("[p0-gfx] initLibrary export not found\n");
            return -1;
        }
        sRenderLib = initLibrary();
        LOGF("[p0-gfx] initLibrary(dll) -> RenderLib %p\n", (void*)sRenderLib.get());

        /* P0 M1: bind the optional per-layer sink.  P0_M1 unset -> never
         * registered -> DLL compose() stays on the zero-cost path. */
        if (getenv("P0_M1")) {
            typedef void (*SetSinkFn)(p0_layer_sink_fn);
            SetSinkFn setSink = (SetSinkFn)(void*)GetProcAddress(
                gs, "stream_renderer_set_p0_layer_sink");
            if (setSink) {
                setSink(&p0_m1_layer_sink);
                g_m1Enabled = true;
                LOGF("[p0-gfx] P0_M1 layer sink registered\n");
            } else {
                LOGF("[p0-gfx] P0_M1 requested but DLL has no layer sink export\n");
            }
            /* M1.2: per-app window exports.  Optional so that a DLL without
             * them still boots (M1.1 behaviour, app windows just go stale). */
            g_p0WinAdd = (P0WinAddFn)(void*)GetProcAddress(
                gs, "stream_renderer_p0_window_add");
            g_p0WinUpdate = (P0WinUpdateFn)(void*)GetProcAddress(
                gs, "stream_renderer_p0_window_update");
            g_p0WinRemove = (P0WinRemoveFn)(void*)GetProcAddress(
                gs, "stream_renderer_p0_window_remove");
            g_p0SkipSet = (P0SkipSetFn)(void*)GetProcAddress(
                gs, "stream_renderer_p0_skip_set");
            LOGF("[p0-gfx] P0_M1.2 win exports add=%p update=%p remove=%p skip=%p\n",
                 (void*)g_p0WinAdd, (void*)g_p0WinUpdate, (void*)g_p0WinRemove,
                 (void*)g_p0SkipSet);
        }
        /* M4 route B: multi-display paint exports (independent of P0_M1). */
        g_p0PaintMulti = (P0PaintMultiFn)(void*)GetProcAddress(
            gs, "stream_renderer_p0_paint_multi_display");
        g_p0MultiRemove = (P0MultiRemoveFn)(void*)GetProcAddress(
            gs, "stream_renderer_p0_multi_window_remove");
        g_p0SuspendMulti = (P0SuspendMultiFn)(void*)GetProcAddress(
            gs, "stream_renderer_p0_suspend_multi_surface");
        g_p0RepaintMulti = (P0RepaintMultiFn)(void*)GetProcAddress(
            gs, "stream_renderer_p0_repaint_multi_display");
        g_p0CaptureDisplay = (P0CaptureDisplayFn)(void*)GetProcAddress(
            gs, "stream_renderer_p0_capture_display");
        g_p0CaptureMain = (P0CaptureMainFn)(void*)GetProcAddress(
            gs, "stream_renderer_p0_capture_main");
        g_p0CaptureMainBitmap = (P0CaptureMainBitmapFn)(void*)GetProcAddress(
            gs, "stream_renderer_p0_capture_main_bitmap");
        g_p0CaptureDisplayBitmap = (P0CaptureDisplayBitmapFn)(void*)GetProcAddress(
            gs, "stream_renderer_p0_capture_display_bitmap");
        g_p0MainPostCount = (P0MainPostCountFn)(void*)GetProcAddress(
            gs, "stream_renderer_p0_main_post_count");
        g_p0MainSigWanted = (P0MainSigWantedFn)(void*)GetProcAddress(
            gs, "stream_renderer_p0_main_sig_wanted");
        g_p0MainSigQuery = (P0MainSigQueryFn)(void*)GetProcAddress(
            gs, "stream_renderer_p0_main_sig");
        g_p0ResetMulti = (P0ResetMultiFn)(void*)GetProcAddress(
            gs, "stream_renderer_p0_reset_multi_surface");
        g_p0SetLogicalSize = (P0SetLogicalSizeFn)(void*)GetProcAddress(
            gs, "stream_renderer_p0_set_logical_size");
        LOGF("[p0-multi] exports paint=%p remove=%p capD=%p capM=%p h3set=%p\n",
             (void*)g_p0PaintMulti, (void*)g_p0MultiRemove,
             (void*)g_p0CaptureDisplay, (void*)g_p0CaptureMain,
             (void*)g_p0SetLogicalSize);
    } else {
        sRenderLib = gfxstream::initLibrary();
        LOGF("[p0-gfx] initLibrary(static) -> RenderLib %p\n", (void*)sRenderLib.get());
    }
    if (!sRenderLib) return -1;

    /* 照官方 android_startOpenglesRenderer：initRenderer 之前必须把各 ops 装好 */
    sRenderLib->setLogger([](gfxstream_logging_level level, const char* file, int line,
                             const char* func, const char* msg) {
        LOGF("[gfxstream][%d] %s:%d %s: %s\n", (int)level, file ? file : "?", line,
             func ? func : "?", msg ? msg : "");
    });
    sRenderLib->setRenderer(SELECTED_RENDERER_HOST);
    if (getenv("P0_GFX_VERBOSE")) {
        sRenderLib->setLogLevel(GFXSTREAM_LOGGING_LEVEL_VERBOSE);
    }
    sRenderLib->setGuestAndroidApiLevel(34);
    sRenderLib->setGrallocImplementation(GOLDFISH_GRALLOC);

    sRenderLib->setSyncDevice(p0_wrap_create_timeline,
                              p0_wrap_create_fence,
                              p0_wrap_timeline_inc,
                              p0_wrap_destroy_timeline,
                              goldfish_sync_register_trigger_wait,
                              goldfish_sync_device_exists);

    gfxstream_dma_ops dma_ops = {};
    /* 照官方 GoldfishDma.cpp: android_goldfish_dma_get_host_addr() 先走
     * address_space_device_control_ops->get_host_ptr(guest_paddr)，再退回 DmaMap。
     * 我们这里等价实现：直接用 QEMU 的 gpa→宿主指针（同一套 ASG 映射）。
     * 原来返回 nullptr 会让宿主读不到 guest 共享缓冲（合成/上屏全部静默失败）。 */
    dma_ops.get_host_addr = [](uint64_t gpa) -> void* {
        return p0_physical_memory_get_addr(gpa);
    };
    dma_ops.unlock = [](uint64_t) {};
    sRenderLib->setDmaOps(dma_ops);

    gfxstream_vm_ops vm_ops = {};
    /* 照官方 android_startOpenglesRenderer：vm ops 全部接实现，不是空壳。
     * gfxstream 用它们把宿主 buffer 映射进 guest 物理地址空间（gralloc/ASG 必需）。 */
    vm_ops.map_user_memory = [](uint64_t gpa, void* ptr, uint64_t size) {
        p0_map_user_backed_ram(gpa, ptr, size);
    };
    vm_ops.unmap_user_memory = [](uint64_t gpa, uint64_t size) {
        p0_unmap_user_backed_ram(gpa, size);
    };
    vm_ops.unmap_user_memory_async = [](uint64_t gpa, uint64_t size) {
        p0_unmap_user_backed_ram(gpa, size);
    };
    vm_ops.lookup_user_memory = [](uint64_t gpa) -> void* {
        return p0_physical_memory_get_addr(gpa);
    };
    /* Vulkan 路径会直接调用这些回调，不能留空指针（gfxstream 内部未判空）。 */
    vm_ops.register_vulkan_instance = [](uint64_t id, const char* name) {
        LOGF("[p0-vk] registerVulkanInstance id=%llu name=%s\n",
             (unsigned long long)id, name ? name : "");
    };
    vm_ops.unregister_vulkan_instance = [](uint64_t id) {
        LOGF("[p0-vk] unregisterVulkanInstance id=%llu\n", (unsigned long long)id);
    };
    vm_ops.set_skip_snapshot_save = [](bool used) {
        LOGF("[p0-vk] set_skip_snapshot_save used=%d\n", used ? 1 : 0);
    };
    vm_ops.set_skip_snapshot_save_reason = [](uint32_t reason) {
        LOGF("[p0-vk] set_skip_snapshot_save_reason reason=%u\n", (unsigned)reason);
    };
    vm_ops.set_snapshot_uses_vulkan = []() {
        LOGF("[p0-vk] set_snapshot_uses_vulkan\n");
    };
    vm_ops.add_crash_reporter_log = [](const char* message) {
        LOGF("[p0-vk] %s\n", message ? message : "");
    };
    sRenderLib->setVmOps(vm_ops);

    gfxstream_window_ops win_ops = {};
    win_ops.is_current_thread_ui_thread = []() -> bool {
        return g_uiTid != 0 && GetCurrentThreadId() == g_uiTid;
    };
    win_ops.run_on_ui_thread = [](gfxstream_window_ui_thread_runnable_t f, void* data, bool) {
        if (f) p0_post_ui((void (*)(void*))f, data);
    };
    /* M4 route B: draw each extra display's cb into its own window.
     * Env-gated (P0_MULTI_PAINT) inside p0_paint_multi_display. */
    win_ops.paint_multi_display_window = [](uint32_t displayId, uint32_t cbHandle) -> bool {
        return p0_paint_multi_display(displayId, cbHandle);
    };
    win_ops.is_folded = []() -> bool { return false; };
    win_ops.get_folded_area = [](int*, int*, int*, int*) -> bool { return false; };
    sRenderLib->setWindowOps(win_ops);

    /* P0 S1 步骤一：多显示改用 gfxstream 默认实现（sDisplayInfos）。
     * 旧桩 create_display 恒返回 0，导致 display 1 的 color buffer 与 display 0
     * 撞车，两块屏交替写同一块输出 —— S0-B 实测 create_display -> 0 被调 3 次，
     * 用户看到的就是"画面在两块屏之间反复跳"。
     * is_multi_window 必须为 true：默认的合并画布分支要 get_combined_size，
     * 而默认实现是空函数，会把 frame 尺寸置 0。
     * paint_multi_display_window 现已实现（P0_MULTI_PAINT 门控）：逐 display
     * 的 cb 整帧画进各自的 HWND，见 p0_paint_multi_display。 */
    gfxstream_multi_display_ops disp_ops = gfxstream::host::get_gfxstream_multi_display_operations();
    disp_ops.is_multi_window = []() -> bool { return true; };
    g_dispOps = disp_ops;
    g_dispOpsSet = true;
    {
        uint32_t id0 = 0;
        if (disp_ops.create_display) disp_ops.create_display(&id0);
        if (disp_ops.set_display_pose) {
            disp_ops.set_display_pose(0, 0, 0, (uint32_t)g_dispW, (uint32_t)g_dispH,
                                      (uint32_t)g_dispDpi);
        }
    }
    sRenderLib->setDisplayOps(disp_ops);

    sRenderLib->setAddressSpaceDeviceControlOps(get_address_space_device_control_ops());
    LOGF("[p0-gfx] ops installed\n");

    /* 照官方 37.4.2 host(-gpu host) 的 gfxstreamFeature 表逐项对齐。
     * 官方实测值（official-hostgpu.txt 的 gfxstreamFeature:* 段）：
     *   GlPipeChecksum=1 Vulkan=1 HasSharedSlotsHostMemoryAllocator=1 GlAsyncSwap=1
     *   GlDma=1 GlDirectMem=1 GlesDynamicVersion=1 RefCountPipe=1 HostComposition=1
     *   VulkanNullOptionalStrings=1 YuvCache=1 VulkanIgnoredHandles=1
     *   VulkanQueueSubmitWithCommands=1 HwcMultiConfigs=1
     *   VulkanNativeSwapchain=0 Minigbm=0 VirtioGpuNext=0 ExternalBlob=0 SystemBlob=0
     * 少开这些时，guest 侧 RanchuHwc 的 createHostComposerDisplayInfo 会
     * "failed to allocate swapchain"，进而 createDisplayLocked 失败、SF 拿不到
     * AidlComposerClient 而 abort —— 这是本轮定位到的真因。 */
    gfxstream::host::FeatureSet features;
    features.GlesDynamicVersion.setEnabled(getenv("P0_GLES_DYN_VER") == nullptr ||
                                          atoi(getenv("P0_GLES_DYN_VER")) != 0);
    features.GlPipeChecksum.setEnabled(true);
    /* 官方 Vulkan=1。它同时是 shouldEnableAsyncSwap 的前提（render_control.cpp:355），
     * Vulkan 关掉会让 composition fence 不走 vsync gated 路径而掉进 3~5s 的
     * eglClientWaitSyncKHR 超时路径，时间线几乎没有推进。宿主无 loader 时会崩，
     * 所以用 P0_GFX_VULKAN=1 显式打开；值 0 可显式关闭（如无 Vulkan 兜底场景）。 */
    const char* vkEnv = getenv("P0_GFX_VULKAN");
    features.Vulkan.setEnabled(vkEnv != nullptr && atoi(vkEnv) != 0);
    features.HasSharedSlotsHostMemoryAllocator.setEnabled(true);
    /* P0_GFX_NOASYNC=1：关掉 async swap 做 A/B（判断 5s fence 超时是不是它引起的） */
    features.GlAsyncSwap.setEnabled(getenv("P0_GFX_NOASYNC") == nullptr);
    features.GlDma.setEnabled(true);
    features.GlDirectMem.setEnabled(true);
    features.RefCountPipe.setEnabled(true);
    /* P0_NO_HWC=1：关掉宿主合成（HostComposition），让 guest 自己合成后直接把
     * 最终 color buffer post 给宿主 —— 用来单变量判定"黑屏是不是宿主合成这条路
     * 在桌面 WGL 下没有出口"。 */
    features.HostComposition.setEnabled(getenv("P0_NO_HWC") == nullptr);
    features.HwcMultiConfigs.setEnabled(true);
    features.VulkanNullOptionalStrings.setEnabled(true);
    features.VulkanIgnoredHandles.setEnabled(true);
    /* P0 Vulkan pipe fix: strict per-process seqno ordering wedges app-owned Vulkan
     * pipes (VkEncoder sequence numbers vs ProcessResources sequence counter diverge
     * across multiple streams in one process) and spins host RenderThreads forever.
     * SurfaceFlinger remains fine without it; disable unconditionally. */
    features.VulkanQueueSubmitWithCommands.setEnabled(false);
    /* 桌面 GPU 通常不暴露可选 Feature textureCompressionETC2，而 Android 应用/新版
     * Chromium Graphite(Dawn) 默认要求它。gfxstream 自带 GPU 解压仿真，官方 virtio
     * 路径默认开启；这里补齐，P0_VK_ETC2_EMU=0 可显式关闭对比。 */
    features.VulkanEtc2Emulation.setEnabled(getenv("P0_VK_ETC2_EMU") == nullptr ||
                                            atoi(getenv("P0_VK_ETC2_EMU")) != 0);
    features.YuvCache.setEnabled(true);
    /* P0 通用优化：打开 gfxstream 的 async frame commands
     * (ANDROID_EMU_async_frame_commands)。guest 侧 libEGL/Framework 已经支持：
     *   - HWC HostFrameComposer 的 rcCompose / rcDestroySyncKHR 走 async 版本，
     *     不再每帧对这两个命令做同步 write+read 往返（实测占 HWC 线程 ~55% CPU）；
     *   - SurfaceFlinger RenderEngine / app 的 eglDestroySyncKHR、eglMakeCurrent
     *     走 async，少一次同步往返。
     * 只影响 gfxstream 命令是否等待 host 回包，协议和渲染结果不变。
     * P0_ASYNC_COMPOSE=0 可回退做 A/B。 */
    features.AsyncComposeSupport.setEnabled(getenv("P0_ASYNC_COMPOSE") == nullptr ||
                                            atoi(getenv("P0_ASYNC_COMPOSE")) != 0);
    features.VulkanNativeSwapchain.setEnabled(false);
    features.Minigbm.setEnabled(false);
    features.VirtioGpuNext.setEnabled(false);
    features.ExternalBlob.setEnabled(false);
    features.SystemBlob.setEnabled(false);

    /* 官方模拟器 initRenderer 的 useSubWindow 是 true：宿主 GL 把 guest 的帧
     * 直接画到给定原生窗口里，Renderer 也才有 mRenderWindow 可挂 post 回调
     * （setPostCallback 内部就 Deref 它）。这里照官方传 true。 */
    /* shouldEnableAsyncSwap 的三个条件打点（render_control.cpp:355 复核）：
     *   GlAsyncSwap.enabled() && !VulkanNativeSwapchain.enabled() &&
     *   gfxstream_sync_device_exists() && sizeof(void*)==8
     * 注意 Vulkan 不在其中。这里打印我们去问 aemu 那份 goldfish_sync_device_exists
     * 的结果，用于判断 gating 是否被 sync device 判空关掉。 */
    LOGF("[p0-sync] ingredients: GlAsyncSwap=%d VulkanNativeSwapchain=%d "
         "goldfish_sync_device_exists=%d ptr64=%d Vulkan=%d AsyncCompose=%d\n",
         (int)features.GlAsyncSwap.enabled(),
         (int)features.VulkanNativeSwapchain.enabled(),
         (int)goldfish_sync_device_exists(),
         (int)(sizeof(void*) == 8),
         (int)features.Vulkan.enabled(),
         (int)features.AsyncComposeSupport.enabled());

    /* 路线1：照官方把「EGL on EGL」打开。
     * gfxstream 的官方开关就是 FeatureSet 里的 EglOnEgl（frame_buffer.cpp:1424
     *   EmulationGl::initDispatchers(m_features.EglOnEgl.enabled())
     * → s_egl.eglUseOsEglApi(true) → EglGlobalInfo::setEgl2Egl(true)
     * → 引擎换成 getEgl2EglHostInstance()，即 LoadLibrary("libEGL.dll")
     *   （gles_angle / gles_swiftshader），不再用桌面 WGL（nvoglv64）。
     * 这是官方原生通路，不需要改 gfxstream 源码去读环境变量。 */
    bool egl2egl = getenv("P0_EGL2EGL") ? (atoi(getenv("P0_EGL2EGL")) != 0) : true;
    features.EglOnEgl.setEnabled(egl2egl);
    if (egl2egl) {
        LOGF("[p0-gfx] FeatureSet.EglOnEgl=true (official switch); gfxstream will "
             "LoadLibrary(\"libEGL.dll\") from PATH\n");
    } else {
        LOGF("[p0-gfx] FeatureSet.EglOnEgl=false, using desktop WGL (nvoglv64)\n");
    }
    LOGF("[p0-gfx] calling initRenderer(%dx%d, useSubWindow=true, egl2egl=%d)\n",
         g_dispW, g_dispH, (int)egl2egl);
    sRenderer = sRenderLib->initRenderer(g_dispW, g_dispH, features, true);
    if (!sRenderer) {
        LOGF("[p0-gfx] initRenderer failed (headless)\n");
        return -1;
    }
    LOGF("[p0-gfx] renderer=%p\n", (void*)sRenderer.get());

    /* 刷新率：照官方 main-common-ui.c:472 → android_setVsyncHz(hw_lcd_vsync) →
     * RendererImpl::setVsyncHz → FrameBuffer::Impl::setVsyncHz →
     * VsyncThread::setPeriod(1e9/vsyncHz)。
     * 宿主 gfxstream 的 VsyncThread 默认 60Hz，而 composition fence 是挂在它上面的
     * （render_control.cpp:1105 fb->scheduleVsyncTask），所以不设置的话 guest 侧
     * 即便报 120Hz（VSYNC period 8333333ns），帧节奏仍被宿主钉在 60fps
     * （实测 IntendedVsync 间隔恒 16.67ms）。这里按 guest 请求值设一次。 */
    /* 注意：官方虽然也是 startOpenglesRenderer 之后立刻调，但那时的 RendererImpl
     * 内部已经持有 RenderWindow；我们这个官方 DLL 的 RendererImpl::setVsyncHz 里有
     * `if (mRenderWindow)` 守卫，窗口没建出来时调用是**静默空转**。
     * 实测证据：日志里 setVsyncHz(120) 打印在 showOpenGLSubwindow 之前，之后
     * guest 的 IntendedVsync 间隔仍然是 16.7ms（117/117 帧），即宿主一直是 60Hz。
     * 所以这里只留一条记录，真正的设置在 showOpenGLSubwindow 之后再补一次。 */
    {
        const char* vhz = getenv("P0_VSYNC_HZ");
        if (vhz && atoi(vhz) > 0) {
            LOGF("[p0-gfx] vsync hz requested=%d (re-apply after subwindow)\n", atoi(vhz));
        }
    }

    /* 确认走的是真 GPU + GLES 能力：官方 getHardwareStrings 直接给底层 GL 的
     * vendor/renderer/version（软件渲染会是 Google SwiftShader / llvmpipe）。 */
    {
        auto hw = sRenderer->getHardwareStrings();
        LOGF("[p0-gfx] GL vendor=[%s] renderer=[%s] version=[%s]\n",
             hw.vendor.c_str(), hw.renderer.c_str(), hw.version.c_str());
    }

    /* 触摸自测：P0_TOUCH_TEST="x,y" 在 guest 起来后点一下，用来验证输入链路 */
    if (const char* tt = getenv("P0_TOUCH_TEST")) {
        int tx = 0, ty = 0;
        if (sscanf(tt, "%d,%d", &tx, &ty) == 2) {
            int delayMs = getenv("P0_TOUCH_DELAY") ? atoi(getenv("P0_TOUCH_DELAY")) : 75000;
            std::thread([tx, ty, delayMs]() {
                Sleep(delayMs);
                int ax = (int)((long long)tx * 0x7fff / (g_clientW > 1 ? g_clientW - 1 : 1));
                int ay = (int)((long long)ty * 0x7fff / (g_clientH > 1 ? g_clientH - 1 : 1));
                LOGF("[p0-touch] tap (%d,%d) -> abs(%d,%d)\n", tx, ty, ax, ay);
                p0_goldfish_touch(ax, ay, 1);
                Sleep(60);
                p0_goldfish_touch(ax, ay, 0);
            }).detach();
        }
    }

    /* 官方 RendererImpl::setPostCallback 里有 assert(mRenderWindow) 且随后
     * mRenderWindow->setPostCallback(...)，无窗口时（initRenderer(useSubWindow=false)）
     * 就是空指针 → 0xC0000005。官方模拟器是先把 Qt 窗口 HWND 交给
     * showOpenGLSubwindow()，窗口存在后才注册 post 回调（multitouch-port.c）。
     * 这里照做：自建一个 Win32 窗口作为原生窗口，再挂 post 回调。
     * P0_GFX_NO_WIN=1 时不建任何原生窗口（诊断用：区分"我们的窗口/blit 绑定"
     * 与"gfxstream 内部无窗口路径"哪一侧出问题）。 */
    if (!getenv("P0_GFX_NO_WIN")) {
        int winW = getenv("P0_GFX_WIN_W") ? atoi(getenv("P0_GFX_WIN_W")) : 0;
        int winH = getenv("P0_GFX_WIN_H") ? atoi(getenv("P0_GFX_WIN_H")) : 0;
        /* 官方 Framebuffer 是 1280x720（"Creating Framebuffer: 1280x720,
         * useSubWindow=1"）。客户区必须正好 1280x720 才是点对点 blit：
         * 先按 AdjustWindowRectEx 反推外框尺寸，建好以后再核对一次客户区，
         * 有偏差就在 ShowWindow/showOpenGLSubwindow 之前修掉（事后改尺寸会让
         * 驱动的 GL surface 与窗口不一致，实测在 nvoglv64 里写空指针崩）。 */
        RECT wa = {};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        if (winH <= 0) winH = g_dispH;
        if (winW <= 0) winW = g_dispW;
        g_mainWinW = winW;
        g_mainWinH = winH;
        int posX = wa.left + 20, posY = wa.top + 30;
        p0_caption_compute(0, {posX, posY});
        /* S4 C2: popup frame with our caption strip; client = content +
         * strip (subwindow sits below it, size unchanged). */
        /* Framed style with zero NC (see secondary path): window rect ==
         * client rect; DWM draws border/shadow/rounded corners. */
        const int outerW = winW, outerH = winH + g_capH[0];

        /* 窗口必须建在自带消息循环的 UI 线程上：QEMU 主线程没有 GetMessage，
         * 窗口消息没人处理 → 系统判定"未响应"。官方是 Qt 主线程干这事。 */
        g_uiTid = 0;
        std::thread([winW, winH, outerW, outerH, posX, posY]() {
            /* Windows 的 DPI 虚拟化会把窗口内容再拉伸一层（用户看到的"糊/不等比例"）。
             * 进程级 SetProcessDpiAwarenessContext 可能已被 QEMU 先设过而失败，但线程级
             * 一定生效：建窗口的这个 UI 线程切到 PER_MONITOR_AWARE_V2，客户区就是物理像素，
             * PostWorker 的 1280x720 blit 才能 1:1 落到屏幕上。 */
            {
                typedef BOOL (WINAPI* SetThreadDpiFn)(void*);
                HMODULE u = GetModuleHandleA("user32.dll");
                SetThreadDpiFn fn = u ? (SetThreadDpiFn)(void*)GetProcAddress(u,
                    "SetThreadDpiAwarenessContext") : nullptr;
                if (fn) LOGF("[p0-gfx] SetThreadDpiAwarenessContext(V2) -> %d\n", (int)fn((void*)-4));
            }
            WNDCLASSEXW wc = {};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = p0_wndproc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"P0GfxWindow";
            /* OpenGL 窗口的经典要求：CS_OWNDC。没有它，每次 GetDC 可能拿到不同 DC，
             * WGL 的像素格式/上下文绑定就可能在驱动里错位（NVIDIA 上表现为 nvoglv64 AV）。 */
            wc.style = CS_OWNDC;
            wc.hbrBackground = nullptr;  /* 不做 GDI 背景绘制，见 p0_wndproc 里的注释 */
            RegisterClassExW(&wc);
            HWND h = CreateWindowExW(WS_EX_APPWINDOW, L"P0GfxWindow", L"P0 Android (gfxstream)",
                                     WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_CLIPSIBLINGS, posX, posY, outerW, outerH, nullptr,
                                     nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!h) {
                LOGF("[p0-gfx] CreateWindowEx failed err=%lu\n", GetLastError());
                return;
            }
            g_hwnd = h;
            p0_touch_register_window(h, "main");
            p0_dwm_extend_frame(h);
            p0_set_app_user_model_id(h, L"P0.0");
            p0_hostime_start(); p0ctl_start_once();
            g_uiTid = GetCurrentThreadId();
            p0_loading_create_from_env();
            /* 原生 WGL 呈现要求窗口 DC 上有一个"能画到窗口"的像素格式（官方 emulator
             * 的 Qt 窗口就是先 SetPixelFormat 再建 QOpenGLContext）。我们的窗口一直
             * 没有设过像素格式，WGL 引擎在窗口 DC 上 wglMakeCurrent/SwapBuffers 会失败，
             * 于是渲染全落在离屏 pbuffer 上 → 窗口永远黑。这里按最普通的 32 位
             * 双缓冲格式设一次（CS_OWNDC 保证 DC 唯一，设一次即固定）。 */
            {
                HDC hdc = GetDC(h);
                PIXELFORMATDESCRIPTOR pfd = {};
                pfd.nSize = sizeof(pfd);
                pfd.nVersion = 1;
                pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
                pfd.iPixelType = PFD_TYPE_RGBA;
                pfd.cColorBits = 32;
                pfd.cAlphaBits = 8;
                pfd.cDepthBits = 24;
                pfd.cStencilBits = 8;
                int pf = ChoosePixelFormat(hdc, &pfd);
                BOOL sok = (pf > 0) ? SetPixelFormat(hdc, pf, &pfd) : FALSE;
                LOGF("[p0-gfx] pixelformat: chosen=%d set=%d\n", pf, (int)sok);
            }
            /* 把宿主窗口句柄交给 gfxstream 的呈现路径：官方 emulator 有自己的窗口和
             * window surface，我们这棵树没有 —— gfxstream 里 ex5_present_cb /
             * ex5_present_begin 只有在 g_ex5_hwnd 非空时才可能上屏，而这个句柄
             * 之前只能由 EX5_WIN 自建窗口设置，于是画面一直是黑的（抓帧恒 5446B）。
             * 这里用环境变量把 qemu 的客户区窗口传过去，gfxstream 侧读它即可。 */
            {
                char hbuf[32];
                snprintf(hbuf, sizeof(hbuf), "%p", (void*)h);
                _putenv_s("EX5_HOST_HWND", hbuf);
                _putenv_s("EX5_NO_OWN_WIN", "1");
                LOGF("[p0-gfx] host window handed to gfxstream: EX5_HOST_HWND=%s\n", hbuf);
            }
            RECT cr = {};
            GetClientRect(h, &cr);
            int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
            const int wantW = winW;
            const int wantH = winH + g_capH[0];  /* frame client incl. strip */
            if (cw != wantW || ch != wantH) {
                /* DPI 缩放导致客户区不等于期望值：按差值修正一次（仍在显示之前） */
                LOGF("[p0-gfx] client %dx%d != %dx%d, adjusting\n", cw, ch, wantW, wantH);
                SetWindowPos(h, nullptr, 0, 0, outerW + (wantW - cw), outerH + (wantH - ch),
                             SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                GetClientRect(h, &cr);
                cw = cr.right - cr.left;
                ch = cr.bottom - cr.top;
            }
            g_clientW = cw;
            g_clientH = ch - g_capH[0];  /* content height (touch normalization) */
            {
                typedef UINT (WINAPI* GetDpiFn)(HWND);
                HMODULE u2 = GetModuleHandleA("user32.dll");
                GetDpiFn gd = u2 ? (GetDpiFn)(void*)GetProcAddress(u2, "GetDpiForWindow") : nullptr;
                LOGF("[p0-gfx] native window hwnd=%p (outer %dx%d client %dx%d) uiTid=%lu dpi=%u\n",
                     (void*)h, outerW, outerH, cw, ch, g_uiTid, gd ? gd(h) : 0);
            }
            InterlockedExchange(&g_winReady, 1);
            /* 首次 ShowWindow 会被 STARTUPINFO(SW_SHOWMINIMIZED) 顶掉 → 再调一次
             * 以正常尺寸显示；不做 SetForegroundWindow，不抢前台。 */
            if (!getenv("P0_POOL_HIDE_AT_BOOT")) {
                ShowWindow(h, SW_SHOWNORMAL);
                ShowWindow(h, SW_SHOWNOACTIVATE);
                UpdateWindow(h);
            } else {
                LOGF("[p0-gfx] P0_POOL_HIDE_AT_BOOT=1: main window starts hidden\n");
            }
            MSG msg;
            for (;;) {
                /* 1s 超时轮询：窗口被谁 Hide 掉了就拉回来，同时保证消息始终在泵 */
                MsgWaitForMultipleObjects(0, nullptr, FALSE, 1000, QS_ALLINPUT);
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    if (msg.message == WM_QUIT) return;
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
                /* 进程由 -WindowStyle Minimized 启动时，首次 ShowWindow 会被
                 * STARTUPINFO 的 SW_SHOWMINIMIZED 顶掉 → 窗口在 (-32000,-32000)。
                 * 这里用 IsIconic 兜住，强制 RESTORE。 */
                /* 默认不碰窗口：子窗口（GL surface）挂上来之后，父窗口的
                 * ShowWindow/SetWindowPos 会触发子窗口 WS_VISIBLE 变化与重绘，
                 * 与 gfxstream 在 PostWorker 线程里持有并 present 的 EGL surface
                 * 打架，NVIDIA 驱动在 DrvPresentBuffers 里写空指针。
                 * 官方窗口由 Qt 自己管，从头到尾只有一次 setupSubWindow。
                 * Reshow-on-hide behaviour removed (§47 audit). */
            }
        }).detach();
        /* 等 UI 线程把窗口建好（最多 5s） */
        for (int i = 0; i < 500 && !g_hwnd; ++i) Sleep(10);
        if (!g_hwnd) LOGF("[p0-gfx] window not created, skip subwindow\n");
        /* g_hwnd is published before client rect adjustment; wait until the
         * final client size is available so showOpenGLSubwindow receives the
         * P0_DISPLAY_SIZE-sized client instead of the 1280x720 defaults. */
        for (int i = 0; i < 500 && g_hwnd && !InterlockedCompareExchange(&g_winReady, 0, 0); ++i)
            Sleep(10);
        if (g_hwnd && !InterlockedCompareExchange(&g_winReady, 0, 0))
            LOGF("[p0-gfx] window size not ready after 5s, using cw=%dx%d\n", g_clientW, g_clientH);
    }

    if (g_hwnd && sRenderer) {
        struct ShowArg { int w, h; };
        static ShowArg s_show;
        s_show.w = g_clientW;
        s_show.h = g_clientH;
        auto doShow = [](void* p) {
            auto* a = (ShowArg*)p;
            HWND h = g_hwnd;
            /* P0_NO_SUBWIN：走 gfxstream 的 hideWindow 路径 —— 不创建子窗口、
             * 也不创建挂在子窗口上的 window surface（等价官方 -no-window 的
             * headless 呈现）。用来单变量判定"ANGLE-D3D11 崩溃 / ANGLE-GL 把
             * guest 卡住"是不是 window surface 造成的。 */
            bool hideSub = getenv("P0_NO_SUBWIN") != nullptr;
            /* P0_POST_CB：走"官方 Qt 的 onPost 消费"这条路 —— 不要 GL 子窗口
             * （GL 与 GDI 在同一 HWND 上抢绘制会打崩 nvoglv64），窗口只用 GDI
             * 贴 onPost 送来的 RGBA 帧。 */
            if (getenv("P0_POST_CB") && getenv("P0_POST_NOSUB")) {
                LOGF("[p0-gfx] P0_POST_CB: skip showOpenGLSubwindow, present via onPost+GDI\n");
                return;
            }
            bool ok = sRenderer->showOpenGLSubwindow(h, 0, g_capH[0], a->w, a->h,
                                                     g_dispW, g_dispH, 1.0f, 0.0f,
                                                     true, hideSub);
            LOGF_ALWAYS("[p0-gfx] showOpenGLSubwindow -> %d (client %dx%d, fb %dx%d)\n", (int)ok,
                 a->w, a->h, g_dispW, g_dispH);
            /* 刷新率真正的设置点：RenderWindow 已在 showOpenGLSubwindow 内建好，
             * 此时 RendererImpl::setVsyncHz 才能穿过 `if (mRenderWindow)` 守卫，
             * 经 CMD_SET_VSYNC_HZ → FrameBuffer::Impl::setVsyncHz → VsyncThread 周期。 */
            if (ok) {
                const char* vhz = getenv("P0_VSYNC_HZ");
                if (vhz && atoi(vhz) > 0) {
                    sRenderer->setVsyncHz(atoi(vhz));
                    LOGF("[p0-gfx] setVsyncHz(%d) applied AFTER subwindow\n", atoi(vhz));
                }
            }
            LOGF("[p0-gfx] after show: visible=%d\n", (int)IsWindowVisible(h));
            p0_subclass_gfx_child(h);
            /* 关键：gfxstream 的 WinSurface(WGL) 直接拿子窗口的 DC 去 wglMakeCurrent，
             * 而 native_sub_window_win32.cpp 只建了 CS_OWNDC 子窗口，**没有**
             * SetPixelFormat。DC 上没有像素格式 → wglMakeCurrent 失败 → 所有 GL
             * 绘制都落不到这个窗口上（离屏 pbuffer 照常画，所以日志一切正常、窗口恒黑）。
             * 这里给 gfxstream 建出来的子窗口补上像素格式，然后请它 repaint 一次。 */
            if (getenv("P0_SUBWIN_PF")) {
                struct FindCtx { HWND found; };
                FindCtx fc = {nullptr};
                EnumChildWindows(h, [](HWND c, LPARAM lp) -> BOOL {
                    *(HWND*)lp = c;
                    return FALSE;
                }, (LPARAM)&fc.found);
                if (fc.found) {
                    HDC cdc = GetDC(fc.found);
                    PIXELFORMATDESCRIPTOR pfd = {};
                    pfd.nSize = sizeof(pfd);
                    pfd.nVersion = 1;
                    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
                    pfd.iPixelType = PFD_TYPE_RGBA;
                    pfd.cColorBits = 32;
                    pfd.cAlphaBits = 8;
                    pfd.cDepthBits = 24;
                    pfd.cStencilBits = 8;
                    int pf = GetPixelFormat(cdc);
                    BOOL sok = TRUE;
                    if (pf <= 0) {
                        pf = ChoosePixelFormat(cdc, &pfd);
                        sok = (pf > 0) ? SetPixelFormat(cdc, pf, &pfd) : FALSE;
                    }
                    LOGF("[p0-gfx] subwin hwnd=%p existing_pf=%d chosen=%d set=%d\n",
                         (void*)fc.found, GetPixelFormat(cdc), pf, (int)sok);
                    InvalidateRect(fc.found, nullptr, TRUE);
                    UpdateWindow(fc.found);
                } else {
                    LOGF("[p0-gfx] subwin not found\n");
                }
            }
            /* 默认不再 ShowWindow/SetWindowPos：见上面 UI 循环里的说明。
             * 官方（Qt）在这一步之后也不动窗口，只有 setupSubWindow 一次。 */
        };
        p0_run_ui_sync(doShow, &s_show);
    }

    /* 官方模拟器的出画方式不是 post 回调，而是 useSubWindow=true +
     * showOpenGLSubwindow(hwnd)：guest 的 post 走 PostWorker，直接 blit 到原生窗口。
     * 37.4.2 的 FrameBuffer::setPostCallback 在 onPost 分支里会 start readback thread
     * 并 waitQueuedItems()，在 we 这里持有 m_lock 的情况下直接死等（实测卡住 init），
     * 所以默认不注册，只在 P0_POST_CB=1 时尝试。 */
    if (getenv("P0_POST_CB")) {
        /* 官方 gpu_frame.cpp:133 用的是 BGRA readback（true），GDI 的 32bpp BI_RGB
         * 正好就是 BGRA 顺序，可以直接 StretchDIBits。 */
        sRenderer->setPostCallback(p0_on_post, nullptr, true, 0);
        LOGF("[p0-gfx] post callback registered\n");
    }
    /* 注册 opengles pipe 服务（官方 android_init_opengles_pipe 等价） */
    android::AndroidPipe::Service::add(std::make_unique<EmuglPipe::Service>());
    LOGF("[p0-gfx] opengles pipe service registered\n");
    /* 注册 qemud:adb 服务（官方 AdbGuestPipe 等价），给 guest 的 adbd 一条宿主通道 */
    android::AndroidPipe::Service::add(std::make_unique<AdbPipe::Service>());
    LOGF("[p0-adb] qemud:adb pipe service registered\n");

    if (getenv("P0_GFX_WARM")) {
        g_warm = sRenderer->createRenderChannel(nullptr, 0xFFFFFFFFu);
        LOGF("[p0-gfx] warm channel created %p\n", (void*)g_warm.get());
    }
    if (getenv("P0_GFX_SELFTEST")) {
        /* 自测：直接把 guest 首包序列喂给 RenderChannel，验证后端是否产回包 */
        RenderChannelPtr ch = sRenderer->createRenderChannel(nullptr, 0xFFFFFFFFu);
        if (!ch) {
            LOGF("[p0-self] createRenderChannel failed\n");
        } else {
            static const unsigned char kSeq[] = {
                0x00,0x00,0x00,0x00,
                0x55,0x27,0x00,0x00, 0x10,0x00,0x00,0x00, 0x00,0x04,0x00,0x00, 0x00,0x04,0x00,0x00,
                0x10,0x27,0x00,0x00, 0x08,0x00,0x00,0x00,
            };
            ChannelBuffer b;
            b.resize_noinit(sizeof(kSeq));
            memcpy(b.data(), kSeq, sizeof(kSeq));
            if (getenv("P0_GFX_SELFTEST_SPLIT")) {
                /* 变体 B：像 guest 一样分成 4 / 16 / 8 三段写入 */
                auto pushBytes = [&](const unsigned char* p, size_t n) {
                    ChannelBuffer o;
                    o.resize_noinit(n);
                    memcpy(o.data(), p, n);
                    auto r = ch->tryWrite(std::move(o));
                    LOGF("[p0-self] split write %zu -> %d\n", n, (int)r);
                    Sleep(3);
                };
                if (getenv("P0_GFX_SELFTEST_THREAD")) {
                    /* 变体 C：由另一个线程写入，模拟 vCPU 线程 */
                    std::thread([&, ch]() {
                        Sleep(5);
                        pushBytes(kSeq, 4);
                        pushBytes(kSeq + 4, 16);
                        pushBytes(kSeq + 20, 8);
                    }).detach();
                } else {
                    Sleep(getenv("P0_GFX_SELFTEST_DELAY") ? atoi(getenv("P0_GFX_SELFTEST_DELAY")) : 20);
                    pushBytes(kSeq, 4);
                    pushBytes(kSeq + 4, 16);
                    pushBytes(kSeq + 20, 8);
                }
            } else {
                auto wr = ch->tryWrite(std::move(b));
                LOGF("[p0-self] flags+hello write=%d state=%d\n", (int)wr, (int)ch->state());
            }
            for (int i = 0; i < 40; ++i) {
                ChannelBuffer out;
                auto rd = ch->tryRead(&out);
                if (rd == IoResult::Ok) {
                    char hex[3 * 96 + 1];
                    int p = 0;
                    size_t n = out.size() > 96 ? 96 : out.size();
                    for (size_t k = 0; k < n; ++k)
                        p += snprintf(hex + p, sizeof(hex) - p, "%02x ", (unsigned char)out.data()[k]);
                    LOGF("[p0-self] reply #%d size=%zu hex=[%s]\n", i, out.size(), hex);
                } else if (rd == IoResult::Error) {
                    LOGF("[p0-self] reply #%d ERROR\n", i);
                    break;
                }
                Sleep(5);
            }
            LOGF("[p0-self] done state=%d\n", (int)ch->state());
            ch->stop();
        }
    }
    return 0;
}

/* 供 p0_pipe_services.cpp（GLProcessPipe）调用：官方 GLProcessPipe 构造时
 * android_onGuestGraphicsProcessCreate(m_uniqueId)，宿主据此建立 per-process
 * 资源表（否则 gfxstream 报 "Failed to find process owned resources for puid N"）。 */
extern "C" void p0_gfx_process_create(unsigned long long id)
{
    LOGF("[p0-gfx] guest graphics process create ENTER id=%llu\n", id);
    if (sRenderer) sRenderer->onGuestGraphicsProcessCreate((uint64_t)id);
    LOGF("[p0-gfx] guest graphics process create id=%llu\n", id);
}

extern "C" void p0_gfx_process_cleanup(unsigned long long id)
{
    if (sRenderer) sRenderer->cleanupProcGLObjects((uint64_t)id);
    LOGF("[p0-gfx] guest graphics process cleanup id=%llu\n", id);
}

/* P0 media host -> gfxstream color buffer bridge.
 * Called from aemu-host-common MediaH264DecoderWin getImage (hostColorBuffer path).
 * Pixel data is packed according to `order`: 0=i420(Y,U,V), 1=yv12(Y,V,U), 2=nv12. */
extern "C" int p0_media_update_color_buffer(uint32_t handle, int x, int y, int width, int height,
                                            const void* pixels, int order)
{
    if (!sRenderer) {
        LOGF("[p0-media] update_color_buffer: renderer not ready\n");
        return -1;
    }
    auto* ops = sRenderer->getVirtioGpuOps();
    if (!ops || !ops->update_color_buffer) {
        LOGF("[p0-media] update_color_buffer: virtio gpu ops unavailable\n");
        return -2;
    }
    ops->update_color_buffer(handle, x, y, width, height, 0x1908 /*GL_RGBA*/,
                             0x1401 /*GL_UNSIGNED_BYTE*/, const_cast<void*>(pixels));
    static std::atomic<int> s_count{0};
    int n = s_count.fetch_add(1);
    if (n < 12 || (n % 120) == 0) {
        LOGF("[p0-media] update_color_buffer #%d handle=%u %dx%d order=%d\n", n, handle, width,
             height, order);
    }
    return 0;
}

