#include "launcher.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <initializer_list>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "common.h"
#include "ipc.h"

#pragma comment(lib, "ws2_32.lib")

namespace p0 {
namespace {

// ---------------- small path / env helpers ----------------
std::wstring FullPath(const std::wstring& p) {
    wchar_t buf[32768];
    DWORD n = GetFullPathNameW(p.c_str(), (DWORD)(sizeof(buf) / sizeof(buf[0])), buf, nullptr);
    return n ? std::wstring(buf, n) : p;
}

std::wstring ParentDir(const std::wstring& p) {
    size_t pos = p.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return p;
    if (pos == 2 && p.size() >= 3 && p[1] == L':') return p.substr(0, 3);
    return p.substr(0, pos);
}

std::wstring JoinPath(const std::wstring& a, const std::wstring& b) {
    if (a.empty()) return b;
    if (a.back() == L'\\' || a.back() == L'/') return a + b;
    return a + L"\\" + b;
}

std::wstring FwdPath(std::wstring p) {
    for (auto& c : p)
        if (c == L'\\') c = L'/';
    return p;
}

bool IsDir(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring FindUpPath(const std::wstring& start, const std::wstring& rel) {
    std::wstring cur = start;
    for (int i = 0; i < 8; ++i) {
        std::wstring cand = JoinPath(cur, rel);
        if (FileExists(cand) || IsDir(cand)) return FullPath(cand);
        std::wstring up = ParentDir(cur);
        if (up == cur) break;
        cur = up;
    }
    return L"";
}

std::wstring FindRoot() {
    // 便携发行：wsarebuild.json 所在目录就是根（解压目录内自包含）。
    std::wstring portable = p0::FindPortableRoot();
    if (!portable.empty()) return portable;
    const std::string over = EnvStr("P0MGR_ROOT", "");
    if (!over.empty()) {
        std::wstring r = FullPath(Utf8ToWide(over));
        if (IsDir(JoinPath(r, L"api36"))) return r;
    }
    std::wstring cur = FullPath(ExeDir());
    for (int i = 0; i < 8; ++i) {
        if (IsDir(JoinPath(cur, L"api36"))) return cur;
        std::wstring up = ParentDir(cur);
        if (up == cur) break;
        cur = up;
    }
    return FullPath(JoinPath(ExeDir(), L"..\\..\\.."));
}

bool GetEnvValue(const wchar_t* name, std::wstring& out) {
    DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    if (n == 0) return false;
    out.resize(n);
    DWORD got = GetEnvironmentVariableW(name, out.data(), n);
    if (got == 0) {
        out.clear();
        return false;
    }
    out.resize(got);
    return true;
}

class ScopedEnv {
public:
    ~ScopedEnv() {
        for (auto it = saved_.rbegin(); it != saved_.rend(); ++it) {
            SetEnvironmentVariableW(it->name.c_str(), it->had ? it->val.c_str() : nullptr);
        }
    }
    void Set(const std::wstring& name, const std::wstring& val) {
        Remember(name);
        SetEnvironmentVariableW(name.c_str(), val.c_str());
    }
    void SetUtf8(const char* name, const std::string& val) { Set(Utf8ToWide(name), Utf8ToWide(val)); }
    void Clear(const std::wstring& name) {
        Remember(name);
        SetEnvironmentVariableW(name.c_str(), nullptr);
    }
    void PrependPath(const std::vector<std::wstring>& dirs) {
        std::wstring cur;
        GetEnvValue(L"PATH", cur);
        std::wstring out;
        for (const auto& d : dirs) {
            if (d.empty() || !IsDir(d)) continue;
            if (!out.empty()) out += L";";
            out += d;
        }
        if (!out.empty()) {
            if (!cur.empty()) out += L";" + cur;
            Set(L"PATH", out);
        }
    }
private:
    struct Saved {
        std::wstring name;
        bool had = false;
        std::wstring val;
    };
    void Remember(const std::wstring& name) {
        for (const auto& s : saved_)
            if (s.name == name) return;
        Saved s;
        s.name = name;
        s.had = GetEnvValue(name.c_str(), s.val);
        saved_.push_back(std::move(s));
    }
    std::vector<Saved> saved_;
};

std::wstring QuoteArg(const std::wstring& a) {
    if (a.empty()) return L"\"\"";
    if (a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring out = L"\"";
    size_t bs = 0;
    for (wchar_t c : a) {
        if (c == L'\\') {
            ++bs;
        } else if (c == L'"') {
            out.append(bs * 2 + 1, L'\\');
            out.push_back(L'"');
            bs = 0;
        } else {
            out.append(bs, L'\\');
            bs = 0;
            out.push_back(c);
        }
    }
    out.append(bs * 2, L'\\');
    out.push_back(L'"');
    return out;
}

std::wstring BuildCommandLine(const std::wstring& exe, const std::vector<std::wstring>& args) {
    std::wstring cmd = QuoteArg(exe);
    for (const auto& a : args) {
        cmd += L" ";
        cmd += QuoteArg(a);
    }
    return cmd;
}

std::string WideToUtf8Lossy(const std::wstring& w) { return WideToUtf8(w); }

std::string RunCapture(const std::wstring& cmd, DWORD& exitCode, DWORD timeoutMs = 20000) {
    exitCode = 1;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return {};
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = nullptr;
    PROCESS_INFORMATION pi{};
    std::wstring mut = cmd;
    BOOL ok = CreateProcessW(nullptr, mut.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    if (!ok) {
        CloseHandle(rd);
        return {};
    }
    std::string out;
    char buf[4096];
    DWORD n = 0;
    while (ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n > 0) out.append(buf, n);
    WaitForSingleObject(pi.hProcess, timeoutMs);
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(rd);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return out;
}

bool ParseJsonU64(const std::string& s, const char* key, uint64_t& out) {
    std::string pat = std::string("\"") + key + "\"";
    size_t p = s.find(pat);
    if (p == std::string::npos) return false;
    p = s.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    ++p;
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n')) ++p;
    if (p >= s.size() || s[p] < '0' || s[p] > '9') return false;
    out = 0;
    while (p < s.size() && s[p] >= '0' && s[p] <= '9') {
        out = out * 10 + (uint64_t)(s[p] - '0');
        ++p;
    }
    return true;
}

// ---------------- in-process fake HCI (port 7001) ----------------
std::atomic<bool> g_hciStop{false};
std::thread g_hciThread;
SOCKET g_hciListen = INVALID_SOCKET;

void SendAllHci(SOCKET s, const uint8_t* p, size_t n) {
    size_t sent = 0;
    while (sent < n) {
        int r = send(s, (const char*)(p + sent), (int)(n - sent), 0);
        if (r <= 0) return;
        sent += (size_t)r;
    }
}

bool RecvAllHci(SOCKET s, uint8_t* p, size_t n) {
    size_t got = 0;
    while (got < n) {
        int r = recv(s, (char*)(p + got), (int)(n - got), 0);
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

std::vector<uint8_t> BuildHciResponse(uint16_t op) {
    std::vector<uint8_t> params;
    auto addBytes = [&](std::initializer_list<uint8_t> v) { params.insert(params.end(), v.begin(), v.end()); };
    switch (op) {
        case 0x0c03: break;  // reset -> status 0
        case 0x1001: params.assign(8, 0xff); break;
        case 0x1002: params.assign(64, 0xff); break;
        case 0x1003: addBytes({0x0b, 0x00, 0x00, 0x0b, 0x00, 0x00, 0x00, 0x00}); break;
        case 0x1005: addBytes({0xfd, 0x03, 0x00, 0x08, 0x00}); break;
        case 0x1009: addBytes({0x11, 0x22, 0x33, 0x44, 0x55, 0x66}); break;
        case 0x0c14: {
            params.assign(248, 0);
            const char* name = "Android Emulator";
            memcpy(params.data(), name, strlen(name));
            break;
        }
        case 0x0c23: addBytes({0x00, 0x00, 0x00}); break;
        case 0x0c25: addBytes({0x01, 0x02, 0x03}); break;
        case 0x2002: addBytes({0xfd, 0x03, 0x08}); break;
        case 0x2003: params.assign(8, 0); break;
        case 0x0c6d: break;
        default: break;
    }
    std::vector<uint8_t> payload;
    payload.reserve(4 + params.size());
    payload.push_back(0x01);
    payload.push_back((uint8_t)(op & 0xff));
    payload.push_back((uint8_t)((op >> 8) & 0xff));
    payload.push_back(0x00);
    payload.insert(payload.end(), params.begin(), params.end());
    std::vector<uint8_t> out;
    out.reserve(3 + payload.size());
    out.push_back(0x04);
    out.push_back(0x0e);
    out.push_back((uint8_t)payload.size());
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

void HciServeClient(SOCKET cs) {
    while (!g_hciStop.load()) {
        uint8_t hdr = 0;
        if (!RecvAllHci(cs, &hdr, 1)) break;
        if (hdr != 0x01) continue;
        uint8_t rest[3];
        if (!RecvAllHci(cs, rest, 3)) break;
        uint16_t op = (uint16_t)(rest[0] | ((uint16_t)rest[1] << 8));
        uint8_t plen = rest[2];
        if (plen > 0) {
            uint8_t dummy[8];
            if (!RecvAllHci(cs, dummy, plen)) break;
        }
        std::vector<uint8_t> resp = BuildHciResponse(op);
        SendAllHci(cs, resp.data(), resp.size());
    }
    closesocket(cs);
}

void EnsureFakeHci() {
    if (g_hciThread.joinable()) return;
    NetInit();
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        Logf("LAUNCH fake HCI socket failed err=%d", WSAGetLastError());
        return;
    }
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(7001);
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (bind(s, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR || listen(s, 4) == SOCKET_ERROR) {
        Logf("LAUNCH fake HCI bind/ listen 7001 failed err=%d (another backend may be running)", WSAGetLastError());
        closesocket(s);
        return;
    }
    g_hciListen = s;
    g_hciStop.store(false);
    g_hciThread = std::thread([] {
        while (!g_hciStop.load()) {
            fd_set rf;
            FD_ZERO(&rf);
            FD_SET(g_hciListen, &rf);
            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 200000;
            int sel = select(0, &rf, nullptr, nullptr, &tv);
            if (sel <= 0) continue;
            SOCKET cs = accept(g_hciListen, nullptr, nullptr);
            if (cs == INVALID_SOCKET) continue;
            std::thread(HciServeClient, cs).detach();
        }
    });
    Logf("LAUNCH fake HCI listening 127.0.0.1:7001 (C++/p0mgr)");
}

// ---------------- userdata / qemu-img ----------------
bool PrepareUserdata(const std::wstring& root, const std::wstring& runDir, const std::wstring& logDir,
                     bool portable, std::wstring& detail) {
    EnsureDir(runDir);
    if (LogEnabled()) EnsureDir(logDir);
    std::wstring seed, qemuImg, userdata = JoinPath(runDir, L"ud-userdata.qcow2");
#if defined(_M_ARM64)
    seed = JoinPath(root, L"images\\ud-seed.qcow2");
    if (portable) {
        qemuImg = JoinPath(root, L"bin\\x64tools\\qemu-img.exe");
        if (!FileExists(qemuImg)) qemuImg = JoinPath(root, L"bin\\qemu-img.exe");
    } else {
        qemuImg = JoinPath(root, L"bin\\x64tools\\qemu-img.exe");
        if (!FileExists(qemuImg)) qemuImg = JoinPath(root, L"bin\\qemu-img.exe");
    }
#else
    if (portable) {
        seed = JoinPath(root, L"images\\ud-seed.qcow2");
        qemuImg = JoinPath(root, L"bin\\qemu-img.exe");
    } else {
        seed = JoinPath(root, L"api36\\images\\ud-seed.qcow2");
        if (!FileExists(seed)) seed = JoinPath(root, L"api36\\ud-seed.qcow2");
        qemuImg = JoinPath(root, L"api36\\sdk\\emulator\\qemu-img.exe");
    }
#endif
    // 便携包把 cache/encryption/pstore 等运行模板放在 templates\run；首次启动/缺失时补到 run。
    if (portable) {
        const wchar_t* tplNames[] = {L"cache.img", L"cache.img.qcow2", L"encryptionkey.img", L"pstore.bin"};
        for (const wchar_t* n : tplNames) {
            std::wstring src = JoinPath(root, std::wstring(L"templates\\run\\") + n);
            std::wstring dst = JoinPath(runDir, n);
            if (FileExists(src) && !FileExists(dst)) {
                if (CopyFileW(src.c_str(), dst.c_str(), FALSE))
                    Logf("LAUNCH template copied %s -> %s", WideToUtf8(src).c_str(), WideToUtf8(dst).c_str());
            }
        }
    }
    if (!FileExists(seed)) {
        detail = L"userdata seed 不存在: " + seed;
        return false;
    }
    if (!FileExists(qemuImg)) {
        detail = L"qemu-img 不存在: " + qemuImg;
        return false;
    }
    if (!FileExists(userdata)) {
        if (!CopyFileW(seed.c_str(), userdata.c_str(), FALSE)) {
            detail = L"复制 userdata seed 失败: " + userdata;
            return false;
        }
        Logf("LAUNCH userdata copied seed -> %s", WideToUtf8(userdata).c_str());
    }
    int dataMaxGb = EnvInt("P0_DATA_MAX_GB", 64);
    if (dataMaxGb < 8 || dataMaxGb > 512) {
        detail = L"P0_DATA_MAX_GB 必须在 8..512 之间";
        return false;
    }
    DWORD ec = 0;
    std::string info = RunCapture(L"\"" + qemuImg + L"\" info --output=json \"" + userdata + L"\"", ec);
    uint64_t cur = 0;
    if (ec != 0 || !ParseJsonU64(info, "virtual-size", cur)) {
        detail = L"qemu-img info 失败: " + Utf8ToWide(info.substr(0, 300));
        return false;
    }
    uint64_t target = (uint64_t)dataMaxGb * 1024ULL * 1024ULL * 1024ULL;
    if (cur < target) {
        std::wstring cmd = L"\"" + qemuImg + L"\" resize -f qcow2 \"" + userdata + L"\" \"" +
                           std::to_wstring(dataMaxGb) + L"G\"";
        std::string r = RunCapture(cmd, ec);
        if (ec != 0) {
            detail = L"qemu-img resize 失败: " + Utf8ToWide(r.substr(0, 300));
            return false;
        }
        info = RunCapture(L"\"" + qemuImg + L"\" info --output=json \"" + userdata + L"\"", ec);
        if (ec == 0) ParseJsonU64(info, "virtual-size", cur);
    } else if (cur > target) {
        Logf("LAUNCH userdata virtual size %.1f GiB > P0_DATA_MAX_GB=%d; keeping current size",
             (double)cur / (1024.0 * 1024.0 * 1024.0), dataMaxGb);
    }
    if (LogEnabled()) {
        std::string cap = "DATA cap_gb=" + std::to_string(dataMaxGb) + " virtual_gb=" +
                          std::to_string((double)cur / (1024.0 * 1024.0 * 1024.0)) +
                          " path=" + WideToUtf8(userdata);
        WriteFileAll(JoinPath(logDir, L"data-cap.txt"), cap);
    }
    return true;
}

void SetCommonEnv(ScopedEnv& env) {
    env.SetUtf8("P0_EGL2EGL", "0");
    env.SetUtf8("P0_GLES", "native");
    env.SetUtf8("P0_SYNC_INC", "1");
    env.SetUtf8("P0_SERIAL_SOCKET", "1");
    env.SetUtf8("P0_VSYNC_HZ", "120");
    env.SetUtf8("P0_MAX_OUTPUTS", "4");
    env.SetUtf8("P0_MULTI_INPUT", "1");
    env.SetUtf8("P0_HOSTIME", "1");
    env.SetUtf8("P0_POOL_HIDE_AT_BOOT", "1");
    // GLES 3.0 收口：p0mgr 启动路径固定 QEMU 子进程的 GLES 上限，不依赖外部环境变量。
    env.SetUtf8("P0_MAX_GLES", "30");
    env.Clear(L"ANDROID_EGL_ON_EGL");
    env.Clear(L"P0_INPUT_DEV");
    env.Clear(L"P0_GFX_DLL");
    env.Clear(L"P0_SMP_CORES");
}

}  // namespace

void ShutdownNativeHelpers() {
    g_hciStop.store(true);
    if (g_hciListen != INVALID_SOCKET) {
        closesocket(g_hciListen);
        g_hciListen = INVALID_SOCKET;
    }
}

NativeLaunchResult LaunchNativeQemu() {
    NativeLaunchResult res;
    const std::wstring root = FindRoot();
    const bool portable = !p0::FindPortableRoot().empty();
    const bool loggingOn = LogEnabled();
    std::wstring runDir, logDir = LogDir(), exe, romDir, kernel, initrd, vendorImg, systemImg, cmdlineLog;
    std::vector<std::wstring> pathDirs;
#if defined(_M_ARM64)
    const bool arm = true;
    if (portable) {
        runDir = JoinPath(root, L"run");
        exe = JoinPath(root, L"bin\\qemu-system-aarch64.exe");
        romDir = JoinPath(root, L"share\\qemu");
        kernel = JoinPath(root, L"images\\kernel-ranchu-ksu-arm64");
        initrd = JoinPath(root, L"images\\ramdisk-gsi36.img");
        vendorImg = JoinPath(root, L"images\\vendor-gsi36.img");
        systemImg = JoinPath(root, L"images\\system-gsi.img");
        cmdlineLog = JoinPath(logDir, L"cmdline.txt");
        pathDirs.push_back(JoinPath(root, L"bin"));
        pathDirs.push_back(JoinPath(root, L"bin\\x64tools"));
    } else {
        runDir = JoinPath(root, L"run");
        exe = JoinPath(root, L"bin\\qemu-system-aarch64.exe");
        romDir = JoinPath(root, L"share\\qemu");
        kernel = JoinPath(root, L"images\\kernel-ranchu-ksu-arm64");
        initrd = JoinPath(root, L"images\\ramdisk-gsi36.img");
        vendorImg = JoinPath(root, L"images\\vendor-gsi36.img");
        systemImg = JoinPath(root, L"images\\system-gsi.img");
        cmdlineLog = JoinPath(logDir, L"cmdline.txt");
        pathDirs.push_back(JoinPath(root, L"bin"));
    }
#else
    const bool arm = false;
    std::wstring x64img;
    if (portable) {
        runDir = JoinPath(root, L"run");
        exe = JoinPath(root, L"bin\\qemu-system-x86_64.exe");
        romDir = JoinPath(root, L"share\\qemu");
        kernel = JoinPath(root, L"images\\kernel-ranchu");
        systemImg = JoinPath(root, L"images\\system.img");
        initrd = JoinPath(root, L"images\\initrd-36s3");
        vendorImg = JoinPath(root, L"images\\vendor-patched120-hwc3.img");
        if (!FileExists(vendorImg)) vendorImg = JoinPath(root, L"images\\vendor-patched120.img");
        cmdlineLog = JoinPath(logDir, L"p0-s1-cmdline.txt");
        pathDirs.push_back(JoinPath(root, L"bin"));
    } else {
        runDir = JoinPath(root, L"api36\\run\\s1");
        exe = Utf8ToWide(EnvStr("P0_QEMU_BIN", ""));
        if (exe.empty() || !FileExists(exe)) {
            std::wstring c = JoinPath(root, L"bin\\qemu-system-x86_64.exe");
            if (FileExists(c)) exe = c;
        }
        if (exe.empty() || !FileExists(exe)) {
            exe = FindUpPath(root, L"MSVC-PATH-TICKETS\\work\\T1\\qemu-src-msvc\\build\\qemu-system-x86_64.exe");
        }
        romDir = Utf8ToWide(EnvStr("P0_QEMU_BIOS", ""));
        if (romDir.empty() || !IsDir(romDir)) romDir = JoinPath(root, L"share\\qemu");
        if (!IsDir(romDir)) romDir = FindUpPath(root, L"deliverables\\B10\\x64win-r9\\share\\qemu");
        x64img = JoinPath(root, L"api36\\sdk\\system-images\\android-36\\default\\x86_64");
        kernel = JoinPath(x64img, L"kernel-ranchu");
        systemImg = JoinPath(x64img, L"system.img");
        initrd = JoinPath(root, L"api36\\initrd-36s3");
        vendorImg = JoinPath(root, L"api36\\vendor-patched120-hwc3.img");
        cmdlineLog = JoinPath(logDir, L"p0-s1-cmdline.txt");
        // Keep the same DLL resolution order as launch-36-s3f.ps1 + run-p0-lc2-36-s3f.ps1:
        // own gfxstream backend before emulator lib64 (official DLL has incompatible ABI),
        // and no gles_angle when P0_GLES=native (the wrapper default).
        pathDirs.push_back(JoinPath(root, L"gfxstream-own"));
        pathDirs.push_back(JoinPath(root, L"emu\\emulator\\lib64"));
        pathDirs.push_back(FindUpPath(root, L"MSVC-PATH-TICKETS\\work\\T3-lite\\build\\host-common"));
        pathDirs.push_back(FindUpPath(root, L"MSVC-PATH-TICKETS\\work\\T3-lite\\build\\base"));
    }
#endif
    (void)arm;

    if (!FileExists(exe)) {
        res.detail = L"QEMU 可执行文件不存在: " + exe;
        return res;
    }
    if (!IsDir(romDir)) {
        res.detail = L"QEMU BIOS/ROM 目录不存在: " + romDir;
        return res;
    }
    for (const auto& f : {kernel, initrd, vendorImg}) {
        if (!FileExists(f)) {
            res.detail = L"启动资产不存在: " + f;
            return res;
        }
    }
    EnsureDir(runDir);
    if (loggingOn) EnsureDir(logDir);
    std::wstring udDetail;
    if (!PrepareUserdata(root, runDir, logDir, portable, udDetail)) {
        res.detail = udDetail;
        return res;
    }

    ScopedEnv env;
    SetCommonEnv(env);
    Logf("LAUNCH gles lock=3.0 P0_MAX_GLES=30");
    env.PrependPath(pathDirs);
    std::vector<std::wstring> args;

#if defined(_M_ARM64)
    // Mirror api36/launch-36-s3f.ps1 + run-p0-lc2-36-arm64.ps1.
    const std::string extraAppend = EnvStr(
        "P0_EXTRA_APPEND",
        "androidboot.qemu.external.displays=0,1280,720,160,0,1,1280,720,160,0,2,1280,720,160,0");
    env.SetUtf8("P0_EXTRA_APPEND", extraAppend);
    env.SetUtf8("P0_MULTI_PAINT", EnvStr("P0_MULTI_PAINT", "1"));
    env.SetUtf8("P0_VCPU_BIGBIND", EnvStr("P0_VCPU_BIGBIND", "1"));
    env.SetUtf8("P0_ADB_VSOCK_PROXY", EnvStr("P0_ADB_VSOCK_PROXY", "1"));
    if (!loggingOn) {
        env.Set(L"P0_GFX_HOST_LOG", L"NUL");  // fopen("NUL") 成功但丢弃，不产生 gfx 日志文件
        env.Clear(L"P0_MEDIA_LOG");
        env.SetUtf8("P0_GFX_LOG", "0");
    } else {
        if (EnvStr("P0_GFX_HOST_LOG", "").empty())
            env.Set(L"P0_GFX_HOST_LOG", FwdPath(JoinPath(logDir, L"p0-gfx-host.txt")));
        if (EnvStr("P0_MEDIA_LOG", "").empty())
            env.Set(L"P0_MEDIA_LOG", FwdPath(JoinPath(logDir, L"p0-media-host.txt")));
    }
    std::string vk = EnvStr("P0_GFX_VULKAN", "0");
    if (vk.empty()) vk = "0";
    env.SetUtf8("P0_GFX_VULKAN", vk);
    // 兼容包 Vulkan（Doze）兼容修复：仅在 Vulkan 开启且管理器配置开启 shim 时透传；原生 Vulkan 不需要。
    const std::string vkShim = EnvStr("P0_VK_YCBCR_SHIM", "0");
    const bool vkShimOn = (vk != "0" && vkShim == "1");
    env.SetUtf8("P0_VK_YCBCR_SHIM", vkShimOn ? "1" : "0");
    // 选中的 Vulkan ICD：仅给 QEMU 子进程设置 VK_DRIVER_FILES/VK_ICD_FILENAMES；空=交给系统 loader 自动选择。
    const std::wstring vkIcdPath = Utf8ToWide(EnvStr("P0_VK_ICD_PATH", ""));
    if (!vkIcdPath.empty() && FileExists(vkIcdPath)) {
        env.Set(L"VK_DRIVER_FILES", vkIcdPath);
        env.Set(L"VK_ICD_FILENAMES", vkIcdPath);
    } else {
        env.Clear(L"VK_DRIVER_FILES");
        env.Clear(L"VK_ICD_FILENAMES");
    }

    int smp = EnvInt("P0_QEMU_SMP_CORES", EnvInt("P0_SMP_CORES", HostDefaultCpuCores()));
    if (smp < 1) smp = HostDefaultCpuCores();
    // ARM dual-cluster topology: split big:little.  p0mgr now injects explicit
    // P/E vCPU counts; fall back to legacy 4:4 when only smp=8 is provided.
    int pCores = EnvInt("P0_QEMU_CPU_P_CORES", -1);
    int eCores = EnvInt("P0_QEMU_CPU_E_CORES", -1);
    std::string clusterSplit;
    if (pCores >= 1 && eCores >= 0) {
        smp = pCores + eCores;
        if (smp < 1) smp = 1;
        clusterSplit = std::to_string(pCores) + ":" + std::to_string(eCores);
    } else {
        clusterSplit = EnvStr("P0_VCPU_CLUSTER_SPLIT", smp == 8 ? "4:4" : "");
    }
    unsigned clusterCores = 0, clusterLittle = 0;
    const bool splitOk =
        sscanf(clusterSplit.c_str(), "%u:%u", &clusterCores, &clusterLittle) == 2 &&
        clusterCores > 0 && clusterLittle > 0 && (int)(clusterCores + clusterLittle) == smp;
    const bool dualCluster = splitOk && clusterCores == clusterLittle;
    if (splitOk) {
        env.SetUtf8("P0_VCPU_CLUSTER_SPLIT", clusterSplit);
    } else {
        env.Clear(L"P0_VCPU_CLUSTER_SPLIT");
    }
    if (dualCluster) {
        env.SetUtf8("P0_GUEST_LITTLE_CAP", EnvStr("P0_GUEST_LITTLE_CAP", "870"));
    } else {
        env.Clear(L"P0_GUEST_LITTLE_CAP");
    }
    Logf("LAUNCH arm64 cpu split=%s smp=%d dual=%d p=%d e=%d vulkan=%s shim=%d icd=%s",
         clusterSplit.c_str(), smp, dualCluster ? 1 : 0, pCores, eCores, vk.c_str(), vkShimOn ? 1 : 0,
         vkIcdPath.empty() ? "(auto)" : WideToUtf8(vkIcdPath).c_str());
    int memMb = EnvInt("P0_QEMU_MEM_MB", HostDefaultMemMb());
    if (memMb < 1024) memMb = 1024;
    std::string dispSize = EnvStr("P0_DISPLAY_SIZE", "1280x720");
    if (dispSize.find('x') == std::string::npos) dispSize = "1280x720";
    const std::string hwcodecPart =
        EnvStr("P0_HWCODEC", "") == "1"
            ? "androidboot.qemu.hwcodec.avcdec=2 androidboot.qemu.hwcodec.hevcdec=2 androidboot.qemu.hwcodec.vpxdec=2 "
            : "";
    const std::string vulkanPart =
        vk == "0" ? "androidboot.hardware.vulkan=none androidboot.qemu.cpuvulkan.version=0 androidboot.debug.hwui.renderer=skiagl "
                  : "androidboot.hardware.vulkan=ranchu androidboot.qemu.cpuvulkan.version=4206592 androidboot.debug.renderengine.backend=skiavk androidboot.debug.hwui.renderer=skiagl ";
    std::string app =
        "console=ttyAMA0 earlycon=pl011,0x9000000 clocksource=pit no_timer_check loop.max_part=7 "
        "ramoops.mem_address=0xff018000 ramoops.mem_size=0x10000 memmap=0x10000$0xff018000 printk.devkmsg=on "
        "log_buf_len=4194304 androidboot.console=ttyAMA0 androidboot.hardware=ranchu androidboot.qemu=1 "
        "androidboot.qemu.avd_name=p0a androidboot.qemu.skin=" + dispSize +
        " androidboot.qemu.vsync=120 androidboot.hardware.gltransport=pipe androidboot.qemu.gltransport.name=pipe "
        "androidboot.qemu.gltransport.drawFlushInterval=800 androidboot.opengles.version=196608 "
        "androidboot.debug.sf.nobootanimation=1 "
        "androidboot.dalvik.vm.heapsize=576m androidboot.logcat=*:I androidboot.serialno=EMULATOR37X4X2X0 "
        "mac80211_hwsim.radios=0 " + vulkanPart +
        "androidboot.qemu.virtiowifi=1 androidboot.qemu.settings.system.screen_off_timeout=2147483647 " +
        hwcodecPart +
        "androidboot.qemu.camera_hq_edge_processing=0 androidboot.qemu.camera_protocol_ver=1 bootconfig " +
        extraAppend + " ";
    const std::wstring hvc0 = FwdPath(JoinPath(logDir, L"guest-hvc0.txt"));
    const std::wstring hvc1 = FwdPath(JoinPath(logDir, L"guest-logcat.txt"));
    if (loggingOn) DeleteFileIfExists(JoinPath(logDir, L"guest-logcat.txt"));
    std::string gpuDev = "virtio-gpu-gfxstream-pci,addr=01.0";
    if (!EnvStr("P0_MAX_OUTPUTS", "").empty())
        gpuDev += ",max_outputs=" + EnvStr("P0_MAX_OUTPUTS", "4");

    auto add = [&](const std::wstring& s) { args.push_back(s); };
    add(L"-L"); add(FwdPath(romDir));
    add(L"-M"); add(L"virt,gic-version=3");
    add(L"-accel"); add(L"whpx");
    add(L"-cpu"); add(L"max");
    add(L"-smp");
    if (dualCluster) {
        add(L"clusters=2,cores=" + std::to_wstring(clusterCores));
    } else {
        add(L"cores=" + std::to_wstring(smp));
    }
    add(L"-m"); add(std::to_wstring(memMb));
    add(L"-display"); add(L"none");
    add(L"-monitor"); add(L"none");
    add(L"-nic"); add(L"none");
    add(L"-qmp"); add(L"tcp:127.0.0.1:14466,server,nowait");
    add(L"-device"); add(Utf8ToWide(gpuDev));
    add(L"-device"); add(L"virtio-rng-pci,addr=02.0");
    add(L"-device"); add(L"virtio-wifi-pci,addr=03.0,disable-legacy=on");
    add(L"-device"); add(L"virtio-serial-pci,ioeventfd=off,addr=04.0,id=vser0");
    if (loggingOn) {
        add(L"-chardev"); add(L"file,id=hvc0,path=" + hvc0);
        add(L"-device"); add(L"virtconsole,chardev=hvc0");
        add(L"-chardev"); add(L"file,id=hvc1,path=" + hvc1);
        add(L"-device"); add(L"virtconsole,chardev=hvc1");
    } else {
        add(L"-chardev"); add(L"null,id=hvc0");
        add(L"-device"); add(L"virtconsole,chardev=hvc0");
        add(L"-chardev"); add(L"null,id=hvc1");
        add(L"-device"); add(L"virtconsole,chardev=hvc1");
    }
    add(L"-chardev"); add(L"null,id=modem");
    add(L"-device"); add(L"virtserialport,chardev=modem,name=modem,bus=vser0.0");
    add(L"-kernel"); add(FwdPath(kernel));
    add(L"-initrd"); add(FwdPath(initrd));
    add(L"-append"); add(Utf8ToWide(app));
    add(L"-chardev"); add(L"socket,id=ser0,host=127.0.0.1,port=7002,server=on,wait=off");
    add(L"-serial"); add(L"chardev:ser0");
    add(L"-drive"); add(L"if=none,id=system,file=" + FwdPath(systemImg) +
                          L",format=raw,cache=unsafe,snapshot=on");
    add(L"-device"); add(L"virtio-blk-pci,drive=system,addr=05.0");
    add(L"-drive"); add(L"if=none,id=vendor,file=" + FwdPath(vendorImg) +
                          L",format=raw,cache=unsafe,snapshot=on");
    add(L"-device"); add(L"virtio-blk-pci,drive=vendor,addr=06.0");
    add(L"-drive"); add(L"if=none,id=userdata,file=" + FwdPath(JoinPath(runDir, L"ud-userdata.qcow2")) +
                          L",format=qcow2,cache=unsafe,discard=unmap,snapshot=off");
    add(L"-device"); add(L"virtio-blk-pci,drive=userdata,addr=07.0");
    add(L"-drive"); add(L"if=none,id=metadata,file=" + FwdPath(JoinPath(root, L"images\\metadata-raw.img")) +
                          L",format=raw,cache=unsafe,snapshot=off");
    add(L"-device"); add(L"virtio-blk-pci,drive=metadata,addr=08.0");
    add(L"-device"); add(L"virtio-vsock-pci,guest-cid=77,disable-legacy=on,addr=09.0");
    add(L"-device"); add(L"virtio-keyboard-pci,addr=0a.0");
    add(L"-device"); add(L"goldfish_address_space,addr=0b.0");
    add(L"-device"); add(L"virtio-multitouch-pci,serial=local:0,addr=0c.0");
    int hostFwdBase = EnvInt("P0_HOSTFWD_BASE", 15555);
    add(L"-netdev"); add(L"user,id=mynet,hostfwd=tcp:127.0.0.1:" + std::to_wstring(hostFwdBase) +
                         L"-10.0.2.15:5555");
    add(L"-device"); add(L"virtio-net-pci,netdev=mynet");
    if (!EnvStr("P0_MULTI_INPUT", "").empty()) {
        int maxOut = EnvInt("P0_MAX_OUTPUTS", 4);
        int cnt = maxOut > 1 ? maxOut - 1 : 0;
        for (int i = 1; i <= cnt; ++i)
            add(L"-device"), add(L"virtio-multitouch-pci,serial=local:" + std::to_wstring(i));
    }
    if (EnvStr("P0_BALLOON", "") == "1")
        add(L"-device"), add(L"virtio-balloon-pci,free-page-reporting=on,deflate-on-oom=on");
    // ARM has no bluetooth device/backend (guest bluetooth_on=0 in userdata).

#else  // x64
    env.SetUtf8("P0_GFX_VULKAN", EnvStr("P0_GFX_VULKAN", "1").empty() ? "1" : EnvStr("P0_GFX_VULKAN", "1"));
    env.Clear(L"P0_VK_YCBCR_SHIM");  // x64 原生 Vulkan 不需要兼容包 shim，保持原样不启用
    env.Set(L"ANDROID_AVD_HOME", JoinPath(root, L"avd"));
    if (loggingOn) {
        env.SetUtf8("P0_PRESENT_LOG", "1");
        env.SetUtf8("P0_TOUCH_TIMING", "1");
    } else {
        env.Clear(L"P0_PRESENT_LOG");
        env.Clear(L"P0_TOUCH_TIMING");
        env.SetUtf8("P0_GFX_LOG", "0");
    }
    env.SetUtf8("P0_HOSTFWD_BASE", "15555");
    env.SetUtf8("P0_GUEST_IP", "10.0.2.15");
    env.SetUtf8("P0_MULTI_PAINT", "1");
    env.SetUtf8("P0_VCPU_BIGBIND", EnvStr("P0_VCPU_BIGBIND", "1"));
    const std::string extraAppend = EnvStr(
        "P0_EXTRA_APPEND",
        "androidboot.qemu.external.displays=0,1280,720,160,0,1,1280,720,160,0,2,1280,720,160,0");
    env.SetUtf8("P0_EXTRA_APPEND", extraAppend);
    if (!loggingOn) {
        env.Set(L"P0_GFX_HOST_LOG", L"NUL");
        env.Clear(L"P0_MEDIA_LOG");
    } else if (EnvStr("P0_GFX_HOST_LOG", "").empty()) {
        env.Set(L"P0_GFX_HOST_LOG", FwdPath(JoinPath(logDir, L"p0-gfx-host.txt")));
    }
    env.SetUtf8("__GL_THREADED_OPTIMIZATIONS", "0");
    env.Clear(L"ANDROID_EGL_ON_EGL");

    int smp = EnvInt("P0_QEMU_SMP_CORES", EnvInt("P0_SMP_CORES", HostDefaultCpuCores()));
    if (smp < 1) smp = HostDefaultCpuCores();
    int pCores = EnvInt("P0_QEMU_CPU_P_CORES", -1);
    int eCores = EnvInt("P0_QEMU_CPU_E_CORES", -1);
    if (pCores >= 1 && eCores >= 0) {
        smp = pCores + eCores;
        if (smp < 1) smp = 1;
    } else {
        pCores = smp;
        eCores = 0;
    }
    const bool dualCluster = (pCores > 0 && eCores > 0);
    const std::string clusterSplit = std::to_string(pCores) + ":" + std::to_string(eCores);
    if (dualCluster) {
        env.SetUtf8("P0_VCPU_CLUSTER_SPLIT", clusterSplit);
    } else {
        env.Clear(L"P0_VCPU_CLUSTER_SPLIT");
    }
    std::string cpusetPart;
    if (dualCluster) {
        const std::string bigMask =
            pCores == 1 ? "0" : ("0-" + std::to_string(pCores - 1));
        const std::string littleMask =
            eCores == 1 ? std::to_string(pCores)
                        : (std::to_string(pCores) + "-" + std::to_string(pCores + eCores - 1));
        cpusetPart = "androidboot.p0.bigcpus=" + bigMask +
                     " androidboot.p0.littlecpus=" + littleMask + " ";
    }
    Logf("LAUNCH x64 cpu split=%s smp=%d dual=%d p=%d e=%d",
         clusterSplit.c_str(), smp, dualCluster ? 1 : 0, pCores, eCores);
    int memMb = EnvInt("P0_QEMU_MEM_MB", HostDefaultMemMb());
    const std::string clocksource = EnvStr("P0_CLOCKSOURCE", "hpet");
    const std::string guestVsync = EnvStr("P0_GUEST_VSYNC", "120");
    const std::string flushInterval = EnvStr("P0_FLUSH_INTERVAL", "800");
    const bool serialOff = EnvStr("P0_SERIAL_CONSOLE", "") == "0";
    const std::string consolePart = serialOff ? "console=ttynull" : "console=ttyS0,115200";
    const std::string androidConsole = serialOff ? "androidboot.console=ttynull" : "androidboot.console=ttyS0";
    const std::string vk = EnvStr("P0_GFX_VULKAN", "1").empty() ? "1" : EnvStr("P0_GFX_VULKAN", "1");
    const std::string vulkanPart =
        vk == "0" ? "androidboot.hardware.vulkan=none androidboot.qemu.cpuvulkan.version=0 "
                  : "androidboot.hardware.vulkan=ranchu androidboot.qemu.cpuvulkan.version=4206592 ";
    const std::string hwcodecPart =
        EnvStr("P0_HWCODEC", "") == "1"
            ? "androidboot.qemu.hwcodec.avcdec=2 androidboot.qemu.hwcodec.hevcdec=2 androidboot.qemu.hwcodec.vpxdec=2 "
            : "";
    static const char* kAdbPubKey =
        "androidboot.qemu.adb.pubkey=QAAAAMGv2/u/n6+AvjGDT0G6WRYvrXAl5EhgXTxkzhouwvoCzx8zfaWuZws/"
        "cm03s1qQ25XWMr+mN4Ci6uBTC+/SXL1t00Byny8GYnj9KZlOrIu8hsHuBJisbzKAxM5OnNVNXXhYGsFuepwnh7JoB4bcBEQEySBNhfbYI15Zo3xhJV4RAZj"
        "0pdXzciqjKJyn1p25ePnuGmYQRPXWyahWvrl85YTgdqdbbT8QYU/fLwbS+TWp993dz9bt9ReRZfGsAS5UDbXeWRvXZypW5Ixt/woTAccJv0X2FGElqmSii1hSZpP6"
        "xXcWLA5o9Yp8S+GUdWgowPBBU6WDIKxwhvUQwOV3G9HxjJ/cp1Z77uWiLaiO+rIm+qTHhQloDPBHziXuHZ8/2ipFC5O0evMXv5QAt96PVWsvNoYeiBxvT/PTc5X"
        "61F1nDxOrLMlgYpn4B0dvgcYjh9Sp/sMmO/6igeLMaQgMzlBisz3ArSyf+yIpN/TeYweUuZ2Qem1X4K+6628xicBNeWAUVjtN8lYapfaFLFhmqxekH3p+IkegFj"
        "X7gkcvnVJibcmQtz+VXMnRHy6gpz4wbz6618vAOctInQdno7DECbbJARZs6vouQodGzkpA00w3r6He+M+0qd4cCAEgtLugrScYP5sdgyIu2tfimIw/0C3vxCczB"
        "acgavFAtcc464dsUiQg2QEAAQA= ";
    std::string app =
        "8250.nr_uarts=1 clocksource=" + clocksource + " no_timer_check " + consolePart +
        " loop.max_part=7 ramoops.mem_address=0xff018000 ramoops.mem_size=0x10000 "
        "memmap=0x10000$0xff018000 printk.devkmsg=on log_buf_len=4194304 " +
        androidConsole +
        " androidboot.hardware=ranchu androidboot.qemu=1 androidboot.qemu.avd_name=p0a "
        "androidboot.qemu.skin=1280x720 androidboot.qemu.vsync=" + guestVsync +
        " androidboot.hardware.gltransport=pipe androidboot.qemu.gltransport.name=pipe "
        "androidboot.qemu.gltransport.drawFlushInterval=" + flushInterval +
        " androidboot.opengles.version=196608 androidboot.debug.hwui.renderer=skiagl "
        "androidboot.debug.sf.nobootanimation=1 androidboot.dalvik.vm.heapsize=576m androidboot.logcat=*:I "
        "androidboot.serialno=EMULATOR37X4X2X0 mac80211_hwsim.radios=0 " + extraAppend + " " + vulkanPart +
        "androidboot.qemu.virtiowifi=1 androidboot.qemu.settings.system.screen_off_timeout=2147483647 " +
        hwcodecPart +
        "androidboot.qemu.camera_hq_edge_processing=0 androidboot.qemu.camera_protocol_ver=1 " +
        cpusetPart + std::string(kAdbPubKey) + "bootconfig ";

    const std::wstring logcatFile = JoinPath(logDir, L"guest-logcat.txt");
    if (loggingOn) DeleteFileIfExists(logcatFile);
    const std::wstring hvc0 = FwdPath(JoinPath(logDir, L"guest-hvc0.txt"));
    const std::wstring hvc1 = FwdPath(logcatFile);
    const std::string hyperv = EnvStr("P0_WHPX_HYPERV", "");
    const std::string accel = (EnvStr("P0_IRQCHIP", "") != "")
                                  ? "whpx,kernel-irqchip=on,hyperv=" + (hyperv.empty() ? "off" : hyperv)
                                  : "whpx,hyperv=" + (hyperv.empty() ? "off" : hyperv);
    std::string inputDev = EnvStr("P0_INPUT_DEV", "");
    if (inputDev.empty()) inputDev = "virtio-multitouch-pci,serial=local:0";
    bool official = EnvStr("P0_NO_OFFICIAL_DEV", "") == "";
    std::string hostFwdBaseEnv = EnvStr("P0_HOSTFWD_BASE", "15555");
    int hostFwdBase = atoi(hostFwdBaseEnv.c_str());
    if (hostFwdBase <= 0) hostFwdBase = 15555;
    const std::string guestIp = "10.0.2.15";
    if (EnvStr("P0_MEMPATH", "") != "") {
        DeleteFileIfExists(JoinPath(runDir, L"ram.img"));
    }
    auto add = [&](const std::wstring& s) { args.push_back(s); };
    add(L"-L"); add(FwdPath(romDir));
    add(L"-M"); add(L"q35");
    add(L"-accel"); add(Utf8ToWide(accel));
    add(L"-cpu"); add(L"android64");
    add(L"-smp"); add(L"cores=" + std::to_wstring(smp));
    add(L"-m"); add(std::to_wstring(memMb));
    if (EnvStr("P0_MEMPATH", "") != "") {
        add(L"-mem-path"); add(FwdPath(JoinPath(runDir, L"ram.img")));
    }
    add(L"-nodefaults"); add(L"-vga"); add(L"none");
    add(L"-display"); add(L"none");
    {
        std::string gpu = "virtio-gpu-gfxstream-pci,bus=pcie.0,addr=0x8,id=vga";
        if (!EnvStr("P0_MAX_OUTPUTS", "").empty()) gpu += ",max_outputs=" + EnvStr("P0_MAX_OUTPUTS", "4");
        add(L"-device"); add(Utf8ToWide(gpu));
    }
    if (!inputDev.empty()) {
        add(L"-device"); add(Utf8ToWide(inputDev + ",bus=pcie.0,addr=0xa"));
    }
    if (official) {
        add(L"-device"); add(L"virtio-rng-pci");
        add(L"-netdev");
        add(Utf8ToWide("user,id=mynet,hostfwd=tcp:127.0.0.1:" + std::to_string(hostFwdBase) + "-" + guestIp +
                       ":5555,hostfwd=tcp:127.0.0.1:" + std::to_string(hostFwdBase - 1) + "-" + guestIp +
                       ":5554"));
        add(L"-device"); add(L"virtio-net-pci,netdev=mynet,bus=pcie.0,addr=0xc");
        if (EnvStr("P0_NO_WIFI", "") == "") {
            add(L"-device"); add(L"virtio-wifi-pci,bus=pcie.0,addr=0xd,disable-legacy=on");
        }
        add(L"-device");
        add(L"goldfish_pstore,addr=0xff018000,size=0x10000,file=" + FwdPath(JoinPath(runDir, L"pstore.bin")));
    }
    add(L"-kernel"); add(FwdPath(kernel));
    add(L"-initrd"); add(FwdPath(initrd));
    add(L"-append"); add(Utf8ToWide(app));
    if (EnvStr("P0_SERIAL_SOCKET", "") != "") {
        add(L"-chardev"); add(L"socket,id=ser0,host=127.0.0.1,port=7002,server=on,wait=off");
        add(L"-device"); add(L"isa-serial,chardev=ser0");
    } else if (loggingOn) {
        add(L"-chardev"); add(L"file,id=ser0,path=" + FwdPath(JoinPath(logDir, L"console-stream.txt")));
        add(L"-device"); add(L"isa-serial,chardev=ser0");
    } else {
        add(L"-chardev"); add(L"null,id=ser0");
        add(L"-device"); add(L"isa-serial,chardev=ser0");
    }
    if (loggingOn) {
        add(L"-chardev"); add(L"file,id=forhvc0,path=" + hvc0);
        add(L"-chardev"); add(L"file,id=forhvc1,path=" + hvc1);
    } else {
        add(L"-chardev"); add(L"null,id=forhvc0");
        add(L"-chardev"); add(L"null,id=forhvc1");
    }
    {
        std::string vs = "virtio-vsock-pci,guest-cid=77";
        if (EnvStr("P0_VSOCK_LEGACY", "") == "") vs += ",disable-legacy=on";
        add(L"-device"); add(Utf8ToWide(vs));
    }
    add(L"-device"); add(L"virtio-serial-pci,ioeventfd=off,bus=pcie.0,addr=0x9,id=vser0");
    add(L"-device"); add(L"virtconsole,chardev=forhvc0");
    add(L"-device"); add(L"virtconsole,chardev=forhvc1");
    add(L"-chardev"); add(L"null,id=modem");
    add(L"-device"); add(L"virtserialport,chardev=modem,name=modem,bus=vser0.0");
    // Fake HCI backend in C++ (no python fhci.py).
    EnsureFakeHci();
    add(L"-chardev"); add(L"socket,id=bluetooth,host=127.0.0.1,port=7001");
    add(L"-device"); add(L"virtserialport,chardev=bluetooth,name=bluetooth");
    add(L"-drive"); add(L"if=none,id=system,file=" + FwdPath(systemImg) +
                          L",read-only=on,format=raw");
    add(L"-device"); add(L"virtio-blk-pci,drive=system,modern-pio-notify=on,bus=pcie.0,addr=0x3");
    add(L"-drive"); add(L"if=none,id=cache,file=" + FwdPath(JoinPath(runDir, L"cache.img.qcow2")) +
                          L",format=qcow2,cache=unsafe,overlap-check=none,l2-cache-size=1048576");
    add(L"-device"); add(L"virtio-blk-pci,drive=cache,modern-pio-notify=on,bus=pcie.0,addr=0x4");
    add(L"-drive"); add(L"if=none,id=userdata,file=" + FwdPath(JoinPath(runDir, L"ud-userdata.qcow2")) +
                          L",format=qcow2,cache=unsafe,discard=unmap");
    add(L"-device"); add(L"virtio-blk-pci,drive=userdata,modern-pio-notify=on,bus=pcie.0,addr=0x5");
    add(L"-drive"); add(L"if=none,id=encrypt,file=" + FwdPath(JoinPath(runDir, L"encryptionkey.img")) +
                          L",format=raw");
    add(L"-device"); add(L"virtio-blk-pci,drive=encrypt,modern-pio-notify=on,bus=pcie.0,addr=0x6");
    add(L"-drive"); add(L"if=none,id=vendor,file=" + FwdPath(vendorImg) + L",read-only=on,format=raw");
    add(L"-device"); add(L"virtio-blk-pci,drive=vendor,modern-pio-notify=on,bus=pcie.0,addr=0x7");
    add(L"-monitor"); add(L"tcp:127.0.0.1:14455,server,nowait");
    add(L"-qmp"); add(L"tcp:127.0.0.1:14466,server,nowait");
    if (EnvStr("P0_MULTI_INPUT", "") != "") {
        int maxOut = EnvInt("P0_MAX_OUTPUTS", 4);
        int cnt = maxOut > 1 ? maxOut - 1 : 0;
        for (int i = 1; i <= cnt; ++i)
            add(L"-device"), add(L"virtio-multitouch-pci,serial=local:" + std::to_wstring(i));
    }
    add(L"-device"); add(L"virtio-keyboard-pci");
    if (EnvStr("P0_BALLOON", "") == "1")
        add(L"-device"), add(L"virtio-balloon-pci,free-page-reporting=on,deflate-on-oom=on");
#endif

    std::wstring cmdline = BuildCommandLine(FwdPath(exe), args);
    if (loggingOn) WriteFileAll(cmdlineLog, WideToUtf8(cmdline));
    Logf("LAUNCH native root=%s exe=%s cmdline=%s", WideToUtf8(root).c_str(), WideToUtf8(exe).c_str(),
         WideToUtf8(cmdlineLog).c_str());

    // 全局日志关闭时，QEMU stdout/stderr 重定向到 NUL，不产生 p0-s1-err/console 文件。
    std::wstring outPath = loggingOn ? JoinPath(logDir, arm ? L"qemu-out.txt" : L"p0-s1-console.txt") : L"NUL";
    std::wstring errPath = loggingOn ? JoinPath(logDir, arm ? L"qemu-err.txt" : L"p0-s1-err.txt") : L"NUL";
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    DWORD outDisp = loggingOn ? CREATE_ALWAYS : OPEN_EXISTING;
    HANDLE outH = CreateFileW(outPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              outDisp, FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE errH = CreateFileW(errPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              outDisp, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW | (outH != INVALID_HANDLE_VALUE ? STARTF_USESTDHANDLES : 0u);
    si.wShowWindow = SW_HIDE;
    if (outH != INVALID_HANDLE_VALUE) {
        si.hStdOutput = outH;
        si.hStdError = (errH != INVALID_HANDLE_VALUE) ? errH : outH;
        si.hStdInput = INVALID_HANDLE_VALUE;
    }
    PROCESS_INFORMATION pi{};
    std::wstring mut = cmdline;
    std::wstring cwd = ParentDir(exe);
    BOOL ok = CreateProcessW(nullptr, mut.data(), nullptr, nullptr,
                             outH != INVALID_HANDLE_VALUE ? TRUE : FALSE, CREATE_NO_WINDOW, nullptr,
                             cwd.empty() ? nullptr : cwd.c_str(), &si, &pi);
    if (outH != INVALID_HANDLE_VALUE) CloseHandle(outH);
    if (errH != INVALID_HANDLE_VALUE) CloseHandle(errH);
    if (!ok) {
        res.detail = L"CreateProcessW 失败 err=" + std::to_wstring(GetLastError());
        Logf("LAUNCH failed err=%lu cmd=%s", (unsigned long)GetLastError(), WideToUtf8(cmdline).c_str());
        return res;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    Logf("LAUNCH QEMU started pid=%lu", (unsigned long)pi.dwProcessId);
    res.ok = true;
    res.pid = pi.dwProcessId;
    return res;
}

}  // namespace p0