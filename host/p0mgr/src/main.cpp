// 入口：无参 = GUI（实例在跑则 attach，没在跑只闲置不拉起）；--launch <pkg> = 单实例转发后退出
// （转发到的驻留实例会在起 APP 时自动拉起实例）。
#include <windows.h>
#include <shellapi.h>

#include <exception>
#include <string>
#include <vector>

#include "browser.h"
#include "catalog.h"
#include "common.h"
#include "engine.h"
#include "files.h"
#include "ipc.h"
#include "json.h"
#include "shortcut.h"
#include "ui.h"

#pragma comment(lib, "shell32.lib")

namespace {

std::wstring ArgAt(int argc, wchar_t** argv, int i) {
    if (i < argc) return argv[i];
    return L"";
}

// 转发到驻留实例；返回 true 表示送达
bool ForwardLaunch(const std::wstring& pipeName, const std::string& pkg, int connectMs) {
    p0::PipeClient pc;
    if (!pc.Connect(pipeName, connectMs)) return false;
    p0::Json req = p0::Json::Obj();
    req.set("launch", p0::Json::Str(pkg));
    if (!pc.SendFrame(req.dump())) return false;
    std::string resp;
    pc.RecvFrame(resp, 5000);
    p0::Logf("FORWARD launch pkg=%s resp=%s", pkg.c_str(), resp.c_str());
    return true;
}

// 转发安装 APK 到驻留实例；返回 true 表示送达
bool ForwardInstall(const std::wstring& pipeName, const std::string& apkPath, int connectMs) {
    p0::PipeClient pc;
    if (!pc.Connect(pipeName, connectMs)) return false;
    p0::Json req = p0::Json::Obj();
    req.set("install", p0::Json::Str(apkPath));
    if (!pc.SendFrame(req.dump())) return false;
    std::string resp;
    pc.RecvFrame(resp, 5000);
    p0::Logf("FORWARD install apk=%s resp=%s", apkPath.c_str(), resp.c_str());
    return true;
}

// 唤醒已驻留/隐藏到托盘的管理器主窗
bool ForwardShow(const std::wstring& pipeName, int connectMs) {
    p0::PipeClient pc;
    if (!pc.Connect(pipeName, connectMs)) return false;
    p0::Json req = p0::Json::Obj();
    req.set("show", p0::Json::Bool(true));
    if (!pc.SendFrame(req.dump())) return false;
    std::string resp;
    pc.RecvFrame(resp, 2000);
    p0::Logf("FORWARD show resp=%s", resp.c_str());
    return true;
}

// 拉起自身 GUI（分离进程）
bool SpawnSelfGui() {
    std::wstring exe = p0::ExePath();
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe + L"\"";
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    BOOL ok = CreateProcessW(exe.c_str(), buf.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, nullptr, &si,
                             &pi);
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        p0::Logf("SPAWN self gui pid=%lu", (unsigned long)pi.dwProcessId);
        return true;
    }
    p0::Logf("SPAWN self failed err=%lu", (unsigned long)GetLastError());
    return false;
}

// 便携发行包未完成初始化（未运行 WSArebuildSetup.exe）时拒绝启动管理器。
// 返回 0 放行；9 未初始化。开发树（无 wsarebuild.json）不受影响。
int CheckPortableSetup() {
    std::wstring root = p0::FindPortableRoot();
    if (root.empty()) return 0;
    const std::wstring statePath = root + L"\\data\\setup-state.json";
    const std::wstring settingsPath = root + L"\\data\\settings.json";
    const std::wstring userdata = root + L"\\run\\ud-userdata.qcow2";
    bool ok = false;
    if (p0::FileExists(statePath)) {
        std::string text;
        p0::Json j = p0::Json::Obj();
        bool parsed = false;
        if (p0::ReadFileAll(statePath, text)) {
            if (text.size() >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB &&
                (unsigned char)text[2] == 0xBF)
                text.erase(0, 3);
            parsed = p0::Json::parse(text, j);
        }
        ok = parsed && j.isObj() && j["result"].asStr("") == "ok" && p0::FileExists(userdata);
    } else {
        // 兼容旧版安装器（无 setup-state.json）：有配置且已展开 userdata 才视为已初始化
        ok = p0::FileExists(settingsPath) && p0::FileExists(userdata);
    }
    if (ok) return 0;
    p0::Logf("SETUP gate: portable root=%s not initialized, refuse to start", p0::WideToUtf8(root).c_str());
    if (!p0::EnvFlag("P0MGR_TEST")) {
        std::wstring msg =
            L"WSArebuild 尚未完成初始设置，无法启动管理器。\r\n\r\n"
            L"请先运行解压目录中的 WSArebuildSetup.exe（或 install.cmd）完成初始化，再重新打开管理器。\r\n\r\n"
            L"解压目录: " + root;
        MessageBoxW(nullptr, msg.c_str(), L"WSArebuild 管理器", MB_OK | MB_ICONERROR);
    }
    return 9;
}

int RunGuiMode(HINSTANCE inst, const std::wstring& pipeName) {
    // 单实例：已有驻留实例则唤醒/恢复其主窗（可能隐藏在托盘），只留一个 GUI
    HANDLE mtx = CreateMutexW(nullptr, FALSE, p0::kMutexName);
    if (mtx && GetLastError() == ERROR_ALREADY_EXISTS) {
        p0::LogLine("SECOND instance detected, show existing window");
        bool shown = false;
        for (int i = 0; i < 10 && !shown; ++i) {
            if (ForwardShow(pipeName, 300)) {
                shown = true;
                break;
            }
            HWND w = FindWindowW(L"P0MgrMainWnd", nullptr);
            if (w) {
                PostMessageW(w, WM_P0_SHOW, 0, 0);
                shown = true;
                break;
            }
            Sleep(100);
        }
        p0::Logf("SECOND instance show existing ok=%d", shown ? 1 : 0);
        CloseHandle(mtx);
        return 0;
    }
    p0::Engine eng;
    /* Browser pass-through listener (127.0.0.1:17006, guest dials 10.0.2.2).
     * Independent from the Engine worker; survives tray hide like the rest. */
    p0::StartBrowserBridge();
    /* File sharing service (127.0.0.1:17007, guest dials 10.0.2.2). Roots/开关由
     * Engine 加载 settings.json 后经 SetFileShareConfig 热更新。 */
    p0::StartFileService();
    int rc = p0::RunGui(inst, &eng);
    p0::StopFileService();
    p0::StopBrowserBridge();
    if (mtx) CloseHandle(mtx);
    return rc;
}

}  // namespace

static LONG WINAPI P0CrashFilter(EXCEPTION_POINTERS* ep) {
    if (!p0::LogEnabled()) return EXCEPTION_EXECUTE_HANDLER;
    char buf[512];
    char* p = buf;
    p += sprintf_s(p, (size_t)(buf + sizeof(buf) - p), "p0mgr CRASH code=%08lx addr=%p tid=%lu\n",
                 (unsigned long)(ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0),
                 ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionAddress : nullptr,
                 (unsigned long)GetCurrentThreadId());
    for (int i = 0; i < 8 && ep->ExceptionRecord && i < (int)ep->ExceptionRecord->NumberParameters; ++i)
        p += sprintf_s(p, (size_t)(buf + sizeof(buf) - p), "  param[%d]=%p\n", i, (void*)ep->ExceptionRecord->ExceptionInformation[i]);
    HANDLE h = CreateFileW((p0::LogDir() + L"\\p0mgr-crash.txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(h, buf, (DWORD)strlen(buf), &w, nullptr);
        CloseHandle(h);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

static void WriteCrashNote(const char* msg) {
    if (!p0::LogEnabled()) return;
    HANDLE h = CreateFileW((p0::LogDir() + L"\\p0mgr-crash.txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(h, msg, (DWORD)strlen(msg), &w, nullptr);
        CloseHandle(h);
    }
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    SetUnhandledExceptionFilter(P0CrashFilter);
    std::set_terminate([] {
        char buf[256];
        snprintf(buf, sizeof(buf), "p0mgr std::terminate (unhandled C++ exception) tid=%lu\n",
                 (unsigned long)GetCurrentThreadId());
        WriteCrashNote(buf);
        abort();
    });
    p0::LoadEnvDefaults();  // <exeDir>\data\env.txt 提供分支默认配置（显式环境变量优先）
    p0::LogInit();
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    p0::Logf("==== p0mgr start pid=%lu argc=%d ====", (unsigned long)GetCurrentProcessId(), argc);

    std::wstring pipeName = p0::Utf8ToWide(p0::EnvStr("P0MGR_SELF_PIPE", "\\\\.\\pipe\\p0mgr"));

    {
        std::wstring peek = argc >= 2 ? ArgAt(argc, argv, 1) : L"";
        const bool gateExempt = (peek == L"--help" || peek == L"-h" || peek == L"--mk-link");
        if (!gateExempt) {
            int gate = CheckPortableSetup();
            if (gate != 0) {
                if (argv) LocalFree(argv);
                return gate;
            }
        }
    }

    if (argc >= 2) {
        std::wstring a1 = ArgAt(argc, argv, 1);
        if (a1 == L"--launch") {
            std::string pkg = p0::WideToUtf8(ArgAt(argc, argv, 2));
            if (pkg.empty()) {
                p0::LogLine("--launch missing pkg");
                return 2;
            }
            if (ForwardLaunch(pipeName, pkg, 300)) {
                p0::Logf("--launch forwarded pkg=%s", pkg.c_str());
                return 0;
            }
            // 无实例：先拉起 GUI，等管道就绪 ≤10s 再转发
            if (!SpawnSelfGui()) return 3;
            uint64_t t0 = p0::NowMs();
            bool ok = false;
            while (p0::NowMs() - t0 < 10000) {
                if (ForwardLaunch(pipeName, pkg, 300)) {
                    ok = true;
                    break;
                }
                Sleep(200);
            }
            p0::Logf("--launch cold-forward ok=%d after %.0fms", ok ? 1 : 0, (double)(p0::NowMs() - t0));
            return ok ? 0 : 4;
        }
        if (a1 == L"--install-apk") {
            std::string apk = p0::WideToUtf8(ArgAt(argc, argv, 2));
            if (apk.empty()) {
                p0::LogLine("--install-apk missing path");
                return 2;
            }
            if (ForwardInstall(pipeName, apk, 300)) {
                p0::Logf("--install-apk forwarded path=%s", apk.c_str());
                return 0;
            }
            if (!SpawnSelfGui()) return 3;
            uint64_t t0 = p0::NowMs();
            bool ok = false;
            while (p0::NowMs() - t0 < 10000) {
                if (ForwardInstall(pipeName, apk, 300)) {
                    ok = true;
                    break;
                }
                Sleep(200);
            }
            p0::Logf("--install-apk cold-forward ok=%d after %.0fms", ok ? 1 : 0, (double)(p0::NowMs() - t0));
            return ok ? 0 : 4;
        }
        if (a1 == L"--mk-link") {
            // 测试/调试辅助（不属于冻结 CLI 面）：直接生成快捷方式
            std::wstring where = ArgAt(argc, argv, 2);
            std::string pkg = p0::WideToUtf8(ArgAt(argc, argv, 3));
            if (pkg.empty()) return 2;
            // 名称/描述取目录里的 label（未拉过目录时退化为包名）
            std::string label = pkg;
            std::vector<p0::CatalogApp> apps;
            if (p0::CatalogStore::Load(apps)) {
                for (const auto& a : apps)
                    if (a.pkg == pkg) label = a.label;
            }
            std::wstring lnk = p0::CreateShortcut(where == L"startmenu" ? p0::LinkWhere::StartMenu : p0::LinkWhere::Desktop,
                                                  pkg, label);
            return lnk.empty() ? 5 : 0;
        }
        if (a1 == L"--help" || a1 == L"-h") {
            MessageBoxW(nullptr,
                        L"用法：\n  p0mgr.exe                 打开管理器（不拉实例：已在跑则连接，没在跑则闲置）\n"
                        L"  p0mgr.exe --launch <pkg>  打开指定应用（单实例转发）\n"
                        L"  p0mgr.exe --install-apk <path>  安装 APK 到设备（单实例转发）\n"
                        L"  p0mgr.exe --mk-link <desktop|startmenu> <pkg>   生成快捷方式（调试）",
                        L"P0 管理器", MB_OK | MB_ICONINFORMATION);
            return 0;
        }
        p0::Logf("unknown arg: %s", p0::WideToUtf8(a1).c_str());
    }
    if (argv) LocalFree(argv);
    return RunGuiMode(inst, pipeName);
}
