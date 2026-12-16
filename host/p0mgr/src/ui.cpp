// 管理器 GUI（Dear ImGui + Win32 + Direct3D 11）：
//   主页（应用列表 + 运行状态 + 实例控制） / 选项（冻结遮罩、快捷方式、目录、数据）
//   自绘主题（跟随系统明暗）、圆角卡片、状态胶囊；保留单实例转发与优雅关机链路。
#include "ui.h"

#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wincodec.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "imgui.h"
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

UINT g_dpi = 96;
float g_scale = 1.0f;

// 单实例转发服务端线程
PipeServer g_selfSrv;
std::thread g_selfThread;
std::atomic<bool> g_selfStop{false};

// D3D11
ID3D11Device* g_dev = nullptr;
ID3D11DeviceContext* g_ctx = nullptr;
IDXGISwapChain* g_swap = nullptr;
ID3D11RenderTargetView* g_rtv = nullptr;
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
    ID3D11ShaderResourceView* icon = nullptr;
};

std::vector<UiApp> g_apps;
std::map<std::string, ID3D11ShaderResourceView*> g_iconCache;
std::string g_selectedPkg;
std::string g_ctxPkg;
bool g_appsDirty = true;
int g_tab = 0;  // 0 应用 / 1 选项

std::string g_errorText;
bool g_errorPending = false;
bool g_errorOpen = false;
std::string g_toast;
double g_toastUntil = 0.0;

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

// ---------------- 图标纹理（WIC 解码 PNG -> DX11 SRV） ----------------
ID3D11ShaderResourceView* LoadPngTexture(const std::wstring& path) {
    if (!g_dev || !FileExists(path)) return nullptr;
    static IWICImagingFactory* s_fac = nullptr;
    if (!s_fac) {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&s_fac))))
            return nullptr;
    }
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    ID3D11ShaderResourceView* out = nullptr;
    if (SUCCEEDED(s_fac->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                   WICDecodeMetadataCacheOnLoad, &dec)) &&
        dec && SUCCEEDED(dec->GetFrame(0, &frame)) && frame &&
        SUCCEEDED(s_fac->CreateFormatConverter(&conv)) && conv &&
        SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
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
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    return out;
}

void RefreshApps() {
    if (!g_eng) return;
    auto apps = g_eng->Apps();
    std::vector<UiApp> out;
    out.reserve(apps.size());
    for (auto& a : apps) {
        UiApp u;
        u.pkg = a.pkg;
        u.label = a.label;
        auto it = g_iconCache.find(a.pkg);
        if (it == g_iconCache.end()) {
            ID3D11ShaderResourceView* tex = LoadPngTexture(CatalogStore::PngPath(a.pkg));
            it = g_iconCache.emplace(a.pkg, tex).first;
        }
        u.icon = it->second;
        out.push_back(std::move(u));
    }
    g_apps = std::move(out);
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
    g_toast = msg;
    g_toastUntil = ImGui::GetTime() + 6.0;
}

void ShowError(const std::string& msg) {
    g_errorText = msg;
    if (!g_testMode) g_errorPending = true;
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
    if (g_eng) g_eng->PostRefreshCatalog();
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
        ShowToast("正在安装 APK：" + WideToUtf8(path));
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
        // SimplifiedCommon (2500 常用字) 缺 帧/瞬/烁 等字：把源码里用到的所有非 ASCII 字符并入子集。
        ImFontGlyphRangesBuilder bodyRb;
        bodyRb.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
        bodyRb.AddText(kP0UiExtraGlyphs);
        static ImVector<ImWchar> bodyRanges;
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
        if (g_backendReady && g_dev) ImGui_ImplDX11_InvalidateDeviceObjects();
    }
}

// ---------------- D3D11 ----------------
void CreateRenderTarget() {
    if (!g_swap || !g_dev) return;
    ID3D11Texture2D* backBuffer = nullptr;
    if (SUCCEEDED(g_swap->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) && backBuffer) {
        g_dev->CreateRenderTargetView(backBuffer, nullptr, &g_rtv);
        backBuffer->Release();
    }
}

void CleanupRenderTarget() {
    if (g_rtv) {
        g_rtv->Release();
        g_rtv = nullptr;
    }
}

bool CreateDeviceD3D(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL featureLevel;
    const D3D_FEATURE_LEVEL levels[2] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    HRESULT res = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2,
                                                D3D11_SDK_VERSION, &sd, &g_swap, &g_dev, &featureLevel, &g_ctx);
    if (res == DXGI_ERROR_UNSUPPORTED) {
        res = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION,
                                            &sd, &g_swap, &g_dev, &featureLevel, &g_ctx);
    }
    if (FAILED(res) || !g_swap || !g_dev || !g_ctx) return false;
    CreateRenderTarget();
    return g_rtv != nullptr;
}

void CleanupDeviceD3D() {
    CleanupRenderTarget();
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
        dl->AddCircleFilled(ImVec2(cpos.x + 24 * s, cpos.y + ch * 0.5f), 5 * s, ToU32(dotCol));
        dl->AddText(g_fontBody, g_fontBody->FontSize, ImVec2(cpos.x + 40 * s, cpos.y + 14 * s), ToU32(g_pal.text),
                    title);
        dl->AddText(g_fontBody, 12.5f * s, ImVec2(cpos.x + 40 * s, cpos.y + 42 * s), ToU32(g_pal.dim), sub.c_str());

        const bool stopping = snap.stopping;
        const bool canStart = (snap.state == InstanceState::Stopped || snap.state == InstanceState::Running) && !stopping;
        const bool canStop = ((snap.state == InstanceState::Ready || snap.state == InstanceState::Running) ||
                              (snap.qemuPid != 0 && snap.pidAlive)) && !stopping;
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
        if (InstanceButton("重启实例", "##instrestart", ImVec2(bw, bh), canStop, false, s) && g_eng)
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
            ImGui::InvisibleButton("##row", rsz);
            const bool hovered = ImGui::IsItemHovered();
            const bool lclick = ImGui::IsItemClicked(ImGuiMouseButton_Left);
            const bool rclick = ImGui::IsItemClicked(ImGuiMouseButton_Right);
            const bool dbl = hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
            if (lclick || dbl) g_selectedPkg = a.pkg;
            if (rclick) {
                g_selectedPkg = a.pkg;
                g_ctxPkg = a.pkg;
            }
            if (dbl) DoOpenPkg(a.pkg);
            ImGui::PopID();
            if (rclick) ImGui::OpenPopup("##rowctx");  /* same ID scope as BeginPopup below */

            const bool selected = (g_selectedPkg == a.pkg);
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
            if (a.icon) {
                ldl->AddImage((ImTextureID)(intptr_t)a.icon, ipos, ImVec2(ipos.x + iconSz, ipos.y + iconSz));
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

// ---------------- 选项 ----------------
void RenderOptions() {
    const float s = g_scale;
    const float pad = 22 * s;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, 16 * s));
    ImGui::BeginChild("##options", ImVec2(0, ImGui::GetContentRegionAvail().y),
                      ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_None);

    // 整页草稿：所有设置项先改本地，页尾“应用设置/放弃修改”对整页统一生效。
    // 关键：编辑期间不做 clamp（逐帧回写会干扰 InputInt 的逐字输入，正是 CPU 框输入不了的根因），
    //       只在提交时把值规整到合法范围。
    struct OptionsDraft {
        bool loaded = false;
        bool freeze = false;
        int mem = 3072, cpu = 4, idle = 300, mode = 0;
    };
    static OptionsDraft d;
    auto reloadFromEngine = [&]() {
        if (!g_eng) return;
        d.freeze = g_eng->FreezeMask();
        VmConfig c = g_eng->GetVmConfig();
        d.mem = c.memMb;
        d.cpu = c.cpuCores;
        d.idle = c.idleTimeoutSec;
        d.mode = (c.runMode == RunMode::Always) ? 1 : 0;
        d.loaded = true;
    };
    if (!d.loaded && g_eng) reloadFromEngine();

    // dirty 直接对照 engine 当前值：应用后 worker 落盘即自动变为“已应用”，放弃则重载草稿。
    bool dirty = false;
    if (g_eng && d.loaded) {
        VmConfig c = g_eng->GetVmConfig();
        dirty = (d.freeze != g_eng->FreezeMask() || d.mem != c.memMb || d.cpu != c.cpuCores ||
                 d.idle != c.idleTimeoutSec || d.mode != (int)c.runMode);
    }

    // 冻结画面
    SectionHeader("冻结画面");
    {
        if (g_eng) {
            ImGui::Checkbox("冻结画面用固定遮罩（不抓帧）", &d.freeze);
            DimWrapped("勾选后，应用被换出时不再抓取真实画面，而是显示纯色遮罩 + 应用图标；"
                       "可避免抓帧带来的瞬时卡顿与闪烁，并降低运行时开销。取消勾选则保留真实冻帧。");
        } else {
            DimWrapped("管理器引擎未就绪。");
        }
    }
    ImGui::Spacing();
    ImGui::Separator();

    // 虚拟机配置（内存上限 / CPU 核心数 / 运行模式 / 空闲超时）
    SectionHeader("虚拟机配置");
    {
        if (!g_eng) {
            DimWrapped("管理器引擎未就绪。");
        } else {
            ImGui::TextUnformatted("运行模式");
            ImGui::SameLine(0, 12 * s);
            ImGui::RadioButton("按需（无窗口超时后自动关闭）", &d.mode, 0);
            ImGui::SameLine(0, 12 * s);
            ImGui::RadioButton("始终运行（自启，无窗口不关闭）", &d.mode, 1);

            // 每个数值项独占一行并加宽，避免同排挤压导致输入框难以编辑。
            ImGui::TextUnformatted("内存上限 (MB)");
            ImGui::SetNextItemWidth(180 * s);
            ImGui::InputInt("##vmMem", &d.mem, 256, 0);

            ImGui::TextUnformatted("CPU 核心数");
            ImGui::SetNextItemWidth(180 * s);
            ImGui::InputInt("##vmCpu", &d.cpu, 1, 0);

            ImGui::TextUnformatted("空闲超时 (秒)");
            ImGui::SetNextItemWidth(180 * s);
            ImGui::InputInt("##vmIdle", &d.idle, 30, 0);
            ImGui::SameLine(0, 8 * s);
            DimWrapped("0 = 禁用自动关闭");

            DimWrapped("内存上限与 CPU 核心数在下次启动实例时生效；运行模式与空闲超时立即生效。");
            DimWrapped("始终运行：管理器启动即拉起 QEMU，无窗口也不自动关闭。");
            DimWrapped("按需：管理器启动不自启；所有应用窗口关闭并持续超过空闲超时后自动关闭实例。");
        }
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

    // 整页操作按钮：始终显示，对上面所有设置项（冻结画面 + 虚拟机配置）统一生效。
    ImGui::Spacing();
    ImGui::Separator();
    SectionHeader("设置操作");
    {
        if (!g_eng) {
            DimWrapped("管理器引擎未就绪。");
        } else if (dirty) {
            if (ImGui::Button("应用设置", ImVec2(120 * s, 32 * s))) {
                // 只在提交时规整到合法范围，并把草稿同步为实际提交值。
                int mem = d.mem < 512 ? 512 : (d.mem > 16384 ? 16384 : d.mem);
                int cpu = d.cpu < 1 ? 1 : (d.cpu > 64 ? 64 : d.cpu);
                int idle = d.idle < 0 ? 0 : (d.idle > 86400 ? 86400 : d.idle);
                d.mem = mem; d.cpu = cpu; d.idle = idle;
                VmConfig c;
                c.memMb = mem;
                c.cpuCores = cpu;
                c.idleTimeoutSec = idle;
                c.runMode = d.mode == 1 ? RunMode::Always : RunMode::OnDemand;
                Logf("UI options apply freeze=%d mem=%d cpu=%d mode=%d idle=%d",
                     d.freeze ? 1 : 0, c.memMb, c.cpuCores, d.mode, c.idleTimeoutSec);
                g_eng->PostSetFreezeMask(d.freeze);
                g_eng->PostSetVmConfig(c);
            }
            ImGui::SameLine(0, 8 * s);
            if (ImGui::Button("放弃修改", ImVec2(120 * s, 32 * s))) {
                reloadFromEngine();
                Logf("UI options revert");
            }
        } else {
            ImGui::TextColored(g_pal.dim, "已应用（无待提交的修改）");
        }
    }

    ImGui::EndChild();
    ImGui::PopStyleVar();
}

// ---------------- 根 UI ----------------
void RenderUi() {
    if (g_appsDirty) {
        RefreshApps();
        g_appsDirty = false;
    }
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
        ImGui::OpenPopup("提示");
        g_errorOpen = true;
        g_errorPending = false;
    }

    const ImVec2 wp = ImGui::GetWindowPos();
    const float ww = ImGui::GetWindowWidth();
    const float wh = ImGui::GetWindowHeight();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float headerH = 60 * s;
    const float footH = 26 * s;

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
            ImGui::InvisibleButton("##tab", ImVec2(tabW, tabH));
            const bool hov = ImGui::IsItemHovered();
            if (ImGui::IsItemClicked()) g_tab = i;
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
        if (snap.state == InstanceState::Ready) {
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
    else
        RenderOptions();
    ImGui::EndChild();

    // 底部提示
    if (!g_toast.empty() && ImGui::GetTime() < g_toastUntil) {
        dl->AddText(g_fontBody, 12.5f * s, ImVec2(wp.x + 22 * s, wp.y + wh - footH + 4 * s), ToU32(g_pal.accent),
                    g_toast.c_str());
    }

    // 错误提示模态框
    if (g_errorOpen) {
        if (ImGui::BeginPopupModal("提示", &g_errorOpen, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::PushTextWrapPos(420 * s);
            ImGui::TextUnformatted(g_errorText.c_str());
            ImGui::PopTextWrapPos();
            ImGui::Spacing();
            if (ImGui::Button("确定", ImVec2(88 * s, 30 * s)) || ImGui::IsKeyPressed(ImGuiKey_Enter) ||
                ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                ImGui::CloseCurrentPopup();
                g_errorOpen = false;
            }
            ImGui::EndPopup();
        }
    }

    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
}

// ---------------- 窗口过程 ----------------
LRESULT CALLBACK MainProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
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
                ApplyStyleAndFonts(true);
            }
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
            if (!g_testMode) g_errorPending = true;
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
        case WM_CLOSE:
            LogLine("UI WM_CLOSE (main window)");
            if (g_closing) return 0;
            g_closing = true;
            /* Closing the manager must NOT stop the QEMU instance: leave it
             * running so the next manager start attaches to it. */
            LogLine("UI WM_CLOSE leave instance running");
            DestroyWindow(h);
            return 0;
        case WM_QUERYENDSESSION:
            Logf("UI WM_QUERYENDSESSION lparam=0x%llx", (unsigned long long)l);
            if (g_eng) g_eng->ShutdownForHostExit(12000);
            return TRUE;
        case WM_ENDSESSION:
            Logf("UI WM_ENDSESSION ending=%d", (int)w);
            if (w && g_eng) g_eng->ShutdownForHostExit(12000);
            return 0;
        case WM_DESTROY:
            LogLine("UI WM_DESTROY (main window)");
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

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = MainProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = L"P0MgrMainWnd";
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    RegisterClassExW(&wc);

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
    ApplyStyleAndFonts(true);
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_dev, g_ctx);
    g_backendReady = true;

    // 单实例转发通道
    std::wstring selfPipe = Utf8ToWide(EnvStr("P0MGR_SELF_PIPE", "\\\\.\\pipe\\p0mgr"));
    if (g_selfSrv.Create(selfPipe)) {
        g_selfThread = std::thread([] { SelfPipeThread(); });
        Logf("SELF pipe ready %s", WideToUtf8(selfPipe).c_str());
    }

    if (!eng->Start(hwnd)) Logf("ENGINE start failed");
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    LogLine("UI main window shown");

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
        if (g_swapOccluded || !g_rtv) {
            Sleep(10);
            continue;
        }
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        RenderUi();
        ImGui::Render();
        const float clear[4] = {g_pal.bg.x, g_pal.bg.y, g_pal.bg.z, 1.0f};
        g_ctx->OMSetRenderTargets(1, &g_rtv, nullptr);
        g_ctx->ClearRenderTargetView(g_rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_swap->Present(1, 0);
    }

    g_selfStop = true;
    g_selfSrv.Stop();
    if (g_selfThread.joinable()) g_selfThread.join();
    eng->Stop();

    for (auto& kv : g_iconCache) {
        if (kv.second) kv.second->Release();
    }
    g_iconCache.clear();
    g_apps.clear();
    g_backendReady = false;
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    CleanupDeviceD3D();
    CoUninitialize();
    LogLine("UI exit");
    return 0;
}

}  // namespace p0
