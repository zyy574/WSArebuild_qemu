// WSArebuild 便携发行版：安装/初始化 + 环境检测 + 卸载（单 exe，静态 CRT，无 PowerShell/Python 依赖）。
// 支持 GUI（默认）与静默参数：
//   WSArebuildSetup.exe [--silent] [--autostart 0|1] [--uninstall] [--purge-data]
#include <windows.h>
#include <dxgi.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "common.h"
#include "json.h"

using p0::Json;

namespace {

constexpr const wchar_t* kManagerShortcutName = L"WSArebuild管理器.lnk";

std::wstring Join(const std::wstring& a, const std::wstring& b) {
    if (a.empty()) return b;
    if (a.back() == L'\\' || a.back() == L'/') return a + b;
    return a + L"\\" + b;
}

// 简单绘制式安装进度窗口：不依赖 comctl32 进度条消息，纯 GDI 自绘，
// 保持单 exe、静态 CRT，并且可随时响应重绘。
struct ProgressWindow {
    HWND hwnd = nullptr;
    HINSTANCE inst = nullptr;
    int percent = 0;
    bool failed = false;
    std::wstring status;
    std::wstring detail;
    int dots = 0;

    static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        ProgressWindow* self = reinterpret_cast<ProgressWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_CLOSE) return 0;  // 安装中不允许关闭
        if (msg == WM_PAINT && self) {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(h, &ps);
            RECT rc{};
            GetClientRect(h, &rc);
            HBRUSH bg = (HBRUSH)(COLOR_BTNFACE + 1);
            FillRect(dc, &rc, bg);
            SetBkMode(dc, TRANSPARENT);
            SetBkColor(dc, GetSysColor(COLOR_BTNFACE));

            HFONT titleFont = CreateFontW(-23, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                          DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
            HFONT textFont = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                         OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                         DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
            HFONT smallFont = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                          DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");

            SetTextColor(dc, RGB(28, 28, 28));
            HGDIOBJ oldFont = SelectObject(dc, titleFont);
            RECT tr{28, 20, rc.right - 28, 54};
            DrawTextW(dc, L"WSArebuild 便携版初始化", -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

            SelectObject(dc, textFont);
            RECT sr{28, 62, rc.right - 28, 88};
            DrawTextW(dc, self->status.c_str(), -1, &sr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

            RECT bar{28, 98, rc.right - 28, 128};
            HBRUSH back = CreateSolidBrush(RGB(230, 232, 235));
            FillRect(dc, &bar, back);
            DeleteObject(back);
            int pct = self->percent;
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            RECT fill = bar;
            fill.right = bar.left + (bar.right - bar.left) * pct / 100;
            HBRUSH fg = CreateSolidBrush(self->failed ? RGB(196, 43, 28) : RGB(0, 120, 212));
            if (fill.right > fill.left) FillRect(dc, &fill, fg);
            DeleteObject(fg);
            HPEN pen = CreatePen(PS_SOLID, 1, RGB(160, 164, 170));
            HGDIOBJ oldPen = SelectObject(dc, pen);
            HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
            Rectangle(dc, bar.left, bar.top, bar.right, bar.bottom);
            SelectObject(dc, oldBrush);
            SelectObject(dc, oldPen);
            DeleteObject(pen);

            wchar_t pctText[32];
            swprintf_s(pctText, L"%d%%", pct);
            RECT pr = bar;
            pr.top -= 26;
            pr.bottom = bar.top + 2;
            DrawTextW(dc, pctText, -1, &pr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

            SelectObject(dc, smallFont);
            SetTextColor(dc, RGB(70, 74, 80));
            RECT dr{28, 142, rc.right - 28, rc.bottom - 16};
            DrawTextW(dc, self->detail.c_str(), -1, &dr, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);

            SelectObject(dc, oldFont);
            DeleteObject(titleFont);
            DeleteObject(textFont);
            DeleteObject(smallFont);
            EndPaint(h, &ps);
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }

    void Pump() {
        if (!hwnd) return;
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    bool Create(HINSTANCE hInst, const std::wstring& initial) {
        inst = hInst;
        status = initial;
        WNDCLASSW wc{};
        wc.lpfnWndProc = WndProc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"P0SetupProgressWindow";
        RegisterClassW(&wc);
        const int w = 580, h = 260;
        int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
        int y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        hwnd = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, L"WSArebuild 安装",
                               WS_POPUP | WS_CAPTION, x, y, w, h, nullptr, nullptr, inst, nullptr);
        if (!hwnd) return false;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);
        Pump();
        return true;
    }

    void Set(int pct, const std::wstring& s, const std::wstring& d = L"") {
        percent = pct;
        if (!s.empty()) status = s;
        if (!d.empty() || pct >= 100 || failed) detail = d;
        if (!hwnd) return;
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
        Pump();
    }

    void Tick(const std::wstring& base, const std::wstring& d) {
        dots = (dots + 1) % 4;
        std::wstring s = base;
        for (int i = 0; i < dots; ++i) s += L".";
        Set(percent, s, d);
    }

    void Close() {
        if (hwnd) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            DestroyWindow(hwnd);
            hwnd = nullptr;
            UnregisterClassW(L"P0SetupProgressWindow", inst);
        }
    }
};

std::string Narrow(const std::wstring& s) { return p0::WideToUtf8(s); }

std::wstring Quote(const std::wstring& s) { return L"\"" + s + L"\""; }

std::wstring ArchName() {
#if defined(_M_ARM64)
    return L"arm64";
#else
    return L"x64";
#endif
}

struct GpuAdapter {
    std::wstring name;
    unsigned vendorId = 0;
    size_t dedicatedMb = 0;
};

struct Probe {
    bool whpx = false;
    bool wgl = false;
    bool vulkan = false;
    int vulkanDevices = 0;
    int totalRamMb = 0;
    int physicalCores = 0;
    int pCores = 0;
    int defaultMemMb = 0;
    int defaultCpu = 0;
    bool defaultVulkan = false;
    bool vkCompat = false;      // ARM64：检测到兼容包 Vulkan（D3DMappingLayers / Doze）
    bool vkNative = false;      // ARM64：检测到原生 Vulkan（非兼容包）
    bool defaultShim = false;   // ARM64：默认开启兼容包 Vulkan 兼容修复（shim）
    bool nativeTry = false;     // ARM64：用户在初始化提示中选择尝试原生 Vulkan
    std::wstring defaultIcd;    // ARM64：默认 Vulkan ICD 选择（compat/native/路径）
    // 显卡 / WGL 渲染器检测（x64 默认 Vulkan 策略用）
    std::vector<GpuAdapter> gpus;
    std::wstring glVendor;
    std::wstring glRenderer;
    std::wstring glVersion;
    bool glExtKnown = false;      // 成功读到 GL_EXTENSIONS
    bool glVulkanInterop = false; // GL 含 GL_EXT_memory_object + GL_EXT_semaphore（gfxstream Vulkan 共享纹理前提）
    bool glIsIntel = false;       // WGL 渲染器厂商/型号为 Intel
    bool unverifiedIntel = false; // Intel 显卡走 WGL + Vulkan 共享纹理直通未验证（默认关闭 Vulkan）
    std::wstring warnings;
};

std::wstring LowerWide(std::wstring s) {
    for (auto& c : s)
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    return s;
}

bool ContainsNoCase(const std::wstring& hay, const wchar_t* needle) {
    return LowerWide(hay).find(LowerWide(needle)) != std::wstring::npos;
}

std::wstring GpuText(const Probe& p) {
    std::wstring s;
    std::vector<std::wstring> seen;
    for (const auto& g : p.gpus) {
        if (g.name.empty()) continue;
        bool dup = false;
        for (const auto& x : seen)
            if (LowerWide(x) == LowerWide(g.name)) { dup = true; break; }
        if (dup) continue;
        seen.push_back(g.name);
        if (!s.empty()) s += L" / ";
        s += g.name;
    }
    if (s.empty()) s = L"未检测到硬件显卡";
    return s;
}

// WHvGetCapability(WHvCapabilityCodeHypervisorPresent = 0)
bool ProbeWhpx() {
    HMODULE h = LoadLibraryW(L"WinHvPlatform.dll");
    if (!h) return false;
    using Fn = HRESULT(WINAPI*)(int, void*, unsigned long, unsigned long*);
    Fn fn = reinterpret_cast<Fn>(GetProcAddress(h, "WHvGetCapability"));
    BOOL present = FALSE;
    ULONG written = 0;
    HRESULT hr = E_FAIL;
    if (fn) hr = fn(0, &present, sizeof(present), &written);
    FreeLibrary(h);
    return SUCCEEDED(hr) && present != FALSE;
}

// 真正创建隐藏窗口 + OpenGL context，验证当前系统 WGL 是否可用（WoA 无兼容包时通常会失败），
// 同时记录实际渲染器（GL_VENDOR/GL_RENDERER）与 Vulkan 共享纹理所需 GL 扩展。
bool ProbeWgl(Probe& p) {
    HMODULE gl = LoadLibraryW(L"opengl32.dll");
    if (!gl) return false;
    using CreateFn = HGLRC(WINAPI*)(HDC);
    using MakeFn = BOOL(WINAPI*)(HDC, HGLRC);
    using DeleteFn = BOOL(WINAPI*)(HGLRC);
    using GetStringFn = const unsigned char*(WINAPI*)(unsigned int);
    auto wglCreate = reinterpret_cast<CreateFn>(GetProcAddress(gl, "wglCreateContext"));
    auto wglMake = reinterpret_cast<MakeFn>(GetProcAddress(gl, "wglMakeCurrent"));
    auto wglDelete = reinterpret_cast<DeleteFn>(GetProcAddress(gl, "wglDeleteContext"));
    auto glGetString = reinterpret_cast<GetStringFn>(GetProcAddress(gl, "glGetString"));
    if (!wglCreate || !wglMake || !wglDelete) {
        FreeLibrary(gl);
        return false;
    }
    bool ok = false;
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"P0SetupWglProbe";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr,
                                wc.hInstance, nullptr);
    if (hwnd) {
        HDC dc = GetDC(hwnd);
        if (dc) {
            PIXELFORMATDESCRIPTOR pfd{};
            pfd.nSize = sizeof(pfd);
            pfd.nVersion = 1;
            pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
            pfd.iPixelType = PFD_TYPE_RGBA;
            pfd.cColorBits = 32;
            pfd.cDepthBits = 24;
            int pf = ChoosePixelFormat(dc, &pfd);
            if (pf && SetPixelFormat(dc, pf, &pfd)) {
                HGLRC rc = wglCreate(dc);
                if (rc) {
                    if (wglMake(dc, rc)) {
                        ok = true;
                        if (glGetString) {
                            auto readStr = [&](unsigned int name) -> std::string {
                                const unsigned char* s = glGetString(name);
                                return s ? std::string(reinterpret_cast<const char*>(s)) : std::string();
                            };
                            const std::string vs = readStr(0x1F00);  // GL_VENDOR
                            const std::string rs = readStr(0x1F01);  // GL_RENDERER
                            const std::string ver = readStr(0x1F02); // GL_VERSION
                            const std::string ex = readStr(0x1F03);  // GL_EXTENSIONS
                            p.glVendor = p0::Utf8ToWide(vs);
                            p.glRenderer = p0::Utf8ToWide(rs);
                            p.glVersion = p0::Utf8ToWide(ver);
                            if (!ex.empty()) {
                                p.glExtKnown = true;
                                p.glVulkanInterop = ex.find("GL_EXT_memory_object") != std::string::npos &&
                                                    ex.find("GL_EXT_semaphore") != std::string::npos;
                            }
                            p.glIsIntel = ContainsNoCase(p.glVendor, L"intel") || ContainsNoCase(p.glRenderer, L"intel");
                        }
                        wglMake(dc, nullptr);
                    }
                    wglDelete(rc);
                }
            }
            ReleaseDC(hwnd, dc);
        }
        DestroyWindow(hwnd);
    }
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    FreeLibrary(gl);
    return ok;
}

// 枚举 DXGI 硬件显卡（型号用于报告/诊断；软件适配器与基本渲染驱动忽略）。
std::vector<GpuAdapter> ProbeGpus() {
    std::vector<GpuAdapter> out;
    IDXGIFactory1* fac = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fac))) || !fac) return out;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* ad = nullptr;
        if (fac->EnumAdapters1(i, &ad) == DXGI_ERROR_NOT_FOUND) break;
        if (!ad) continue;
        DXGI_ADAPTER_DESC1 d{};
        if (SUCCEEDED(ad->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            GpuAdapter g;
            g.name = d.Description;
            g.vendorId = d.VendorId;
            g.dedicatedMb = static_cast<size_t>(d.DedicatedVideoMemory / (1024ULL * 1024ULL));
            if (!g.name.empty()) out.push_back(g);
        }
        ad->Release();
    }
    fac->Release();
    return out;
}

struct VkApplicationInfoMin {
    uint32_t sType;
    const void* pNext;
    const char* pApplicationName;
    uint32_t applicationVersion;
    const char* pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
};
struct VkInstanceCreateInfoMin {
    uint32_t sType;
    const void* pNext;
    uint32_t flags;
    const VkApplicationInfoMin* pApplicationInfo;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
};

bool ProbeVulkan(int& deviceCount) {
    deviceCount = 0;
    HMODULE vk = LoadLibraryW(L"vulkan-1.dll");
    if (!vk) return false;
    using CreateFn = int32_t (*)(const VkInstanceCreateInfoMin*, const void*, void**);
    using EnumFn = int32_t (*)(void*, uint32_t*, void**);
    using DestroyFn = void (*)(void*, const void*);
    auto create = reinterpret_cast<CreateFn>(GetProcAddress(vk, "vkCreateInstance"));
    auto enumerate = reinterpret_cast<EnumFn>(GetProcAddress(vk, "vkEnumeratePhysicalDevices"));
    auto destroy = reinterpret_cast<DestroyFn>(GetProcAddress(vk, "vkDestroyInstance"));
    if (!create || !enumerate) {
        FreeLibrary(vk);
        return false;
    }
    VkApplicationInfoMin app{};
    app.sType = 0;  // VK_STRUCTURE_TYPE_APPLICATION_INFO
    app.pApplicationName = "WSArebuildSetup";
    app.applicationVersion = 1;
    app.pEngineName = "WSArebuild";
    app.engineVersion = 1;
    app.apiVersion = (1u << 22);  // 1.0
    VkInstanceCreateInfoMin ci{};
    ci.sType = 1;  // VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO
    ci.pApplicationInfo = &app;
    void* inst = nullptr;
    int32_t r = create(&ci, nullptr, &inst);
    bool ok = false;
    if (r == 0 && inst) {
        uint32_t n = 0;
        if (enumerate(inst, &n, nullptr) == 0 && n > 0) {
            deviceCount = (int)n;
            ok = true;
        }
        if (destroy) destroy(inst, nullptr);
    }
    FreeLibrary(vk);
    return ok;
}

Probe RunProbe() {
    Probe p;
    p.whpx = ProbeWhpx();
    p.wgl = ProbeWgl(p);
    p.gpus = ProbeGpus();
    p.totalRamMb = p0::HostTotalMemMb();
    p.physicalCores = p0::HostPhysicalCoreCount();
    p.pCores = p0::HostPCoreCount();
    p.defaultMemMb = p0::HostDefaultMemMb();
    p.defaultCpu = p0::HostDefaultCpuCores();
#if defined(_M_ARM64)
    p.unverifiedIntel = false;
    // 按宿主 Vulkan 提供方决定默认值：
    //   兼容包 Vulkan（含既有原生又有兼容包）→ 默认开启 Vulkan + 兼容修复 shim，ICD 默认选兼容包；
    //   仅原生 Vulkan → 默认关闭（setup 提示未测试并询问是否尝试），不启用 shim；
    //   无 Vulkan → 默认关闭。
    {
        const p0::HostVulkanInfo vi = p0::HostVulkan();
        p.vulkan = vi.devices > 0;
        p.vulkanDevices = vi.devices;
        p.vkCompat = vi.compatible;
        p.vkNative = vi.native;
        p.defaultVulkan = vi.compatible;
        p.defaultShim = vi.compatible;
        p.defaultIcd = p0::DefaultVulkanIcdSelection(vi);
    }
#else
    p.vulkan = ProbeVulkan(p.vulkanDevices);
    p.unverifiedIntel = p.glIsIntel;
    p.defaultVulkan = p.vulkan;
    if (p.vulkan) {
        // Intel 平台：当前 WGL + Vulkan 共享纹理直通未验证，默认关闭 Vulkan。
        if (p.unverifiedIntel) p.defaultVulkan = false;
        // GL 扩展缺失（无 GL_EXT_memory_object / GL_EXT_semaphore）：gfxstream 无法做 Vulkan 共享纹理直通。
        if (p.glExtKnown && !p.glVulkanInterop) p.defaultVulkan = false;
    }
#endif
    if (!p.whpx) {
        p.warnings += L"⚠ Windows 虚拟机平台 / WHPX 未就绪：请在“启用或关闭 Windows 功能”中启用 "
                      L"VirtualMachinePlatform 和 HypervisorPlatform，然后重启 Windows。\r\n";
    }
#if defined(_M_ARM64)
    if (!p.wgl) {
        p.warnings += L"⚠ 未检测到可用 WGL：Windows on ARM 请安装“OpenCL 和 OpenGL 兼容包”"
                      L"（OpenGL Compatibility Pack），否则当前 GL 渲染路径无法启动。\r\n";
    }
#else
    if (!p.wgl) {
        p.warnings += L"⚠ 未检测到可用 WGL：请检查显卡驱动/OpenGL 支持（远程桌面或虚拟机可能无 WGL）。\r\n";
    }
#endif
    if (!p.vulkan) p.warnings += L"ℹ 未检测到 Vulkan 设备（vulkan-1.dll 或物理设备不可用）。\r\n";
#if defined(_M_ARM64)
    if (p.vkCompat) {
        p.warnings += L"ℹ 检测到兼容包 Vulkan（Microsoft D3DMappingLayers / Doze）：默认开启 Vulkan 与兼容修复（shim），"
                      L"Vulkan ICD 默认选择兼容包。\r\n";
        if (p.vkNative)
            p.warnings += L"ℹ 同时检测到原生 Vulkan：默认仍按兼容包 Vulkan 配置；可在管理器“选项”中选择 Vulkan ICD。\r\n";
    } else if (p.vkNative) {
        p.warnings += L"⚠ 检测到原生 Vulkan 驱动（非兼容包提供）：ARM64 原生 Vulkan 路径未测试，默认关闭且不使用 shim；"
                      L"初始化时会询问是否尝试（也可稍后在管理器“选项”中手动开启）。\r\n";
    }
#else
    if (p.vulkan && p.unverifiedIntel) {
        p.warnings += L"⚠ 检测到 Intel 显卡渲染路径（" +
                      (p.glRenderer.empty() ? GpuText(p) : p.glRenderer) +
                      L"）：Intel 平台的 WGL + Vulkan 共享纹理直通尚未验证、大概率不可用，默认已关闭 Vulkan；"
                      L"如确需尝试可在初始化后的管理器“选项”中手动开启（可能导致黑屏/花屏）。\r\n";
    } else if (p.vulkan && p.glExtKnown && !p.glVulkanInterop) {
        p.warnings += L"⚠ 当前 WGL 渲染器不支持 GL_EXT_memory_object / GL_EXT_semaphore（Vulkan 共享纹理直通前提）："
                      L"默认已关闭 Vulkan。\r\n";
    }
#endif
    return p;
}

bool IsArm() {
#if defined(_M_ARM64)
    return true;
#else
    return false;
#endif
}

std::wstring QemuImgPath(const std::wstring& root) {
    if (IsArm()) {
        std::wstring p = Join(root, L"bin\\x64tools\\qemu-img.exe");
        if (p0::FileExists(p)) return p;
    }
    return Join(root, L"bin\\qemu-img.exe");
}

std::wstring P0MgrPath(const std::wstring& root) { return Join(root, L"p0mgr\\bin\\" + ArchName() + L"\\p0mgr.exe"); }

bool RunAndWait(const std::wstring& cmd, DWORD timeoutMs, DWORD& exitCode, ProgressWindow* ui = nullptr,
                const std::wstring& baseStatus = L"", const std::wstring& detail = L"") {
    exitCode = 1;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::wstring mut = cmd;
    if (!CreateProcessW(nullptr, mut.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    DWORD start = GetTickCount();
    while (WaitForSingleObject(pi.hProcess, 80) == WAIT_TIMEOUT) {
        if (ui) ui->Tick(baseStatus, detail);
        if (GetTickCount() - start > timeoutMs) {
            TerminateProcess(pi.hProcess, 1);
            break;
        }
    }
    WaitForSingleObject(pi.hProcess, 2000);
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

DWORD CALLBACK CopyProgressCb(LARGE_INTEGER total, LARGE_INTEGER transferred, LARGE_INTEGER, LARGE_INTEGER, DWORD,
                              DWORD, HANDLE, HANDLE, LPVOID ctx) {
    ProgressWindow* ui = reinterpret_cast<ProgressWindow*>(ctx);
    if (!ui) return PROGRESS_CONTINUE;
    int pct = 5;
    if (total.QuadPart > 0) pct = 5 + (int)(transferred.QuadPart * 55 / total.QuadPart);
    wchar_t buf[256];
    swprintf_s(buf, L"正在展开用户数据镜像，请稍候...\r\n已写入 %.0f MB / %.0f MB\r\n目标: run\\ud-userdata.qcow2",
               (double)transferred.QuadPart / 1048576.0, (double)total.QuadPart / 1048576.0);
    ui->Set(pct, L"正在展开用户数据镜像...", buf);
    return PROGRESS_CONTINUE;
}

// ---------------- 预检 / 致命检查（任何失败都阻断安装、不写配置） ----------------

// 解析 JSON 文本（容忍记事本等工具写入的 UTF-8 BOM）
bool ParseJsonText(std::string s, Json& out) {
    if (s.size() >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF)
        s.erase(0, 3);
    return Json::parse(s, out);
}

bool ReadManifest(const std::wstring& root, std::wstring& version, std::wstring& arch, std::wstring& err) {
    err.clear();
    std::wstring path = Join(root, L"wsarebuild.json");
    std::string s;
    Json j = Json::Obj();
    if (!p0::ReadFileAll(path, s)) {
        err = L"不是有效的 WSArebuild 发行包目录（缺少 wsarebuild.json）: " + root;
        return false;
    }
    if (!ParseJsonText(s, j) || !j.isObj()) {
        err = L"发行包清单 wsarebuild.json 解析失败（文件损坏）: " + path;
        return false;
    }
    arch = p0::Utf8ToWide(j["arch"].asStr(""));
    version = p0::Utf8ToWide(j["version"].asStr(""));
    if (version.empty()) version = L"0.1.0";
    std::wstring name = p0::Utf8ToWide(j["name"].asStr(""));
    if (arch.empty()) {
        err = L"发行包清单 wsarebuild.json 缺少 arch 字段: " + path;
        return false;
    }
    if (!name.empty() && name != L"WSArebuild") {
        err = L"发行包清单 wsarebuild.json 的 name 字段不是 WSArebuild: " + path;
        return false;
    }
    return true;
}

std::wstring CheckRequiredFiles(const std::wstring& root) {
    std::vector<std::wstring> req;
    if (IsArm()) {
        req = {L"p0mgr\\bin\\arm64\\p0mgr.exe", L"bin\\qemu-system-aarch64.exe", L"bin\\x64tools\\qemu-img.exe",
               L"bin\\libgfxstream_backend.dll", L"share\\qemu\\efi-virtio.rom", L"images\\ud-seed.qcow2",
               L"images\\kernel-ranchu-ksu-arm64", L"images\\ramdisk-gsi36.img", L"images\\vendor-gsi36.img",
               L"images\\system-gsi.img", L"images\\metadata-raw.img"};
    } else {
        req = {L"p0mgr\\bin\\x64\\p0mgr.exe", L"bin\\qemu-system-x86_64.exe", L"bin\\qemu-img.exe",
               L"bin\\libgfxstream_backend.dll", L"share\\qemu\\bios-256k.bin", L"images\\ud-seed.qcow2",
               L"images\\kernel-ranchu", L"images\\system.img", L"images\\initrd-36s3",
               L"images\\vendor-patched120-hwc3.img", L"templates\\run\\cache.img",
               L"templates\\run\\cache.img.qcow2", L"templates\\run\\encryptionkey.img",
               L"templates\\run\\pstore.bin"};
    }
    std::wstring missing;
    for (const auto& r : req) {
        if (!p0::FileExists(Join(root, r))) {
            if (!missing.empty()) missing += L"\r\n  ";
            missing += r;
        }
    }
    if (!missing.empty()) return L"发行包不完整，缺少必要文件：\r\n  " + missing;
    return L"";
}

std::wstring CheckRootWritable(const std::wstring& root) {
    wchar_t tmp[MAX_PATH];
    swprintf_s(tmp, L"%s\\.p0setup-write-test-%lu", root.c_str(), (unsigned long)GetCurrentProcessId());
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return L"解压目录不可写（请解压到可写位置，不要放在只读/受保护目录）: " + root;
    }
    CloseHandle(h);
    DeleteFileW(tmp);
    return L"";
}

std::wstring CheckExistingSettings(const std::wstring& root) {
    std::wstring path = Join(root, L"data\\settings.json");
    if (!p0::FileExists(path)) return L"";
    std::string s;
    Json j = Json::Obj();
    if (!p0::ReadFileAll(path, s) || !ParseJsonText(s, j) || !j.isObj()) {
        return L"现有 data\\settings.json 无法读取或解析失败（文件损坏）。\r\n为避免覆盖您的配置，初始化已中止；"
               L"请备份后删除该文件再重新运行初始化。\r\n路径: " + path;
    }
    return L"";
}

std::wstring CheckExistingUserdata(const std::wstring& root) {
    std::wstring userdata = Join(root, L"run\\ud-userdata.qcow2");
    if (!p0::FileExists(userdata)) return L"";
    std::wstring qemuImg = QemuImgPath(root);
    if (!p0::FileExists(qemuImg)) return L"缺少 qemu-img: " + qemuImg;
    DWORD ec = 1;
    std::wstring cmd = Quote(qemuImg) + L" info -f qcow2 " + Quote(userdata);
    if (!RunAndWait(cmd, 30000, ec) || ec != 0) {
        return L"现有 run\\ud-userdata.qcow2 无法读取（可能已损坏或不是 qcow2）。\r\n"
               L"为避免覆盖用户数据，初始化已中止；请备份后删除该文件再重试。\r\n文件: " + userdata;
    }
    return L"";
}

std::wstring CheckDiskSpace(const std::wstring& root, bool needExpand) {
    ULARGE_INTEGER avail{};
    if (!GetDiskFreeSpaceExW(root.c_str(), &avail, nullptr, nullptr)) return L"无法获取磁盘空间信息: " + root;
    unsigned long long need = (needExpand ? 0ULL : 0ULL) + 256ULL * 1024ULL * 1024ULL;
    unsigned long long seedBytes = 0;
    if (needExpand) {
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (!GetFileAttributesExW(Join(root, L"images\\ud-seed.qcow2").c_str(), GetFileExInfoStandard, &fa))
            return L"无法读取 data 种子镜像信息: " + Join(root, L"images\\ud-seed.qcow2");
        seedBytes = (static_cast<unsigned long long>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
        if (seedBytes < 64ULL * 1024ULL * 1024ULL)
            return L"data 种子镜像异常（体积过小，可能已损坏）: " + Join(root, L"images\\ud-seed.qcow2");
        need = seedBytes + 256ULL * 1024ULL * 1024ULL;
    }
    if (avail.QuadPart < need) {
        wchar_t msg[512];
        swprintf_s(msg, L"磁盘剩余空间不足：可用 %.1f GB，至少需要 %.1f GB（解压目录: %s）",
                   (double)avail.QuadPart / 1073741824.0, (double)need / 1073741824.0, root.c_str());
        return msg;
    }
    return L"";
}

std::wstring CheckProbeFatal(const Probe& p) {
    if (!p.whpx)
        return L"Windows 虚拟机平台 / WHPX 未就绪。\r\n请在“启用或关闭 Windows 功能”中启用 VirtualMachinePlatform 与 "
               L"HypervisorPlatform，重启 Windows 后再运行初始化。";
    if (!p.wgl) {
#if defined(_M_ARM64)
        return L"未检测到可用 WGL。\r\nWindows on ARM 请先安装“OpenCL 和 OpenGL 兼容包（OpenGL Compatibility Pack）”"
               L"后再运行初始化。";
#else
        return L"未检测到可用 WGL（OpenGL）。\r\n请检查显卡驱动是否正常；远程桌面/虚拟机/无显卡驱动环境下无法运行。";
#endif
    }
    if (p.totalRamMb < 4096)
        return L"本机内存不足（总计 " + std::to_wstring(p.totalRamMb) + L" MB，至少需要 4096 MB）。";
    if (p.physicalCores < 2)
        return L"本机 CPU 物理核心数不足（至少需要 2 核）。";
    return L"";
}

struct Preflight {
    int code = 0;  // 0=通过；1=通用错误；2=架构不匹配
    std::wstring err;
    std::wstring version;
    std::string arch;
    bool needExpand = true;
};

Preflight RunPreflight(const std::wstring& root) {
    Preflight f;
    std::wstring arch;
    if (!ReadManifest(root, f.version, arch, f.err)) {
        f.code = 1;
        return f;
    }
    f.arch = Narrow(arch);
    if (arch != ArchName()) {
        f.err = L"安装包架构与当前程序不匹配: 包=" + arch + L" exe=" + ArchName();
        f.code = 2;
        return f;
    }
    f.needExpand = !p0::FileExists(Join(root, L"run\\ud-userdata.qcow2"));
    f.err = CheckRequiredFiles(root);
    if (f.err.empty()) f.err = CheckRootWritable(root);
    if (f.err.empty()) f.err = CheckExistingSettings(root);
    if (f.err.empty()) f.err = CheckExistingUserdata(root);
    if (f.err.empty()) f.err = CheckDiskSpace(root, f.needExpand);
    if (!f.err.empty()) f.code = 1;
    return f;
}

std::wstring ExpandUserData(const std::wstring& root, std::string& logOut, ProgressWindow* ui = nullptr) {
    if (ui) ui->Set(2, L"正在准备运行目录...", L"创建 data / logs / log / run 目录并复制运行模板");
    const wchar_t* dirs[] = {L"data", L"logs", L"log", L"run", L"snaps"};
    for (const wchar_t* d : dirs) {
        std::wstring p = Join(root, d);
        if (!p0::EnsureDir(p)) return L"无法创建目录: " + p;
    }
    // 运行目录模板（x64 需要 cache/encryption/pstore；ARM 无 templates 目录时跳过）
    const wchar_t* tplNames[] = {L"cache.img", L"cache.img.qcow2", L"encryptionkey.img", L"pstore.bin"};
    for (const wchar_t* n : tplNames) {
        std::wstring src = Join(root, L"templates\\run\\" + std::wstring(n));
        std::wstring dst = Join(root, L"run\\" + std::wstring(n));
        if (!p0::FileExists(src) || p0::FileExists(dst)) continue;
        if (!CopyFileW(src.c_str(), dst.c_str(), TRUE)) {
            DWORD e = GetLastError();
            return L"复制运行模板失败 (err=" + std::to_wstring(e) + L"): " + dst;
        }
        logOut += "template copied: " + Narrow(n) + "\n";
    }
    std::wstring seed = Join(root, L"images\\ud-seed.qcow2");
    std::wstring userdata = Join(root, L"run\\ud-userdata.qcow2");
    if (!p0::FileExists(seed)) return L"缺少 data 种子镜像: " + seed;
    if (p0::FileExists(userdata)) {
        logOut += "userdata already exists, kept: " + Narrow(userdata) + "\n";
        if (ui) ui->Set(62, L"已保留现有用户数据", L"检测到 run\\ud-userdata.qcow2，跳过展开步骤");
        return L"";
    }
    // 先写 .part，扩容并校验成功后再原子改名，失败不留半成品 userdata（否则下次会被当成“已存在”跳过）
    std::wstring part = userdata + L".part";
    p0::DeleteFileIfExists(part);
    if (ui) ui->Set(5, L"正在展开用户数据镜像...", L"复制 images\\ud-seed.qcow2 -> run\\ud-userdata.qcow2");
    BOOL copied = FALSE;
    if (ui) {
        copied = CopyFileExW(seed.c_str(), part.c_str(), CopyProgressCb, ui, nullptr, 0);
    } else {
        copied = CopyFileW(seed.c_str(), part.c_str(), TRUE);
    }
    if (!copied) {
        DWORD err = GetLastError();
        DeleteFileW(part.c_str());
        return L"复制 data 种子失败: " + userdata + L" (err=" + std::to_wstring(err) + L")";
    }
    std::wstring qemuImg = QemuImgPath(root);
    if (!p0::FileExists(qemuImg)) {
        DeleteFileW(part.c_str());
        return L"缺少 qemu-img: " + qemuImg;
    }
    if (ui) ui->Set(62, L"正在扩展 userdata 到 64G...", L"执行 qemu-img resize（稀疏 qcow2，不会写满磁盘）");
    DWORD ec = 1;
    std::wstring cmd = Quote(qemuImg) + L" resize -f qcow2 " + Quote(part) + L" \"64G\"";
    if (!RunAndWait(cmd, 120000, ec, ui, L"正在扩展 userdata 到 64G", L"执行 qemu-img resize（稀疏 qcow2）") ||
        ec != 0) {
        DeleteFileW(part.c_str());
        return L"qemu-img 扩容失败 (exit=" + std::to_wstring(ec) + L"): " + qemuImg;
    }
    ec = 1;
    std::wstring chk = Quote(qemuImg) + L" info -f qcow2 " + Quote(part);
    if (!RunAndWait(chk, 30000, ec) || ec != 0) {
        DeleteFileW(part.c_str());
        return L"qemu-img 校验扩容结果失败: " + part;
    }
    if (!MoveFileExW(part.c_str(), userdata.c_str(), 0)) {
        DWORD e = GetLastError();
        DeleteFileW(part.c_str());
        return L"提交用户数据镜像失败 (err=" + std::to_wstring(e) + L"): " + userdata;
    }
    logOut += "userdata expanded from seed: " + Narrow(seed) + " -> " + Narrow(userdata) + "\n";
    logOut += "userdata virtual size resized to 64G (sparse qcow2)\n";
    if (ui) ui->Set(70, L"用户数据镜像已就绪", L"run\\ud-userdata.qcow2 已展开为 64G 稀疏 qcow2");
    return L"";
}

std::wstring CreateManagerShortcut(const std::wstring& root) {
    std::wstring target = P0MgrPath(root);
    if (!p0::FileExists(target)) return L"缺少管理器可执行文件: " + target;
    std::wstring lnk = Join(root, kManagerShortcutName);
    p0::DeleteFileIfExists(lnk);
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IShellLinkW* link = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                  reinterpret_cast<void**>(&link));
    if (FAILED(hr) || !link) {
        if (SUCCEEDED(hrCo)) CoUninitialize();
        return L"创建管理器快捷方式失败 (CoCreateInstance)";
    }
    std::wstring workDir = Join(root, L"p0mgr\\bin\\" + ArchName());
    link->SetPath(target.c_str());
    link->SetWorkingDirectory(workDir.c_str());
    link->SetDescription(L"启动 WSArebuild 管理器");
    link->SetIconLocation(target.c_str(), 0);
    IPersistFile* pf = nullptr;
    hr = link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&pf));
    bool ok = false;
    if (SUCCEEDED(hr) && pf) {
        ok = SUCCEEDED(pf->Save(lnk.c_str(), TRUE));
        pf->Release();
    }
    link->Release();
    if (SUCCEEDED(hrCo)) CoUninitialize();
    if (!ok) return L"保存管理器快捷方式失败: " + lnk;
    return L"";
}

std::wstring WriteAtomicText(const std::wstring& path, const std::string& data) {
    std::wstring tmp = path + L".tmp";
    if (!p0::WriteFileAll(tmp, data)) return L"写入临时文件失败: " + tmp;
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DWORD e = GetLastError();
        DeleteFileW(tmp.c_str());
        return L"提交文件失败 (err=" + std::to_wstring(e) + L"): " + path;
    }
    return L"";
}

std::wstring WriteDefaults(const std::wstring& root, const Probe& p) {
    p0::EnsureDir(Join(root, L"data"));
    std::wstring path = Join(root, L"data\\settings.json");
    Json j = Json::Obj();
    std::string old;
    if (p0::FileExists(path)) {
        // 旧配置存在但不可读/不可解析时拒绝覆盖，避免静默丢失用户配置
        if (!p0::ReadFileAll(path, old) || !ParseJsonText(old, j) || !j.isObj())
            return L"现有 data\\settings.json 无法读取或解析失败（为避免覆盖已中止）: " + path;
    }
    auto addNum = [&](const char* k, int v) { if (j[k].isNull()) j.set(k, Json::Num(v)); };
    auto addStr = [&](const char* k, const char* v) { if (j[k].isNull()) j.set(k, Json::Str(v)); };
    auto addBool = [&](const char* k, bool v) { if (j[k].isNull()) j.set(k, Json::Bool(v)); };
    addNum("memMb", p.defaultMemMb);
    addNum("cpuCores", p.defaultCpu);
    addNum("eCores", p0::HostDefaultECores());
    addStr("runMode", "always");
    addBool("runModeDefaultV2", true);
    addNum("idleTimeoutSec", 300);
    addNum("dataMaxGb", 64);
    addStr("zramAlg", "lz4");
    if (j["zramPct"].isNull()) j.set("zramPct", Json::Num(100.0));
    addStr("memPolicy", "smart");
    addBool("workingSetTrim", true);
    addNum("smartIdleSec", 90);
    #if defined(_M_ARM64)
    // 旧 settings.json 已有 vulkanEnabled 时不在此覆盖、也不写 vulkanDefaultV2 标记，
    // 由 p0mgr 启动时按宿主 Vulkan 提供方一次性迁移（兼容包→开+shim，原生/无→关）。
    if (j["vulkanEnabled"].isNull()) {
        j.set("vulkanEnabled", Json::Bool(p.defaultVulkan));
        j.set("vulkanShimEnabled", Json::Bool(p.defaultShim));
        j.set("vulkanIcd", Json::Str(Narrow(p.defaultIcd)));
        j.set("vulkanDefaultV2", Json::Bool(true));
    }
#else
    addBool("vulkanEnabled", p.defaultVulkan);
#endif
    addBool("freezeMask", true);
    return WriteAtomicText(path, j.dump());
}

// 初始化完成标记：管理器启动时据此判断本目录已完成 setup（未初始化直接启动管理器会被拦下并提示）。
std::wstring WriteSetupState(const std::wstring& root, const std::wstring& version, const Probe& p, bool autostart) {
    Json j = Json::Obj();
    j.set("schema", Json::Num(1));
    j.set("result", Json::Str("ok"));
    j.set("version", Json::Str(Narrow(version)));
    j.set("arch", Json::Str(Narrow(ArchName())));
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char ts[64];
    snprintf(ts, sizeof(ts), "%04d-%02d-%02d %02d:%02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
             st.wSecond);
    j.set("setupAt", Json::Str(ts));
    j.set("gpu", Json::Str(Narrow(GpuText(p))));
    j.set("wglRenderer", Json::Str(Narrow(p.glRenderer)));
    j.set("vulkanEnabledByDefault", Json::Bool(p.defaultVulkan));
    j.set("autostart", Json::Bool(autostart));
    return WriteAtomicText(Join(root, L"data\\setup-state.json"), j.dump());
}

void RemoveAutostartRunValue() {
    HKEY h = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &h) ==
        ERROR_SUCCESS) {
        RegDeleteValueW(h, L"WSArebuild");
        RegCloseKey(h);
    }
}

std::wstring XmlEsc(const std::wstring& s) {
    std::wstring o;
    o.reserve(s.size() + 16);
    for (wchar_t c : s) {
        switch (c) {
            case L'&': o += L"&amp;"; break;
            case L'<': o += L"&lt;"; break;
            case L'>': o += L"&gt;"; break;
            case L'"': o += L"&quot;"; break;
            case L'\'': o += L"&apos;"; break;
            default: o.push_back(c); break;
        }
    }
    return o;
}

std::wstring CurrentUserAccount() {
    // 优先用当前用户 SID：本地账号的 USERDOMAIN 可能是 WORKGROUP，
    // 拼成 "WORKGROUP\\user" 会被 schtasks 拒绝（找不到账户映射）。
    HANDLE tok = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok) && tok) {
        DWORD need = 0;
        GetTokenInformation(tok, TokenUser, nullptr, 0, &need);
        std::vector<BYTE> buf(need);
        if (need && GetTokenInformation(tok, TokenUser, buf.data(), need, &need)) {
            auto* tu = reinterpret_cast<TOKEN_USER*>(buf.data());
            LPWSTR sidStr = nullptr;
            if (ConvertSidToStringSidW(tu->User.Sid, &sidStr) && sidStr) {
                std::wstring out = sidStr;
                LocalFree(sidStr);
                CloseHandle(tok);
                return out;
            }
        }
        CloseHandle(tok);
    }
    wchar_t user[256] = {};
    DWORD un = (DWORD)_countof(user);
    if (!GetUserNameW(user, &un) || !user[0]) return L"";
    wchar_t dom[256] = {};
    DWORD dn = GetEnvironmentVariableW(L"USERDOMAIN", dom, (DWORD)_countof(dom));
    if (dn > 0 && dn < _countof(dom)) return std::wstring(dom) + L"\\" + user;
    return user;
}

// 自启动改为“当前用户登录时运行”的计划任务，而不是 HKCU Run：
// - 允许电池供电时启动 / 继续运行（DisallowStartIfOnBatteries=false、StopIfGoingOnBatteries=false）；
// - 不限制运行时长（ExecutionTimeLimit=PT0S，管理器需要常驻）；
// - 仅交互登录会话运行（WGL 直通需要桌面会话）。
std::wstring SetupAutostart(const std::wstring& root) {
    // 清掉旧版 HKCU Run，避免同时启动两份。
    RemoveAutostartRunValue();

    std::wstring m = P0MgrPath(root);
    if (!p0::FileExists(m)) return L"找不到管理器程序: " + m;
    std::wstring user = CurrentUserAccount();
    if (user.empty()) return L"无法获取当前用户账号名";

    wchar_t tempDir[MAX_PATH] = {};
    wchar_t xmlPath[MAX_PATH] = {};
    if (!GetTempPathW(MAX_PATH, tempDir) || !GetTempFileNameW(tempDir, L"p0t", 0, xmlPath))
        return L"无法创建自启动任务临时文件";
    std::wstring xml =
        L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
        L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
        L"  <RegistrationInfo>\r\n"
        L"    <Description>WSArebuild 管理器登录自启动</Description>\r\n"
        L"  </RegistrationInfo>\r\n"
        L"  <Triggers>\r\n"
        L"    <LogonTrigger>\r\n"
        L"      <Enabled>true</Enabled>\r\n"
        L"      <UserId>" + XmlEsc(user) + L"</UserId>\r\n"
        L"    </LogonTrigger>\r\n"
        L"  </Triggers>\r\n"
        L"  <Principals>\r\n"
        L"    <Principal id=\"Author\">\r\n"
        L"      <UserId>" + XmlEsc(user) + L"</UserId>\r\n"
        L"      <LogonType>InteractiveToken</LogonType>\r\n"
        L"      <RunLevel>LeastPrivilege</RunLevel>\r\n"
        L"    </Principal>\r\n"
        L"  </Principals>\r\n"
        L"  <Settings>\r\n"
        L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n"
        L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n"
        L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n"
        L"    <AllowHardTerminate>true</AllowHardTerminate>\r\n"
        L"    <StartWhenAvailable>true</StartWhenAvailable>\r\n"
        L"    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>\r\n"
        L"    <IdleSettings>\r\n"
        L"      <StopOnIdleEnd>false</StopOnIdleEnd>\r\n"
        L"      <RestartOnIdle>false</RestartOnIdle>\r\n"
        L"    </IdleSettings>\r\n"
        L"    <AllowStartOnDemand>true</AllowStartOnDemand>\r\n"
        L"    <Enabled>true</Enabled>\r\n"
        L"    <Hidden>false</Hidden>\r\n"
        L"    <RunOnlyIfIdle>false</RunOnlyIfIdle>\r\n"
        L"    <WakeToRun>false</WakeToRun>\r\n"
        L"    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\r\n"
        L"    <Priority>7</Priority>\r\n"
        L"  </Settings>\r\n"
        L"  <Actions Context=\"Author\">\r\n"
        L"    <Exec>\r\n"
        L"      <Command>" + XmlEsc(m) + L"</Command>\r\n"
        L"      <WorkingDirectory>" + XmlEsc(Join(root, L"p0mgr\\bin\\" + ArchName())) + L"</WorkingDirectory>\r\n"
        L"    </Exec>\r\n"
        L"  </Actions>\r\n"
        L"</Task>\r\n";
    bool wrote = false;
    {
        HANDLE h = CreateFileW(xmlPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            const WORD bom = 0xFEFF;
            DWORD wr = 0;
            WriteFile(h, &bom, sizeof(bom), &wr, nullptr);
            WriteFile(h, xml.data(), (DWORD)(xml.size() * sizeof(wchar_t)), &wr, nullptr);
            CloseHandle(h);
            wrote = true;
        }
    }
    if (!wrote) return L"无法写入自启动任务临时文件";

    wchar_t sysDir[MAX_PATH] = {};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring schtasks = Quote(std::wstring(sysDir) + L"\\schtasks.exe");
    std::wstring cmd = schtasks + L" /Create /TN \"WSArebuild\" /XML " + Quote(xmlPath) + L" /F";
    DWORD ec = 1;
    bool ran = RunAndWait(cmd, 30000, ec);
    DeleteFileW(xmlPath);
    if (!ran) return L"无法启动 schtasks.exe";
    if (ec != 0) return L"注册登录自启动计划任务失败（schtasks 退出码 " + std::to_wstring(ec) + L"）";
    // 创建后再查询确认任务确实存在（防止 schtasks 静默未落地）
    DWORD qec = 1;
    if (!RunAndWait(schtasks + L" /Query /TN \"WSArebuild\"", 15000, qec) || qec != 0)
        return L"自启动计划任务创建后校验失败（查询不到 WSArebuild 任务）";
    return L"";
}

std::wstring RemoveAutostart() {
    RemoveAutostartRunValue();
    wchar_t sysDir[MAX_PATH] = {};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring cmd = Quote(std::wstring(sysDir) + L"\\schtasks.exe") + L" /Delete /TN \"WSArebuild\" /F";
    DWORD ec = 0;
    RunAndWait(cmd, 15000, ec);  // 任务不存在时返回非 0，属正常
    return L"";
}

std::wstring SetupUninstallKey(const std::wstring& root, const std::wstring& version) {
    HKEY h = nullptr;
    const wchar_t* k = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\WSArebuild";
    if (RegCreateKeyExW(HKEY_CURRENT_USER, k, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &h, nullptr) != ERROR_SUCCESS)
        return L"无法创建卸载注册表键";
    LSTATUS last = ERROR_SUCCESS;
    auto setStr = [&](const wchar_t* name, const std::wstring& val) {
        LSTATUS r = RegSetValueExW(h, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(val.c_str()),
                                   (DWORD)((val.size() + 1) * sizeof(wchar_t)));
        if (r != ERROR_SUCCESS) last = r;
    };
    auto setDword = [&](const wchar_t* name, DWORD val) {
        LSTATUS r = RegSetValueExW(h, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
        if (r != ERROR_SUCCESS) last = r;
    };
    setStr(L"DisplayName", L"WSArebuild");
    setStr(L"DisplayVersion", version.empty() ? L"0.1.0" : version);
    setStr(L"Publisher", L"WSArebuild");
    setStr(L"InstallLocation", root);
    setStr(L"DisplayIcon", P0MgrPath(root));
    setStr(L"UninstallString", Quote(Join(root, L"WSArebuildSetup.exe")) + L" --uninstall");
    setDword(L"NoModify", 1);
    setDword(L"NoRepair", 1);
    RegCloseKey(h);
    if (last != ERROR_SUCCESS) return L"写入卸载注册表项失败 (err=" + std::to_wstring(last) + L")";
    return L"";
}

std::wstring RemoveUninstallKey() {
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\WSArebuild");
    return L"";
}

bool DeleteTree(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return true;
    if (!(a & FILE_ATTRIBUTE_DIRECTORY)) return DeleteFileW(path.c_str()) != 0;
    std::wstring pat = Join(path, L"*");
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            std::wstring full = Join(path, n);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                DeleteTree(full);
            else {
                SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(full.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    return RemoveDirectoryW(path.c_str()) != 0;
}

std::wstring BuildReport(const std::wstring& root, const std::wstring& version, const Probe& p) {
    wchar_t buf[8192];
    const bool hybrid = p.pCores != p.physicalCores;
#if defined(_M_ARM64)
    std::wstring defVkText;
    if (p.defaultVulkan) {
        if (p.defaultShim) {
            std::wstring icdText;
            if (p.defaultIcd == L"compat")
                icdText = L"兼容包（D3DMappingLayers / Doze）";
            else if (p.defaultIcd == L"auto")
                icdText = L"自动";
            else if (p.defaultIcd == L"native")
                icdText = L"原生（系统默认）";
            else {
                size_t pos = p.defaultIcd.find_last_of(L"\\/");
                icdText = L"原生（" + (pos == std::wstring::npos ? p.defaultIcd : p.defaultIcd.substr(pos + 1)) + L"）";
            }
            defVkText = L"开启（兼容包 Vulkan + 兼容修复 shim；ICD：" + icdText + L"）";
        } else if (p.nativeTry) {
            defVkText = L"开启（尝试原生 Vulkan，未测试；不启用 shim）";
        } else {
            defVkText = L"开启";
        }
    } else {
        defVkText = (p.vkNative && !p.vkCompat) ? L"关闭（原生 Vulkan 未测试）" : L"关闭";
    }
#else
    std::wstring defVkText;
    if (!p.vulkan) defVkText = L"关闭（未检测到 Vulkan 设备）";
    else if (p.unverifiedIntel) defVkText = L"关闭（Intel 显卡：WGL + Vulkan 共享纹理直通未验证）";
    else if (p.glExtKnown && !p.glVulkanInterop) defVkText = L"关闭（WGL 缺少 Vulkan 共享纹理扩展）";
    else defVkText = p.defaultVulkan ? L"开启" : L"关闭";
#endif
    const std::wstring glInfo = p.glRenderer.empty()
                                    ? std::wstring(L"未检测到")
                                    : p.glRenderer + L"（" + (p.glVendor.empty() ? std::wstring(L"未知厂商") : p.glVendor) +
                                          L"）";
    const wchar_t* interopText = !p.glExtKnown ? L"未知" : (p.glVulkanInterop ? L"支持" : L"缺失");
    swprintf_s(buf, _countof(buf),
               L"WSArebuild 便携版初始化\r\n"
               L"版本/架构: v%s %s\r\n"
               L"解压根目录: %s\r\n\r\n"
               L"环境检测:\r\n"
               L"  %s Windows 虚拟机平台 / WHPX\r\n"
               L"  %s WGL (OpenGL)\r\n"
               L"  %s Vulkan%s\r\n"
               L"  GPU: %s\r\n"
               L"  WGL 渲染器: %s；Vulkan 共享纹理扩展: %s\r\n"
               L"  CPU: 物理核心 %d，P 核 %d（%s）→ 默认 vCPU %d\r\n"
               L"  RAM: 总计 %d MB → 默认 guest 内存 %d MB\r\n"
               L"  默认 Vulkan: %s\r\n\r\n"
               L"初始化内容:\r\n"
               L"  · 根据本机配置写入 data\\settings.json\r\n"
               L"  · 首次展开 run\\ud-userdata.qcow2（64G 稀疏 qcow2，不覆盖已有数据）\r\n"
               L"  · 在解压根目录创建“WSArebuild管理器.lnk”快捷方式\r\n"
               L"  · 可选注册当前用户登录自启动（计划任务，允许电池供电）与卸载项\r\n\r\n"
               L"%s"
               L"点击“是”：应用并启用自启动\r\n"
               L"点击“否”：仅应用，不注册自启动\r\n"
               L"点击“取消”：退出",
               version.c_str(), ArchName().c_str(), root.c_str(), p.whpx ? L"[OK]  " : L"[WARN]",
               p.wgl ? L"[OK]  " : L"[WARN]", p.vulkan ? L"[OK]  " : L"[WARN]",
               p.vulkan ? (L"（设备数 " + std::to_wstring(p.vulkanDevices) + L"）").c_str() : L"（不可用）",
               GpuText(p).c_str(), glInfo.c_str(), interopText, p.physicalCores, p.pCores,
               hybrid ? L"异构" : L"非异构", p.defaultCpu, p.totalRamMb, p.defaultMemMb, defVkText.c_str(),
               p.warnings.empty() ? L"" : (L"\r\n" + p.warnings + L"\r\n").c_str());
    return buf;
}

void WriteSetupLog(const std::wstring& root, const std::string& content) {
    p0::EnsureDir(Join(root, L"logs"));
    p0::WriteFileAll(Join(root, L"logs\\setup.log"), content);
}

std::string TimeLine() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char line[96];
    snprintf(line, sizeof(line), "time=%04d-%02d-%02d %02d:%02d:%02d\r\n", st.wYear, st.wMonth, st.wDay, st.wHour,
             st.wMinute, st.wSecond);
    return line;
}

std::string FailLogBase(const std::wstring& version, const std::wstring& arch, const std::wstring& root) {
    return "WSArebuild portable setup\r\nversion=" + Narrow(version) + " arch=" + Narrow(arch) + " root=" +
           Narrow(root) + "\r\n" + TimeLine();
}

bool HasUninstallKey() {
    HKEY h = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\WSArebuild", 0,
                      KEY_READ, &h) == ERROR_SUCCESS) {
        RegCloseKey(h);
        return true;
    }
    return false;
}

bool HasAutostartTask() {
    wchar_t sysDir[MAX_PATH] = {};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    DWORD ec = 1;
    if (!RunAndWait(Quote(std::wstring(sysDir) + L"\\schtasks.exe") + L" /Query /TN \"WSArebuild\"", 15000, ec))
        return false;
    return ec == 0;
}

int DoInstall(const std::wstring& root, bool silent, int autostartOverride) {
    // 1) 预检：清单/架构/必需文件/可写性/现有配置与 userdata 完整性/磁盘空间
    Preflight pf = RunPreflight(root);
    if (pf.code != 0) {
        WriteSetupLog(root, FailLogBase(pf.version, ArchName(), root) + "result=FAIL " + Narrow(pf.err) + "\r\n");
        if (!silent) MessageBoxW(nullptr, pf.err.c_str(), L"WSArebuild 安装", MB_ICONERROR);
        return pf.code;
    }
    // 2) 环境探测 + 致命检查（缺 WHPX/WGL、内存/核心不足 → 拒绝生成配置）
    Probe p = RunProbe();
    std::wstring fatal = CheckProbeFatal(p);
    if (!fatal.empty()) {
        std::string l = FailLogBase(pf.version, ArchName(), root);
        char info[2048];
        snprintf(info, sizeof(info),
                 "whpx=%d wgl=%d wgl_vendor=%s wgl_renderer=%s gl_interop=%d gl_intel=%d vulkan=%d(%d) gpu=%s "
                 "ram_mb=%d phys=%d\r\n",
                 p.whpx ? 1 : 0, p.wgl ? 1 : 0, Narrow(p.glVendor).c_str(), Narrow(p.glRenderer).c_str(),
                 p.glVulkanInterop ? 1 : 0, p.glIsIntel ? 1 : 0, p.vulkan ? 1 : 0, p.vulkanDevices,
                 Narrow(GpuText(p)).c_str(), p.totalRamMb, p.physicalCores);
        l += info;
        l += "result=FAIL " + Narrow(fatal) + "\r\n";
        WriteSetupLog(root, l);
        if (!silent) MessageBoxW(nullptr, fatal.c_str(), L"WSArebuild 初始化失败", MB_ICONERROR);
        return 1;
    }
    std::string log;
    bool autostart = (autostartOverride >= 0) ? (autostartOverride != 0) : false;
#if defined(_M_ARM64)
    // 仅原生 Vulkan（无兼容包）：ARM64 原生 Vulkan 未测试，初始化时明确提示并询问是否尝试。
    if (!silent && p.vkNative && !p.vkCompat) {
        int r = MessageBoxW(
            nullptr,
            L"检测到原生 Vulkan 驱动（非兼容包提供）。\r\n\r\n"
            L"ARM64 原生 Vulkan 路径尚未测试，开启后可能出现渲染异常、黑屏或应用崩溃。\r\n"
            L"是否尝试启用 Vulkan 加速？\r\n\r\n"
            L"点击“是”：尝试开启 Vulkan（原生驱动，不启用兼容包 shim）\r\n"
            L"点击“否”：保持默认关闭（推荐）",
            L"WSArebuild 便携版初始化 - 原生 Vulkan 提示", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
        if (r == IDYES) {
            p.defaultVulkan = true;
            p.defaultShim = false;
            p.nativeTry = true;
        }
    }
#endif
    if (!silent) {
        std::wstring rep = BuildReport(root, pf.version, p);
        UINT flags = MB_YESNOCANCEL | (p.warnings.empty() ? MB_ICONINFORMATION : MB_ICONWARNING);
        int r = MessageBoxW(nullptr, rep.c_str(), L"WSArebuild 便携版初始化", flags);
        if (r == IDCANCEL || r == 0) return 0;
        autostart = (r == IDYES);
    }
    ProgressWindow ui;
    ProgressWindow* uip = nullptr;
    if (!silent) {
        if (ui.Create(GetModuleHandleW(nullptr), L"正在准备安装...")) {
            ui.Set(1, L"正在准备安装...", L"写入运行目录、默认设置与快捷方式");
            uip = &ui;
        }
    }
    auto step = [&](int pct, const wchar_t* s, const wchar_t* d) {
        if (uip) uip->Set(pct, s, d);
    };

    // 记录安装前状态，失败时只回滚本轮新建的东西（已有安装不被破坏）
    const std::wstring statePath = Join(root, L"data\\setup-state.json");
    const std::wstring settingsPath = Join(root, L"data\\settings.json");
    std::string oldSettings, oldState;
    const bool hadOldSettings = p0::ReadFileAll(settingsPath, oldSettings);
    const bool hadOldState = p0::ReadFileAll(statePath, oldState);
    const bool hadOldShortcut = p0::FileExists(Join(root, kManagerShortcutName));
    const bool hadOldUninstall = HasUninstallKey();
    const bool hadOldTask = HasAutostartTask();
    // 已有快捷方式先备份一份：重装/重跑时若中途失败可恢复原状
    const std::wstring lnkPath = Join(root, kManagerShortcutName);
    const std::wstring lnkBak = lnkPath + L".bak";
    if (hadOldShortcut) CopyFileW(lnkPath.c_str(), lnkBak.c_str(), FALSE);

    std::wstring err = ExpandUserData(root, log, uip);
    // attempted*：只要本轮尝试过创建，失败回滚时一律清理（覆盖“写了一半”的情况）；安装前已存在的保留
    bool attemptedShortcut = false, attemptedUninstall = false, attemptedTask = false, settingsTouched = false;
    if (err.empty()) {
        step(74, L"正在创建管理器快捷方式...", L"解压根目录\\WSArebuild管理器.lnk");
        attemptedShortcut = true;
        err = CreateManagerShortcut(root);
    }
    if (err.empty()) {
        step(80, L"正在写入卸载信息...", L"当前用户卸载注册表项");
        attemptedUninstall = true;
        err = SetupUninstallKey(root, pf.version);
    }
    if (err.empty() && autostart) {
        step(84, L"正在注册自启动...", L"当前用户登录时启动 WSArebuild 管理器（允许电池供电）");
        attemptedTask = true;
        err = SetupAutostart(root);
    }
    if (err.empty()) {
        step(90, L"正在写入默认设置...", L"data\\settings.json");
        settingsTouched = true;
        err = WriteDefaults(root, p);
    }
    if (err.empty()) {
        step(95, L"正在写入初始化状态...", L"data\\setup-state.json");
        err = WriteSetupState(root, pf.version, p, autostart);
    }
    if (!err.empty()) {
        // 失败回滚：绝不留下新生成的配置/状态或半初始化注册
        p0::DeleteFileIfExists(statePath + L".tmp");
        p0::DeleteFileIfExists(settingsPath + L".tmp");
        if (hadOldState) p0::WriteFileAll(statePath, oldState);
        else p0::DeleteFileIfExists(statePath);
        if (settingsTouched) {
            if (hadOldSettings) p0::WriteFileAll(settingsPath, oldSettings);
            else p0::DeleteFileIfExists(settingsPath);
        }
        if (attemptedShortcut) {
            if (hadOldShortcut && p0::FileExists(lnkBak))
                MoveFileExW(lnkBak.c_str(), lnkPath.c_str(), MOVEFILE_REPLACE_EXISTING);
            else if (!hadOldShortcut)
                p0::DeleteFileIfExists(lnkPath);
        }
        p0::DeleteFileIfExists(lnkBak);
        if (attemptedUninstall && !hadOldUninstall) RemoveUninstallKey();
        if (attemptedTask && !hadOldTask) RemoveAutostart();
    } else {
        p0::DeleteFileIfExists(lnkBak);
    }

    std::string head = "WSArebuild portable setup\r\nversion=" + Narrow(pf.version) + " arch=" + Narrow(ArchName()) +
                       " root=" + Narrow(root) + "\r\n";
    head += "whpx=" + std::to_string(p.whpx ? 1 : 0) + " wgl=" + std::to_string(p.wgl ? 1 : 0) +
            " vulkan=" + std::to_string(p.vulkan ? 1 : 0) + "(" + std::to_string(p.vulkanDevices) + ")" +
            " gl_interop=" + std::to_string(p.glVulkanInterop ? 1 : 0) +
            " gl_intel=" + std::to_string(p.glIsIntel ? 1 : 0) +
            " default_vulkan=" + std::to_string(p.defaultVulkan ? 1 : 0) +
            " default_shim=" + std::to_string(p.defaultShim ? 1 : 0) + " default_icd=" + Narrow(p.defaultIcd) +
            " vk_compat=" + std::to_string(p.vkCompat ? 1 : 0) + " vk_native=" + std::to_string(p.vkNative ? 1 : 0) +
            " ram_mb=" + std::to_string(p.totalRamMb) + " phys=" + std::to_string(p.physicalCores) +
            " pcores=" + std::to_string(p.pCores) + " default_mem_mb=" + std::to_string(p.defaultMemMb) +
            " default_cpu=" + std::to_string(p.defaultCpu) + " autostart=" + std::to_string(autostart ? 1 : 0) + "\r\n";
    head += "gpu=" + Narrow(GpuText(p)) + " wgl_vendor=" + Narrow(p.glVendor) +
            " wgl_renderer=" + Narrow(p.glRenderer) + " wgl_version=" + Narrow(p.glVersion) + "\r\n";
    log = head + TimeLine() + log;
    if (err.empty()) log += "shortcut=" + Narrow(kManagerShortcutName) + "\nresult=OK\n";
    else log += "result=FAIL " + p0::WideToUtf8(err) + "\n";
    WriteSetupLog(root, log);
    if (!err.empty()) {
        if (uip) {
            uip->failed = true;
            uip->percent = 100;
            uip->Set(100, L"安装失败", err);
            MessageBoxW(uip->hwnd, err.c_str(), L"WSArebuild 初始化失败", MB_ICONERROR);
            uip->Close();
        } else if (!silent) {
            MessageBoxW(nullptr, err.c_str(), L"WSArebuild 初始化失败", MB_ICONERROR);
        }
        return 1;
    }
    if (!silent) {
        if (uip) step(100, L"安装完成", L"初始化已完成，点击“确定”即可关闭");
        std::wstring done = L"初始化完成。\r\n数据目录: " + Join(root, L"data") + L"\r\n日志: " + Join(root, L"logs") +
                            L"\r\n管理器快捷方式: " + Join(root, kManagerShortcutName) +
                            L"\r\n自启动: " + (autostart ? L"已注册" : L"未注册");
        if (!p.warnings.empty()) done += L"\r\n\r\n" + p.warnings;
        MessageBoxW(uip ? uip->hwnd : nullptr, done.c_str(), L"WSArebuild 安装完成", MB_OK | MB_ICONINFORMATION);
        if (uip) uip->Close();
    }
    return 0;
}

int DoUninstall(const std::wstring& root, bool silent, bool purge) {
    RemoveAutostart();
    RemoveUninstallKey();
    // 始终移除初始化完成标记：卸载后管理器不能再被当作“已初始化”直接启动
    p0::DeleteFileIfExists(Join(root, L"data\\setup-state.json"));
    p0::DeleteFileIfExists(Join(root, L"data\\setup-state.json.tmp"));
    bool purgeData = purge;
    if (!silent && !purge) {
        int r = MessageBoxW(nullptr,
                            L"将移除 WSArebuild 的当前用户自启动（登录计划任务）与卸载注册表项。\r\n\r\n"
                            L"“是”：同时删除本目录生成的用户数据（data\\logs\\run\\log）\r\n"
                            L"“否”：保留用户数据，仅移除注册表项\r\n"
                            L"“取消”：退出",
                            L"WSArebuild 卸载", MB_YESNOCANCEL | MB_ICONQUESTION);
        if (r == IDCANCEL || r == 0) return 0;
        purgeData = (r == IDYES);
    }
    if (purgeData) {
        DeleteTree(Join(root, L"data"));
        DeleteTree(Join(root, L"logs"));
        DeleteTree(Join(root, L"snaps"));
        DeleteTree(Join(root, L"run"));
        DeleteTree(Join(root, L"log"));
    }
    p0::DeleteFileIfExists(Join(root, kManagerShortcutName));
    if (!silent) {
        std::wstring m = L"已移除自启动与卸载项。" +
                         std::wstring(purgeData ? L"用户数据已删除。" : L"用户数据已保留。") +
                         L"\r\n如需彻底删除程序，请手动删除整个解压目录。";
        MessageBoxW(nullptr, m.c_str(), L"WSArebuild 卸载", MB_ICONINFORMATION);
    }
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool silent = false, uninstall = false, purge = false;
    int autostart = -1;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--silent") silent = true;
        else if (a == L"--uninstall") uninstall = true;
        else if (a == L"--purge-data") purge = true;
        else if (a == L"--autostart" && i + 1 < argc) {
            std::wstring v = argv[++i];
            autostart = (v == L"1" || v == L"true" || v == L"on") ? 1 : 0;
        } else if (a == L"--no-autostart") autostart = 0;
    }
    if (argv) LocalFree(argv);
    std::wstring root = p0::ExeDir();
    if (uninstall) return DoUninstall(root, silent, purge);
    return DoInstall(root, silent, autostart);
}