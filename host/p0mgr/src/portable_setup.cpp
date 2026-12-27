// WSArebuild 便携发行版：安装/初始化 + 环境检测 + 卸载（单 exe，静态 CRT，无 PowerShell/Python 依赖）。
// 支持 GUI（默认）与静默参数：
//   WSArebuildSetup.exe [--silent] [--autostart 0|1] [--uninstall] [--purge-data]
#include <windows.h>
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
    std::wstring warnings;
};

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

// 真正创建隐藏窗口 + OpenGL context，验证当前系统 WGL 是否可用（WoA 无兼容包时通常会失败）。
bool ProbeWgl() {
    HMODULE gl = LoadLibraryW(L"opengl32.dll");
    if (!gl) return false;
    using CreateFn = HGLRC(WINAPI*)(HDC);
    using MakeFn = BOOL(WINAPI*)(HDC, HGLRC);
    using DeleteFn = BOOL(WINAPI*)(HGLRC);
    auto wglCreate = reinterpret_cast<CreateFn>(GetProcAddress(gl, "wglCreateContext"));
    auto wglMake = reinterpret_cast<MakeFn>(GetProcAddress(gl, "wglMakeCurrent"));
    auto wglDelete = reinterpret_cast<DeleteFn>(GetProcAddress(gl, "wglDeleteContext"));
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
    p.wgl = ProbeWgl();
    p.totalRamMb = p0::HostTotalMemMb();
    p.physicalCores = p0::HostPhysicalCoreCount();
    p.pCores = p0::HostPCoreCount();
    p.defaultMemMb = p0::HostDefaultMemMb();
    p.defaultCpu = p0::HostDefaultCpuCores();
#if defined(_M_ARM64)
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
    p.defaultVulkan = p.vulkan;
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

std::wstring ExpandUserData(const std::wstring& root, std::string& logOut, ProgressWindow* ui = nullptr) {
    if (ui) ui->Set(2, L"正在准备运行目录...", L"创建 data / logs / log / run 目录并复制运行模板");
    p0::EnsureDir(Join(root, L"data"));
    p0::EnsureDir(Join(root, L"logs"));
    p0::EnsureDir(Join(root, L"log"));
    p0::EnsureDir(Join(root, L"run"));
    p0::EnsureDir(Join(root, L"snaps"));
    // 运行目录模板（x64 需要 cache/encryption/pstore）
    const wchar_t* tplNames[] = {L"cache.img", L"cache.img.qcow2", L"encryptionkey.img", L"pstore.bin"};
    for (const wchar_t* n : tplNames) {
        std::wstring src = Join(root, L"templates\\run\\" + std::wstring(n));
        std::wstring dst = Join(root, L"run\\" + std::wstring(n));
        if (p0::FileExists(src) && !p0::FileExists(dst)) {
            if (CopyFileW(src.c_str(), dst.c_str(), FALSE))
                logOut += "template copied: " + Narrow(n) + "\n";
        }
    }
    std::wstring seed = Join(root, L"images\\ud-seed.qcow2");
    std::wstring userdata = Join(root, L"run\\ud-userdata.qcow2");
    if (!p0::FileExists(seed)) return L"缺少 data 种子镜像: " + seed;
    if (p0::FileExists(userdata)) {
        logOut += "userdata already exists, kept: " + Narrow(userdata) + "\n";
        if (ui) ui->Set(62, L"已保留现有用户数据", L"检测到 run\\ud-userdata.qcow2，跳过展开步骤");
        return L"";
    }
    if (ui) ui->Set(5, L"正在展开用户数据镜像...", L"复制 images\\ud-seed.qcow2 -> run\\ud-userdata.qcow2");
    BOOL copied = FALSE;
    if (ui) {
        copied = CopyFileExW(seed.c_str(), userdata.c_str(), CopyProgressCb, ui, nullptr, 0);
    } else {
        copied = CopyFileW(seed.c_str(), userdata.c_str(), FALSE);
    }
    if (!copied) {
        DWORD err = GetLastError();
        return L"复制 data 种子失败: " + userdata + L" (err=" + std::to_wstring(err) + L")";
    }
    logOut += "userdata expanded from seed: " + Narrow(seed) + " -> " + Narrow(userdata) + "\n";
    std::wstring qemuImg = QemuImgPath(root);
    if (!p0::FileExists(qemuImg)) return L"缺少 qemu-img: " + qemuImg;
    if (ui) ui->Set(62, L"正在扩展 userdata 到 64G...", L"执行 qemu-img resize（稀疏 qcow2，不会写满磁盘）");
    DWORD ec = 1;
    std::wstring cmd = Quote(qemuImg) + L" resize -f qcow2 " + Quote(userdata) + L" \"64G\"";
    if (!RunAndWait(cmd, 120000, ec, ui, L"正在扩展 userdata 到 64G", L"执行 qemu-img resize（稀疏 qcow2）") ||
        ec != 0) {
        return L"qemu-img 扩容失败 (exit=" + std::to_wstring(ec) + L"): " + qemuImg;
    }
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

std::wstring WriteDefaults(const std::wstring& root, const Probe& p) {
    p0::EnsureDir(Join(root, L"data"));
    std::wstring path = Join(root, L"data\\settings.json");
    Json j = Json::Obj();
    std::string old;
    if (p0::ReadFileAll(path, old) && Json::parse(old, j) && !j.isObj()) j = Json::Obj();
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
    return p0::WriteFileAll(path, j.dump()) ? L"" : (L"写入 settings.json 失败: " + path);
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
    std::wstring cmd = Quote(std::wstring(sysDir) + L"\\schtasks.exe") + L" /Create /TN \"WSArebuild\" /XML " +
                       Quote(xmlPath) + L" /F";
    DWORD ec = 1;
    bool ran = RunAndWait(cmd, 30000, ec);
    DeleteFileW(xmlPath);
    if (!ran) return L"无法启动 schtasks.exe";
    if (ec != 0) return L"注册登录自启动计划任务失败（schtasks 退出码 " + std::to_wstring(ec) + L"）";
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
    auto setStr = [&](const wchar_t* name, const std::wstring& val) {
        RegSetValueExW(h, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(val.c_str()),
                       (DWORD)((val.size() + 1) * sizeof(wchar_t)));
    };
    auto setDword = [&](const wchar_t* name, DWORD val) {
        RegSetValueExW(h, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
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

std::wstring ReadVersion(const std::wstring& root, std::wstring& manifestArch) {
    std::string s;
    Json j = Json::Obj();
    if (p0::ReadFileAll(Join(root, L"wsarebuild.json"), s) && Json::parse(s, j) && j.isObj()) {
        manifestArch = p0::Utf8ToWide(j["arch"].asStr(""));
        return p0::Utf8ToWide(j["version"].asStr("0.1.0"));
    }
    manifestArch.clear();
    return L"0.1.0";
}

std::wstring BuildReport(const std::wstring& root, const std::wstring& version, const Probe& p) {
    wchar_t buf[4096];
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
    std::wstring defVkText = p.defaultVulkan ? L"开启" : L"关闭";
#endif
    swprintf_s(buf, _countof(buf),
               L"WSArebuild 便携版初始化\r\n"
               L"版本/架构: v%s %s\r\n"
               L"解压根目录: %s\r\n\r\n"
               L"环境检测:\r\n"
               L"  %s Windows 虚拟机平台 / WHPX\r\n"
               L"  %s WGL (OpenGL)\r\n"
               L"  %s Vulkan%s\r\n"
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
               version.c_str(), ArchName().c_str(), root.c_str(),
               p.whpx ? L"[OK]  " : L"[WARN]", p.wgl ? L"[OK]  " : L"[WARN]",
               p.vulkan ? L"[OK]  " : L"[WARN]",
               p.vulkan ? (L"（设备数 " + std::to_wstring(p.vulkanDevices) + L"）").c_str() : L"（不可用）",
               p.physicalCores, p.pCores, hybrid ? L"异构" : L"非异构", p.defaultCpu, p.totalRamMb, p.defaultMemMb,
               defVkText.c_str(), p.warnings.empty() ? L"" : (L"\r\n" + p.warnings + L"\r\n").c_str());
    return buf;
}

int DoInstall(const std::wstring& root, bool silent, int autostartOverride) {
    std::wstring manifestArch, version = ReadVersion(root, manifestArch);
    std::string log;
    if (!manifestArch.empty() && manifestArch != ArchName()) {
        std::wstring err = L"安装包架构与当前程序不匹配: 包=" + manifestArch + L" exe=" + ArchName();
        if (!silent) MessageBoxW(nullptr, err.c_str(), L"WSArebuild 安装", MB_ICONERROR);
        return 2;
    }
    Probe p = RunProbe();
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
        std::wstring rep = BuildReport(root, version, p);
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
    std::wstring err = ExpandUserData(root, log, uip);
    if (err.empty()) {
        step(74, L"正在写入默认设置...", L"data\\settings.json");
        err = WriteDefaults(root, p);
    }
    if (err.empty() && autostart) {
        step(80, L"正在注册自启动...", L"当前用户登录时启动 WSArebuild 管理器");
        err = SetupAutostart(root);
    }
    if (err.empty()) {
        step(86, L"正在创建管理器快捷方式...", L"解压根目录\\WSArebuild管理器.lnk");
        err = CreateManagerShortcut(root);
    }
    if (err.empty()) {
        step(93, L"正在写入卸载信息...", L"当前用户卸载注册表项");
        err = SetupUninstallKey(root, version);
    }
    char head[1024];
    SYSTEMTIME st{};
    GetLocalTime(&st);
    snprintf(head, sizeof(head),
             "WSArebuild portable setup\r\nversion=%s arch=%s root=%s\r\nwhpx=%d wgl=%d vulkan=%d(%d) "
             "vk_compat=%d vk_native=%d default_vulkan=%d default_shim=%d default_icd=%s "
             "ram_mb=%d phys=%d pcores=%d default_mem_mb=%d default_cpu=%d autostart=%d\r\n",
             p0::WideToUtf8(version).c_str(), p0::WideToUtf8(ArchName()).c_str(), p0::WideToUtf8(root).c_str(),
             p.whpx ? 1 : 0, p.wgl ? 1 : 0, p.vulkan ? 1 : 0, p.vulkanDevices,
             p.vkCompat ? 1 : 0, p.vkNative ? 1 : 0, p.defaultVulkan ? 1 : 0, p.defaultShim ? 1 : 0,
             p0::WideToUtf8(p.defaultIcd).c_str(),
             p.totalRamMb, p.physicalCores,
             p.pCores, p.defaultMemMb, p.defaultCpu, autostart ? 1 : 0);
    log = std::string(head) + "time=" + std::to_string(st.wYear) + "-" + std::to_string(st.wMonth) + "-" +
          std::to_string(st.wDay) + " " + std::to_string(st.wHour) + ":" + std::to_string(st.wMinute) + "\n";
    if (err.empty()) log += "shortcut=" + Narrow(kManagerShortcutName) + "\nresult=OK\n";
    else log += "result=FAIL " + p0::WideToUtf8(err) + "\n";
    p0::EnsureDir(Join(root, L"logs"));
    p0::WriteFileAll(Join(root, L"logs\\setup.log"), log);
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