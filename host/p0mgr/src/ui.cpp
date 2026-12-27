// 管理器 GUI（Dear ImGui + Win32 + Direct3D 11）：
//   主页（应用列表 + 运行状态 + 实例控制） / 选项（冻结遮罩、快捷方式、目录、数据）
//   自绘主题（跟随系统明暗）、圆角卡片、状态胶囊；保留单实例转发与优雅关机链路。
#include "ui.h"

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <commdlg.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <malloc.h>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#include "catalog.h"
#include "common.h"
#include "ipc.h"
#include "json.h"
#include "shortcut.h"
#include "ui_glyphs.generated.h"  // build.ps1 生成：src 内所有非 ASCII 字符的 UTF-8 转义（供字体子集覆盖）

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "shell32.lib")

// imgui_impl_win32.h intentionally keeps this declaration inside #if 0 to
// avoid dragging <windows.h> into the header; the app copies it here.
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace p0 {

const wchar_t* kSelfPipe = L"\\\\.\\pipe\\p0mgr";
const wchar_t* kMutexName = L"Local\\P0MgrSingleInstance";

namespace {

// ---------------- 全局状态 ----------------
Engine* g_eng = nullptr;
HWND g_hwnd = nullptr;
bool g_testMode = false;
bool g_closing = false;
bool g_swapOccluded = false;

// 托盘：关闭主窗只隐藏，进程/引擎 worker/单实例管道继续驻留。
bool g_windowHidden = false;
bool g_exitRequested = false;     // 真正退出：WM_CLOSE 不再隐藏
bool g_exitWaitingStop = false;   // 托盘“关闭实例并退出”后台停止中
bool g_trayAdded = false;
HICON g_appIcon = nullptr;
UINT g_taskbarCreatedMsg = 0;
NOTIFYICONDATAW g_nid{};
std::wstring g_trayTip;
std::thread g_exitStopThread;
// 宿主注销/关机（WM_QUERYENDSESSION / WM_ENDSESSION）：
// 管理器默认隐藏到托盘（无可见顶层窗口），按 Windows 文档推荐做法：
//   WM_QUERYENDSESSION 里 ShutdownBlockReasonCreate 后直接返回 TRUE（不阻止关机，
//   同时让系统给 WM_ENDSESSION 30s 处理窗口，而不是隐藏窗口默认的 5s）；
//   WM_ENDSESSION(TRUE) 里同步优雅停止实例（受总预算约束），完成后再销毁阻塞原因并退出。
// 注意：不能返回 FALSE 后异步停实例——系统会紧接发送 WM_ENDSESSION(FALSE) 取消会话，
// 并把管理器留在托盘（实例虽已停但管理器不退出）。
bool g_hostExitBlocking = false;   // ShutdownBlockReasonCreate 已持有
const wchar_t* kHostExitReason = L"正在关闭 Android 实例，请稍候…";
enum { ID_TRAY_OPEN = 1, ID_TRAY_EXIT = 2 };

// 按需渲染：仅在输入/状态变化/动画期间出帧，空闲时不占 GPU。
// （旧实现每帧无条件 Render + Present(1,0)，弱 GPU 上闲置也持续 20-30% 占用。）
bool g_uiDirty = true;
uint64_t g_forceFramesUntilMs = 0;   // 输入后短时连帧，让点击/弹层/动画走完
uint64_t g_toastWallUntilMs = 0;     // toast 消失的墙钟时刻（用于定时唤醒）
uint64_t g_frameCount = 0;
uint64_t g_uiLoopStartMs = 0;
int g_tab = 0;  // 0 应用 / 1 选项

// 局部刷新：只重绘发生变化的矩形（实例状态卡 / 底部 toast / 头部），
// 避免每秒时钟、加载转圈等小动画触发整窗填充与全屏 Present。
RECT g_uiCardRect = {0, 0, 0, 0};
RECT g_uiHeaderRect = {0, 0, 0, 0};
RECT g_uiFooterRect = {0, 0, 0, 0};
bool g_cardRectValid = false;

UINT g_dpi = 96;
float g_scale = 1.0f;

UINT QueryWindowEffectiveDpi(HWND hwnd) {
    if (!hwnd) return 0;
    typedef UINT(WINAPI* FnGetDpiForWindow)(HWND);
    static FnGetDpiForWindow fn = nullptr;
    static bool probed = false;
    if (!probed) {
        probed = true;
        HMODULE u = GetModuleHandleW(L"user32.dll");
        if (u) fn = (FnGetDpiForWindow)(void*)GetProcAddress(u, "GetDpiForWindow");
    }
    if (fn) {
        UINT d = fn(hwnd);
        if (d >= 72 && d <= 960) return d;
    }
    HDC dc = GetDC(hwnd);
    if (!dc) return 0;
    UINT d = (UINT)GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(hwnd, dc);
    return (d >= 72 && d <= 960) ? d : 0;
}

// 单实例转发服务端线程
PipeServer g_selfSrv;
std::thread g_selfThread;
std::atomic<bool> g_selfStop{false};

// D3D11
ID3D11Device* g_dev = nullptr;
ID3D11DeviceContext* g_ctx = nullptr;
ID3D11DeviceContext1* g_ctx1 = nullptr;
IDXGISwapChain* g_swap = nullptr;
IDXGISwapChain1* g_swap1 = nullptr;
ID3D11RenderTargetView* g_rtv = nullptr;    // 后台缓冲 RTV（FLIP_SEQUENTIAL 保留内容，局部重绘直接画在它上面）
UINT g_sceneW = 0, g_sceneH = 0;            // 后台缓冲尺寸（沿用旧名，供布局/裁剪使用）
bool g_swapFlip = false;                    // FLIP_SEQUENTIAL swapchain（支持脏矩形 Present1）
bool g_dirtyPresent = false;                // Present1 脏矩形是否可用（失败自动降级全量 Present）
bool g_backendReady = false;

// ImGui 字体
ImFont* g_fontBody = nullptr;
ImFont* g_fontBold = nullptr;

struct Palette {
    bool dark = false;
    ImVec4 bg, header, card, cardBorder, text, dim;
    ImVec4 accent, accentHover, accentPressed, onAccent;
    ImVec4 sep, green, amber, gray, red;
};
Palette g_pal;

struct UiApp {
    std::string pkg;
    std::string label;
};

struct IconEntry {
    ID3D11ShaderResourceView* srv = nullptr;
    uint64_t lastFrame = 0;
};

std::vector<UiApp> g_apps;
std::map<std::string, IconEntry> g_iconCache;
uint64_t g_uiFrameSerial = 0;
const size_t kIconCacheMax = 24;  // 图标缓存上限（24×64²≈0.4MB @200%），只保留当前帧用到/最近用过的图标

// 字形集合：常用 2500 字 + 源码字 + 动态文本补字（目录标签/toast/错误/安装路径与输出）
std::set<unsigned int> g_baseGlyphs;     // 基础范围查表（只建一次）
bool g_baseGlyphsReady = false;
std::set<unsigned int> g_dynGlyphs;      // 基础范围之外的动态码点（BMP）
bool g_fontsNeedRebuild = false;
uint64_t g_fontRebuildAtMs = 0;
uint64_t g_lastFontRebuildMs = 0;

// 动画限帧：转圈（停止/重启实例）与安装 APK 加载圈统一 15fps
const uint64_t kAnimFrameIntervalMs = 67;  // 1000/15 ≈ 66.7ms
uint64_t g_animNextFrameMs = 0;
bool g_animForceFull = false;              // 动画限帧期间攒下的整帧刷新请求（状态变化），到帧槽再画
HANDLE g_animWaitTimer = nullptr;  // 高精度可等待定时器：动画帧槽精准 15fps（普通 MsgWait 超时按 15.6ms 取整会掉到 ~13fps）
RECT g_installModalRect = {0, 0, 0, 0};
bool g_installRectValid = false;
RECT g_installSpinRect = {0, 0, 0, 0};      // 安装模态加载圈动画脏矩形（仅右上角加载圈区域）
bool g_installSpinRectValid = false;
RECT g_spinnerDirtyRect = {0, 0, 0, 0};     // 实例按钮转圈动画脏矩形（仅忙碌按钮区域）
bool g_spinnerRectValid = false;
std::string g_selectedPkg;
std::string g_ctxPkg;
bool g_appsDirty = true;

std::string g_errorText;
bool g_errorPending = false;
bool g_errorOpen = false;
bool g_errorScrollTop = true;
bool g_errorCopied = false;
// APK 安装模态框状态
bool g_installPending = false;
bool g_installOpen = false;
bool g_installScrollTop = true;
bool g_installFollowTail = true;
bool g_installCopied = false;
size_t g_installSeenOutput = 0;
InstallState g_installSeenState = InstallState::None;
std::string g_toast;
double g_toastUntil = 0.0;
// 设置应用后：若改动含需重启生效项且实例正在运行，弹窗询问是否立即重启。
bool g_restartAskPending = false;
bool g_restartAskOpen = false;
std::string g_restartAskFields;

// 列表行的“双击打开”：自己按抬起事件计时，不用 ImGui 的 IsMouseDoubleClicked
// （后者以按下事件计数，触摸滑动会被误判成双击）。
struct RowTapState {
    std::string pkg;
    uint64_t ms = 0;
    ImVec2 pos{0.0f, 0.0f};
};
RowTapState g_rowTap;
constexpr uint64_t kRowDoubleTapMs = 420;      // 两次抬起的最长间隔
constexpr float kRowDoubleTapTolPx = 24.0f;    // 两次点击允许的偏移（逻辑 px）

// ---------------- 基础工具 ----------------
ImVec4 WithA(const ImVec4& c, float a) { return ImVec4(c.x, c.y, c.z, a); }
ImU32 ToU32(const ImVec4& c) { return ImGui::ColorConvertFloat4ToU32(c); }

bool SystemDarkTheme() {
    DWORD val = 1, sz = sizeof(val);
    LSTATUS st = RegGetValueW(HKEY_CURRENT_USER,
                              L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                              L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &sz);
    return st == ERROR_SUCCESS && val == 0;
}

Palette MakePalette() {
    Palette p;
    p.dark = SystemDarkTheme();
    if (p.dark) {
        p.bg = ImVec4(0.106f, 0.106f, 0.114f, 1.0f);
        p.header = ImVec4(0.125f, 0.125f, 0.133f, 1.0f);
        p.card = ImVec4(0.157f, 0.157f, 0.169f, 1.0f);
        p.cardBorder = ImVec4(0.235f, 0.235f, 0.251f, 1.0f);
        p.text = ImVec4(0.93f, 0.93f, 0.94f, 1.0f);
        p.dim = ImVec4(0.60f, 0.60f, 0.65f, 1.0f);
        p.accent = ImVec4(0.376f, 0.804f, 1.0f, 1.0f);
        p.accentHover = ImVec4(0.52f, 0.85f, 1.0f, 1.0f);
        p.accentPressed = ImVec4(0.30f, 0.72f, 0.92f, 1.0f);
        p.onAccent = ImVec4(0.05f, 0.09f, 0.13f, 1.0f);
        p.sep = ImVec4(0.22f, 0.22f, 0.24f, 1.0f);
        p.green = ImVec4(0.32f, 0.82f, 0.48f, 1.0f);
        p.amber = ImVec4(0.98f, 0.74f, 0.25f, 1.0f);
        p.gray = ImVec4(0.50f, 0.50f, 0.55f, 1.0f);
        p.red = ImVec4(0.96f, 0.42f, 0.42f, 1.0f);
    } else {
        p.bg = ImVec4(0.957f, 0.957f, 0.965f, 1.0f);
        p.header = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
        p.card = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
        p.cardBorder = ImVec4(0.87f, 0.87f, 0.89f, 1.0f);
        p.text = ImVec4(0.10f, 0.10f, 0.12f, 1.0f);
        p.dim = ImVec4(0.42f, 0.42f, 0.47f, 1.0f);
        p.accent = ImVec4(0.0f, 0.373f, 0.722f, 1.0f);
        p.accentHover = ImVec4(0.0f, 0.45f, 0.82f, 1.0f);
        p.accentPressed = ImVec4(0.0f, 0.30f, 0.60f, 1.0f);
        p.onAccent = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
        p.sep = ImVec4(0.88f, 0.88f, 0.90f, 1.0f);
        p.green = ImVec4(0.06f, 0.60f, 0.30f, 1.0f);
        p.amber = ImVec4(0.78f, 0.49f, 0.0f, 1.0f);
        p.gray = ImVec4(0.55f, 0.55f, 0.60f, 1.0f);
        p.red = ImVec4(0.78f, 0.15f, 0.15f, 1.0f);
    }
    return p;
}

std::string FormatUptime(uint64_t sinceMs) {
    if (!sinceMs) return "";
    uint64_t sec = (NowMs() - sinceMs) / 1000;
    uint64_t h = sec / 3600, m = (sec % 3600) / 60, s = sec % 60;
    char buf[48];
    if (h)
        snprintf(buf, sizeof(buf), "%llu:%02llu:%02llu", (unsigned long long)h, (unsigned long long)m,
                 (unsigned long long)s);
    else
        snprintf(buf, sizeof(buf), "%02llu:%02llu", (unsigned long long)m, (unsigned long long)s);
    return buf;
}

// ---------------- 触控输入（WM_TOUCH -> 列表拖动/惯性滚动 + 合成鼠标点击） ----------------
// 触摸设备上 RegisterTouchWindow 后系统不再把触摸提升为鼠标消息，因此：
//   - 单击/双击：向 ImGui 注入触摸源（TouchScreen）的按下/抬起，复用原有按钮/行点击逻辑；
//   - 纵向拖动：若起点所在的 ImGui 窗口（或祖先）可纵向滚动，则直接改其 ScrollTarget；
//     超过阈值即取消待处理的点击（发送 FarPos+Up），松手后按速度继续惯性滑动直到衰减；
//   - 仅跟踪第一个触点，其余触点忽略（列表单指滑动即可）。
struct TouchSynthEvent {
    int kind;  // 0=pos 1=far 2=button down 3=button up
    float x, y;
};

struct TouchState {
    bool active = false;    // 当前有主触点在屏上
    bool moved = false;     // 已超过拖动阈值（本次触摸不再是点击）
    bool dragging = false;  // 正在拖动可滚动列表
    bool inertia = false;   // 松手后的惯性滚动中
    bool suppressTap = false;  // 本次触摸不产生点击（落指用于刹停惯性滚动）
    DWORD pointerId = 0;
    float startX = 0, startY = 0;
    float curX = 0, curY = 0;
    float lastY = 0;
    uint64_t downMs = 0, lastMoveMs = 0, lastInertiaMs = 0;
    ImGuiWindow* target = nullptr;
    ImGuiID targetId = 0;
    float baseScroll = 0;   // 拖动起始时目标的 Scroll.y
    float scrollPos = 0;    // 当前滚动位置（px）
    float velocity = 0;     // 滚动速度（内容 px/s，正=向下滚动/内容上移）
};

TouchState g_touch;
std::deque<TouchSynthEvent> g_touchSynth;

bool TouchLogEnabled() {
    static int s = -1;
    if (s < 0) s = EnvFlag("P0MGR_TOUCH_LOG") ? 1 : 0;
    return s != 0;
}

float ClampF(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

ImGuiWindow* FindTouchScrollTarget(float x, float y) {
    if (!ImGui::GetCurrentContext()) return nullptr;
    ImGuiWindow* hovered = nullptr;
    ImGuiWindow* under = nullptr;
    ImGui::FindHoveredWindowEx(ImVec2(x, y), false, &hovered, &under);
    for (ImGuiWindow* w = hovered; w; w = w->ParentWindow) {
        if (w->ScrollMax.y > 0.5f && !(w->Flags & ImGuiWindowFlags_NoScrollWithMouse)) return w;
    }
    return nullptr;
}

void TouchQueue(int kind, float x = 0.0f, float y = 0.0f) { g_touchSynth.push_back({kind, x, y}); }

void TouchCancelPendingClick() {
    if (g_touch.suppressTap) return;  // 本来就没按下过，不用取消
    TouchQueue(1);  // FarPos
    TouchQueue(3);  // ButtonUp
}

void TouchDown(DWORD id, float x, float y) {
    if (g_touch.active) return;  // 忽略第二触点
    /* 惯性滚动中落指 = 想刹停列表，不是点击：本次手势只用于继续拖动，
     * 不向 ImGui 注入按下（否则松手就成了点击/双击，正是滑动点开应用的来源）。 */
    const bool stopFling = g_touch.inertia;
    g_touch = TouchState{};
    g_touch.inertia = false;
    g_touch.active = true;
    g_touch.suppressTap = stopFling;
    g_touch.pointerId = id;
    g_touch.startX = g_touch.curX = x;
    g_touch.startY = g_touch.curY = g_touch.lastY = y;
    g_touch.downMs = g_touch.lastMoveMs = NowMs();
    g_touch.target = FindTouchScrollTarget(x, y);
    g_touch.targetId = g_touch.target ? g_touch.target->ID : 0;
    g_touch.baseScroll = g_touch.target ? g_touch.target->Scroll.y : 0.0f;
    g_touch.scrollPos = g_touch.baseScroll;
    if (!stopFling) {
        TouchQueue(0, x, y);
        TouchQueue(2);  // ButtonDown
    }
    g_uiDirty = true;
    if (TouchLogEnabled())
        Logf("TOUCH down id=%lu x=%.1f y=%.1f target=%s maxScroll=%.1f scroll=%.1f%s", (unsigned long)id, x, y,
             g_touch.target ? g_touch.target->Name : "(none)", g_touch.target ? g_touch.target->ScrollMax.y : 0.0f,
             g_touch.baseScroll, stopFling ? " (stop-fling, no click)" : "");
}

void TouchMove(DWORD id, float x, float y) {
    if (!g_touch.active || id != g_touch.pointerId) return;
    const uint64_t now = NowMs();
    const float s = g_scale > 0.0f ? g_scale : 1.0f;
    const float threshold = 8.0f * s;
    if (!g_touch.moved) {
        const float dx = x - g_touch.startX;
        const float dy = y - g_touch.startY;
        if (fabsf(dx) > threshold || fabsf(dy) > threshold) {
            g_touch.moved = true;
            TouchCancelPendingClick();
            if (g_touch.target && g_touch.targetId != 0 && g_touch.target->ID == g_touch.targetId &&
                g_touch.target->ScrollMax.y > 0.5f) {
                g_touch.dragging = true;
                g_touch.baseScroll = g_touch.target->Scroll.y;
                g_touch.scrollPos = g_touch.baseScroll;
                g_touch.velocity = 0.0f;
            }
            if (TouchLogEnabled())
                Logf("TOUCH drag %s x=%.1f y=%.1f target=%s", g_touch.dragging ? "start" : "cancel", x, y,
                     g_touch.target ? g_touch.target->Name : "(none)");
        }
    }
    if (g_touch.moved && g_touch.dragging && g_touch.target && g_touch.target->ID == g_touch.targetId) {
        ImGuiWindow* w = g_touch.target;
        const float dyStep = g_touch.lastY - y;  // 手指上滑 -> dyStep>0 -> 内容上移/滚动增大
        const float dt = (float)(now - g_touch.lastMoveMs) / 1000.0f;
        g_touch.scrollPos = ClampF(g_touch.baseScroll + (g_touch.startY - y), 0.0f, w->ScrollMax.y);
        if (dt > 0.0005f) {
            float inst = dyStep / dt;
            if (inst > 12000.0f) inst = 12000.0f;
            if (inst < -12000.0f) inst = -12000.0f;
            g_touch.velocity = g_touch.velocity * 0.60f + inst * 0.40f;
        }
        w->ScrollTarget.y = g_touch.scrollPos;
        w->ScrollTargetCenterRatio.y = 0.0f;
        w->ScrollTargetEdgeSnapDist.y = 0.0f;
        g_uiDirty = true;
    }
    g_touch.lastY = g_touch.curY = y;
    g_touch.curX = x;
    g_touch.lastMoveMs = now;
    if (!g_touch.moved) g_uiDirty = true;
}

void TouchUp(DWORD id) {
    if (!g_touch.active || id != g_touch.pointerId) return;
    const uint64_t now = NowMs();
    if (g_touch.dragging && g_touch.target && g_touch.target->ID == g_touch.targetId) {
        ImGuiWindow* w = g_touch.target;
        float v = (now - g_touch.lastMoveMs > 80) ? 0.0f : g_touch.velocity;
        if (fabsf(v) > 250.0f && w->ScrollMax.y > 0.5f) {
            g_touch.inertia = true;
            g_touch.lastInertiaMs = now;
            g_touch.velocity = v;
            w->ScrollTarget.y = g_touch.scrollPos;
            w->ScrollTargetCenterRatio.y = 0.0f;
            w->ScrollTargetEdgeSnapDist.y = 0.0f;
            if (TouchLogEnabled()) Logf("TOUCH fling start v=%.0f scroll=%.1f", v, g_touch.scrollPos);
        } else {
            g_touch.velocity = 0.0f;
            if (TouchLogEnabled()) Logf("TOUCH drag end scroll=%.1f v=%.0f", g_touch.scrollPos, v);
        }
        g_uiDirty = true;
    } else if (!g_touch.moved && !g_touch.suppressTap) {
        TouchQueue(0, g_touch.curX, g_touch.curY);
        TouchQueue(3);
        if (TouchLogEnabled()) Logf("TOUCH tap x=%.1f y=%.1f", g_touch.curX, g_touch.curY);
    }
    g_touch.active = false;
    g_touch.dragging = false;
    g_touch.pointerId = 0;
}

// 返回 true 表示本帧需要重绘（惯性仍在滑动或刚结束需出最终帧）
bool TouchTick(uint64_t nowMs) {
    if (!g_touch.inertia) return false;
    ImGuiWindow* w = g_touch.target;
    if (!w || g_touch.targetId == 0 || w->ID != g_touch.targetId) {
        g_touch.inertia = false;
        return false;
    }
    const double dtSec = (double)(nowMs - g_touch.lastInertiaMs) / 1000.0;
    g_touch.lastInertiaMs = nowMs;
    if (dtSec <= 0.0) return true;
    const float dt = (float)(dtSec > 0.05 ? 0.05 : dtSec);
    const float maxS = w->ScrollMax.y;
    if (maxS <= 0.5f) {
        g_touch.inertia = false;
        return false;
    }
    float v = g_touch.velocity;
    float pos = g_touch.scrollPos + v * dt;
    v *= expf(-4.5f * dt);
    if (pos <= 0.0f) {
        pos = 0.0f;
        v = 0.0f;
    } else if (pos >= maxS) {
        pos = maxS;
        v = 0.0f;
    }
    g_touch.scrollPos = pos;
    g_touch.velocity = v;
    w->ScrollTarget.y = pos;
    w->ScrollTargetCenterRatio.y = 0.0f;
    w->ScrollTargetEdgeSnapDist.y = 0.0f;
    if (fabsf(v) < 30.0f) {
        g_touch.inertia = false;
        if (TouchLogEnabled()) Logf("TOUCH fling end scroll=%.1f", pos);
    }
    return true;
}

// 每帧在 ImGui_ImplWin32_NewFrame 之后、ImGui::NewFrame 之前调用：
// 注入触摸合成的鼠标事件；同时保证触摸按住期间位置不被后端 OS 光标回退覆盖。
void FeedTouchToImGui() {
    if (!ImGui::GetCurrentContext()) {
        g_touchSynth.clear();
        return;
    }
    ImGuiIO& io = ImGui::GetIO();
    if (g_touch.active) {
        io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
        if (g_touch.dragging || g_touch.moved)
            io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        else
            io.AddMousePosEvent(g_touch.curX, g_touch.curY);
    }
    for (const auto& e : g_touchSynth) {
        io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
        switch (e.kind) {
            case 0: io.AddMousePosEvent(e.x, e.y); break;
            case 1: io.AddMousePosEvent(-FLT_MAX, -FLT_MAX); break;
            case 2: io.AddMouseButtonEvent(0, true); break;
            case 3: io.AddMouseButtonEvent(0, false); break;
            default: break;
        }
    }
    g_touchSynth.clear();
}

void OnTouchMessage(HWND h, WPARAM w, LPARAM l) {
    const UINT count = (UINT)w;
    if (count == 0 || count > 10) {
        if (l) CloseTouchInputHandle((HTOUCHINPUT)l);
        return;
    }
    TOUCHINPUT ti[10] = {};
    if (!GetTouchInputInfo((HTOUCHINPUT)l, count, ti, sizeof(TOUCHINPUT))) {
        if (l) CloseTouchInputHandle((HTOUCHINPUT)l);
        return;
    }
    g_forceFramesUntilMs = NowMs() + 300;
    for (UINT i = 0; i < count; ++i) {
        POINT pt;
        pt.x = (LONG)llround((double)ti[i].x / 100.0);
        pt.y = (LONG)llround((double)ti[i].y / 100.0);
        ScreenToClient(h, &pt);
        const float x = (float)pt.x;
        const float y = (float)pt.y;
        if (ti[i].dwFlags & TOUCHEVENTF_DOWN) {
            if (GetForegroundWindow() != h) SetForegroundWindow(h);
            TouchDown(ti[i].dwID, x, y);
        } else if (ti[i].dwFlags & TOUCHEVENTF_UP) {
            TouchUp(ti[i].dwID);
        } else if (ti[i].dwFlags & TOUCHEVENTF_MOVE) {
            TouchMove(ti[i].dwID, x, y);
        }
    }
    CloseTouchInputHandle((HTOUCHINPUT)l);
    g_uiDirty = true;
}

// ---------------- 图标纹理（WIC 解码 PNG -> 缩小到显示尺寸 -> DX11 SRV） ----------------
// 图标显示尺寸约 28*s px（200% 为 56px）；按显示尺寸下采样解码（32/64/128…），
// 不再为 56px 显示保留 256×256 RGBA（0.25MB/个 → 64² 约 0.016MB/个）。
int IconDecodeSize() {
    const int need = (int)std::ceil(28.0f * g_scale);
    int px = 16;
    while (px < need && px < 256) px <<= 1;
    return px;
}

ID3D11ShaderResourceView* LoadPngTexture(const std::wstring& path) {
    if (!g_dev || !FileExists(path)) return nullptr;
    static IWICImagingFactory* s_fac = nullptr;
    if (!s_fac) {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&s_fac))))
            return nullptr;
    }
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICBitmapScaler* scaler = nullptr;
    IWICFormatConverter* conv = nullptr;
    ID3D11ShaderResourceView* out = nullptr;
    if (SUCCEEDED(s_fac->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                   WICDecodeMetadataCacheOnLoad, &dec)) &&
        dec && SUCCEEDED(dec->GetFrame(0, &frame)) && frame) {
        IWICBitmapSource* src = frame;
        UINT ow = 0, oh = 0;
        if (SUCCEEDED(frame->GetSize(&ow, &oh)) && ow > 0 && oh > 0) {
            const UINT maxDim = ow > oh ? ow : oh;
            const int target = IconDecodeSize();
            if ((int)maxDim > target) {
                const double k = (double)target / (double)maxDim;
                const UINT dw = (UINT)std::max(1L, std::lround((double)ow * k));
                const UINT dh = (UINT)std::max(1L, std::lround((double)oh * k));
                if (SUCCEEDED(s_fac->CreateBitmapScaler(&scaler)) && scaler &&
                    SUCCEEDED(scaler->Initialize(frame, dw, dh, WICBitmapInterpolationModeFant))) {
                    src = scaler;
                }
            }
        }
        if (SUCCEEDED(s_fac->CreateFormatConverter(&conv)) && conv &&
            SUCCEEDED(conv->Initialize(src, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                       WICBitmapPaletteTypeCustom))) {
            UINT w = 0, h = 0;
            if (SUCCEEDED(conv->GetSize(&w, &h)) && w > 0 && h > 0 && w <= 1024 && h <= 1024) {
                std::vector<unsigned char> px((size_t)w * h * 4);
                if (SUCCEEDED(conv->CopyPixels(nullptr, w * 4, (UINT)px.size(), px.data()))) {
                    for (size_t i = 0; i + 3 < px.size(); i += 4) {
                        unsigned char b = px[i];
                        px[i] = px[i + 2];
                        px[i + 2] = b;
                    }
                    D3D11_TEXTURE2D_DESC td{};
                    td.Width = w;
                    td.Height = h;
                    td.MipLevels = 1;
                    td.ArraySize = 1;
                    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    td.SampleDesc.Count = 1;
                    td.Usage = D3D11_USAGE_IMMUTABLE;
                    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    D3D11_SUBRESOURCE_DATA sd{};
                    sd.pSysMem = px.data();
                    sd.SysMemPitch = w * 4;
                    ID3D11Texture2D* tex = nullptr;
                    if (SUCCEEDED(g_dev->CreateTexture2D(&td, &sd, &tex)) && tex) {
                        g_dev->CreateShaderResourceView(tex, nullptr, &out);
                        tex->Release();
                    }
                }
            }
        }
    }
    if (conv) conv->Release();
    if (scaler) scaler->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    return out;
}

// 基础字形集合（常用 2500 字 + 源码非 ASCII 字）查表；用于判断动态字符是否真的新增
void BuildBaseGlyphLookup() {
    if (g_baseGlyphsReady) return;
    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    ImFontGlyphRangesBuilder rb;
    rb.AddRanges(atlas->GetGlyphRangesChineseSimplifiedCommon());
    rb.AddText(kP0UiExtraGlyphs);
    static ImVector<ImWchar> r;
    r.clear();
    rb.BuildRanges(&r);
    for (int i = 0; i + 1 < r.Size; i += 2) {
        for (unsigned int c = (unsigned int)r[i]; c != 0 && c <= (unsigned int)r[i + 1]; ++c)
            g_baseGlyphs.insert(c);
    }
    g_baseGlyphsReady = true;
}

// 把文本里的 BMP 码点加入动态字形集合；有新字则安排一次图集重建（≤800ms 节流，避免安装日志流式输出反复重建）
void EnsureDynamicGlyphs(const std::string& text) {
    if (text.empty()) return;
    BuildBaseGlyphLookup();
    bool added = false;
    const unsigned char* p = (const unsigned char*)text.data();
    const size_t n = text.size();
    size_t i = 0;
    while (i < n) {
        const unsigned int c0 = p[i];
        if (c0 < 0x80) { ++i; continue; }
        unsigned int cp = 0;
        int extra = 0;
        if ((c0 & 0xE0) == 0xC0) { cp = c0 & 0x1F; extra = 1; }
        else if ((c0 & 0xF0) == 0xE0) { cp = c0 & 0x0F; extra = 2; }
        else if ((c0 & 0xF8) == 0xF0) { cp = c0 & 0x07; extra = 3; }
        else { ++i; continue; }
        if (i + (size_t)extra >= n) break;
        bool ok = true;
        for (int k = 1; k <= extra; ++k) {
            const unsigned char cc = p[i + (size_t)k];
            if ((cc & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!ok) { ++i; continue; }
        i += (size_t)extra + 1;
        if (cp < 0x80 || cp > 0xFFFF || (cp >= 0xD800 && cp <= 0xDFFF)) continue;  // 非 BMP 不进 16 位 ImWchar
        if (g_baseGlyphs.find(cp) != g_baseGlyphs.end()) continue;
        if (g_dynGlyphs.insert(cp).second) added = true;
    }
    if (added) {
        g_fontsNeedRebuild = true;
        const uint64_t now = NowMs();
        uint64_t at = now;
        if (g_lastFontRebuildMs != 0 && now < g_lastFontRebuildMs + 800)
            at = g_lastFontRebuildMs + 800;
        g_fontRebuildAtMs = at;
    }
}

void ClearIconCache() {
    for (auto& kv : g_iconCache) {
        if (kv.second.srv) kv.second.srv->Release();
    }
    g_iconCache.clear();
}

// 按需图标缓存：滚动到哪行才加载哪行图标，LRU 上限 kIconCacheMax，RefreshApps 再清已下架包
ID3D11ShaderResourceView* IconForPkg(const std::string& pkg) {
    auto it = g_iconCache.find(pkg);
    if (it == g_iconCache.end()) {
        ID3D11ShaderResourceView* tex = LoadPngTexture(CatalogStore::PngPath(pkg));
        IconEntry e;
        e.srv = tex;
        e.lastFrame = g_uiFrameSerial;
        it = g_iconCache.emplace(pkg, e).first;
    } else {
        it->second.lastFrame = g_uiFrameSerial;
    }
    while (g_iconCache.size() > kIconCacheMax) {
        auto victim = g_iconCache.end();
        for (auto e = g_iconCache.begin(); e != g_iconCache.end(); ++e) {
            if (e->second.lastFrame == g_uiFrameSerial) continue;  // 本帧还被绘制命令引用，不能释放
            if (victim == g_iconCache.end() || e->second.lastFrame < victim->second.lastFrame) victim = e;
        }
        if (victim == g_iconCache.end()) break;
        if (victim->second.srv) victim->second.srv->Release();
        g_iconCache.erase(victim);
    }
    return it->second.srv;
}

void RefreshApps() {
    if (!g_eng) return;
    auto apps = g_eng->Apps();
    std::vector<UiApp> out;
    out.reserve(apps.size());
    std::set<std::string> active;
    for (auto& a : apps) {
        UiApp u;
        u.pkg = a.pkg;
        u.label = a.label;
        EnsureDynamicGlyphs(a.label);  // 应用名（新装/改名的中文标签）动态补字
        active.insert(a.pkg);
        out.push_back(std::move(u));
    }
    g_apps = std::move(out);
    for (auto it = g_iconCache.begin(); it != g_iconCache.end();) {
        if (!active.count(it->first)) {  // 已不在目录中的包，释放 SRV 并从缓存移除
            if (it->second.srv) it->second.srv->Release();
            it = g_iconCache.erase(it);
        } else {
            ++it;
        }
    }
    if (!g_selectedPkg.empty()) {
        bool found = false;
        for (auto& a : g_apps)
            if (a.pkg == g_selectedPkg) found = true;
        if (!found) g_selectedPkg.clear();
    }
}

std::string LabelOf(const std::string& pkg) {
    for (auto& a : g_apps)
        if (a.pkg == pkg) return a.label.empty() ? a.pkg : a.label;
    return pkg;
}

// ---------------- 动作 ----------------
void DoOpenPkg(const std::string& pkg) {
    if (!g_eng || pkg.empty()) return;
    Logf("UI open pkg=%s", pkg.c_str());
    g_eng->PostLaunch(pkg);
}

void DoStopPkg(const std::string& pkg) {
    if (!g_eng || pkg.empty()) return;
    Logf("UI stop pkg=%s", pkg.c_str());
    g_eng->PostClose(pkg);
}

void ShowToast(const std::string& msg) {
    EnsureDynamicGlyphs(msg);
    g_toast = msg;
    g_toastUntil = ImGui::GetTime() + 6.0;
    g_toastWallUntilMs = NowMs() + 6000;  // 到点唤醒重绘一次让 toast 消失
    g_uiDirty = true;
}

void ShowError(const std::string& msg) {
    EnsureDynamicGlyphs(msg);
    g_errorText = msg;
    g_errorScrollTop = true;
    g_errorCopied = false;
    if (!g_testMode) {
        g_errorPending = true;
        g_uiDirty = true;
    }
}

void DoShortcutPkg(LinkWhere where, const std::string& pkg) {
    if (!g_eng || pkg.empty()) return;
    std::wstring lnk = CreateShortcut(where, pkg, g_eng->TitleOf(pkg));
    if (lnk.empty()) {
        ShowError(WideToUtf8(L"创建快捷方式失败，详见 logs\\p0mgr.log。"));
    } else {
        ShowToast("已创建快捷方式：" + WideToUtf8(lnk));
    }
}

void DoRefreshSelected() {
    if (g_eng) g_eng->PostRefreshCatalog(true);
}

void DoInstallApk() {
    if (!g_eng) return;
    wchar_t buf[32768] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFilter = L"Android APK (*.apk)\0*.apk\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = (DWORD)_countof(buf);
    ofn.lpstrTitle = L"选择要安装的 APK";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        std::wstring path(buf);
        Logf("UI install apk path=%ls", path.c_str());
        g_eng->PostInstallApk(path);
    }
}

// ---------------- 样式与字体 ----------------
void ApplyStyleAndFonts(bool rebuildFonts) {
    g_pal = MakePalette();
    const float s = g_scale;
    ImGuiStyle& st = ImGui::GetStyle();
    st = ImGuiStyle();
    st.WindowPadding = ImVec2(16 * s, 14 * s);
    st.FramePadding = ImVec2(12 * s, 7 * s);
    st.ItemSpacing = ImVec2(10 * s, 8 * s);
    st.ItemInnerSpacing = ImVec2(8 * s, 6 * s);
    st.CellPadding = ImVec2(10 * s, 8 * s);
    st.ScrollbarSize = 10 * s;
    st.GrabMinSize = 10 * s;
    st.WindowRounding = 0.0f;
    st.ChildRounding = 10 * s;
    st.FrameRounding = 6 * s;
    st.PopupRounding = 8 * s;
    st.ScrollbarRounding = 6 * s;
    st.GrabRounding = 6 * s;
    st.WindowBorderSize = 0.0f;
    st.ChildBorderSize = 1.0f;
    st.PopupBorderSize = 1.0f;
    st.FrameBorderSize = 0.0f;
    st.TabBorderSize = 0.0f;
    st.WindowMinSize = ImVec2(100 * s, 100 * s);
    st.AntiAliasedLines = true;
    st.AntiAliasedFill = true;

    const Palette& p = g_pal;
    st.Colors[ImGuiCol_Text] = p.text;
    st.Colors[ImGuiCol_TextDisabled] = p.dim;
    st.Colors[ImGuiCol_WindowBg] = p.bg;
    st.Colors[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    st.Colors[ImGuiCol_PopupBg] = p.card;
    st.Colors[ImGuiCol_Border] = p.cardBorder;
    st.Colors[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
    st.Colors[ImGuiCol_FrameBg] = WithA(p.text, 0.07f);
    st.Colors[ImGuiCol_FrameBgHovered] = WithA(p.text, 0.11f);
    st.Colors[ImGuiCol_FrameBgActive] = WithA(p.text, 0.15f);
    st.Colors[ImGuiCol_TitleBg] = p.card;
    st.Colors[ImGuiCol_TitleBgActive] = p.card;
    st.Colors[ImGuiCol_TitleBgCollapsed] = p.card;
    st.Colors[ImGuiCol_MenuBarBg] = p.card;
    st.Colors[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    st.Colors[ImGuiCol_ScrollbarGrab] = WithA(p.text, 0.20f);
    st.Colors[ImGuiCol_ScrollbarGrabHovered] = WithA(p.text, 0.30f);
    st.Colors[ImGuiCol_ScrollbarGrabActive] = WithA(p.text, 0.38f);
    st.Colors[ImGuiCol_CheckMark] = p.accent;
    st.Colors[ImGuiCol_SliderGrab] = p.accent;
    st.Colors[ImGuiCol_SliderGrabActive] = p.accentHover;
    st.Colors[ImGuiCol_Button] = WithA(p.text, p.dark ? 0.09f : 0.05f);
    st.Colors[ImGuiCol_ButtonHovered] = WithA(p.text, p.dark ? 0.14f : 0.09f);
    st.Colors[ImGuiCol_ButtonActive] = WithA(p.text, p.dark ? 0.19f : 0.13f);
    st.Colors[ImGuiCol_Header] = WithA(p.accent, 0.14f);
    st.Colors[ImGuiCol_HeaderHovered] = WithA(p.accent, 0.20f);
    st.Colors[ImGuiCol_HeaderActive] = WithA(p.accent, 0.26f);
    st.Colors[ImGuiCol_Separator] = p.sep;
    st.Colors[ImGuiCol_SeparatorHovered] = p.accent;
    st.Colors[ImGuiCol_SeparatorActive] = p.accent;
    st.Colors[ImGuiCol_ResizeGrip] = WithA(p.accent, 0.25f);
    st.Colors[ImGuiCol_TableHeaderBg] = p.card;
    st.Colors[ImGuiCol_TableBorderStrong] = p.cardBorder;
    st.Colors[ImGuiCol_TableBorderLight] = p.sep;
    st.Colors[ImGuiCol_Tab] = p.card;
    st.Colors[ImGuiCol_TabHovered] = p.accent;
    st.Colors[ImGuiCol_TabSelected] = p.accent;
    st.Colors[ImGuiCol_TabSelectedOverline] = p.accent;
    st.Colors[ImGuiCol_TabDimmed] = p.card;
    st.Colors[ImGuiCol_TabDimmedSelected] = p.accent;
    st.Colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, p.dark ? 0.45f : 0.25f);
    st.Colors[ImGuiCol_NavHighlight] = p.accent;

    if (rebuildFonts) {
        ImGuiIO& io = ImGui::GetIO();
        io.Fonts->Clear();
        const char* bodyPath =
            FileExists(L"C:\\Windows\\Fonts\\msyh.ttc") ? "C:\\Windows\\Fonts\\msyh.ttc" : "C:\\Windows\\Fonts\\simsun.ttc";
        // 正文 = 常用 2500 字 + 源码非 ASCII 字 + 动态补字（目录标签/toast/错误/安装路径与输出）：
        // 不再烘焙完整 CJK 21631 字（200% 下 4096×8192/128MB）；常用字兜底 99%+，动态补“哔/哩”等
        // 应用名用字与运行期任意文本，目录/文本变化时重建图集（见 EnsureDynamicGlyphs / 主循环）。
        ImFontGlyphRangesBuilder bodyRb;
        bodyRb.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
        bodyRb.AddText(kP0UiExtraGlyphs);
        for (unsigned int cp : g_dynGlyphs)
            if (cp > 0x7F && cp <= 0xFFFF) bodyRb.AddChar((ImWchar)cp);
        static ImVector<ImWchar> bodyRanges;
        bodyRanges.clear();
        bodyRb.BuildRanges(&bodyRanges);
        g_fontBody = io.Fonts->AddFontFromFileTTF(bodyPath, 15.5f * s, nullptr, bodyRanges.Data);
        if (!g_fontBody) g_fontBody = io.Fonts->AddFontDefault();
        static const char* kHeadline = "P0 管理器 应用 选项 冻结画面 快捷方式 应用目录 数据目录 提示 确定 关于";
        ImFontGlyphRangesBuilder rb;
        rb.AddRanges(io.Fonts->GetGlyphRangesDefault());
        rb.AddText(kHeadline);
        rb.AddText(kP0UiExtraGlyphs);
        static ImVector<ImWchar> ranges;
        rb.BuildRanges(&ranges);
        const char* boldPath =
            FileExists(L"C:\\Windows\\Fonts\\msyhbd.ttc") ? "C:\\Windows\\Fonts\\msyhbd.ttc" : bodyPath;
        g_fontBold = io.Fonts->AddFontFromFileTTF(boldPath, 17.0f * s, nullptr, ranges.Data);
        if (!g_fontBold) g_fontBold = g_fontBody;
        io.FontDefault = g_fontBody;
        io.Fonts->Build();
        // TTF 原文件缓冲（msyh.ttc+msyhbd.ttc≈36MB）只在 Build 时用，保留会长期占私有 WS ~35MB；
        // 释放输入数据（字形/图集/字体对象保留）；下次重建字体前 ApplyStyleAndFonts 会重新加载。
        io.Fonts->ClearInputData();
        g_lastFontRebuildMs = NowMs();
        if (g_backendReady && g_dev) {
            ImGui_ImplDX11_InvalidateDeviceObjects();
            // 立即解开上下文/管线对旧字体纹理的引用再重建，否则每次重建旧 32MB 图集纹理滞留（实测 +32MB/次）
            if (g_ctx) {
                g_ctx->ClearState();
                g_ctx->Flush();
            }
        }
    }
}

// ---------------- D3D11 ----------------
// FLIP_SEQUENTIAL 后台缓冲内容跨 Present 保留：局部刷新直接在后台缓冲上 Clear 脏矩形/裁剪绘制，
// Present1 只提交脏矩形；不再额外分配/拷贝全窗场景纹理（200% 下省 ~9.3MB 显存与每帧拷贝）。
// 若环境只能回退 DISCARD（后台缓冲不保留），则每帧整帧重绘（见主循环 g_dirtyPresent）。
void CreateRenderTarget() {
    if (!g_swap || !g_dev) return;
    if (g_rtv) {
        g_rtv->Release();
        g_rtv = nullptr;
    }
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(g_swap->GetBuffer(0, IID_PPV_ARGS(&bb))) || !bb) return;
    D3D11_TEXTURE2D_DESC bd{};
    bb->GetDesc(&bd);
    g_sceneW = bd.Width;
    g_sceneH = bd.Height;
    if (FAILED(g_dev->CreateRenderTargetView(bb, nullptr, &g_rtv))) g_rtv = nullptr;
    bb->Release();
}

void CleanupRenderTarget() {
    // 先解绑并 Flush，确保 ResizeBuffers 前运行时不持有后台缓冲引用
    if (g_ctx) {
        ID3D11RenderTargetView* nullRtv = nullptr;
        g_ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
        g_ctx->Flush();
    }
    if (g_rtv) {
        g_rtv->Release();
        g_rtv = nullptr;
    }
    g_sceneW = 0;
    g_sceneH = 0;
}

bool CreateDeviceD3D(HWND hWnd) {
    // 优先 FLIP_SEQUENTIAL（保留后台缓冲内容并支持 Present1 脏矩形局部呈现，直接在其上局部重绘）；
    // 老驱动/环境不支持时回退到 DISCARD：后台缓冲不保留，退化为每帧整帧重绘+Present。
    bool created = false;
    bool flip = false;
    for (int attempt = 0; attempt < 2 && !created; ++attempt) {
        const bool wantFlip = (attempt == 0);
        DXGI_SWAP_CHAIN_DESC sd{};
        sd.BufferCount = 2;
        sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.BufferDesc.RefreshRate.Numerator = 60;
        sd.BufferDesc.RefreshRate.Denominator = 1;
        sd.Flags = wantFlip ? 0 : DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow = hWnd;
        sd.SampleDesc.Count = 1;
        sd.SampleDesc.Quality = 0;
        sd.Windowed = TRUE;
        sd.SwapEffect = wantFlip ? DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL : DXGI_SWAP_EFFECT_DISCARD;

        D3D_FEATURE_LEVEL featureLevel;
        const D3D_FEATURE_LEVEL levels[2] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
        HRESULT res = D3D11CreateDeviceAndSwapChain(
                nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd, &g_swap,
                &g_dev, &featureLevel, &g_ctx);
        if (res == DXGI_ERROR_UNSUPPORTED) {
            res = D3D11CreateDeviceAndSwapChain(
                    nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd, &g_swap,
                    &g_dev, &featureLevel, &g_ctx);
        }
        if (SUCCEEDED(res) && g_swap && g_dev && g_ctx) {
            created = true;
            flip = wantFlip;
        } else {
            if (g_ctx) { g_ctx->Release(); g_ctx = nullptr; }
            if (g_dev) { g_dev->Release(); g_dev = nullptr; }
            if (g_swap) { g_swap->Release(); g_swap = nullptr; }
        }
    }
    if (!created || !g_swap || !g_dev || !g_ctx) return false;
    g_swapFlip = flip;
    if (flip) {
        g_swap->QueryInterface(IID_PPV_ARGS(&g_swap1));
        g_dev->QueryInterface(IID_PPV_ARGS(&g_ctx1));
        g_dirtyPresent = (g_swap1 != nullptr);
    } else {
        g_dirtyPresent = false;
    }
    Logf("UI D3D11 swapchain effect=%s present1=%d", flip ? "FLIP_SEQUENTIAL" : "DISCARD",
         g_dirtyPresent ? 1 : 0);
    CreateRenderTarget();
    return g_rtv != nullptr && g_sceneW != 0 && g_sceneH != 0;
}

void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_swap1) {
        g_swap1->Release();
        g_swap1 = nullptr;
    }
    if (g_ctx1) {
        g_ctx1->Release();
        g_ctx1 = nullptr;
    }
    if (g_swap) {
        g_swap->Release();
        g_swap = nullptr;
    }
    if (g_ctx) {
        g_ctx->Release();
        g_ctx = nullptr;
    }
    if (g_dev) {
        g_dev->Release();
        g_dev = nullptr;
    }
}

// ---------------- 局部重绘 / 脏矩形呈现 ----------------
static RECT IntersectUiRect(const RECT& a, const RECT& b) {
    RECT r;
    r.left = std::max(a.left, b.left);
    r.top = std::max(a.top, b.top);
    r.right = std::min(a.right, b.right);
    r.bottom = std::min(a.bottom, b.bottom);
    return r;
}

static void MergeUiRects(std::vector<RECT>& rects) {
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0; i < rects.size() && !changed; ++i) {
            for (size_t j = i + 1; j < rects.size(); ++j) {
                RECT inter = IntersectUiRect(rects[i], rects[j]);
                if (inter.right >= inter.left && inter.bottom >= inter.top) {
                    rects[i].left = std::min(rects[i].left, rects[j].left);
                    rects[i].top = std::min(rects[i].top, rects[j].top);
                    rects[i].right = std::max(rects[i].right, rects[j].right);
                    rects[i].bottom = std::max(rects[i].bottom, rects[j].bottom);
                    rects.erase(rects.begin() + (ptrdiff_t)j);
                    changed = true;
                    break;
                }
            }
        }
    }
}

// 把 ImGui 的每个绘制命令裁剪到脏矩形内，只栅格化/填充该区域。
// 修改的 ClipRect 在返回前完整恢复，不污染下一帧。
static void RenderImGuiClippedToRects(ImDrawData* dd, const std::vector<RECT>& rects) {
    struct ClipBackup {
        ImDrawCmd* cmd;
        ImVec4 clip;
    };
    std::vector<ClipBackup> backup;
    for (int n = 0; n < dd->CmdListsCount; ++n) {
        ImDrawList* dl = dd->CmdLists[n];
        for (int i = 0; i < dl->CmdBuffer.Size; ++i) {
            ImDrawCmd& cmd = dl->CmdBuffer[i];
            backup.push_back(ClipBackup{&cmd, cmd.ClipRect});
        }
    }
    for (const RECT& r : rects) {
        const ImVec4 clip((float)r.left, (float)r.top, (float)r.right, (float)r.bottom);
        for (ClipBackup& b : backup) {
            ImVec4 c = b.clip;
            c.x = std::max(c.x, clip.x);
            c.y = std::max(c.y, clip.y);
            c.z = std::min(c.z, clip.z);
            c.w = std::min(c.w, clip.w);
            b.cmd->ClipRect = c;
        }
        ImGui_ImplDX11_RenderDrawData(dd);
    }
    for (ClipBackup& b : backup) b.cmd->ClipRect = b.clip;
}

// ---------------- 绘制小件 ----------------
void DrawPill(ImDrawList* dl, ImVec2 rightCenter, const char* text, ImU32 bg, ImU32 fg, float fontSize) {
    const float s = g_scale;
    const float padX = 9 * s, padY = 3 * s;
    const ImVec2 ts = g_fontBody->CalcTextSizeA(fontSize, 10000.0f, 0.0f, text);
    const float w = ts.x + padX * 2;
    const float h = ts.y + padY * 2;
    const ImVec2 a(rightCenter.x - w, rightCenter.y - h * 0.5f);
    dl->AddRectFilled(a, ImVec2(a.x + w, a.y + h), bg, h * 0.5f);
    dl->AddText(g_fontBody, fontSize, ImVec2(a.x + padX, a.y + padY), fg, text);
}

void DrawFallbackIcon(ImDrawList* dl, ImVec2 pos, float sz, const UiApp& a) {
    unsigned hash = 2166136261u;
    const std::string& label = a.label.empty() ? a.pkg : a.label;
    for (char c : label) hash = (hash ^ (unsigned char)c) * 16777619u;
    const float hue = (float)(hash % 360) / 360.0f;
    const ImU32 col = ImGui::ColorConvertFloat4ToU32(ImColor::HSV(hue, 0.45f, 0.72f));
    dl->AddRectFilled(pos, ImVec2(pos.x + sz, pos.y + sz), col, 7 * g_scale);
    std::string first;
    if (!label.empty()) {
        first.push_back(label[0]);
        for (size_t i = 1; i < label.size() && ((unsigned char)label[i] & 0xC0) == 0x80; ++i) first.push_back(label[i]);
    }
    const float fs = sz * 0.5f;
    const ImVec2 ts = g_fontBody->CalcTextSizeA(fs, 1000.0f, 0.0f, first.c_str());
    dl->AddText(g_fontBody, fs, ImVec2(pos.x + (sz - ts.x) * 0.5f, pos.y + (sz - ts.y) * 0.5f),
                IM_COL32(255, 255, 255, 255), first.c_str());
}

void SectionHeader(const char* title) {
    ImGui::Spacing();
    ImGui::PushFont(g_fontBold);
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
    ImGui::Spacing();
}

void DimWrapped(const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, g_pal.dim);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

// 实例控制按钮（自绘）：支持置灰与忙碌态下“文字 + 旋转加载圈”。
bool InstanceButton(const char* label, const char* id, ImVec2 size, bool enabled, bool busy, float s) {
    ImGui::PushID(id);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("##btn", size) && enabled;
    const bool hov = enabled && ImGui::IsItemHovered();
    const bool act = enabled && ImGui::IsItemActive();
    ImGui::PopID();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const Palette& pal = g_pal;
    ImVec4 bg = WithA(pal.text, pal.dark ? 0.09f : 0.05f);
    if (hov) bg = WithA(pal.text, pal.dark ? 0.14f : 0.09f);
    if (act) bg = WithA(pal.text, pal.dark ? 0.19f : 0.13f);
    if (!enabled) bg = WithA(pal.text, pal.dark ? 0.05f : 0.035f);
    dl->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), ToU32(bg), 6 * s);
    const ImVec4 fg = enabled ? pal.text : pal.dim;
    const float fs = g_fontBody->FontSize;
    const ImVec2 ts = g_fontBody->CalcTextSizeA(fs, 1000.0f, 0.0f, label);
    const float sp = busy ? 12 * s : 0.0f;
    const float gap = busy ? 7 * s : 0.0f;
    const float total = ts.x + gap + sp;
    const float x0 = p.x + (size.x - total) * 0.5f;
    const float cy = p.y + size.y * 0.5f;
    if (busy) {
        g_spinnerDirtyRect = RECT{(LONG)std::floor(p.x - 2 * s), (LONG)std::floor(p.y - 2 * s),
                                  (LONG)std::ceil(p.x + size.x + 2 * s), (LONG)std::ceil(p.y + size.y + 2 * s)};
        g_spinnerRectValid = true;
        const ImVec2 c(x0 + sp * 0.5f, cy);
        const float r = 4.8f * s;
        const float th = 1.8f * s;
        dl->AddCircle(c, r, ToU32(WithA(fg, 0.25f)), 20, th);
        const float a0 = (float)(ImGui::GetTime() * 2.0 * 3.14159265358979323846 / 0.85);
        dl->PathArcTo(c, r, a0, a0 + 3.7f, 18);
        dl->PathStroke(ToU32(fg), 0, th);
    }
    dl->AddText(g_fontBody, fs, ImVec2(x0 + sp + gap, cy - ts.y * 0.5f), ToU32(fg), label);
    return clicked;
}

// ---------------- 主页 ----------------
void RenderHome() {
    const float s = g_scale;
    const float pad = 22 * s;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, 16 * s));
    ImGui::BeginChild("##home", ImVec2(0, ImGui::GetContentRegionAvail().y),
                      ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_None);
    ImDrawList* dl = ImGui::GetWindowDrawList();

    InstanceSnapshot snap{};
    if (g_eng) snap = g_eng->GetInstanceSnapshot();

    // ---- 实例状态卡片 ----
    {
        const ImVec2 cpos = ImGui::GetCursorScreenPos();
        const float cw = ImGui::GetContentRegionAvail().x;
        const float ch = 76 * s;
        g_uiCardRect = RECT{(LONG)std::floor(cpos.x - 3 * s), (LONG)std::floor(cpos.y - 3 * s),
                            (LONG)std::ceil(cpos.x + cw + 3 * s), (LONG)std::ceil(cpos.y + ch + 3 * s)};
        g_cardRectValid = true;
        dl->AddRectFilled(cpos, ImVec2(cpos.x + cw, cpos.y + ch), ToU32(g_pal.card), 10 * s);
        dl->AddRect(cpos, ImVec2(cpos.x + cw, cpos.y + ch), ToU32(g_pal.cardBorder), 10 * s, 0, 1.0f);

        const char* title = "实例未启动";
        std::string sub = "打开应用或点击“启动实例”时自动冷启动";
        ImVec4 dotCol = g_pal.gray;
        switch (snap.state) {
            case InstanceState::Stopped:
                break;
            case InstanceState::Starting:
                title = "实例启动中…";
                sub = "首次冷启动通常需要 20–30 秒";
                dotCol = g_pal.amber;
                break;
            case InstanceState::Running:
                title = "实例运行中（未连接）";
                sub = "QEMU 进程 PID " + std::to_string(snap.qemuPid) + "，正在尝试连接…";
                dotCol = g_pal.amber;
                break;
            case InstanceState::Ready: {
                title = "实例运行中";
                dotCol = g_pal.green;
                sub = snap.qemuPid ? "QEMU PID " + std::to_string(snap.qemuPid) : "已连接";
                std::string up = FormatUptime(snap.sinceMs);
                if (!up.empty()) sub += " · 已运行 " + up;
                break;
            }
        }
        if (snap.restarting) {
            title = "实例重启中…";
            sub = "正在停止旧实例并重新启动…";
            dotCol = g_pal.amber;
        }
        dl->AddCircleFilled(ImVec2(cpos.x + 24 * s, cpos.y + ch * 0.5f), 5 * s, ToU32(dotCol));
        dl->AddText(g_fontBody, g_fontBody->FontSize, ImVec2(cpos.x + 40 * s, cpos.y + 14 * s), ToU32(g_pal.text),
                    title);
        dl->AddText(g_fontBody, 12.5f * s, ImVec2(cpos.x + 40 * s, cpos.y + 42 * s), ToU32(g_pal.dim), sub.c_str());

        const bool stopping = snap.stopping;
        const bool restarting = snap.restarting;
        const bool busy = stopping || restarting;
        const bool canStart = (snap.state == InstanceState::Stopped || snap.state == InstanceState::Running) && !busy;
        const bool canStop = ((snap.state == InstanceState::Ready || snap.state == InstanceState::Running) ||
                              (snap.qemuPid != 0 && snap.pidAlive)) && !busy;
        const float bw = 92 * s, bh = 32 * s, gap = 8 * s;
        float bx = cpos.x + cw - 16 * s - (bw * 3 + gap * 2);
        const float by = cpos.y + (ch - bh) * 0.5f;
        ImGui::SetCursorScreenPos(ImVec2(bx, by));
        if (InstanceButton("启动实例", "##inststart", ImVec2(bw, bh), canStart, false, s) && g_eng)
            g_eng->PostStartInstance();
        bx += bw + gap;
        ImGui::SetCursorScreenPos(ImVec2(bx, by));
        if (InstanceButton(stopping ? "正在停止" : "停止实例", "##inststop", ImVec2(bw, bh), canStop, stopping, s) &&
            g_eng)
            g_eng->PostStopInstance();
        bx += bw + gap;
        ImGui::SetCursorScreenPos(ImVec2(bx, by));
        if (InstanceButton(restarting ? "正在重启" : "重启实例", "##instrestart", ImVec2(bw, bh), canStop, restarting, s) &&
            g_eng)
            g_eng->PostRestartInstance();

        ImGui::SetCursorScreenPos(ImVec2(cpos.x, cpos.y + ch + 12 * s));
    }

    // ---- 工具栏 ----
    const bool hasSel = !g_selectedPkg.empty();
    {
        ImGui::BeginDisabled(!hasSel);
        ImGui::PushStyleColor(ImGuiCol_Button, g_pal.accent);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, g_pal.accentHover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, g_pal.accentPressed);
        ImGui::PushStyleColor(ImGuiCol_Text, g_pal.onAccent);
        if (ImGui::Button("打开", ImVec2(84 * s, 32 * s))) DoOpenPkg(g_selectedPkg);
        ImGui::PopStyleColor(4);
        ImGui::SameLine(0, 8 * s);
        if (ImGui::Button("停止", ImVec2(84 * s, 32 * s))) DoStopPkg(g_selectedPkg);
        ImGui::EndDisabled();
        ImGui::SameLine(0, 16 * s);
        if (ImGui::Button("刷新列表", ImVec2(96 * s, 32 * s))) DoRefreshSelected();
        ImGui::SameLine(0, 8 * s);
        if (ImGui::Button("安装 APK", ImVec2(96 * s, 32 * s))) DoInstallApk();

        const ImVec2 wpos = ImGui::GetWindowPos();
        const float winR = wpos.x + ImGui::GetWindowWidth() - pad;
        const char* hint = "双击应用直接打开 · 右键更多操作";
        const float hfs = 12.5f * s;
        const ImVec2 hts = g_fontBody->CalcTextSizeA(hfs, 1000.0f, 0.0f, hint);
        dl->AddText(g_fontBody, hfs,
                    ImVec2(winR - hts.x, ImGui::GetCursorScreenPos().y - 32 * s + (32 * s - hts.y) * 0.5f),
                    ToU32(g_pal.dim), hint);
    }
    ImGui::Dummy(ImVec2(0, 2 * s));

    // ---- 应用列表 ----
    {
        const float avail = ImGui::GetContentRegionAvail().y;
        const float listH = avail > 80 * s ? avail : 80 * s;
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8 * s, 8 * s));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10 * s);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ToU32(g_pal.card));
        ImGui::PushStyleColor(ImGuiCol_Border, ToU32(g_pal.cardBorder));
        ImGui::BeginChild("##applist", ImVec2(0, listH), ImGuiChildFlags_Borders, ImGuiWindowFlags_None);
        ImDrawList* ldl = ImGui::GetWindowDrawList();

        if (g_apps.empty()) {
            const char* t1 = "暂无应用目录";
            const char* t2 = "连接实例后点击“刷新列表”从设备拉取应用";
            const float cx = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() * 0.5f;
            const float cy = ImGui::GetWindowPos().y + ImGui::GetWindowHeight() * 0.42f;
            const ImVec2 s1 = g_fontBody->CalcTextSizeA(g_fontBody->FontSize, 1000.0f, 0.0f, t1);
            const ImVec2 s2 = g_fontBody->CalcTextSizeA(12.5f * s, 1000.0f, 0.0f, t2);
            ldl->AddText(g_fontBody, g_fontBody->FontSize, ImVec2(cx - s1.x * 0.5f, cy), ToU32(g_pal.text), t1);
            ldl->AddText(g_fontBody, 12.5f * s, ImVec2(cx - s2.x * 0.5f, cy + s1.y + 6 * s), ToU32(g_pal.dim), t2);
        }

        const float rowH = 50 * s;
        const float iconSz = 28 * s;
        for (int i = 0; i < (int)g_apps.size(); ++i) {
            const UiApp& a = g_apps[(size_t)i];
            const ImVec2 rmin = ImGui::GetCursorScreenPos();
            const ImVec2 rsz(ImGui::GetContentRegionAvail().x, rowH);
            ImGui::PushID(i);
            /* 行点击只认“抬起”：InvisibleButton 默认 PressedOnClickRelease，松手时
             * 光标还在本行才算点击。旧代码用 IsItemClicked（按下即算）叠 ImGui 的
             * IsMouseDoubleClicked（也是按下计数），触摸滑动时会被判成点击/双击，
             * 滑动就点开了应用。 */
            const bool rowClicked = ImGui::InvisibleButton("##row", rsz);
            const bool hovered = ImGui::IsItemHovered();
            const bool rclick = ImGui::IsItemClicked(ImGuiMouseButton_Right);
            bool dbl = false;
            if (rowClicked) {
                const uint64_t now = NowMs();
                const ImVec2 mp = ImGui::GetIO().MousePos;
                const float tol = kRowDoubleTapTolPx * s;
                dbl = !g_rowTap.pkg.empty() && g_rowTap.pkg == a.pkg && now >= g_rowTap.ms &&
                      now - g_rowTap.ms <= kRowDoubleTapMs && fabsf(mp.x - g_rowTap.pos.x) <= tol &&
                      fabsf(mp.y - g_rowTap.pos.y) <= tol;
                g_selectedPkg = a.pkg;
                if (dbl) {
                    g_rowTap = RowTapState{};  // 双击已消费，连点三次不再重复打开
                } else {
                    g_rowTap.pkg = a.pkg;
                    g_rowTap.ms = now;
                    g_rowTap.pos = mp;
                }
            }
            if (rclick) {
                g_selectedPkg = a.pkg;
                g_ctxPkg = a.pkg;
            }
            if (dbl) DoOpenPkg(a.pkg);
            ImGui::PopID();
            if (rclick) ImGui::OpenPopup("##rowctx");  /* same ID scope as BeginPopup below */

            const bool rowVisible = ImGui::IsRectVisible(rmin, ImVec2(rmin.x + rsz.x, rmin.y + rowH));
            const bool selected = (g_selectedPkg == a.pkg);
            if (!rowVisible) continue;  // 离屏行不加载图标、不画文字/状态胶囊（滚动可见时才按需加载）
            if (selected) {
                ldl->AddRectFilled(rmin, ImVec2(rmin.x + rsz.x, rmin.y + rowH), ToU32(WithA(g_pal.accent, 0.14f)),
                                   8 * s);
                ldl->AddRectFilled(ImVec2(rmin.x, rmin.y + 9 * s), ImVec2(rmin.x + 3 * s, rmin.y + rowH - 9 * s),
                                   ToU32(g_pal.accent), 2 * s);
            } else if (hovered) {
                ldl->AddRectFilled(rmin, ImVec2(rmin.x + rsz.x, rmin.y + rowH), ToU32(WithA(g_pal.text, 0.05f)),
                                   8 * s);
            }

            const ImVec2 ipos(rmin.x + 12 * s, rmin.y + (rowH - iconSz) * 0.5f);
            ID3D11ShaderResourceView* iconSrv = IconForPkg(a.pkg);  // 仅可见行按需加载 + LRU
            if (iconSrv) {
                ldl->AddImage((ImTextureID)(intptr_t)iconSrv, ipos, ImVec2(ipos.x + iconSz, ipos.y + iconSz));
            } else {
                DrawFallbackIcon(ldl, ipos, iconSz, a);
            }
            const float tx = ipos.x + iconSz + 12 * s;
            const std::string& label = a.label.empty() ? a.pkg : a.label;
            ldl->AddText(g_fontBody, g_fontBody->FontSize, ImVec2(tx, rmin.y + 6 * s), ToU32(g_pal.text),
                         label.c_str());
            ldl->AddText(g_fontBody, 12.0f * s, ImVec2(tx, rmin.y + 29 * s), ToU32(g_pal.dim), a.pkg.c_str());

            AppRuntime rt{};
            if (g_eng) rt = g_eng->StateOf(a.pkg);
            std::string stText = "未运行";
            ImVec4 pillBg = WithA(g_pal.text, 0.08f), pillFg = g_pal.dim;
            if (rt.st == RunState::Live) {
                stText = "运行中 · 屏" + std::to_string(rt.disp);
                pillBg = WithA(g_pal.accent, 0.16f);
                pillFg = g_pal.accent;
            } else if (rt.st == RunState::Snapshot) {
                stText = "快照 · 屏" + std::to_string(rt.disp);
                pillBg = WithA(g_pal.amber, 0.16f);
                pillFg = g_pal.amber;
            }
            DrawPill(ldl, ImVec2(rmin.x + rsz.x - 14 * s, rmin.y + rowH * 0.5f), stText.c_str(), ToU32(pillBg),
                     ToU32(pillFg), 12.5f * s);
        }

        if (ImGui::BeginPopup("##rowctx")) {
            if (!g_ctxPkg.empty()) {
                const std::string lbl = LabelOf(g_ctxPkg);
                ImGui::TextDisabled("%s", lbl.c_str());
                ImGui::Separator();
                if (ImGui::MenuItem("打开")) DoOpenPkg(g_ctxPkg);
                if (ImGui::MenuItem("停止")) DoStopPkg(g_ctxPkg);
                ImGui::Separator();
                if (ImGui::MenuItem("创建桌面快捷方式")) DoShortcutPkg(LinkWhere::Desktop, g_ctxPkg);
                if (ImGui::MenuItem("创建开始菜单快捷方式")) DoShortcutPkg(LinkWhere::StartMenu, g_ctxPkg);
            }
            ImGui::EndPopup();
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(2);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

// ---------------- 文件共享辅助（选项页「文件共享」段） ----------------
static bool SameSharePreset(const SharePresetCfg& a, const SharePresetCfg& b) {
    return a.enabled == b.enabled && a.mode == b.mode;
}
static bool SameFileShare(const FileShareConfig& a, const FileShareConfig& b) {
    return a.enabled == b.enabled && a.recycleBin == b.recycleBin && a.debugLog == b.debugLog &&
           SameSharePreset(a.downloads, b.downloads) && SameSharePreset(a.documents, b.documents) &&
           SameSharePreset(a.pictures, b.pictures) && SameSharePreset(a.music, b.music) &&
           SameSharePreset(a.videos, b.videos) && a.custom.enabled == b.custom.enabled &&
           a.custom.name == b.custom.name && a.custom.hostPath == b.custom.hostPath &&
           a.custom.mode == b.custom.mode;
}

static std::string g_sharePickMsg;
static std::string g_sharePickReject;

// 选择自定义共享目录：只允许用户目录下的子目录；盘符根/用户目录根/其上级直接拒绝
static void PickShareFolder(std::string& hostPathOut, std::string& nameOut) {
    g_sharePickReject.clear();
    BROWSEINFOW bi{};
    bi.hwndOwner = GetActiveWindow();
    bi.lpszTitle = L"选择要共享给 Android 的文件夹（不能选盘符根或用户目录本身）";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return;
    wchar_t buf[MAX_PATH * 4] = {0};
    bool ok = SHGetPathFromIDListW(pidl, buf) != FALSE;
    CoTaskMemFree(pidl);
    if (!ok || !buf[0]) return;
    std::wstring w = buf;
    if (!ShareValidateCustomDir(w)) {
        g_sharePickReject = "不能共享盘符根、用户目录根或其上级目录，请选择用户目录下的子目录。";
        return;
    }
    hostPathOut = WideToUtf8(w);
    if (nameOut.empty()) {
        size_t p = hostPathOut.find_last_of("\\/");
        nameOut = (p == std::string::npos) ? hostPathOut : hostPathOut.substr(p + 1);
    }
}

// ---------------- 选项 ----------------
void RenderOptions() {
    const float s = g_scale;
    const float pad = 22 * s;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, 16 * s));
    const float actionsH = 78 * s;
    float scrollH = ImGui::GetContentRegionAvail().y - actionsH;
    if (scrollH < 120 * s) scrollH = 120 * s;
    ImGui::BeginChild("##options", ImVec2(0, scrollH),
                      ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_None);

    // 整页草稿：所有设置项先改本地，页尾“应用设置/放弃修改”对整页统一生效。
    // 关键：编辑期间不做 clamp（逐帧回写会干扰 InputInt 的逐字输入，正是 CPU 框输入不了的根因），
    //       只在提交时把值规整到合法范围。
    struct OptionsDraft {
        bool loaded = false;
        bool freeze = true;
        int mem = 3072, cpu = 4, ecpu = 4, idle = 300, smartIdle = 90, mode = 0, dataMax = 64;
        std::string zram = "lz4";
        float zramPct = 100.0f;  // ZRAM 容量占 guest 最大内存百分比（1..150）
        int policy = 1;  // 0=最小化内存占用, 1=智能管理
        bool workSet = true;  // 清空 QEMU 宿主工作集总开关
        bool vulkan = true;
        bool vkShim = false;       // ARM64：兼容包 Vulkan 兼容修复（P0_VK_YCBCR_SHIM）
        std::string vkIcd;         // ARM64：选择的 Vulkan ICD（compat/native/auto/路径）
        bool logEnabled = false;  // 全局日志开关（默认关）
        bool browserPass = true;  // 浏览器内链直通（默认开）
        bool browserDebug = false;  // 浏览器日志记录完整 URL
        float densityK = 0.65f;
        float fontScaleK = 1.05f;
        FileShareConfig fileCfg;
    };
    static OptionsDraft d;
    auto reloadFromEngine = [&]() {
        if (!g_eng) return;
        d.freeze = g_eng->FreezeMask();
        VmConfig c = g_eng->GetVmConfig();
        d.mem = c.memMb;
        d.cpu = c.cpuCores;
        d.ecpu = c.eCores;
        d.idle = c.idleTimeoutSec;
        d.smartIdle = c.smartIdleSec;
        d.dataMax = c.dataMaxGb;
        d.mode = (c.runMode == RunMode::Always) ? 1 : 0;
        d.zram = c.zramAlg;
        d.zramPct = (float)c.zramPct;
        d.policy = (c.memPolicy == MemPolicy::Minimize) ? 0 : 1;
        d.workSet = c.workingSetTrim;
        d.vulkan = c.vulkanEnabled;
        d.vkShim = c.vulkanShimEnabled;
        d.vkIcd = c.vulkanIcd;
        d.logEnabled = c.logEnabled;
        d.browserPass = c.browserPassThrough;
        d.browserDebug = c.browserDebugLog;
        d.fileCfg = c.fileShare;
        d.densityK = (float)c.densityK;
        d.fontScaleK = (float)c.fontScaleK;
        d.loaded = true;
    };
    if (!d.loaded && g_eng) reloadFromEngine();

    // dirty 直接对照 engine 当前值：应用后 worker 落盘即自动变为“已应用”，放弃则重载草稿。
    bool dirty = false;
    if (g_eng && d.loaded) {
        VmConfig c = g_eng->GetVmConfig();
        MemPolicy draftPolicy = (d.policy == 0) ? MemPolicy::Minimize : MemPolicy::Smart;
        dirty = (d.freeze != g_eng->FreezeMask() || d.mem != c.memMb || d.cpu != c.cpuCores ||
                 d.ecpu != c.eCores ||
                 d.idle != c.idleTimeoutSec || d.smartIdle != c.smartIdleSec || d.dataMax != c.dataMaxGb ||
                 d.mode != (int)c.runMode || d.zram != c.zramAlg ||
                 fabsf(d.zramPct - (float)c.zramPct) > 0.05f || draftPolicy != c.memPolicy ||
                 d.workSet != c.workingSetTrim ||
                 d.vulkan != c.vulkanEnabled || d.vkShim != c.vulkanShimEnabled || d.vkIcd != c.vulkanIcd ||
                 d.logEnabled != c.logEnabled ||
                 d.browserPass != c.browserPassThrough || d.browserDebug != c.browserDebugLog ||
                 !SameFileShare(d.fileCfg, c.fileShare) ||
                 fabsf(d.densityK - (float)c.densityK) > 0.0005f ||
                 fabsf(d.fontScaleK - (float)c.fontScaleK) > 0.0005f);
    }

    // 运行模式与实例自动关闭超时
    SectionHeader("运行模式与实例自动关闭");
    {
        if (!g_eng) {
            DimWrapped("管理器引擎未就绪。");
        } else {
            ImGui::TextUnformatted("运行模式");
            ImGui::RadioButton("按需（管理器启动不自启；无窗口超时后自动关闭实例）", &d.mode, 0);
            ImGui::RadioButton("始终运行（管理器启动即自启；无窗口不自动关闭）", &d.mode, 1);

            ImGui::TextUnformatted("按需模式：无窗口自动关闭实例超时 (秒)");
            ImGui::SetNextItemWidth(180 * s);
            ImGui::InputInt("##vmIdle", &d.idle, 30, 0);
            DimWrapped("仅“按需”模式生效：连续没有任何应用窗口达到该秒数后，停止并退出 QEMU 实例（不是冻结或内存回收）。"
                       "0 = 禁用自动关闭；“始终运行”模式忽略此项。立即生效。");
        }
    }
    ImGui::Spacing();
    ImGui::Separator();

    // 内存与回收（最大内存 / 策略 / 无窗口回收暂停延迟 / 工作集总开关 / ZRAM）
    SectionHeader("内存与回收");
    {
        if (!g_eng) {
            DimWrapped("管理器引擎未就绪。");
        } else {
            ImGui::TextUnformatted("最大内存 (MB)");
            ImGui::SetNextItemWidth(180 * s);
            ImGui::InputInt("##vmMem", &d.mem, 256, 0);
            DimWrapped("作为 guest 最大内存与 balloon 上限；下次启动实例时生效。");

            ImGui::TextUnformatted("内存管理偏好");
            ImGui::RadioButton("最小化内存占用（每次关闭应用后都执行 drop_caches + 完整压缩回收）", &d.policy, 0);
            ImGui::RadioButton("智能管理（关窗后仅 drop_caches + FPR；宿主内存不足时才完整压缩回收）", &d.policy, 1);
            DimWrapped("立即生效。两种模式都在用户关窗 5 秒去抖后执行 drop_caches（清空 guest 页缓存）。"
                       "智能管理随后执行独立 FPR（自由页上报，随 drop_caches 之后的一个上报周期完成），"
                       "仅在宿主可用物理内存低于低水位（默认 1024 MB，回满到高水位后解除）时执行完整压缩回收；"
                       "没有窗口时启动完成/空闲达到下方延迟也只做 drop_caches + FPR。"
                       "最小化内存占用在每次关窗后都执行完整压缩回收，FPR 随该次回收一起完成，不单独再发。"
                       "完整回收按动态反馈逐步压 balloon，试探到不再释放即停并回满，保留 MemAvailable 安全下限。");

            ImGui::TextUnformatted("无窗口空闲回收/暂停延迟 (秒)");
            ImGui::SetNextItemWidth(180 * s);
            ImGui::InputInt("##vmSmartIdle", &d.smartIdle, 10, 0);
            DimWrapped("默认 90 秒，两种内存管理策略都适用：连续没有任何应用窗口达到该秒数后，先执行内存策略动作，"
                       "再暂停 VM（QMP stop）。最小化模式做 drop_caches + 完整回收 + 暂停；"
                       "智能模式做 drop_caches + FPR + 暂停、不做完整回收。0 = 禁用。"
                       "与“按需模式自动关闭实例超时”相互独立；立即生效。");

            ImGui::Checkbox("清空 QEMU 宿主工作集（总开关）", &d.workSet);
            DimWrapped("默认开启。仅在本次确实完成完整内存回收、且无窗口暂停 QEMU 后调用 EmptyWorkingSet；"
                       "smart 等未做完整回收的场景不会触发。关闭后无论策略如何都不再清空工作集。立即生效。");

            ImGui::TextUnformatted("ZRAM 压缩算法");
            ImGui::SetNextItemWidth(260 * s);
            {
                const char* zramItems[] = { "LZ4（压缩/解压更快）", "ZSTD（压缩比更高）" };
                const char* zramVals[] = { "lz4", "zstd" };
                int zramIdx = (d.zram == "zstd") ? 1 : 0;
                if (ImGui::BeginCombo("##vmZramAlg", zramItems[zramIdx])) {
                    for (int i = 0; i < 2; ++i) {
                        bool sel = (i == zramIdx);
                        if (ImGui::Selectable(zramItems[i], sel)) d.zram = zramVals[i];
                        if (sel) ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }
            }
            DimWrapped("guest 内压缩换出匿名页所用算法；需内核支持 zram，管理器在冷启完成后按此重配 zram，下次启动实例时生效。");

            ImGui::TextUnformatted("ZRAM 容量（占 guest 最大内存百分比，最高 150%）");
            ImGui::SetNextItemWidth(180 * s);
            ImGui::InputFloat("##vmZramPct", &d.zramPct, 5.0f, 10.0f, "%.1f");
            {
                float pct = d.zramPct < 1.0f ? 1.0f : (d.zramPct > 150.0f ? 150.0f : d.zramPct);
                int estMb = (int)((double)(d.mem < 512 ? 512 : d.mem) * pct / 100.0 + 0.5);
                if (estMb < 128) estMb = 128;
                ImGui::TextColored(g_pal.dim, "当前最大内存下约为 %d MB（1–150%，默认 100%%；8GB 约 8192MB）", estMb);
            }
            DimWrapped("按 guest 最大内存比例设置 zram swap 容量，最高 150%（允许压缩后交换空间大于物理内存）。"
                       "默认 100%（8GB 最大内存时约 8192MB）。与 ZRAM 算法一样在冷启完成后重配，下次启动实例时生效；"
                       "P0MGR_ZRAM_SIZE_MB 环境变量仍可作为绝对 MB 测试覆盖（同样受 150% 上限约束）。");

            DimWrapped("最大内存、ZRAM 算法/容量在下次启动实例时生效；内存管理偏好、无窗口回收/暂停延迟、工作集总开关立即生效。");
        }
    }
    ImGui::Spacing();
    ImGui::Separator();

    // 处理器配置
    SectionHeader("处理器配置");
    {
        if (!g_eng) {
            DimWrapped("管理器引擎未就绪。");
        } else {
            ImGui::TextUnformatted("CPU 核心数");
            {
                const p0::HostCpuTopology topo = p0::GetHostCpuTopology();
                const int pMax = topo.pCores > 0 ? topo.pCores : 1;
                const int eMax = topo.eCores > 0 ? topo.eCores : 0;
                // P/E 双簇已启用；LPE 与超线程仍为预留项，置灰显示本机总数。
                struct CpuGroupRow {
                    const char* label;
                    const char* id;
                    int total;
                    int* value;
                    int minAllowed;
                    int maxAllowed;
                    bool enabled;
                };
                CpuGroupRow rows[4] = {
                    {"P 核", "##cpuCoresP", topo.pCores, &d.cpu, 1, pMax, true},
                    {"E 核", "##cpuCoresE", topo.eCores, &d.ecpu, 0, eMax, eMax > 0},
                    {"LPE 核", "##cpuCoresLpe", topo.lpeCores, nullptr, 0, 0, false},
                    {"超线程", "##cpuCoresHt", topo.htThreads, nullptr, 0, 0, false},
                };
                for (int i = 0; i < 4; ++i) {
                    CpuGroupRow& row = rows[i];
                    int value = row.enabled && row.value ? *row.value : 0;
                    ImGui::PushID(i);
                    if (!row.enabled) ImGui::BeginDisabled();
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 12 * s);
                    ImGui::TextUnformatted(row.label);
                    ImGui::SameLine(130 * s);
                    ImGui::SetNextItemWidth(96 * s);
                    const bool changed = ImGui::InputInt(row.id, &value, 0, 0);
                    const bool active = ImGui::IsItemActive();
                    ImGui::SameLine(0, 8 * s);
                    ImGui::Text("/ %d", row.total);
                    if (row.enabled && row.value) {
                        if (changed) *row.value = value;
                        if (*row.value < row.minAllowed) *row.value = row.minAllowed;
                        if (!active && *row.value > row.maxAllowed) *row.value = row.maxAllowed;
                    }
                    if (!row.enabled) ImGui::EndDisabled();
                    ImGui::PopID();
                }
                DimWrapped("P 核：1..本机 P 核总数（默认取 P 核总数且不超过 6）；"
                           "E 核：0..本机 E 核总数（默认取 min(4, 本机 E 核总数)，可用 0 关闭 E 核簇）；"
                           "LPE 核与超线程暂不支持分配。vCPU 总数为 P 核数 + E 核数，"
                           "双簇开启时 guest 前台 cpuset 绑定 big 簇、后台 cpuset 绑定 little 簇。"
                           "CPU 核心数在下次启动实例时生效。");
            }
        }
    }
    ImGui::Spacing();
    ImGui::Separator();

    // 虚拟磁盘与图形加速
    SectionHeader("虚拟磁盘与图形加速");
    {
        if (!g_eng) {
            DimWrapped("管理器引擎未就绪。");
        } else {
            ImGui::TextUnformatted("data 分区容量上限 (GiB)");
            ImGui::SetNextItemWidth(180 * s);
            ImGui::InputInt("##vmDataMax", &d.dataMax, 8, 0);
            DimWrapped("8–512；稀疏 qcow2，按实际写入占用宿主空间；下次启动实例时生效。");

            #if defined(_M_ARM64)
            {
                const HostVulkanInfo vkHost = HostVulkan();
                ImGui::Checkbox("启用 Vulkan 加速", &d.vulkan);
                if (vkHost.compatible && vkHost.native)
                    DimWrapped("检测到兼容包 Vulkan（Microsoft D3DMappingLayers / Doze）与原生 Vulkan；"
                               "默认按兼容包 Vulkan 配置（开启 Vulkan + 兼容修复），可在下方选择 Vulkan ICD。");
                else if (vkHost.compatible)
                    DimWrapped("检测到兼容包 Vulkan（Microsoft D3DMappingLayers / Doze），默认开启 Vulkan 与兼容修复（shim）。");
                else if (vkHost.native)
                    DimWrapped("未检测到兼容包 Vulkan（当前为原生 Vulkan 驱动）。ARM64 原生 Vulkan 路径未测试，"
                               "默认关闭；如要尝试可手动开启（原生 Vulkan 不需要兼容修复）。");
                else
                    DimWrapped("未检测到可用 Vulkan 设备；开启后 guest Vulkan 初始化可能失败。");

                // Vulkan ICD 选择：兼容包 Doze / 原生驱动 JSON / 自动
                auto IcdLabel = [](const std::string& val) -> std::string {
                    if (val == "compat") return "兼容包 Vulkan（D3DMappingLayers / Doze）";
                    if (val == "native") return "原生 Vulkan（系统默认）";
                    if (val == "auto" || val.empty()) return "自动（系统默认）";
                    std::wstring w = Utf8ToWide(val);
                    size_t p = w.find_last_of(L"\\/");
                    std::string fn = WideToUtf8(p == std::wstring::npos ? w : w.substr(p + 1));
                    return "原生 Vulkan（" + fn + "）";
                };
                ImGui::TextUnformatted("Vulkan ICD（驱动）");
                ImGui::SetNextItemWidth(380 * s);
                if (ImGui::BeginCombo("##vkIcd", IcdLabel(d.vkIcd).c_str())) {
                    if (vkHost.compatible &&
                        ImGui::Selectable("兼容包 Vulkan（D3DMappingLayers / Doze）", d.vkIcd == "compat"))
                        d.vkIcd = "compat";
                    for (const auto& np : vkHost.nativeIcdPaths) {
                        std::string val = WideToUtf8(np);
                        std::string label = IcdLabel(val) + "##" + val;
                        if (ImGui::Selectable(label.c_str(), d.vkIcd == val)) d.vkIcd = val;
                    }
                    if (vkHost.native && vkHost.nativeIcdPaths.empty() &&
                        ImGui::Selectable("原生 Vulkan（系统默认）", d.vkIcd == "native"))
                        d.vkIcd = "native";
                    if (ImGui::Selectable("自动（系统默认）", d.vkIcd == "auto" || d.vkIcd.empty()))
                        d.vkIcd = "auto";
                    ImGui::EndCombo();
                }
                DimWrapped("下次启动实例时生效：通过 VK_DRIVER_FILES 强制指定该 ICD JSON 给 QEMU/gfxstream；"
                           "“自动”则不强制，由系统 Vulkan loader 选择。");

                const bool selCompat = VulkanIcdSelectionIsCompat(vkHost, d.vkIcd);
                if (vkHost.compatible) {
                    if (!selCompat) d.vkShim = false;
                    const bool shimSelectable = d.vulkan && selCompat;
                    if (!shimSelectable) ImGui::BeginDisabled();
                    ImGui::Checkbox("启用兼容包 Vulkan 兼容修复（shim）", &d.vkShim);
                    if (!shimSelectable) ImGui::EndDisabled();
                    if (!selCompat)
                        DimWrapped("兼容修复（shim）仅适用于兼容包提供的 Vulkan；当前选择的 ICD 不需要 shim。");
                    else if (!d.vulkan)
                        DimWrapped("需先开启 Vulkan 加速后才可选择兼容修复（shim）。");
                    else
                        DimWrapped("仅兼容包 Vulkan（Microsoft D3DMappingLayers / Doze）需要该兼容修复；原生 Vulkan 不需要。");
                } else {
                    d.vkShim = false;
                }
            }
            DimWrapped("Vulkan 开关、Vulkan ICD 与兼容修复在下次启动实例时生效。");
            DimWrapped("data 容量上限与 Vulkan 开关在下次启动实例时生效（调大后 guest 启动自动扩容；缩小需重置数据盘）。");
#else
            ImGui::Checkbox("启用 Vulkan 加速", &d.vulkan);
            DimWrapped("全局开关：关闭后启动 QEMU 时传入 P0_GFX_VULKAN=0，guest 不使用 gfxstream Vulkan；"
                       "下次启动实例时生效。用于对比排查应用是否依赖 Vulkan 或兼容性异常。");
            DimWrapped("data 容量上限与 Vulkan 开关在下次启动实例时生效（调大后 guest 启动自动扩容；缩小需重置数据盘）。");
#endif
        }
    }
    ImGui::Spacing();
    ImGui::Separator();

    // 显示缩放与冻结画面
    SectionHeader("显示缩放与冻结画面");
    {
        if (!g_eng) {
            DimWrapped("管理器引擎未就绪。");
        } else {
            ImGui::TextUnformatted("显示密度倍率（density）");
            ImGui::SetNextItemWidth(180 * s);
            ImGui::InputFloat("##densityK", &d.densityK, 0.05f, 0.10f, "%.2f");
            DimWrapped("Android display density = 物理 density × Windows 缩放比例 × 该倍率；"
                       "纯比例计算，不保留 100% 基线。越小整体布局越紧凑。范围 0.50–2.00。");

            ImGui::TextUnformatted("字体缩放倍率（font_scale）");
            ImGui::SetNextItemWidth(180 * s);
            ImGui::InputFloat("##fontScaleK", &d.fontScaleK, 0.05f, 0.10f, "%.2f");
            DimWrapped("在 display density 缩放结果之上再额外缩放 Android 字体（只影响文字，"
                       "不改变图标、间距和布局）。范围 0.50–2.00。");

            DimWrapped("默认 density 0.65（ARM 200% 缩放时约 277）、font_scale 1.05 为混合模式："
                       "整体按 Windows 缩放纯比例向下调，字体在整体缩放基础上再放大 5%；两项均立即生效。");

            ImGui::Spacing();
            ImGui::Checkbox("冻结画面用固定遮罩（不抓帧）", &d.freeze);
            DimWrapped("勾选后，应用被换出时不再抓取真实画面，而是显示纯色遮罩 + 应用图标；"
                       "可避免抓帧带来的瞬时卡顿与闪烁，并降低运行时开销。取消勾选则保留真实冻帧。");
        }
    }
    ImGui::Spacing();
    ImGui::Separator();

    // 日志（全局开关，默认关闭）
    SectionHeader("日志");
    {
        ImGui::Checkbox("启用日志（全局开关）", &d.logEnabled);
        DimWrapped("默认关闭：不写管理器日志、QEMU 控制台/错误日志、guest 串口/logcat 日志和 gfx 日志，"
                   "所有日志统一写入同一日志目录，减少磁盘写入与内存占用。开启后管理器自身日志立即生效，"
                   "QEMU/guest 日志在下次启动实例时生效。");
        DimWrapped("日志目录：" + WideToUtf8(LogDir()));
    }
    ImGui::Spacing();
    ImGui::Separator();

    // 浏览器内链直通（P0-浏览器内链直通）：应用内 http/https 链接交给 Windows 默认浏览器
    SectionHeader("浏览器内链直通");
    {
        ImGui::Checkbox("在 Windows 浏览器中打开应用内链接", &d.browserPass);
        DimWrapped("开启后，应用内 http/https 链接由宿主默认浏览器打开（组件 com.p0.hostbrowser，"
                   "经 127.0.0.1:17005 转发）；关闭后回退到其他 Android 浏览器或系统选择器。"
                   "立即生效（应用设置后）。");
        ImGui::Checkbox("日志记录完整链接（默认脱敏查询串）", &d.browserDebug);
        DimWrapped("默认只记录 scheme/主机/路径与查询串长度；勾选后把完整 URL 写入管理器日志，便于排查。");

        ImGui::Spacing();
        if (!g_eng) {
            DimWrapped("管理器引擎未就绪。");
        } else {
            BrowserCompanionSnapshot bc = g_eng->GetBrowserCompanion();
            if (!bc.checked) {
                DimWrapped("配套组件状态：尚未检查（实例就绪后会自动检测；也可点“重新检查状态”）。");
            } else {
                DimWrapped(std::string("配套 APK（com.p0.hostbrowser）：") +
                           (bc.apkInstalled ? "已安装" : "未安装"));
                DimWrapped(std::string("默认浏览器角色持有者：") +
                           (bc.roleHolders.empty() ? "（无）" : bc.roleHolders) +
                           "；最近操作 " + bc.lastOp + " → " + bc.lastResult);
            }
            const std::wstring apk = g_eng->ResolveBrowserApk();
            if (apk.empty()) {
                DimWrapped("未找到 hostbrowser.apk（可放到 exe 同目录、tools\\ 或开发树 output\\p0\\hostbrowser\\）。");
            } else {
                ImGui::TextUnformatted(("组件 APK：" + WideToUtf8(apk)).c_str());
            }
            if (ImGui::Button("重新检查状态", ImVec2(120 * s, 30 * s))) g_eng->PostBrowserProvision("query");
            ImGui::SameLine(0, 8 * s);
            ImGui::BeginDisabled(apk.empty());
            if (ImGui::Button("安装 / 更新组件", ImVec2(130 * s, 30 * s))) g_eng->PostInstallApk(apk);
            ImGui::EndDisabled();
            ImGui::SameLine(0, 8 * s);
            if (ImGui::Button("设为默认浏览器", ImVec2(130 * s, 30 * s))) g_eng->PostBrowserProvision("add");
            ImGui::SameLine(0, 8 * s);
            if (ImGui::Button("取消默认浏览器", ImVec2(130 * s, 30 * s))) g_eng->PostBrowserProvision("remove");
            DimWrapped("默认不抢占其他 Android 浏览器：检测到第三方持有者时自动检测会跳过，只有点“设为默认浏览器”才接管。"
                       "注意：若镜像里没有其他合格的 Android 浏览器，系统会把本组件自动加回为 fallback 角色持有者"
                       "（“取消默认浏览器”可能不生效）；要彻底停用请卸载/停用组件，或直接关闭上方直通开关。");
        }
    }
    ImGui::Spacing();
    ImGui::Separator();

    // 文件共享（P0-文件系统共享）：Android 访问 Windows 用户目录
    SectionHeader("文件共享（Android 访问 Windows 用户目录）");
    {
        ImGui::Checkbox("启用文件共享", &d.fileCfg.enabled);
        DimWrapped("通过宿主文件服务（127.0.0.1:17007）与 guest 组件 com.p0.hostfiles 提供；"
                   "打开某项即作为系统文件选择器的根（SAF），「下载」还会把宿主 Downloads 直接映射为设备 /sdcard/Download。");
        ImGui::BeginDisabled(!d.fileCfg.enabled);
        SharePresetCfg* pcfg[5] = {&d.fileCfg.downloads, &d.fileCfg.documents, &d.fileCfg.pictures, &d.fileCfg.music,
                                   &d.fileCfg.videos};
        for (size_t i = 0; i < SharePresetCount(); ++i) {
            const SharePresetInfo& info = SharePresetAt(i);
            ImGui::PushID((int)i);
            ImGui::Checkbox("##fsOn", &pcfg[i]->enabled);
            ImGui::SameLine(0, 8 * s);
            ImGui::TextUnformatted(info.name);
            ImGui::SameLine(0, 12 * s);
            std::wstring hp = ResolveSharePresetPath(i);
            ImGui::TextDisabled("%s", WideToUtf8(hp).c_str());
            ImGui::SameLine(0, 12 * s);
            bool rw = pcfg[i]->mode == "rw";
            ImGui::SetNextItemWidth(90 * s);
            if (ImGui::BeginCombo("##fsMode", rw ? "读写" : "只读")) {
                if (ImGui::Selectable("只读", !rw)) pcfg[i]->mode = "ro";
                if (ImGui::Selectable("读写", rw)) pcfg[i]->mode = "rw";
                ImGui::EndCombo();
            }
            if (i == 0) {
                DimWrapped("同目录共享：设备 /sdcard/Download 即此文件夹（双向：设备下载落在 Windows 下载，反之亦然）。");
            }
            ImGui::PopID();
        }
        ImGui::Spacing();
        ImGui::Checkbox("自定义目录", &d.fileCfg.custom.enabled);
        ImGui::SameLine(0, 8 * s);
        char nameBuf[128] = {0};
        strncpy_s(nameBuf, sizeof(nameBuf), d.fileCfg.custom.name.c_str(), _TRUNCATE);
        ImGui::SetNextItemWidth(160 * s);
        if (ImGui::InputText("##fsCustomName", nameBuf, sizeof(nameBuf))) d.fileCfg.custom.name = nameBuf;
        ImGui::SameLine(0, 8 * s);
        DimWrapped(d.fileCfg.custom.hostPath.empty() ? std::string("（未选择）") : d.fileCfg.custom.hostPath);
        ImGui::SameLine(0, 8 * s);
        if (ImGui::Button("选择文件夹…", ImVec2(110 * s, 0))) {
            PickShareFolder(d.fileCfg.custom.hostPath, d.fileCfg.custom.name);
        }
        ImGui::SameLine(0, 8 * s);
        bool crw = d.fileCfg.custom.mode == "rw";
        ImGui::SetNextItemWidth(90 * s);
        if (ImGui::BeginCombo("##fsCustomMode", crw ? "读写" : "只读")) {
            if (ImGui::Selectable("只读", !crw)) d.fileCfg.custom.mode = "ro";
            if (ImGui::Selectable("读写", crw)) d.fileCfg.custom.mode = "rw";
            ImGui::EndCombo();
        }
        if (!g_sharePickReject.empty()) DimWrapped("已拒绝：" + g_sharePickReject);
        DimWrapped("自定义目录只出现在系统文件选择器里（不映射到 /sdcard），不能选盘符根或用户目录本身。");
        ImGui::Spacing();
        ImGui::Checkbox("删除走 Windows 回收站", &d.fileCfg.recycleBin);
        ImGui::SameLine(0, 16 * s);
        ImGui::Checkbox("日志记录完整路径", &d.fileCfg.debugLog);
        ImGui::Spacing();
        if (!g_eng) {
            DimWrapped("管理器引擎未就绪。");
        } else {
            FileCompanionSnapshot fc = g_eng->GetFileCompanion();
            if (!fc.checked) {
                DimWrapped("组件状态：尚未检查（实例就绪后会自动检测；也可点“重新检查状态”）。");
            } else {
                DimWrapped(std::string("组件 APK（com.p0.hostfiles）：") + (fc.apkInstalled ? "已安装" : "未安装") +
                           "；配置：" + (fc.cfgWritten ? "已写入" : "未写入") + "；最近操作 " + fc.lastOp + " → " +
                           fc.lastResult);
                /* 同目录挂载（p0fsd）：逐项挂载/验证结果 */
                std::string fsdLine;
                const std::string& fr = fc.fsdResult;
                if (fr.empty()) {
                    fsdLine = "同目录挂载（p0fsd）：未执行";
                } else if (fr == "ok") {
                    fsdLine = "同目录挂载（p0fsd）：已挂载 ";
                    for (size_t i = 0; i < fc.fsdMounted.size(); ++i) {
                        if (i) fsdLine += "、";
                        fsdLine += fc.fsdMounted[i];
                    }
                } else if (fr == "no_root") {
                    fsdLine = "同目录挂载（p0fsd）：guest 无 root，未挂载（仅 SAF 可用）";
                } else if (fr == "binary_missing") {
                    fsdLine = "同目录挂载（p0fsd）：未找到 p0fsd 二进制文件";
                } else if (fr == "push_failed") {
                    fsdLine = "同目录挂载（p0fsd）：二进制推送失败";
                } else if (fr == "partial") {
                    fsdLine = "同目录挂载（p0fsd）：部分成功（已挂载 " + std::to_string(fc.fsdMounted.size()) +
                              " 项，失败 " + std::to_string(fc.fsdFailed.size()) + " 项）";
                } else {
                    fsdLine = "同目录挂载（p0fsd）：失败（" + fr + "）";
                }
                if (!fc.fsdArch.empty()) fsdLine += "（架构 " + fc.fsdArch + "）";
                DimWrapped(fsdLine);
            }
            const std::wstring hapk = g_eng->ResolveHostFilesApk();
            if (!hapk.empty()) DimWrapped("组件 APK：" + WideToUtf8(hapk));
            if (ImGui::Button("重新检查状态", ImVec2(120 * s, 30 * s))) g_eng->PostShareProvision("query");
            ImGui::SameLine(0, 8 * s);
            if (ImGui::Button("安装 / 更新并写配置", ImVec2(170 * s, 30 * s))) g_eng->PostShareProvision("apply");
        }
        ImGui::EndDisabled();
    }
    ImGui::Spacing();
    ImGui::Separator();

    // 数据目录
    SectionHeader("数据目录");
    {
        DimWrapped("数据：" + WideToUtf8(DataDir()));
        DimWrapped("日志：" + WideToUtf8(LogDir()));
        ImGui::Spacing();
        if (ImGui::Button("打开数据目录", ImVec2(120 * s, 32 * s))) {
            ShellExecuteW(nullptr, L"open", DataDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    }

    ImGui::EndChild();
    ImGui::PopStyleVar();

    // 整页操作按钮：固定在设置页底部，始终可见，不随设置项滚动。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, 10 * s));
    ImGui::BeginChild("##options_actions", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::Separator();
    {
        const bool haveEng = (g_eng != nullptr);
        ImGui::BeginDisabled(!haveEng || !dirty);
        const bool applyClicked = ImGui::Button("应用设置", ImVec2(120 * s, 32 * s));
        ImGui::EndDisabled();
        ImGui::SameLine(0, 8 * s);
        ImGui::BeginDisabled(!haveEng || !dirty);
        const bool revertClicked = ImGui::Button("放弃修改", ImVec2(120 * s, 32 * s));
        ImGui::EndDisabled();
        ImGui::SameLine(0, 12 * s);
        if (!haveEng) {
            ImGui::TextColored(g_pal.dim, "管理器引擎未就绪。");
        } else if (dirty) {
            ImGui::TextColored(g_pal.dim, "有未应用的修改");
        } else {
            ImGui::TextColored(g_pal.dim, "已应用（无待提交的修改）");
        }

        if (applyClicked && haveEng) {
            // 只在提交时规整到合法范围，并把草稿同步为实际提交值。
            int mem = d.mem < 512 ? 512 : (d.mem > 16384 ? 16384 : d.mem);
            const p0::HostCpuTopology topo = p0::GetHostCpuTopology();
            const int pMax = topo.pCores > 0 ? topo.pCores : 1;
            const int eMax = topo.eCores > 0 ? topo.eCores : 0;
            int cpu = d.cpu < 1 ? 1 : (d.cpu > pMax ? pMax : d.cpu);
            int ecpu = d.ecpu < 0 ? 0 : (d.ecpu > eMax ? eMax : d.ecpu);
            int idle = d.idle < 0 ? 0 : (d.idle > 86400 ? 86400 : d.idle);
            int smartIdle = d.smartIdle < 0 ? 0 : (d.smartIdle > 86400 ? 86400 : d.smartIdle);
            int dataMax = d.dataMax < 8 ? 8 : (d.dataMax > 512 ? 512 : d.dataMax);
            float zramPct = d.zramPct;
            if (zramPct < 1.0f) zramPct = 1.0f;
            if (zramPct > 150.0f) zramPct = 150.0f;
            float densityK = d.densityK;
            if (densityK < 0.50f) densityK = 0.50f;
            if (densityK > 2.00f) densityK = 2.00f;
            float fontScaleK = d.fontScaleK;
            if (fontScaleK < 0.50f) fontScaleK = 0.50f;
            if (fontScaleK > 2.00f) fontScaleK = 2.00f;
            d.mem = mem; d.cpu = cpu; d.ecpu = ecpu; d.idle = idle; d.smartIdle = smartIdle; d.dataMax = dataMax;
            d.zramPct = zramPct;
            d.densityK = densityK; d.fontScaleK = fontScaleK;
            VmConfig c;
            c.memMb = mem;
            c.cpuCores = cpu;
            c.eCores = ecpu;
            c.idleTimeoutSec = idle;
            c.smartIdleSec = smartIdle;
            c.dataMaxGb = dataMax;
            c.runMode = d.mode == 1 ? RunMode::Always : RunMode::OnDemand;
            c.zramAlg = (d.zram == "zstd") ? "zstd" : "lz4";
            c.zramPct = (double)zramPct;
            c.memPolicy = (d.policy == 0) ? MemPolicy::Minimize : MemPolicy::Smart;
            c.workingSetTrim = d.workSet;
            c.vulkanEnabled = d.vulkan;
#if defined(_M_ARM64)
            {
                const HostVulkanInfo vkHost = HostVulkan();
                bool validIcd = d.vkIcd == "compat" || d.vkIcd == "native" || d.vkIcd == "auto" ||
                                (!d.vkIcd.empty() && FileExists(Utf8ToWide(d.vkIcd)));
                if (d.vkIcd == "compat" && !vkHost.compatible) validIcd = false;
                if (!validIcd) d.vkIcd = WideToUtf8(DefaultVulkanIcdSelection(vkHost));
                c.vulkanIcd = d.vkIcd;
                const bool selCompat = VulkanIcdSelectionIsCompat(vkHost, c.vulkanIcd);
                if (!selCompat) d.vkShim = false;
                c.vulkanShimEnabled = d.vkShim && selCompat;
            }
#else
            c.vulkanIcd = "auto";
            c.vulkanShimEnabled = false;
#endif
            c.logEnabled = d.logEnabled;
            c.browserPassThrough = d.browserPass;
            c.browserDebugLog = d.browserDebug;
            c.fileShare = d.fileCfg;
            c.densityK = densityK;
            c.fontScaleK = fontScaleK;
            const VmConfig old = g_eng->GetVmConfig();
            const bool oldFreeze = g_eng->FreezeMask();
            std::string restartFields;
            auto addRestartField = [&](const char* name) {
                if (!restartFields.empty()) restartFields += "、";
                restartFields += name;
            };
            if (c.memMb != old.memMb) addRestartField("最大内存");
            if (c.cpuCores != old.cpuCores) addRestartField("CPU 核心数");
            if (c.eCores != old.eCores) addRestartField("E 核数");
            if (c.zramAlg != old.zramAlg) addRestartField("ZRAM 算法");
            if (fabs(c.zramPct - old.zramPct) > 0.05) addRestartField("ZRAM 容量比例");
            if (c.dataMaxGb != old.dataMaxGb) addRestartField("data 容量上限");
            if (c.vulkanEnabled != old.vulkanEnabled) addRestartField("Vulkan 开关");
            if (c.vulkanShimEnabled != old.vulkanShimEnabled) addRestartField("Vulkan 兼容修复");
            if (c.vulkanIcd != old.vulkanIcd) addRestartField("Vulkan ICD");
            if (c.logEnabled != old.logEnabled) addRestartField("日志开关");
            Logf("UI options apply freeze=%d maxMem=%d cpu=%d eCpu=%d mode=%d idle=%d smartIdle=%d dataMaxGb=%d zramAlg=%s zramPct=%.2f memPolicy=%s workingSetTrim=%d vulkan=%d vkShim=%d vkIcd=%s logEnabled=%d browserPassThrough=%d browserDebugLog=%d densityK=%.2f fontScaleK=%.2f",
                 d.freeze ? 1 : 0, c.memMb, c.cpuCores, c.eCores, d.mode, c.idleTimeoutSec, c.smartIdleSec, c.dataMaxGb,
                 c.zramAlg.c_str(), c.zramPct, c.memPolicy == MemPolicy::Minimize ? "minimize" : "smart",
                 c.workingSetTrim ? 1 : 0, c.vulkanEnabled ? 1 : 0, c.vulkanShimEnabled ? 1 : 0,
                 c.vulkanIcd.c_str(), c.logEnabled ? 1 : 0,
                 c.browserPassThrough ? 1 : 0, c.browserDebugLog ? 1 : 0, c.densityK, c.fontScaleK);
            g_eng->PostSetFreezeMask(d.freeze);
            g_eng->PostSetVmConfig(c);
            const InstanceSnapshot snap = g_eng->GetInstanceSnapshot();
            const bool active = (snap.state != InstanceState::Stopped) ||
                                (snap.qemuPid != 0 && snap.pidAlive);
            if (!restartFields.empty() && active) {
                g_restartAskFields = restartFields;
                g_restartAskPending = true;
                g_uiDirty = true;
                Logf("UI options ask restart fields=%s (freeze=%d)", restartFields.c_str(),
                     oldFreeze == d.freeze ? 0 : 1);
            } else if (!restartFields.empty()) {
                ShowToast("设置已保存，将在下次启动实例时生效");
                Logf("UI options saved pending-restart fields=%s (instance stopped)", restartFields.c_str());
            } else {
                ShowToast(oldFreeze == d.freeze ? "设置已应用并立即生效" : "设置已应用并立即生效（冻结遮罩已更新）");
                Logf("UI options applied immediate-only");
            }
        }
        if (revertClicked && haveEng) {
            reloadFromEngine();
            Logf("UI options revert");
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

// ---------------- 根 UI ----------------
void RenderUi() {
    ++g_uiFrameSerial;
    g_installRectValid = false;
    g_installSpinRectValid = false;
    g_spinnerRectValid = false;
    if (g_appsDirty) {
        RefreshApps();
        g_appsDirty = false;
    }
    if (g_errorOpen && !g_errorText.empty()) EnsureDynamicGlyphs(g_errorText);
    const float s = g_scale;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ToU32(g_pal.bg));
    ImGui::Begin("##p0root", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoScrollWithMouse);

    if (g_errorPending) {
        ImGui::OpenPopup("错误详情");
        g_errorOpen = true;
        g_errorPending = false;
    }
    if (g_installPending) {
        ImGui::OpenPopup("安装 APK");
        g_installPending = false;
    }
    if (g_restartAskPending) {
        ImGui::OpenPopup("重启实例确认");
        g_restartAskOpen = true;
        g_restartAskPending = false;
    }

    const ImVec2 wp = ImGui::GetWindowPos();
    const float ww = ImGui::GetWindowWidth();
    const float wh = ImGui::GetWindowHeight();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float headerH = 60 * s;
    const float footH = 26 * s;
    g_uiHeaderRect = RECT{0, 0, (LONG)std::ceil(ww), (LONG)std::ceil(headerH) + 1};
    g_uiFooterRect = RECT{0, (LONG)std::floor(wh - footH) - 1, (LONG)std::ceil(ww), (LONG)std::ceil(wh) + 1};

    // 顶部栏：左侧标签页（应用 / 选项），右侧连接状态
    dl->AddRectFilled(wp, ImVec2(wp.x + ww, wp.y + headerH), ToU32(g_pal.header));
    dl->AddLine(ImVec2(wp.x, wp.y + headerH - 0.5f), ImVec2(wp.x + ww, wp.y + headerH - 0.5f), ToU32(g_pal.sep));
    {
        const char* names[2] = {"应用", "选项"};
        const float tabH = 32 * s, tabW = 76 * s, gap = 6 * s;
        const float x0 = wp.x + 22 * s;
        const float y0 = wp.y + (headerH - tabH) * 0.5f;
        for (int i = 0; i < 2; ++i) {
            const ImVec2 p(x0 + i * (tabW + gap), y0);
            ImGui::SetCursorScreenPos(p);
            ImGui::PushID(i);
            const bool tabClicked = ImGui::InvisibleButton("##tab", ImVec2(tabW, tabH));  // 抬起才算
            const bool hov = ImGui::IsItemHovered();
            if (tabClicked) g_tab = i;
            ImGui::PopID();
            const bool sel = (g_tab == i);
            if (sel) {
                dl->AddRectFilled(p, ImVec2(p.x + tabW, p.y + tabH), ToU32(g_pal.accent), 8 * s);
            } else if (hov) {
                dl->AddRectFilled(p, ImVec2(p.x + tabW, p.y + tabH), ToU32(WithA(g_pal.text, 0.07f)), 8 * s);
            }
            const ImVec2 ts = g_fontBody->CalcTextSizeA(g_fontBody->FontSize, 1000.0f, 0.0f, names[i]);
            dl->AddText(g_fontBody, g_fontBody->FontSize,
                        ImVec2(p.x + (tabW - ts.x) * 0.5f, p.y + (tabH - ts.y) * 0.5f),
                        sel ? ToU32(g_pal.onAccent) : ToU32(g_pal.text), names[i]);
        }
        // 右上角：连接状态
        InstanceSnapshot snap{};
        if (g_eng) snap = g_eng->GetInstanceSnapshot();
        std::string stShow = "实例未启动";
        ImVec4 stCol = g_pal.gray;
        if (snap.restarting) {
            stShow = "实例重启中…";
            stCol = g_pal.amber;
        } else if (snap.state == InstanceState::Ready) {
            stShow = snap.qemuPid ? ("已连接 · PID " + std::to_string(snap.qemuPid)) : "已连接";
            stCol = g_pal.green;
        } else if (snap.state == InstanceState::Starting) {
            stShow = "实例启动中…";
            stCol = g_pal.amber;
        } else if (snap.state == InstanceState::Running) {
            stShow = "实例运行中（未连接）";
            stCol = g_pal.amber;
        }
        const float fs = 12.5f * s;
        const ImVec2 ts = g_fontBody->CalcTextSizeA(fs, 1000.0f, 0.0f, stShow.c_str());
        const float dotR = 4 * s;
        const float txtR = wp.x + ww - 22 * s;
        const float tx = txtR - ts.x;
        dl->AddCircleFilled(ImVec2(tx - dotR - 7 * s, wp.y + headerH * 0.5f), dotR, ToU32(stCol));
        dl->AddText(g_fontBody, fs, ImVec2(tx, wp.y + (headerH - ts.y) * 0.5f), ToU32(g_pal.dim), stShow.c_str());
    }

    // 内容
    float contentH = wh - headerH - footH;
    if (contentH < 80 * s) contentH = wh - headerH;
    ImGui::SetCursorPos(ImVec2(0, headerH));
    ImGui::BeginChild("##content", ImVec2(0, contentH), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    if (g_tab == 0)
        RenderHome();
    else {
        g_cardRectValid = false;
        RenderOptions();
    }
    ImGui::EndChild();

    // 底部提示
    if (!g_toast.empty() && ImGui::GetTime() < g_toastUntil) {
        dl->AddText(g_fontBody, 12.5f * s, ImVec2(wp.x + 22 * s, wp.y + wh - footH + 4 * s), ToU32(g_pal.accent),
                    g_toast.c_str());
    }

    // 错误详情模态框：固定大小窗口，正文区域可上下滚动，完整展示长错误。
    if (g_errorOpen) {
        ImGuiViewport* vp = ImGui::GetMainViewport();
        const float modalW = std::max(320.0f * s, std::min(760.0f * s, vp->WorkSize.x - 40.0f * s));
        const float modalH = std::max(240.0f * s, std::min(520.0f * s, vp->WorkSize.y - 40.0f * s));
        ImGui::SetNextWindowSize(ImVec2(modalW, modalH), ImGuiCond_Always);
        ImGui::SetNextWindowPos(
                ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                ImGuiCond_Always, ImVec2(0.5f, 0.5f));
            // 模态弹窗使用 WindowRounding（ImGui 中 Modal 不吃 PopupRounding），并加大内边距避免文字贴边。
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f * s);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24.0f * s, 20.0f * s));
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(12.0f * s, 10.0f * s));
            if (ImGui::BeginPopupModal("错误详情", &g_errorOpen,
                                       ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings)) {
                ImGui::TextColored(g_pal.dim, "可上下滚动查看完整错误信息；如为安装失败，可复制后反馈。");
            ImGui::Spacing();
            const float footerH = 46.0f * s;
            float childH = ImGui::GetWindowHeight() - ImGui::GetCursorPosY() - footerH -
                           ImGui::GetStyle().WindowPadding.y;
            if (childH < 80.0f * s) childH = 80.0f * s;
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * s, 12.0f * s));
            ImGui::PushStyleColor(ImGuiCol_ChildBg, WithA(g_pal.bg, 0.65f));
            ImGui::BeginChild("##error_scroll", ImVec2(0, childH),
                              ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding,
                              ImGuiWindowFlags_None);
            if (g_errorScrollTop) {
                ImGui::SetScrollY(0.0f);
                g_errorScrollTop = false;
            }
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(g_errorText.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndChild();
            ImGui::PopStyleColor();
            ImGui::PopStyleVar();
            ImGui::Spacing();
            const float btnW = 96.0f * s;
            const float okW = 88.0f * s;
            const float gap = 8.0f * s;
            float bx = ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - btnW - gap - okW;
            if (bx > ImGui::GetCursorPosX()) ImGui::SetCursorPosX(bx);
            if (ImGui::Button(g_errorCopied ? "已复制" : "复制错误", ImVec2(btnW, 30.0f * s))) {
                ImGui::SetClipboardText(g_errorText.c_str());
                g_errorCopied = true;
            }
            ImGui::SameLine(0.0f, gap);
            if (ImGui::Button("确定", ImVec2(okW, 30.0f * s)) || ImGui::IsKeyPressed(ImGuiKey_Enter) ||
                ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                ImGui::CloseCurrentPopup();
                g_errorOpen = false;
                g_errorCopied = false;
            }
            ImGui::EndPopup();
        }
        ImGui::PopStyleVar(3);
    }

    // 设置应用后的重启询问模态框：仅在含“需重启生效”改动且实例正在运行时弹出。
    if (g_restartAskOpen) {
        ImGuiViewport* vp = ImGui::GetMainViewport();
        const float modalW = std::max(360.0f * s, std::min(520.0f * s, vp->WorkSize.x - 40.0f * s));
        const float modalH = std::max(190.0f * s, std::min(240.0f * s, vp->WorkSize.y - 40.0f * s));
        ImGui::SetNextWindowSize(ImVec2(modalW, modalH), ImGuiCond_Always);
        ImGui::SetNextWindowPos(
                ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f * s);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24.0f * s, 20.0f * s));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(12.0f * s, 10.0f * s));
        bool open = true;
        if (ImGui::BeginPopupModal("重启实例确认", &open,
                                   ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings)) {
            ImGui::PushFont(g_fontBold);
            ImGui::TextColored(g_pal.accent, "是否重启实例以应用设置？");
            ImGui::PopFont();
            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_Text, g_pal.dim);
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted("以下修改已保存，但需要重启实例后才能生效：");
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            ImGui::PushStyleColor(ImGuiCol_Text, g_pal.accent);
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(g_restartAskFields.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            ImGui::Spacing();
            ImGui::TextUnformatted("是否立即重启实例？");
            ImGui::Spacing();
            const float btnW = 104.0f * s;
            const float gap = 8.0f * s;
            float bx = ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - btnW * 2 - gap;
            if (bx > ImGui::GetCursorPosX()) ImGui::SetCursorPosX(bx);
            if (ImGui::Button("稍后", ImVec2(btnW, 30.0f * s)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                ImGui::CloseCurrentPopup();
                g_restartAskOpen = false;
                open = false;
                ShowToast("设置已保存，实例未重启；需重启生效项将在下次启动时生效");
                Logf("UI options ask restart: deferred");
            }
            ImGui::SameLine(0, gap);
            ImGui::PushStyleColor(ImGuiCol_Button, g_pal.accent);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, g_pal.accentHover);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, g_pal.accentPressed);
            ImGui::PushStyleColor(ImGuiCol_Text, g_pal.onAccent);
            if (ImGui::Button("立即重启", ImVec2(btnW, 30.0f * s))) {
                ImGui::PopStyleColor(4);
                ImGui::CloseCurrentPopup();
                g_restartAskOpen = false;
                open = false;
                if (g_eng) g_eng->PostRestartInstance();
                ShowToast("正在重启实例…");
                Logf("UI options ask restart: accepted");
            } else {
                ImGui::PopStyleColor(4);
            }
            ImGui::EndPopup();
        }
        if (!open) g_restartAskOpen = false;
        ImGui::PopStyleVar(3);
    }

    // APK 安装模态框：安装全程展示；运行中右上角加载圈 + 可滚动日志，结束后显示成功/失败与完整输出。
    if (g_installOpen && g_eng) {
        const InstallSnapshot inst = g_eng->GetInstallSnapshot();
        if (inst.state == InstallState::None) {
            g_installOpen = false;
        } else {
            ImGuiViewport* vp = ImGui::GetMainViewport();
            const float modalW = std::max(360.0f * s, std::min(780.0f * s, vp->WorkSize.x - 40.0f * s));
            const float modalH = std::max(280.0f * s, std::min(560.0f * s, vp->WorkSize.y - 40.0f * s));
            ImGui::SetNextWindowSize(ImVec2(modalW, modalH), ImGuiCond_Always);
            ImGui::SetNextWindowPos(
                ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                ImGuiCond_Always, ImVec2(0.5f, 0.5f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f * s);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24.0f * s, 20.0f * s));
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(12.0f * s, 10.0f * s));
            if (ImGui::BeginPopupModal("安装 APK", nullptr,
                                       ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                                           ImGuiWindowFlags_NoMove)) {
                {
                    const ImVec2 mpos = ImGui::GetWindowPos();
                    const ImVec2 msz = ImGui::GetWindowSize();
                    g_installModalRect = RECT{(LONG)std::floor(mpos.x), (LONG)std::floor(mpos.y),
                                              (LONG)std::ceil(mpos.x + msz.x), (LONG)std::ceil(mpos.y + msz.y)};
                    g_installRectValid = true;
                }
                // 安装路径/状态/日志输出可能是任意中文（用户选的文件名、pm 报错），显示前动态补字
                EnsureDynamicGlyphs(inst.apkPath);
                EnsureDynamicGlyphs(inst.statusLine);
                EnsureDynamicGlyphs(inst.output);
                const bool running = inst.state == InstallState::Running;
                const bool success = inst.state == InstallState::Success;
                const bool failed = inst.state == InstallState::Failed;
                const bool stateChanged = inst.state != g_installSeenState;

                // 标题（运行中在右侧空白处放加载圈；不再画进度条）
                const ImVec2 titlePos = ImGui::GetCursorScreenPos();
                const float contentRight = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x;
                ImGui::PushFont(g_fontBold);
                const float titleLineH = ImGui::GetTextLineHeight();
                const char* heading = running ? "正在安装 APK…" : success ? "安装成功" : "安装失败";
                const ImVec4 hcol = success ? g_pal.green : failed ? g_pal.red : g_pal.accent;
                ImGui::TextColored(hcol, "%s", heading);
                ImGui::PopFont();
                if (running) {
                    ImDrawList* sdl = ImGui::GetWindowDrawList();
                    const float sr = 8.0f * s, sth = 2.0f * s;
                    const ImVec2 sc(contentRight - sr - sth, titlePos.y + titleLineH * 0.5f);
                    sdl->AddCircle(sc, sr, ToU32(WithA(g_pal.text, 0.16f)), 28, sth);
                    const float sa0 = (float)(ImGui::GetTime() * 2.0 * 3.14159265358979323846 / 1.2);
                    sdl->PathArcTo(sc, sr, sa0, sa0 + 4.0f, 24);
                    sdl->PathStroke(ToU32(g_pal.accent), 0, sth);
                    g_installSpinRect = RECT{(LONG)std::floor(sc.x - sr - sth - 2 * s), (LONG)std::floor(sc.y - sr - sth - 2 * s),
                                             (LONG)std::ceil(sc.x + sr + sth + 2 * s), (LONG)std::ceil(sc.y + sr + sth + 2 * s)};
                    g_installSpinRectValid = true;
                }

                // 状态行 + APK 路径
                std::string status = inst.statusLine.empty() ? (running ? "正在安装…" : heading) : inst.statusLine;
                EnsureDynamicGlyphs(status);
                ImGui::TextUnformatted(status.c_str());
                if (!inst.apkPath.empty()) {
                    ImGui::PushStyleColor(ImGuiCol_Text, g_pal.dim);
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextUnformatted(inst.apkPath.c_str());
                    ImGui::PopTextWrapPos();
                    ImGui::PopStyleColor();
                }
                ImGui::Spacing();

                ImGui::Spacing();

                // 可滚动输出区
                const float footerH = 46.0f * s;
                float childH = ImGui::GetContentRegionAvail().y - footerH;
                if (childH < 100.0f * s) childH = 100.0f * s;
                const bool newOutput = inst.output.size() != g_installSeenOutput || stateChanged;
                if (stateChanged && !running) g_installScrollTop = true;
                if (stateChanged) {
                    g_installSeenState = inst.state;
                    if (running) g_installFollowTail = true;
                }
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * s, 12.0f * s));
                ImGui::PushStyleColor(ImGuiCol_ChildBg, WithA(g_pal.bg, 0.65f));
                ImGui::BeginChild("##install_scroll", ImVec2(0, childH),
                                  ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding,
                                  ImGuiWindowFlags_None);
                if (g_installScrollTop) {
                    ImGui::SetScrollY(0.0f);
                    g_installScrollTop = false;
                }
                const bool userWheel = ImGui::IsWindowHovered() && ImGui::GetIO().MouseWheel != 0.0f;
                if (userWheel) g_installFollowTail = false;
                std::string shown = inst.output;
                if (shown.empty()) shown = status;
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextUnformatted(shown.c_str());
                ImGui::PopTextWrapPos();
                if (newOutput && running && g_installFollowTail)
                    ImGui::SetScrollY(ImGui::GetScrollMaxY());
                if (!userWheel && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 2.0f)
                    g_installFollowTail = true;
                g_installSeenOutput = inst.output.size();
                ImGui::EndChild();
                ImGui::PopStyleColor();
                ImGui::PopStyleVar();
                ImGui::Spacing();

                // 底部按钮
                const float btnW = 132.0f * s;
                const float okW = 88.0f * s;
                const float gap = 8.0f * s;
                float bx = ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - btnW - gap - okW;
                if (bx > ImGui::GetCursorPosX()) ImGui::SetCursorPosX(bx);
                if (ImGui::Button(g_installCopied ? "已复制" : "复制全部输出", ImVec2(btnW, 30.0f * s))) {
                    ImGui::SetClipboardText((inst.output.empty() ? status : inst.output).c_str());
                    g_installCopied = true;
                }
                ImGui::SameLine(0.0f, gap);
                ImGui::BeginDisabled(running);
                if (ImGui::Button("确定", ImVec2(okW, 30.0f * s)) ||
                    (!running && (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_Escape)))) {
                    ImGui::CloseCurrentPopup();
                    g_installOpen = false;
                    g_installCopied = false;
                    g_installSeenState = InstallState::None;
                    g_installSeenOutput = 0;
                }
                ImGui::EndDisabled();
                ImGui::EndPopup();
            }
            ImGui::PopStyleVar(3);
        }
    }

    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
}

// ---------------- 按需渲染调度 ----------------
bool IsUserInputMessage(UINT msg) {
    switch (msg) {
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
        case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_XBUTTONDBLCLK:
        case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
        case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        case WM_CHAR:
            return true;
        default:
            return false;
    }
}

// UI 可见状态签名：后台轮询（1s）时无消息也能发现引擎状态变化并触发一次重绘
uint64_t UiStateHash() {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](uint64_t v) {
        h ^= v;
        h *= 1099511628211ull;
    };
    auto mixStr = [&](const std::string& s) {
        for (unsigned char c : s) mix(c);
        mix(0xFF);
    };
    InstanceSnapshot snap{};
    if (g_eng) snap = g_eng->GetInstanceSnapshot();
    mix((uint64_t)snap.state);
    mix((uint64_t)snap.qemuPid);
    mix(snap.stopping ? 1 : 0);
    mix(snap.restarting ? 1 : 0);
    mix(snap.pidAlive ? 1 : 0);
    mix((uint64_t)snap.screens.size());
    for (const auto& kv : snap.screens) {
        mix((uint64_t)kv.first);
        mixStr(kv.second);
    }
    for (const auto& a : g_apps) {
        AppRuntime rt{};
        if (g_eng) rt = g_eng->StateOf(a.pkg);
        mix((uint64_t)rt.st);
        mix((uint64_t)(int64_t)rt.disp);
    }
    return h;
}

// 是否需要连续出帧（仅交互/动画期间）：拖动后惯性滑动、输入后的短时连帧、
// 停止实例的加载圈、按住控件/文本输入。静止时全部为 false -> 完全不出帧。
bool UiContinuousFrames(uint64_t nowMs) {
    if (g_touch.inertia) return true;
    if (nowMs < g_forceFramesUntilMs) return true;
    if (g_eng) {
        const InstanceSnapshot snap = g_eng->GetInstanceSnapshot();
        if ((snap.stopping || snap.restarting) && g_tab == 0) return true;
    }
    if (g_eng && g_eng->GetInstallSnapshot().state == InstallState::Running) return true;
    if (g_touch.active) return false;  // 手指按住不动时无需刷帧；移动/松手会置 dirty
    if (ImGui::IsAnyItemActive()) return true;
    if (ImGui::GetIO().WantTextInput) return true;
    return false;
}

// 交互连续帧（必须满速跟手）：触摸惯性、输入后短时连帧、按住控件/文本输入
bool UiInteractiveFrames(uint64_t nowMs) {
    if (g_touch.inertia) return true;
    if (nowMs < g_forceFramesUntilMs) return true;
    if (ImGui::IsAnyItemActive()) return true;
    if (ImGui::GetIO().WantTextInput) return true;
    return false;
}

// 等待动画帧槽到点或窗口消息到达（高精度定时器；失败退回 MsgWait）
void WaitAnimSlotOrMessage(uint64_t targetMs) {
    uint64_t now = NowMs();
    if (now >= targetMs) return;
    if (!g_animWaitTimer)
        g_animWaitTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    DWORD remain = (DWORD)(targetMs - now);
    if (remain > 1000) remain = 1000;
    if (g_animWaitTimer) {
        LARGE_INTEGER due{};
        due.QuadPart = -((LONGLONG)remain * 10000LL);
        if (SetWaitableTimer(g_animWaitTimer, &due, 0, nullptr, nullptr, FALSE)) {
            HANDLE hs[1] = {g_animWaitTimer};
            MsgWaitForMultipleObjectsEx(1, hs, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            return;
        }
    }
    MsgWaitForMultipleObjectsEx(0, nullptr, remain, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
}

enum class UiAnimKind { None, Spinner, InstallBar };

UiAnimKind UiAnimating() {
    if (!g_eng) return UiAnimKind::None;
    if (g_tab == 0) {
        const InstanceSnapshot snap = g_eng->GetInstanceSnapshot();
        if (snap.stopping || snap.restarting) return UiAnimKind::Spinner;
    }
    if (g_eng->GetInstallSnapshot().state == InstallState::Running) return UiAnimKind::InstallBar;
    return UiAnimKind::None;
}

// ---------------- 托盘 ----------------
void TrayAddOrUpdate();

void TraySetTooltip(const std::wstring& tip) {
    if (!g_hwnd || tip.empty()) return;
    if (tip == g_trayTip) return;
    g_trayTip = tip;
    if (!g_trayAdded) {
        TrayAddOrUpdate();
        return;
    }
    NOTIFYICONDATAW nid = g_nid;
    nid.uFlags = NIF_TIP;
    wcsncpy_s(nid.szTip, g_trayTip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void TrayAddOrUpdate() {
    if (!g_hwnd) return;
    if (g_trayTip.empty()) g_trayTip = L"P0 管理器";
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_P0_TRAY;
    nid.hIcon = g_appIcon ? g_appIcon : LoadIconW(nullptr, IDI_APPLICATION);
    wcsncpy_s(nid.szTip, g_trayTip.c_str(), _TRUNCATE);
    BOOL ok = Shell_NotifyIconW(g_trayAdded ? NIM_MODIFY : NIM_ADD, &nid);
    if (!ok && g_trayAdded) {
        ok = Shell_NotifyIconW(NIM_ADD, &nid);
        if (ok) LogLine("TRAY re-add icon");
    }
    if (ok) {
        if (!g_trayAdded) LogLine("TRAY icon added");
        g_trayAdded = true;
        g_nid = nid;
    } else {
        Logf("TRAY icon update failed err=%lu added=%d", (unsigned long)GetLastError(), g_trayAdded ? 1 : 0);
    }
}

void TrayRemove() {
    if (!g_hwnd || !g_trayAdded) return;
    NOTIFYICONDATAW nid = g_nid;
    nid.uFlags = 0;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g_trayAdded = false;
    LogLine("TRAY icon removed");
}

void TrayBalloon(const wchar_t* title, const wchar_t* text, DWORD flags = NIIF_INFO) {
    if (!g_hwnd || !g_trayAdded || !text || !text[0]) return;
    NOTIFYICONDATAW nid = g_nid;
    nid.uFlags = NIF_INFO;
    wcsncpy_s(nid.szInfoTitle, title ? title : L"P0 管理器", _TRUNCATE);
    wcsncpy_s(nid.szInfo, text, _TRUNCATE);
    nid.dwInfoFlags = flags;
    nid.uTimeout = 8000;
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void UpdateTrayStatusTip() {
    if (!g_hwnd) return;
    if (!g_eng) {
        TraySetTooltip(L"P0 管理器");
        return;
    }
    wchar_t buf[160] = {};
    if (g_exitWaitingStop) {
        wcscpy_s(buf, L"P0 管理器 - 正在关闭实例…");
    } else {
        InstanceSnapshot s = g_eng->GetInstanceSnapshot();
        if (s.stopping) {
            wcscpy_s(buf, L"P0 管理器 - 正在停止实例…");
        } else if (s.restarting) {
            wcscpy_s(buf, L"P0 管理器 - 正在重启实例…");
        } else if (s.state == InstanceState::Stopped && !s.pidAlive) {
            wcscpy_s(buf, L"P0 管理器 - 未运行实例");
        } else if (s.qemuPid != 0) {
            swprintf_s(buf, L"P0 管理器 - 实例运行中 (PID %lu)", (unsigned long)s.qemuPid);
        } else {
            wcscpy_s(buf, L"P0 管理器 - 实例启动中");
        }
    }
    TraySetTooltip(buf);
}

void RestoreMainWindow() {
    if (!g_hwnd) return;
    const bool wasHidden = g_windowHidden;
    g_windowHidden = false;
    if (IsIconic(g_hwnd))
        ShowWindow(g_hwnd, SW_RESTORE);
    else
        ShowWindow(g_hwnd, SW_SHOW);
    SetForegroundWindow(g_hwnd);
    g_swapOccluded = IsIconic(g_hwnd) != 0;
    if (wasHidden) {
        g_uiDirty = true;
        g_forceFramesUntilMs = NowMs() + 250;
        LogLine("TRAY show main window");
    }
    UpdateTrayStatusTip();
}

void HideToTray(const char* reason = nullptr) {
    if (!g_hwnd || g_windowHidden) return;
    g_windowHidden = true;
    ShowWindow(g_hwnd, SW_HIDE);
    TrayAddOrUpdate();
    UpdateTrayStatusTip();
    /* Closing the manager must NOT stop the QEMU instance: keep worker and
     * self-pipe running while only the main window is hidden. */
    Logf("TRAY hide main window (%s)", (reason && reason[0]) ? reason : "instance left running");
}

void BeginTrayExit();

void ShowTrayMenu() {
    if (!g_hwnd) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, ID_TRAY_OPEN, L"打开管理器");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g_exitWaitingStop ? MF_GRAYED : 0), ID_TRAY_EXIT, L"彻底退出");
    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(g_hwnd);
    const UINT cmd = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, g_hwnd,
                                    nullptr);
    PostMessageW(g_hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
    if (cmd == ID_TRAY_OPEN)
        RestoreMainWindow();
    else if (cmd == ID_TRAY_EXIT)
        BeginTrayExit();
}

void BeginTrayExit() {
    if (!g_hwnd || g_exitWaitingStop) return;
    LogLine("TRAY exit requested");
    const bool hasInstance = g_eng && g_eng->HasRunningInstance();
    if (!hasInstance) {
        LogLine("TRAY exit stop_instance=0 (no running instance)");
        g_exitRequested = true;
        TrayRemove();
        DestroyWindow(g_hwnd);
        return;
    }
    const int r = MessageBoxW(g_hwnd,
                              L"检测到 Android 实例正在运行。\n\n"
                              L"是：优雅关闭实例并退出管理器\n"
                              L"否：仅退出管理器，实例继续运行\n"
                              L"取消：返回托盘",
                              L"彻底退出 P0 管理器",
                              MB_YESNOCANCEL | MB_ICONQUESTION | MB_DEFBUTTON3 | MB_SETFOREGROUND);
    Logf("TRAY exit choice=%d", r);
    if (r == IDCANCEL) {
        LogLine("TRAY exit canceled");
        return;
    }
    if (r == IDNO) {
        LogLine("TRAY exit stop_instance=0");
        g_exitRequested = true;
        TrayRemove();
        DestroyWindow(g_hwnd);
        return;
    }
    if (r == IDYES) {
        LogLine("TRAY exit stop_instance=1 (stopping instance)");
        g_exitWaitingStop = true;
        TraySetTooltip(L"P0 管理器 - 正在关闭实例…");
        if (g_exitStopThread.joinable()) g_exitStopThread.join();
        Engine* eng = g_eng;
        HWND hwnd = g_hwnd;
        g_exitStopThread = std::thread([eng, hwnd] {
            const bool ok = eng && eng->StopInstanceAndWait(20000, "tray-exit", true);
            if (hwnd) PostMessageW(hwnd, WM_P0_EXIT_STOP_DONE, ok ? 1 : 0, 0);
        });
    }
}

// ---------------- 窗口过程 ----------------
LRESULT CALLBACK MainProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (g_taskbarCreatedMsg && msg == g_taskbarCreatedMsg) {
        LogLine("TRAY TaskbarCreated -> re-add icon");
        g_trayAdded = false;
        TrayAddOrUpdate();
        return 0;
    }
    if (msg == WM_TOUCH) {
        OnTouchMessage(h, w, l);
        return 0;
    }
    if (msg != WM_NULL) {
        g_uiDirty = true;
        if (IsUserInputMessage(msg)) g_forceFramesUntilMs = NowMs() + 250;
    }
    if (ImGui_ImplWin32_WndProcHandler(h, msg, w, l)) return 1;
    switch (msg) {
        case WM_SIZE:
            if (w == SIZE_MINIMIZED) {
                g_swapOccluded = true;
            } else {
                g_swapOccluded = false;
                if (g_swap && g_dev && g_ctx) {
                    CleanupRenderTarget();
                    if (SUCCEEDED(g_swap->ResizeBuffers(0, (UINT)LOWORD(l), (UINT)HIWORD(l), DXGI_FORMAT_UNKNOWN, 0)))
                        CreateRenderTarget();
                }
            }
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = (MINMAXINFO*)l;
            mmi->ptMinTrackSize.x = (LONG)(780 * g_scale);
            mmi->ptMinTrackSize.y = (LONG)(520 * g_scale);
            return 0;
        }
        case WM_DPICHANGED: {
            const UINT nd = HIWORD(w);
            const RECT* r = (const RECT*)l;
            if (r) {
                SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            if (nd >= 72 && nd != g_dpi) {
                g_dpi = nd;
                g_scale = (float)nd / 96.0f;
                ClearIconCache();  // 图标按新 DPI 的显示尺寸重新下采样解码
                ApplyStyleAndFonts(true);
            }
            if (g_eng && nd >= 72) g_eng->SetHostDpi((int)nd);
            return 0;
        }
        case WM_P0_REFRESH:
            g_appsDirty = true;
            return 0;
        case WM_P0_READY:
            g_appsDirty = true;
            return 0;
        case WM_P0_ERROR: {
            std::wstring e = g_eng ? g_eng->ConsumeError() : L"未知错误";
            Logf("UI error: %s", WideToUtf8(e).c_str());
            g_errorText = WideToUtf8(e);
            EnsureDynamicGlyphs(g_errorText);
            g_errorScrollTop = true;
            g_errorCopied = false;
            if (!g_testMode) g_errorPending = true;
            if (g_windowHidden) TrayBalloon(L"P0 管理器 - 错误", e.c_str(), NIIF_WARNING);
            return 0;
        }
        case WM_P0_INFO: {
            if (g_eng) {
                std::wstring info = g_eng->ConsumeInfo();
                if (!info.empty()) ShowToast(WideToUtf8(info));
            }
            g_appsDirty = true;
            return 0;
        }
        case WM_P0_INSTALL: {
            InstallSnapshot is = g_eng ? g_eng->GetInstallSnapshot() : InstallSnapshot{};
            if (!g_installOpen && is.state != InstallState::None) {
                g_installPending = true;
                g_installOpen = true;
                g_installScrollTop = true;
                g_installFollowTail = true;
                g_installCopied = false;
                g_installSeenOutput = 0;
                g_installSeenState = InstallState::None;
            }
            g_uiDirty = true;
            return 0;
        }
        case WM_CLOSE:
            LogLine("UI WM_CLOSE (main window)");
            if (g_exitRequested) {
                DestroyWindow(h);
                return 0;
            }
            if (g_exitWaitingStop) {
                LogLine("UI WM_CLOSE ignored while stopping instance");
                return 0;
            }
            HideToTray();
            return 0;
        case WM_P0_SHOW:
            LogLine("UI WM_P0_SHOW");
            RestoreMainWindow();
            return 0;
        case WM_COMMAND:
            if (LOWORD(w) == ID_TRAY_OPEN) {
                RestoreMainWindow();
                return 0;
            }
            if (LOWORD(w) == ID_TRAY_EXIT) {
                BeginTrayExit();
                return 0;
            }
            break;
        case WM_P0_TRAY: {
            const UINT ev = LOWORD(l);
            if (ev == WM_LBUTTONUP || ev == WM_LBUTTONDBLCLK) {
                RestoreMainWindow();
            } else if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
                ShowTrayMenu();
            }
            return 0;
        }
        case WM_P0_EXIT_STOP_DONE: {
            if (g_exitStopThread.joinable()) g_exitStopThread.join();
            const bool ok = (w != 0);
            g_exitWaitingStop = false;
            Logf("TRAY exit stop done ok=%d", ok ? 1 : 0);
            if (ok) {
                g_exitRequested = true;
                TrayRemove();
                DestroyWindow(h);
            } else {
                UpdateTrayStatusTip();
                if (!g_testMode) {
                    MessageBoxW(h, L"关闭实例失败，管理器继续驻留托盘。请查看日志后重试或手动停止实例。",
                                L"P0 管理器 - 错误", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
                }
            }
            return 0;
        }
        case WM_QUERYENDSESSION: {
            Logf("UI WM_QUERYENDSESSION lparam=0x%llx", (unsigned long long)l);
            if (!g_eng || !g_eng->HasRunningInstance()) {
                LogLine("HOST_EXIT no running instance; allow shutdown");
                return TRUE;
            }
            /* 不返回 FALSE：隐藏到托盘的窗口需要在 WM_ENDSESSION 中做数秒级收尾，
             * 先注册阻塞原因（向用户展示进度，同时使系统给 30s 处理窗口），立即返回 TRUE。 */
            if (!g_hostExitBlocking) {
                BOOL blk = ShutdownBlockReasonCreate(h, kHostExitReason);
                g_hostExitBlocking = true;
                Logf("HOST_EXIT block shutdown reason_create=%d (allow shutdown; stop during WM_ENDSESSION)", (int)blk);
            }
            LogLine("HOST_EXIT allow shutdown; cleanup deferred to WM_ENDSESSION");
            return TRUE;
        }
        case WM_ENDSESSION: {
            Logf("UI WM_ENDSESSION ending=%d", (int)w);
            if (w) {
                const uint64_t budgetEndMs = NowMs() + 23000;  /* 总预算 < Windows 30s 处理窗口 */
                g_exitRequested = true;
                g_exitWaitingStop = false;
                TrayRemove();
                if (g_exitStopThread.joinable()) g_exitStopThread.join();
                if (g_eng && g_eng->HasRunningInstance()) {
                    if (!g_hostExitBlocking) {
                        BOOL blk = ShutdownBlockReasonCreate(h, kHostExitReason);
                        g_hostExitBlocking = true;
                        Logf("HOST_EXIT block shutdown reason_create=%d (late)", (int)blk);
                    }
                    const int remainMs = (int)(budgetEndMs > NowMs() ? budgetEndMs - NowMs() : 0);
                    Logf("HOST_EXIT sync stop begin budget=%dms", remainMs);
                    g_eng->ShutdownForHostExit(remainMs > 1500 ? remainMs : 1500);
                } else {
                    LogLine("HOST_EXIT no running instance");
                }
                if (g_hostExitBlocking) {
                    ShutdownBlockReasonDestroy(h);
                    g_hostExitBlocking = false;
                    LogLine("HOST_EXIT block reason destroyed; exit manager");
                }
                DestroyWindow(h);
            } else {
                /* 还有其它应用阻止了注销/关机：本次不结束会话，也没动实例。 */
                if (g_hostExitBlocking) {
                    ShutdownBlockReasonDestroy(h);
                    g_hostExitBlocking = false;
                    LogLine("HOST_EXIT session canceled before shutdown; block reason released");
                }
            }
            return 0;
        }
        case WM_DESTROY:
            if (g_hostExitBlocking) {
                ShutdownBlockReasonDestroy(h);
                g_hostExitBlocking = false;
            }
            LogLine("UI WM_DESTROY (main window)");
            TrayRemove();
            g_touch = TouchState{};
            g_touchSynth.clear();
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(h, msg, w, l);
}

// 单实例管道服务：接收 --launch 转发
void SelfPipeThread() {
    while (!g_selfStop) {
        HANDLE conn = g_selfSrv.Accept();
        if (conn == INVALID_HANDLE_VALUE) {
            if (g_selfStop) break;
            continue;
        }
        std::string frame;
        while (PipeReadFrame(conn, frame)) {
            Json j;
            if (Json::parse(frame, j)) {
                std::string pkg = j["launch"].asStr();
                std::string apk = j["install"].asStr();
                if (!pkg.empty() && g_eng) {
                    Logf("SELF pipe launch pkg=%s", pkg.c_str());
                    g_eng->PostLaunch(pkg);
                } else if (!apk.empty() && g_eng) {
                    Logf("SELF pipe install apk=%s", apk.c_str());
                    g_eng->PostInstallApk(Utf8ToWide(apk));
                }
                if (j["show"].asBool(false)) {
                    LogLine("SELF pipe show");
                    if (g_hwnd) PostMessageW(g_hwnd, WM_P0_SHOW, 0, 0);
                }
            }
            PipeWriteFrame(conn, "{\"ok\":true}");
        }
        DisconnectNamedPipe(conn);
        CloseHandle(conn);
    }
}

}  // namespace

int RunGui(HINSTANCE inst, Engine* eng) {
    g_eng = eng;
    g_testMode = EnvFlag("P0MGR_TEST");
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    /* 固定任务栏身份，避免 Explorer 拿快捷方式/其它进程的图标混用 */
    SetCurrentProcessExplicitAppUserModelID(L"P0.WSArebuild.Manager");

    /* 管理器图标：优先用 exe 内嵌图标资源（p0mgr.rc ID 101），失败才回退系统默认 */
    const int cxBig = GetSystemMetrics(SM_CXICON), cyBig = GetSystemMetrics(SM_CYICON);
    const int cxSm = GetSystemMetrics(SM_CXSMICON), cySm = GetSystemMetrics(SM_CYSMICON);
    HICON iconBig = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON, cxBig, cyBig, LR_DEFAULTCOLOR);
    HICON iconSmall = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(101), IMAGE_ICON, cxSm, cySm, LR_DEFAULTCOLOR);
    if (!iconBig) iconBig = LoadIconW(nullptr, IDI_APPLICATION);
    if (!iconSmall) iconSmall = iconBig;
    g_appIcon = iconSmall;  // 托盘用 16x16 小图标

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = MainProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = L"P0MgrMainWnd";
    wc.hIcon = iconBig;
    wc.hIconSm = iconSmall;
    RegisterClassExW(&wc);
    g_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");

    UINT dpi = 96;
    {
        HDC dc = GetDC(nullptr);
        if (dc) {
            dpi = (UINT)GetDeviceCaps(dc, LOGPIXELSX);
            ReleaseDC(nullptr, dc);
        }
    }
    if (dpi < 72) dpi = 96;
    g_dpi = dpi;
    g_scale = (float)dpi / 96.0f;

    const int ww = (int)(980 * g_scale);
    const int wh = (int)(660 * g_scale);
    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    const int wx = wa.left + ((wa.right - wa.left) - ww) / 2;
    const int wy = wa.top + ((wa.bottom - wa.top) - wh) / 2;
    HWND hwnd = CreateWindowExW(0, L"P0MgrMainWnd", L"P0 管理器", WS_OVERLAPPEDWINDOW, wx, wy, ww, wh, nullptr,
                                nullptr, inst, nullptr);
    if (!hwnd) {
        Logf("UI main window create failed err=%lu", (unsigned long)GetLastError());
        if (!g_testMode) MessageBoxErr(L"创建主窗口失败。");
        CoUninitialize();
        return 1;
    }
    g_hwnd = hwnd;
    SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)iconBig);
    SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)iconSmall);
    {
        UINT wdpi = QueryWindowEffectiveDpi(hwnd);
        if (wdpi >= 72 && wdpi != g_dpi) {
            g_dpi = wdpi;
            g_scale = (float)wdpi / 96.0f;
        }
        if (eng) eng->SetHostDpi((int)g_dpi);
    }
    g_trayTip = L"P0 管理器";
    TrayAddOrUpdate();
    UpdateTrayStatusTip();
    // 注册触控：接收 WM_TOUCH 原始触点（由 OnTouchMessage 做单指滑动列表/惯性 + 合成点击）。
    // TWF_WANTPALM：不因手掌接触延迟触摸响应。
    if (RegisterTouchWindow(hwnd, TWF_WANTPALM)) {
        LogLine("UI touch registered (WM_TOUCH)");
    } else {
        Logf("UI touch register failed err=%lu", (unsigned long)GetLastError());
    }

    if (!CreateDeviceD3D(hwnd)) {
        LogLine("UI D3D11 init failed");
        if (!g_testMode) MessageBoxErr(L"图形初始化失败（Direct3D 11 不可用）。");
        DestroyWindow(hwnd);
        CoUninitialize();
        return 1;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    g_backendReady = false;
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_dev, g_ctx);

    // 单实例转发通道
    std::wstring selfPipe = Utf8ToWide(EnvStr("P0MGR_SELF_PIPE", "\\\\.\\pipe\\p0mgr"));
    if (g_selfSrv.Create(selfPipe)) {
        g_selfThread = std::thread([] { SelfPipeThread(); });
        Logf("SELF pipe ready %s", WideToUtf8(selfPipe).c_str());
    }

    if (!eng->Start(hwnd)) Logf("ENGINE start failed");
    // 目录缓存已在 Engine::Start 同步加载：先用缓存应用名做一次动态补字，再首次构建字体图集，避免首帧缺字
    {
        std::vector<CatalogApp> cachedApps = eng->Apps();
        for (const auto& a : cachedApps) EnsureDynamicGlyphs(a.label);
        g_fontsNeedRebuild = false;
    }
    ApplyStyleAndFonts(true);
    g_backendReady = true;
    /* 每次启动默认隐藏到托盘（不出窗、不抢焦点/不闪屏）；双击快捷方式等再次
     * 启动会经单实例管道/窗口消息 WM_P0_SHOW 唤出主窗。需要直接可见时设
     * P0MGR_START_SHOWN=1。 */
    if (EnvStr("P0MGR_START_MINIMIZED", "1") != "0") {
        HideToTray("startup to tray");
        LogLine("UI start minimized to tray");
    } else {
        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);
        LogLine("UI main window shown");
    }

    g_uiLoopStartMs = NowMs();
    g_frameCount = 0;
    g_uiDirty = true;
    g_forceFramesUntilMs = g_uiLoopStartMs + 150;  // 启动首帧 + 字体纹理/布局稳定
    uint64_t lastPollMs = 0;
    uint64_t lastSig = 0;
    bool haveSig = false;

    bool done = false;
    while (!done) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                done = true;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (done) break;
        if (g_windowHidden) {
            // 隐藏到托盘：不出帧/Present，仅泵消息并定期刷新托盘提示
            UpdateTrayStatusTip();
            MsgWaitForMultipleObjectsEx(0, nullptr, 1000, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            continue;
        }
        if (g_swapOccluded || !g_rtv) {
            // 最小化/无后台缓冲：挂起等消息，不轮询不出帧（CPU/GPU 均为 0）
            MsgWaitForMultipleObjectsEx(0, nullptr, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            continue;
        }
        const uint64_t now = NowMs();
        if (g_fontsNeedRebuild && now >= g_fontRebuildAtMs) {
            g_fontsNeedRebuild = false;
            ApplyStyleAndFonts(true);  // 动态字形有新增：重建图集（下一帧上传新字体纹理）
            g_uiDirty = true;
        }
        bool frameFull = g_uiDirty;
        g_uiDirty = false;
        std::vector<RECT> frameRects;
        auto addPartial = [&](const RECT& r) {
            if (frameFull) return;
            if (r.right <= r.left || r.bottom <= r.top) return;
            frameRects.push_back(r);
        };
        if (TouchTick(now)) frameFull = true;  // 触摸拖动/惯性涉及列表滚动，整页更新
        if (g_toastWallUntilMs && now >= g_toastWallUntilMs) {
            g_toastWallUntilMs = 0;
            addPartial(g_uiFooterRect);  // 到点只重绘底部 toast 条，让 toast 消失
        }
        if (now - lastPollMs >= 1000) {
            lastPollMs = now;
            const uint64_t sig = UiStateHash();
            if (!haveSig || sig != lastSig) {
                lastSig = sig;
                haveSig = true;
                frameFull = true;  // 无消息兜底：发现引擎/应用状态变化，整页更新
            } else if (g_eng && g_tab == 0) {
                const InstanceSnapshot snap = g_eng->GetInstanceSnapshot();
                if (snap.state == InstanceState::Ready) {
                    if (g_cardRectValid) addPartial(g_uiCardRect);  // 已运行时间只刷新实例卡片
                    else frameFull = true;
                }
            }
        }
        const bool continuous = UiContinuousFrames(now);
        bool animHold = false;
        if (continuous) {
            const bool interactive = UiInteractiveFrames(now);
            const UiAnimKind anim = interactive ? UiAnimKind::None : UiAnimating();
            if (anim != UiAnimKind::None) {
                // 纯动画（转圈/安装加载圈）：严格 15fps。1s 轮询/消息引起的整帧或局部刷新也不提前出帧，
                // 攒到帧槽一起画（ARM 200% 实测：若不攒，轮询多带 ~2fps，稳态 17.2fps 而非 15）。
                if (frameFull) g_animForceFull = true;
                if (now < g_animNextFrameMs) {
                    animHold = true;  // 未到下一个 15fps 帧槽：挂起等消息/帧槽，不渲染
                } else {
                    g_animNextFrameMs = now + kAnimFrameIntervalMs;
                    frameRects.clear();
                    if (g_animForceFull) {
                        g_animForceFull = false;
                        frameFull = true;  // 期间有真实状态变化：本槽整帧重绘
                    } else if (anim == UiAnimKind::Spinner) {
                        if (g_spinnerRectValid)
                            addPartial(g_spinnerDirtyRect);  // 停止/重启转圈：只重绘忙碌按钮区域
                        else if (g_cardRectValid)
                            addPartial(g_uiCardRect);
                        else
                            frameFull = true;
                    } else if (anim == UiAnimKind::InstallBar) {
                        if (g_installSpinRectValid)
                            addPartial(g_installSpinRect);  // 安装加载圈：只重绘右上角加载圈区域
                        else if (g_installRectValid)
                            addPartial(g_installModalRect);
                        else
                            frameFull = true;
                    } else {
                        frameFull = true;
                    }
                }
            } else {
                g_animForceFull = false;
                frameFull = true;  // 触摸惯性/输入连帧/按住控件/文本输入：满速跟手
            }
        }
        if (animHold) {
            WaitAnimSlotOrMessage(g_animNextFrameMs);
            continue;
        }
        // DISCARD 或因驱动失败降级后，后台缓冲内容不跨 Present 保留：只能整帧重绘保证完整
        if (!g_dirtyPresent) frameFull = true;
        std::vector<RECT> drawRects;
        if (!frameFull) {
            const RECT client{0, 0, (LONG)g_sceneW, (LONG)g_sceneH};
            for (const RECT& r : frameRects) {
                RECT c = IntersectUiRect(r, client);
                if (c.right > c.left && c.bottom > c.top) drawRects.push_back(c);
            }
            MergeUiRects(drawRects);
            if (continuous && drawRects.empty()) frameFull = true;
        }
        const bool needRender = frameFull || !drawRects.empty();
        if (needRender) {
            static int frameDebug = -1;
            if (frameDebug < 0) frameDebug = EnvFlag("P0MGR_FRAME_DEBUG") ? 1 : 0;
            if (frameDebug && (g_frameCount < 3 || (g_frameCount % 30) == 0)) {
                Logf("UI frame n=%llu elapsedMs=%llu full=%d rects=%zu cont=%d forceRemain=%lld active=%d text=%d touchA=%d touchI=%d stopping=%d restarting=%d",
                     (unsigned long long)g_frameCount, (unsigned long long)(now - g_uiLoopStartMs),
                     frameFull ? 1 : 0, drawRects.size(), continuous ? 1 : 0,
                     (long long)g_forceFramesUntilMs - (long long)now, ImGui::IsAnyItemActive() ? 1 : 0,
                     ImGui::GetIO().WantTextInput ? 1 : 0, g_touch.active ? 1 : 0, g_touch.inertia ? 1 : 0,
                     (g_eng && g_eng->GetInstanceSnapshot().stopping) ? 1 : 0,
                     (g_eng && g_eng->GetInstanceSnapshot().restarting) ? 1 : 0);
            }
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            FeedTouchToImGui();
            ImGui::NewFrame();
            RenderUi();
            ImGui::Render();
            ImDrawData* dd = ImGui::GetDrawData();
            const float clear[4] = {g_pal.bg.x, g_pal.bg.y, g_pal.bg.z, 1.0f};
            ID3D11RenderTargetView* rt = g_rtv;
            g_ctx->OMSetRenderTargets(1, &rt, nullptr);
            if (frameFull) {
                g_ctx->ClearRenderTargetView(g_rtv, clear);
                ImGui_ImplDX11_RenderDrawData(dd);
            } else {
                if (g_ctx1) {
                    for (const RECT& r : drawRects) {
                        D3D11_RECT dr{r.left, r.top, r.right, r.bottom};
                        g_ctx1->ClearView(g_rtv, clear, &dr, 1);
                    }
                }
                RenderImGuiClippedToRects(dd, drawRects);
            }
            // 字体图集纹理已上传到 GPU 后释放 CPU 侧 Alpha8+RGBA32 副本（200% 下 160MB；DPI/字形重建后会再次执行）
            if (ImGui::GetIO().Fonts->TexPixelsAlpha8 || ImGui::GetIO().Fonts->TexPixelsRGBA32) {
                ImGui::GetIO().Fonts->ClearTexData();
                _heapmin();  // 尽快把释放的字体像素内存还给系统（重建图集/DPI 变化后各一次）
            }
            if (!frameFull && g_swapFlip && g_swap1 && g_dirtyPresent) {
                DXGI_PRESENT_PARAMETERS pp{};
                pp.DirtyRectsCount = (UINT)drawRects.size();
                pp.pDirtyRects = drawRects.data();
                HRESULT hr = g_swap1->Present1(1, 0, &pp);
                if (FAILED(hr)) {
                    Logf("UI Present1 dirty rects failed hr=0x%08lX; degrade to full present",
                         (unsigned long)hr);
                    g_dirtyPresent = false;  // 后续帧强制整帧重绘（后台缓冲内容未必保留）
                    g_swap->Present(1, 0);
                }
            } else {
                g_swap->Present(1, 0);
            }
            ++g_frameCount;
            continue;  // 连续动画直接下一帧（Present(1,0) 已按 vsync 节流）
        }
        // 空闲：阻塞等消息或下一次 1s 轮询 / toast 到期，不空转不出帧
        uint64_t deadline = lastPollMs + 1000;
        if (g_toastWallUntilMs && g_toastWallUntilMs < deadline) deadline = g_toastWallUntilMs;
        if (g_fontsNeedRebuild && g_fontRebuildAtMs < deadline) deadline = g_fontRebuildAtMs;
        uint64_t remain = deadline > now ? deadline - now : 1;
        if (remain > 1000) remain = 1000;
        MsgWaitForMultipleObjectsEx(0, nullptr, (DWORD)remain, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }

    if (g_animWaitTimer) {
        CloseHandle(g_animWaitTimer);
        g_animWaitTimer = nullptr;
    }
    if (g_exitStopThread.joinable()) g_exitStopThread.join();
    TrayRemove();
    g_selfStop = true;
    g_selfSrv.Stop();
    if (g_selfThread.joinable()) g_selfThread.join();
    eng->Stop();

    ClearIconCache();
    g_apps.clear();
    g_backendReady = false;
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    CleanupDeviceD3D();
    CoUninitialize();
    Logf("UI exit frames=%llu elapsedMs=%llu", (unsigned long long)g_frameCount,
         (unsigned long long)(NowMs() - g_uiLoopStartMs));
    return 0;
}

}  // namespace p0
