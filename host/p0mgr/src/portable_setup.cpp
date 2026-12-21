// WSArebuild 便携发行版：安装/初始化 + 环境检测 + 卸载（单 exe，静态 CRT，无 PowerShell/Python 依赖）。
// 支持 GUI（默认）与静默参数：
//   WSArebuildSetup.exe [--silent] [--autostart 0|1] [--uninstall] [--purge-data]
#include <windows.h>
#include <shellapi.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "common.h"
#include "json.h"

using p0::Json;

namespace {

std::wstring Join(const std::wstring& a, const std::wstring& b) {
    if (a.empty()) return b;
    if (a.back() == L'\\' || a.back() == L'/') return a + b;
    return a + L"\\" + b;
}

std::wstring Quote(const std::wstring& s) { return L"\"" + s + L"\""; }

std::string Narrow(const std::wstring& s) { return p0::WideToUtf8(s); }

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
    p.vulkan = ProbeVulkan(p.vulkanDevices);
    p.totalRamMb = p0::HostTotalMemMb();
    p.physicalCores = p0::HostPhysicalCoreCount();
    p.pCores = p0::HostPCoreCount();
    p.defaultMemMb = p0::HostDefaultMemMb();
    p.defaultCpu = p0::HostDefaultCpuCores();
#if defined(_M_ARM64)
    // ARM64 Vulkan 适配仍挂起，首发默认关闭；仅检测并提示。
    p.defaultVulkan = false;
#else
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

bool RunAndWait(const std::wstring& cmd, DWORD timeoutMs, DWORD& exitCode) {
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
    WaitForSingleObject(pi.hProcess, timeoutMs);
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

std::wstring ExpandUserData(const std::wstring& root, std::string& logOut) {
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
        return L"";
    }
    if (!CopyFileW(seed.c_str(), userdata.c_str(), FALSE)) {
        return L"复制 data 种子失败: " + userdata;
    }
    logOut += "userdata expanded from seed: " + Narrow(seed) + " -> " + Narrow(userdata) + "\n";
    std::wstring qemuImg = QemuImgPath(root);
    if (!p0::FileExists(qemuImg)) return L"缺少 qemu-img: " + qemuImg;
    DWORD ec = 1;
    std::wstring cmd = Quote(qemuImg) + L" resize -f qcow2 " + Quote(userdata) + L" \"64G\"";
    if (!RunAndWait(cmd, 120000, ec) || ec != 0) {
        return L"qemu-img 扩容失败 (exit=" + std::to_wstring(ec) + L"): " + qemuImg;
    }
    logOut += "userdata virtual size resized to 64G (sparse qcow2)\n";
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
    addStr("runMode", "ondemand");
    addNum("idleTimeoutSec", 300);
    addNum("dataMaxGb", 64);
    addStr("zramAlg", "lz4");
    addStr("memPolicy", "smart");
    addBool("vulkanEnabled", p.defaultVulkan);
    addBool("freezeMask", false);
    return p0::WriteFileAll(path, j.dump()) ? L"" : (L"写入 settings.json 失败: " + path);
}

std::wstring SetupAutostart(const std::wstring& root) {
    HKEY h = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &h, nullptr) != ERROR_SUCCESS) {
        return L"无法打开 HKCU Run 注册表键";
    }
    std::wstring cmd = Quote(P0MgrPath(root));
    LONG r = RegSetValueExW(h, L"WSArebuild", 0, REG_SZ, reinterpret_cast<const BYTE*>(cmd.c_str()),
                            (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(h);
    return r == ERROR_SUCCESS ? L"" : L"写入自启动失败";
}

std::wstring RemoveAutostart() {
    HKEY h = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &h) ==
        ERROR_SUCCESS) {
        RegDeleteValueW(h, L"WSArebuild");
        RegCloseKey(h);
    }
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
    wchar_t buf[2048];
    const bool hybrid = p.pCores != p.physicalCores;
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
               L"  · 可选注册当前用户登录自启动（HKCU Run）与卸载项\r\n\r\n"
               L"%s"
               L"点击“是”：应用并启用自启动\r\n"
               L"点击“否”：仅应用，不注册自启动\r\n"
               L"点击“取消”：退出",
               version.c_str(), ArchName().c_str(), root.c_str(),
               p.whpx ? L"[OK]  " : L"[WARN]", p.wgl ? L"[OK]  " : L"[WARN]",
               p.vulkan ? L"[OK]  " : L"[WARN]",
               p.vulkan ? (L"（设备数 " + std::to_wstring(p.vulkanDevices) + L"）").c_str() : L"（不可用）",
               p.physicalCores, p.pCores, hybrid ? L"异构" : L"非异构", p.defaultCpu, p.totalRamMb, p.defaultMemMb,
               p.defaultVulkan ? L"开启" : L"关闭", p.warnings.empty() ? L"" : (L"\r\n" + p.warnings + L"\r\n").c_str());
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
    if (!silent) {
        std::wstring rep = BuildReport(root, version, p);
        UINT flags = MB_YESNOCANCEL | (p.warnings.empty() ? MB_ICONINFORMATION : MB_ICONWARNING);
        int r = MessageBoxW(nullptr, rep.c_str(), L"WSArebuild 便携版初始化", flags);
        if (r == IDCANCEL || r == 0) return 0;
        autostart = (r == IDYES);
    }
    std::wstring err = ExpandUserData(root, log);
    if (err.empty()) err = WriteDefaults(root, p);
    if (err.empty() && autostart) err = SetupAutostart(root);
    if (err.empty()) err = SetupUninstallKey(root, version);
    char head[512];
    SYSTEMTIME st{};
    GetLocalTime(&st);
    snprintf(head, sizeof(head),
             "WSArebuild portable setup\r\nversion=%s arch=%s root=%s\r\nwhpx=%d wgl=%d vulkan=%d(%d) "
             "ram_mb=%d phys=%d pcores=%d default_mem_mb=%d default_cpu=%d default_vulkan=%d autostart=%d\r\n",
             p0::WideToUtf8(version).c_str(), p0::WideToUtf8(ArchName()).c_str(), p0::WideToUtf8(root).c_str(),
             p.whpx ? 1 : 0, p.wgl ? 1 : 0, p.vulkan ? 1 : 0, p.vulkanDevices, p.totalRamMb, p.physicalCores,
             p.pCores, p.defaultMemMb, p.defaultCpu, p.defaultVulkan ? 1 : 0, autostart ? 1 : 0);
    log = std::string(head) + "time=" + std::to_string(st.wYear) + "-" + std::to_string(st.wMonth) + "-" +
          std::to_string(st.wDay) + " " + std::to_string(st.wHour) + ":" + std::to_string(st.wMinute) + "\n";
    if (err.empty()) log += "result=OK\n";
    else log += "result=FAIL " + p0::WideToUtf8(err) + "\n";
    p0::EnsureDir(Join(root, L"logs"));
    p0::WriteFileAll(Join(root, L"logs\\setup.log"), log);
    if (!err.empty()) {
        if (!silent) MessageBoxW(nullptr, err.c_str(), L"WSArebuild 初始化失败", MB_ICONERROR);
        return 1;
    }
    if (!silent) {
        std::wstring done = L"初始化完成。\r\n数据目录: " + Join(root, L"data") + L"\r\n日志: " + Join(root, L"logs") +
                            L"\r\n自启动: " + (autostart ? L"已注册" : L"未注册");
        if (!p.warnings.empty()) done += L"\r\n\r\n" + p.warnings;
        MessageBoxW(nullptr, done.c_str(), L"WSArebuild", MB_ICONINFORMATION);
    }
    return 0;
}

int DoUninstall(const std::wstring& root, bool silent, bool purge) {
    RemoveAutostart();
    RemoveUninstallKey();
    bool purgeData = purge;
    if (!silent && !purge) {
        int r = MessageBoxW(nullptr,
                            L"将移除 WSArebuild 的当前用户自启动与卸载注册表项。\r\n\r\n"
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