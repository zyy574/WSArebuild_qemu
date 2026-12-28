#include "engine.h"

#include <algorithm>
#include <exception>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <psapi.h>

#include "apk_error.h"
#include "browser.h"
#include "common.h"
#include "files.h"
#include "launcher.h"

namespace p0 {

/* task 2 (2026-12-15): four-screen boot (guest 0/2/3/4, gfx 0/6/7/8).
 * disp0 (launcher + SystemUI status bar/taskbar) is SHIELDED: never
 * assigned an app; the pool is the three external screens 2/3/4. */
static const int kScreens[3] = {2, 3, 4};
static bool IsManagedScreen(int disp) {
    for (int s : kScreens)
        if (s == disp) return true;
    return false;
}

/* 宿主窗口 effective DPI（PerMonitorV2）。动态取 GetDpiForWindow，失败回退 96。 */
static UINT QueryWindowDpi(HWND hwnd) {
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

/* 解析 `wm density -d N` 输出：
 *   Physical density: 160
 *   Override density: 208   （无 override 时该行不存在） */
static void ParseWmDensityOutput(const std::string& out, int& physical, int& overrideDensity) {
    physical = -1;
    overrideDensity = -1;
    auto parseAfter = [&](const char* key) -> int {
        size_t p = out.find(key);
        if (p == std::string::npos) return -1;
        p += strlen(key);
        while (p < out.size() && (out[p] == ' ' || out[p] == '\t')) ++p;
        if (p >= out.size() || !isdigit((unsigned char)out[p])) return -1;
        return atoi(out.c_str() + p);
    };
    physical = parseAfter("Physical density:");
    overrideDensity = parseAfter("Override density:");
}

/* task 1 + 本轮：所有设置持久化在 data\settings.json；env 可覆盖用于测试/部署。
 * 保留未知字段（读-改-写），避免一处设置覆盖掉另一处。 */
static std::wstring SettingsPath() { return DataDir() + L"\\settings.json"; }

static int ClampInt(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static std::string NormalizeZramAlg(const std::string& v) {
    std::string s = LowerAscii(v);
    return s == "zstd" ? "zstd" : "lz4";
}
static MemPolicy NormalizeMemPolicy(const std::string& v) {
    return LowerAscii(v) == "minimize" ? MemPolicy::Minimize : MemPolicy::Smart;
}
static const char* MemPolicyName(MemPolicy p) { return p == MemPolicy::Minimize ? "minimize" : "smart"; }

// ---------------- 完整内存回收辅助（QMP balloon + guest meminfo + host WS） ----------------
static bool MemKbFromText(const std::string& text, const char* key, long long& outKb) {
    std::string want = std::string(key) + ":";
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        std::string line = text.substr(pos, eol - pos);
        pos = eol + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        size_t b = 0;
        while (b < line.size() && (line[b] == ' ' || line[b] == '\t')) ++b;
        if (line.compare(b, want.size(), want) == 0) {
            const char* p = line.c_str() + b + want.size();
            while (*p == ' ' || *p == '\t') ++p;
            if (*p >= '0' && *p <= '9') {
                outKb = strtoll(p, nullptr, 10);
                return true;
            }
        }
    }
    return false;
}

struct GuestMemInfo {
    bool ok = false;
    double totalMb = 0, availMb = 0, cachedMb = 0, mappedMb = 0, swapTotalMb = 0;
};
static GuestMemInfo ParseGuestMemInfo(const std::string& text) {
    GuestMemInfo m;
    long long total = 0, avail = 0, cached = 0, mapped = 0, swapTotal = 0;
    bool t = MemKbFromText(text, "MemTotal", total);
    bool a = MemKbFromText(text, "MemAvailable", avail);
    bool c = MemKbFromText(text, "Cached", cached);
    bool p = MemKbFromText(text, "Mapped", mapped);
    bool sw = MemKbFromText(text, "SwapTotal", swapTotal);
    if (t && a && c && p) {
        m.ok = true;
        m.totalMb = total / 1024.0;
        m.availMb = avail / 1024.0;
        m.cachedMb = cached / 1024.0;
        m.mappedMb = mapped / 1024.0;
        m.swapTotalMb = sw ? swapTotal / 1024.0 : 0.0;
    }
    return m;
}

static bool ReadHostQemuWsMb(DWORD pid, double& wsMb) {
    if (pid == 0) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!h) h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    PROCESS_MEMORY_COUNTERS pmc{};
    pmc.cb = sizeof(pmc);
    BOOL ok = GetProcessMemoryInfo(h, &pmc, sizeof(pmc));
    CloseHandle(h);
    if (!ok) return false;
    wsMb = pmc.WorkingSetSize / 1048576.0;
    return true;
}

/* 温和层：设置 QEMU 的 ProcessMemoryPriority。这不是清空工作集，
 * 只是告诉 Windows 在系统内存压力下优先回收 QEMU 的冷页；默认 LOW。 */
static const char* MemoryPriorityName(ULONG p) {
    switch (p) {
        case MEMORY_PRIORITY_VERY_LOW: return "verylow";
        case MEMORY_PRIORITY_LOW: return "low";
        case MEMORY_PRIORITY_MEDIUM: return "medium";
        case MEMORY_PRIORITY_BELOW_NORMAL: return "below_normal";
        case MEMORY_PRIORITY_NORMAL: return "normal";
        default: return "unknown";
    }
}

static bool SetQemuMemoryPriority(DWORD pid, ULONG want, ULONG& before, ULONG& after, DWORD& lastErr) {
    before = after = 0;
    lastErr = 0;
    HANDLE h = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_INFORMATION, FALSE, pid);
    if (!h) h = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) {
        lastErr = GetLastError();
        return false;
    }
    MEMORY_PRIORITY_INFORMATION info{};
    if (GetProcessInformation(h, ProcessMemoryPriority, &info, sizeof(info))) before = info.MemoryPriority;
    info.MemoryPriority = want;
    BOOL ok = SetProcessInformation(h, ProcessMemoryPriority, &info, sizeof(info));
    if (!ok) lastErr = GetLastError();
    MEMORY_PRIORITY_INFORMATION out{};
    if (GetProcessInformation(h, ProcessMemoryPriority, &out, sizeof(out))) after = out.MemoryPriority;
    CloseHandle(h);
    return ok != FALSE;
}

/* 显式裁剪 QEMU 工作集：仅在无任何应用窗口持续一段时间后调用；
 * Windows 没有按页选择闲置页的公开 API，EmptyWorkingSet 会整进程裁剪，
 * 页面进入 Modified/压缩内存/Standby，PrivateBytes 不变。 */
static bool TrimQemuWorkingSet(DWORD pid, double& wsBefore, double& wsAfter, DWORD& lastErr) {
    wsBefore = wsAfter = -1.0;
    lastErr = 0;
    if (!ReadHostQemuWsMb(pid, wsBefore)) wsBefore = -1.0;
    HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_SET_QUOTA, FALSE, pid);
    if (!h) h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_QUOTA, FALSE, pid);
    if (!h) {
        lastErr = GetLastError();
        return false;
    }
    BOOL ok = EmptyWorkingSet(h);
    if (!ok) lastErr = GetLastError();
    CloseHandle(h);
    if (!ReadHostQemuWsMb(pid, wsAfter)) wsAfter = -1.0;
    return ok != FALSE;
}

static void ParseZramStats(const std::string& text, long long& origB, long long& comprB, long long& usedB) {
    origB = comprB = usedB = -1;
    // 找第一行至少含 3 个数字的行（mm_stat 第一行：orig compr mem_used ...）
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        std::string line = text.substr(pos, eol - pos);
        pos = eol + 1;
        long long a = -1, b = -1, c = -1;
        const char* p = line.c_str();
        while (*p == ' ' || *p == '\t') ++p;
        if (*p >= '0' && *p <= '9') {
            char* end = nullptr;
            a = strtoll(p, &end, 10);
            p = end;
            while (*p == ' ' || *p == '\t') ++p;
            if (*p >= '0' && *p <= '9') {
                b = strtoll(p, &end, 10);
                p = end;
                while (*p == ' ' || *p == '\t') ++p;
                if (*p >= '0' && *p <= '9') {
                    c = strtoll(p, &end, 10);
                    origB = a; comprB = b; usedB = c;
                    return;
                }
            }
        }
    }
}

class QmpBalloonClient {
public:
    ~QmpBalloonClient() { Close(); }
    void Close() {
        if (s_ != INVALID_SOCKET) {
            closesocket(s_);
            s_ = INVALID_SOCKET;
        }
        connected_ = false;
    }
    bool Connect(int port) {
        Close();
        NetInit();
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return false;
        DWORD timeoutMs = 2500;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeoutMs, sizeof(timeoutMs));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeoutMs, sizeof(timeoutMs));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons((u_short)port);
        a.sin_addr.s_addr = inet_addr("127.0.0.1");
        /* 非阻塞 connect + 400ms 超时：QMP 在本机回环，正常 <10ms；端口不存在时
           Windows 默认要 ~2s 才返回 WSAECONNREFUSED，会拖慢 worker 对账节拍（BUG-01 回归
           时实测 2s 阻塞把对账推后一轮）。失败快速返回，调用方记 skip 原因即可。 */
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);
        int rc = connect(s, (sockaddr*)&a, sizeof(a));
        bool connOk = (rc == 0);
        if (!connOk && WSAGetLastError() == WSAEWOULDBLOCK) {
            fd_set wf;
            FD_ZERO(&wf);
            FD_SET(s, &wf);
            timeval tv{0, 400 * 1000};
            int sel = select(0, nullptr, &wf, nullptr, &tv);
            if (sel > 0 && FD_ISSET(s, &wf)) {
                int soerr = 0;
                int sl = sizeof(soerr);
                getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&soerr, &sl);
                connOk = (soerr == 0);
            }
        }
        nb = 0;
        ioctlsocket(s, FIONBIO, &nb);
        if (!connOk) {
            closesocket(s);
            return false;
        }
        s_ = s;
        std::string line;
        if (!ReadLine(line) || line.find("QMP") == std::string::npos) {
            Close();
            return false;
        }
        if (!Cmd("qmp_capabilities", "")) {
            Close();
            return false;
        }
        connected_ = true;
        return true;
    }
    bool BalloonSetAvailableMb(double availMb) {
        if (availMb < 0) availMb = 0;
        long long bytes = (long long)(availMb * 1048576.0 + 0.5);
        char args[96];
        snprintf(args, sizeof(args), "{\"value\":%lld}", bytes);
        return Cmd("balloon", args);
    }
    bool StopVm() { return Cmd("stop", ""); }
    bool ContVm() { return Cmd("cont", ""); }
    bool QueryStatus(std::string& status) {
        status.clear();
        std::string resp;
        if (!CmdRaw("query-status", "", resp, true)) return false;
        Json j;
        if (!Json::parse(resp, j)) return false;
        const Json& r = j["return"];
        if (!r.isObj()) return false;
        status = r["status"].asStr("");
        return !status.empty();
    }
    bool QueryBalloonMb(double& availMb) {
        availMb = -1.0;
        std::string resp;
        if (!CmdRaw("query-balloon", "", resp, true)) return false;
        Json j;
        if (!Json::parse(resp, j)) return false;
        const Json& r = j["return"];
        if (!r.isObj()) return false;
        double actual = r["actual"].asNum(-1);
        if (actual < 0) return false;
        availMb = actual / 1048576.0;
        return true;
    }
    bool BalloonSetAvailableMbWait(double availMb, int timeoutMs, double& actualMb) {
        if (!BalloonSetAvailableMb(availMb)) return false;
        uint64_t end = NowMs() + (uint64_t)timeoutMs;
        actualMb = -1.0;
        do {
            if (QueryBalloonMb(actualMb) && actualMb >= 0) {
                double d = actualMb - availMb;
                if (d < 0) d = -d;
                if (d <= 8.0) return true;
            }
            Sleep(120);
        } while (NowMs() < end);
        return actualMb >= 0;
    }

private:
    SOCKET s_ = INVALID_SOCKET;
    int id_ = 0;
    bool connected_ = false;

    bool ReadLine(std::string& line) {
        line.clear();
        if (s_ == INVALID_SOCKET) return false;
        for (int i = 0; i < 65536; ++i) {
            char c = 0;
            int n = recv(s_, &c, 1, 0);
            if (n <= 0) return false;
            if (c == '\n') {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                return true;
            }
            line.push_back(c);
        }
        return false;
    }
    bool CmdRaw(const char* name, const char* argsJson, std::string& resp, bool wantResp = false) {
        if (s_ == INVALID_SOCKET) return false;
        ++id_;
        char buf[512];
        if (argsJson && *argsJson)
            snprintf(buf, sizeof(buf), "{\"execute\":\"%s\",\"arguments\":%s,\"id\":%d}\n", name, argsJson, id_);
        else
            snprintf(buf, sizeof(buf), "{\"execute\":\"%s\",\"id\":%d}\n", name, id_);
        if (!SendAll(s_, buf, strlen(buf))) return false;
        for (int lines = 0; lines < 64; ++lines) {
            if (!ReadLine(resp)) return false;
            if (resp.find("\"return\"") != std::string::npos) {
                (void)wantResp;
                return true;
            }
            if (resp.find("\"error\"") != std::string::npos) return false;
            // 忽略异步事件行（如 BALLOON_CHANGE）
        }
        return false;
    }
    bool Cmd(const char* name, const char* argsJson) {
        std::string resp;
        return CmdRaw(name, argsJson, resp, false);
    }
};

static bool LoadFreezeMaskSetting() {
    std::string env = EnvStr("P0MGR_FREEZE_MASK", "");
    if (!env.empty()) return env != "0";
    std::string s;
    if (!ReadFileAll(SettingsPath(), s)) return true;
    Json j;
    if (!Json::parse(s, j)) return true;
    return j["freezeMask"].asBool(true);
}

/* 保存单个字段到 settings.json，读-改-写保留其它字段（含 freezeMask）。 */
static void StoreSettingField(const char* key, Json value) {
    EnsureDir(DataDir());
    Json j = Json::Obj();
    std::string s;
    if (ReadFileAll(SettingsPath(), s) && Json::parse(s, j) && !j.isObj()) j = Json::Obj();
    j.set(key, std::move(value));
    WriteFileAll(SettingsPath(), j.dump());
}

static void StoreFreezeMaskSetting(bool on) { StoreSettingField("freezeMask", Json::Bool(on)); }

static VmConfig LoadVmConfig() {
    VmConfig c;
    c.fileShare = DefaultFileShareConfig();
    c.memMb = HostDefaultMemMb();
    c.cpuCores = HostDefaultCpuCores();
    c.eCores = HostDefaultECores();
#if defined(_M_ARM64)
    // 无 settings.json 时也按宿主 Vulkan 提供方给默认值：兼容包 Vulkan → 开 + shim 开；否则关。
    {
        const HostVulkanInfo vi = HostVulkan();
        c.vulkanEnabled = vi.compatible;
        c.vulkanShimEnabled = vi.compatible;
        c.vulkanIcd = WideToUtf8(DefaultVulkanIcdSelection(vi));
    }
#endif
    std::string s;
    Json j;
    if (ReadFileAll(SettingsPath(), s) && Json::parse(s, j) && j.isObj()) {
        c.memMb = j["memMb"].asInt(c.memMb);
        c.cpuCores = j["cpuCores"].asInt(c.cpuCores);
        c.eCores = j["eCores"].asInt(c.eCores);
        c.idleTimeoutSec = j["idleTimeoutSec"].asInt(c.idleTimeoutSec);
        c.dataMaxGb = j["dataMaxGb"].asInt(c.dataMaxGb);
        c.zramAlg = NormalizeZramAlg(j["zramAlg"].asStr(c.zramAlg));
        c.zramPct = j["zramPct"].asNum(c.zramPct);
        c.memPolicy = NormalizeMemPolicy(j["memPolicy"].asStr(MemPolicyName(c.memPolicy)));
        c.workingSetTrim = j["workingSetTrim"].asBool(c.workingSetTrim);
        c.smartIdleSec = j["smartIdleSec"].asInt(c.smartIdleSec);
        c.vulkanEnabled = j["vulkanEnabled"].asBool(c.vulkanEnabled);
#if defined(_M_ARM64)
        c.vulkanShimEnabled = j["vulkanShimEnabled"].asBool(c.vulkanShimEnabled);
#endif
        c.logEnabled = j["logEnabled"].asBool(c.logEnabled);
        c.browserPassThrough = j["browserPassThrough"].asBool(c.browserPassThrough);
        c.browserDebugLog = j["browserDebugLog"].asBool(c.browserDebugLog);
        c.fileShare = FileShareConfigFromJson(j["fileShare"]);
        c.densityK = j["densityK"].asNum(c.densityK);
        c.fontScaleK = j["fontScaleK"].asNum(c.fontScaleK);
        std::string rm = j["runMode"].asStr("");
        if (!rm.empty()) {
            c.runMode = (LowerAscii(rm) == "always") ? RunMode::Always : RunMode::OnDemand;
        }
        bool writeBack = false;
        /* 默认运行模式由 ondemand 改为 always：旧版安装/安装器写出的
         * settings.json 没有 runModeDefaultV2 标记，这里一次性迁移为新默认；
         * 之后用户在设置页显式选择 ondemand 会写入标记并被保留。 */
        if (!j["runModeDefaultV2"].asBool(false)) {
            c.runMode = RunMode::Always;
            j.set("runMode", Json::Str("always"));
            j.set("runModeDefaultV2", Json::Bool(true));
            writeBack = true;
        }
#if defined(_M_ARM64)
        /* 旧版 ARM64 默认 vulkanEnabled=false（Vulkan 适配挂起）。一次性迁移为按宿主 Vulkan 提供方
         * 的默认值：兼容包 Vulkan（Microsoft D3DMappingLayers / Doze）→ 开 Vulkan + 开 shim；
         * 原生 Vulkan 或未检测到 → 关。既有原生又有兼容包时按兼容包算（默认选 compat ICD）。
         * 之后用户在设置页显式选择写入 vulkanDefaultV2 被保留。 */
        {
            const HostVulkanInfo vi = HostVulkan();
            const std::string defIcd = WideToUtf8(DefaultVulkanIcdSelection(vi));
            if (!j["vulkanDefaultV2"].asBool(false)) {
                c.vulkanEnabled = vi.compatible;
                c.vulkanShimEnabled = vi.compatible;
                c.vulkanIcd = defIcd;
                j.set("vulkanEnabled", Json::Bool(c.vulkanEnabled));
                j.set("vulkanShimEnabled", Json::Bool(c.vulkanShimEnabled));
                j.set("vulkanIcd", Json::Str(c.vulkanIcd));
                j.set("vulkanDefaultV2", Json::Bool(true));
                writeBack = true;
            } else {
                std::string icd = j["vulkanIcd"].asStr("");
                bool valid = !icd.empty();
                if (icd == "compat")
                    valid = vi.compatible;
                else if (icd == "auto" || icd == "native")
                    valid = true;
                else if (valid)
                    valid = FileExists(Utf8ToWide(icd));
                if (!valid) {
                    icd = defIcd;
                    j.set("vulkanIcd", Json::Str(icd));
                    writeBack = true;
                }
                c.vulkanIcd = icd;
            }
            if (!VulkanIcdSelectionIsCompat(vi, c.vulkanIcd) && c.vulkanShimEnabled) {
                c.vulkanShimEnabled = false;
                if (!j["vulkanShimEnabled"].isNull()) {
                    j.set("vulkanShimEnabled", Json::Bool(false));
                    writeBack = true;
                }
            }
        }
#endif
        if (writeBack) WriteFileAll(SettingsPath(), j.dump());
    }
    // env 覆盖（优先级高于 settings.json），供测试/部署：
    std::string e;
    if (!(e = EnvStr("P0MGR_QEMU_MEM_MB", "")).empty()) c.memMb = atoi(e.c_str());
    if (!(e = EnvStr("P0MGR_QEMU_CPU_CORES", "")).empty()) c.cpuCores = atoi(e.c_str());
    if (!(e = EnvStr("P0MGR_QEMU_E_CORES", "")).empty()) c.eCores = atoi(e.c_str());
    if (!(e = EnvStr("P0MGR_IDLE_TIMEOUT_SEC", "")).
            empty()) c.idleTimeoutSec = atoi(e.c_str());  // 0=禁用自动关
    if (!(e = EnvStr("P0MGR_DATA_MAX_GB", "")).empty()) c.dataMaxGb = atoi(e.c_str());
    if (!(e = EnvStr("P0MGR_RUN_MODE", "")).empty())
        c.runMode = (LowerAscii(e) == "always") ? RunMode::Always : RunMode::OnDemand;
    if (!(e = EnvStr("P0MGR_ZRAM_ALG", "")).empty()) c.zramAlg = NormalizeZramAlg(e);
    if (!(e = EnvStr("P0MGR_MEM_POLICY", "")).empty()) c.memPolicy = NormalizeMemPolicy(e);
    if (!(e = EnvStr("P0MGR_WORKINGSET_TRIM", "")).empty()) c.workingSetTrim = e != "0";
    if (!(e = EnvStr("P0MGR_SMART_IDLE_SEC", "")).empty()) c.smartIdleSec = atoi(e.c_str());
    if (!(e = EnvStr("P0MGR_VULKAN", "")).empty()) {
        std::string v = LowerAscii(e);
        c.vulkanEnabled = !(v == "0" || v == "false" || v == "off" || v == "no");
    }
#if defined(_M_ARM64)
    if (!(e = EnvStr("P0MGR_VK_SHIM", "")).empty()) {
        std::string v = LowerAscii(e);
        c.vulkanShimEnabled = !(v == "0" || v == "false" || v == "off" || v == "no");
    }
    if (!(e = EnvStr("P0MGR_VK_ICD", "")).empty()) c.vulkanIcd = e;
#endif
    if (!(e = EnvStr("P0MGR_DENSITY_K", "")).empty()) c.densityK = atof(e.c_str());
    if (!(e = EnvStr("P0MGR_LOG", "")).empty()) {
        std::string v = LowerAscii(e);
        c.logEnabled = !(v == "0" || v == "false" || v == "off" || v == "no");
    }
    if (!(e = EnvStr("P0MGR_FONT_SCALE_K", "")).empty()) c.fontScaleK = atof(e.c_str());
    const HostCpuTopology topo = GetHostCpuTopology();
    const int pMax = topo.pCores > 0 ? topo.pCores : 1;
    const int eMax = topo.eCores > 0 ? topo.eCores : 0;
    c.memMb = ClampInt(c.memMb, 512, 16384);
    c.cpuCores = ClampInt(c.cpuCores, 1, pMax);
    c.eCores = ClampInt(c.eCores, 0, eMax);
    c.idleTimeoutSec = ClampInt(c.idleTimeoutSec, 0, 86400);
    c.smartIdleSec = ClampInt(c.smartIdleSec, 0, 86400);
    c.dataMaxGb = ClampInt(c.dataMaxGb, 8, 512);
    if (c.zramPct < 1.0) c.zramPct = 1.0;
    if (c.zramPct > 150.0) c.zramPct = 150.0;
    if (c.densityK < 0.5) c.densityK = 0.5;
    if (c.densityK > 2.0) c.densityK = 2.0;
    if (c.fontScaleK < 0.5) c.fontScaleK = 0.5;
    if (c.fontScaleK > 2.0) c.fontScaleK = 2.0;
    return c;
}

static void StoreVmConfig(const VmConfig& c) {
    StoreSettingField("memMb", Json::Num(c.memMb));
    StoreSettingField("cpuCores", Json::Num(c.cpuCores));
    StoreSettingField("eCores", Json::Num(c.eCores));
    StoreSettingField("idleTimeoutSec", Json::Num(c.idleTimeoutSec));
    StoreSettingField("dataMaxGb", Json::Num(c.dataMaxGb));
    StoreSettingField("runMode", Json::Str(c.runMode == RunMode::Always ? "always" : "ondemand"));
    StoreSettingField("runModeDefaultV2", Json::Bool(true));
    StoreSettingField("zramAlg", Json::Str(c.zramAlg));
    StoreSettingField("zramPct", Json::Num(c.zramPct));
    StoreSettingField("memPolicy", Json::Str(MemPolicyName(c.memPolicy)));
    StoreSettingField("workingSetTrim", Json::Bool(c.workingSetTrim));
    StoreSettingField("smartIdleSec", Json::Num(c.smartIdleSec));
    StoreSettingField("vulkanEnabled", Json::Bool(c.vulkanEnabled));
#if defined(_M_ARM64)
    StoreSettingField("vulkanShimEnabled", Json::Bool(c.vulkanShimEnabled));
    StoreSettingField("vulkanIcd", Json::Str(c.vulkanIcd));
    StoreSettingField("vulkanDefaultV2", Json::Bool(true));
#endif
    StoreSettingField("logEnabled", Json::Bool(c.logEnabled));
    StoreSettingField("browserPassThrough", Json::Bool(c.browserPassThrough));
    StoreSettingField("browserDebugLog", Json::Bool(c.browserDebugLog));
    StoreSettingField("fileShare", FileShareConfigToJson(c.fileShare));
    StoreSettingField("densityK", Json::Num(c.densityK));
    StoreSettingField("fontScaleK", Json::Num(c.fontScaleK));
}

Engine::~Engine() {
    Stop();
    if (lowMemNotify_) {
        CloseHandle(lowMemNotify_);
        lowMemNotify_ = nullptr;
    }
}

bool Engine::Start(HWND ui) {
    ui_ = ui;
    EnsureDir(DataDir());
    EnsureDir(IconDir());
    EnsureDir(SnapDir());
    freezeMask_ = LoadFreezeMaskSetting();
    vmConfig_ = LoadVmConfig();
    SetBrowserPassThrough(vmConfig_.browserPassThrough);
    SetBrowserDebugLog(vmConfig_.browserDebugLog);
    SetFileShareConfig(vmConfig_.fileShare);
    Logf("SETTINGS fileShare enabled=%d recycle=%d debug=%d roots=%zu",
         vmConfig_.fileShare.enabled ? 1 : 0, vmConfig_.fileShare.recycleBin ? 1 : 0,
         vmConfig_.fileShare.debugLog ? 1 : 0, BuildShareRoots(vmConfig_.fileShare).size());
    SetLogEnabled(vmConfig_.logEnabled);
    if (LogEnabled()) EnsureDir(LogDir());
    ApplyVmConfigAtBoot();  // 内存/CPU 写入进程环境，SpawnLauncher 冷启时继承给启动脚本
    Logf("BALLOON env=%s", EnvStr("P0_BALLOON", "(unset)").c_str());
    Logf("SETTINGS freezeMask=%d (env=%s)", freezeMask_ ? 1 : 0, EnvStr("P0MGR_FREEZE_MASK", "").c_str());
    Logf("SETTINGS vm maxMemMb=%d cpuCores=%d eCores=%d runMode=%s idleTimeoutSec=%d smartIdleSec=%d dataMaxGb=%d zramAlg=%s zramPct=%.2f memPolicy=%s workingSetTrim=%d vulkan=%d vkShim=%d densityK=%.2f fontScaleK=%.2f",
         vmConfig_.memMb, vmConfig_.cpuCores, vmConfig_.eCores, vmConfig_.runMode == RunMode::Always ? "always" : "ondemand",
         vmConfig_.idleTimeoutSec, vmConfig_.smartIdleSec, vmConfig_.dataMaxGb, vmConfig_.zramAlg.c_str(), vmConfig_.zramPct, MemPolicyName(vmConfig_.memPolicy),
         vmConfig_.workingSetTrim ? 1 : 0, vmConfig_.vulkanEnabled ? 1 : 0, vmConfig_.vulkanShimEnabled ? 1 : 0,
         vmConfig_.densityK, vmConfig_.fontScaleK);
#if defined(_M_ARM64)
    {
        const HostVulkanInfo vi = HostVulkan();
        const std::wstring icdPath = ResolveVulkanIcdPath(vi, vmConfig_.vulkanIcd);
        Logf("VULKAN host devices=%d compatDevices=%d nativeDevices=%d enumerated=%d compatible=%d native=%d "
             "icd=%s icdPath=%s shimEffective=%d",
             vi.devices, vi.compatDevices, vi.nativeDevices, vi.enumerated ? 1 : 0, vi.compatible ? 1 : 0,
             vi.native ? 1 : 0, vmConfig_.vulkanIcd.c_str(),
             icdPath.empty() ? "(auto)" : WideToUtf8(icdPath).c_str(),
             (vmConfig_.vulkanEnabled && vmConfig_.vulkanShimEnabled &&
              VulkanIcdSelectionIsCompat(vi, vmConfig_.vulkanIcd))
                 ? 1
                 : 0);
    }
#endif
    Logf("ENV launch=native-cpp serialPort=%d qmpPort=%d selfPipe=%s",
         EnvInt("P0MGR_SERIAL_PORT", 7002), EnvInt("P0MGR_QMP_PORT", 14466),
         EnvStr("P0MGR_SELF_PIPE", "(default)").c_str());

    std::string host = EnvStr("P0MGR_AGENT_HOST", "127.0.0.1");  /* via run-script hostfwd 17003 (assembly fix: slirp does not forward host->guest without hostfwd) */
    int port = EnvInt("P0MGR_AGENT_PORT", 17003);
    agent_.SetEndpoint(host, port);

    // 先画缓存，LIST 成功后覆盖（接口要求：启动先画缓存）
    {
        std::vector<CatalogApp> cached;
        if (CatalogStore::Load(cached)) {
            std::lock_guard<std::mutex> g(mu_);
            apps_ = std::move(cached);
            for (const auto& a : apps_) state_.emplace(a.pkg, AppRuntime{});
        }
    }

    stop_ = false;
    worker_ = std::thread([this] { WorkerLoop(); });
    wakeWatch_ = std::thread([this] { HostWakeWatchLoop(); });
    Enqueue(TaskKind::Startup);
    return true;
}

void Engine::Stop() {
    if (stop_.load()) return;
    /* Break any in-flight 90s Agent LIST/accept before joining the worker:
     * GUI close must exit promptly while leaving QEMU untouched. */
    agent_.RequestStop();
    /* 先入队 Shutdown 再置 stop_：保证 worker 一定能看到 Shutdown 任务并执行退出卸载。 */
    Enqueue(TaskKind::Shutdown);
    stop_.store(true);
    qcv_.notify_all();
    if (worker_.joinable()) worker_.join();
    if (wakeWatch_.joinable()) wakeWatch_.join();
    serial_.Close();
    ctl_.Close();
}

static bool SameCatalog(const std::vector<CatalogApp>& a, const std::vector<CatalogApp>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].pkg != b[i].pkg || a[i].label != b[i].label ||
            a[i].component != b[i].component || a[i].iconPng != b[i].iconPng)
            return false;
    }
    return true;
}

void Engine::Enqueue(TaskKind k, const std::string& arg) {
    {
        std::lock_guard<std::mutex> g(qmu_);
        /* Coalesce duplicate launches (§35): impatient extra clicks on a
         * frozen frame (or double-clicks in the grid) used to enqueue
         * whole extra start attempts behind the first, each able to burn
         * seconds on a failing swap-out -- the queue saturated and the
         * manager appeared frozen. One pending launch per pkg is enough;
         * once it lands, the next click takes the cheap show-only path. */
        if (k == TaskKind::Launch) {
            for (const auto& t : q_)
                if (t.kind == TaskKind::Launch && t.arg == arg) return;
        }
        /* Coalesce catalog refreshes: rapid clicks while one is in flight
         * leave at most one pending trailing refresh; a forced request
         * upgrades an already-queued normal refresh. */
        if (k == TaskKind::Refresh) {
            for (auto& t : q_) {
                if (t.kind == TaskKind::Refresh) {
                    if (arg == "1") t.arg = "1";
                    return;
                }
            }
        }
        /* Coalesce density reapply requests: at most one pending; it reads the
         * latest hostDpi_ / frame DPI when it actually runs. */
        if (k == TaskKind::ApplyDensity) {
            for (const auto& t : q_)
                if (t.kind == TaskKind::ApplyDensity) return;
        }
        q_.push_back(Task{k, arg});
    }
    qcv_.notify_all();
}

void Engine::PostLaunch(const std::string& pkg) {
    if (exiting_) {
        Logf("LAUNCH ignored pkg=%s (exit in progress)", pkg.c_str());
        return;
    }
    /* While the instance is not ready yet, every opened app gets its own
     * cold-boot loading window (the first via P0_LOADING_* env, all later
     * ones via p0ctl LOADING_APP from the worker). */
    if (!pkg.empty() && !ready_.load() && HasApp(pkg)) {
        std::lock_guard<std::mutex> g(pendingLoadingMu_);
        if (std::find(pendingLoading_.begin(), pendingLoading_.end(), pkg) == pendingLoading_.end())
            pendingLoading_.push_back(pkg);
    }
    Enqueue(TaskKind::Launch, pkg);
}
void Engine::PostClose(const std::string& pkg) { Enqueue(TaskKind::Close, pkg); }
void Engine::PostRefreshCatalog(bool force) { Enqueue(TaskKind::Refresh, force ? "1" : ""); }
void Engine::PostInstallApk(const std::wstring& apkPath) {
    {
        std::lock_guard<std::mutex> g(mu_);
        install_ = InstallSnapshot{};
        install_.state = InstallState::Running;
        install_.apkPath = WideToUtf8(apkPath);
        install_.progress = -1.0f;
        install_.statusLine = "正在准备安装…";
        install_.output = "正在准备安装…\nAPK：" + install_.apkPath + "\n";
    }
    if (ui_) PostMessageW(ui_, WM_P0_INSTALL, 0, 0);
    Enqueue(TaskKind::InstallApk, WideToUtf8(apkPath));
}
std::wstring Engine::ConsumeInfo() {
    std::lock_guard<std::mutex> g(mu_);
    std::wstring s = lastInfo_;
    lastInfo_.clear();
    return s;
}
void Engine::PostStartInstance() { Enqueue(TaskKind::StartInstance); }
void Engine::PostStopInstance() {
    stopping_ = true;
    Enqueue(TaskKind::StopInstance);
    ArmStopWatchdog("user");
}
void Engine::PostRestartInstance() {
    /* 重启 = 直接复用“停止实例 + 启动实例”两步；重启标记跨越两步，
     * 让 UI 全程显示“正在重启”转圈并阻止重复点击。 */
    restarting_ = true;
    LogLine("INSTANCE restart requested: queue stop then start");
    Enqueue(TaskKind::StopInstance, "restart");
    Enqueue(TaskKind::StartInstance);
    ArmStopWatchdog("restart");
}
void Engine::PostSetFreezeMask(bool on) { Enqueue(TaskKind::SetFreezeMask, on ? "1" : "0"); }

void Engine::PostSetVmConfig(const VmConfig& c) {
    // 参数规范化（与 LoadVmConfig 一致），避免 UI 传入越界值进入启动脚本
    VmConfig n = c;
    const HostCpuTopology topo = GetHostCpuTopology();
    const int pMax = topo.pCores > 0 ? topo.pCores : 1;
    const int eMax = topo.eCores > 0 ? topo.eCores : 0;
    n.memMb = ClampInt(n.memMb, 512, 16384);
    n.cpuCores = ClampInt(n.cpuCores, 1, pMax);
    n.eCores = ClampInt(n.eCores, 0, eMax);
    n.idleTimeoutSec = ClampInt(n.idleTimeoutSec, 0, 86400);
    n.smartIdleSec = ClampInt(n.smartIdleSec, 0, 86400);
    n.dataMaxGb = ClampInt(n.dataMaxGb, 8, 512);
    n.zramAlg = NormalizeZramAlg(n.zramAlg);
    if (n.zramPct < 1.0) n.zramPct = 1.0;
    if (n.zramPct > 150.0) n.zramPct = 150.0;
    n.memPolicy = NormalizeMemPolicy(MemPolicyName(n.memPolicy));
    if (n.densityK < 0.5) n.densityK = 0.5;
    if (n.densityK > 2.0) n.densityK = 2.0;
    if (n.fontScaleK < 0.5) n.fontScaleK = 0.5;
    if (n.fontScaleK > 2.0) n.fontScaleK = 2.0;
    // 用简单文本载荷传递：maxMemMb,cpuCores,mode(0/1),idleSec,dataMaxGb,zramAlg,memPolicy,vulkan,densityK,fontScaleK,eCores,workingSetTrim,smartIdleSec,zramPct,logEnabled,browserPassThrough,browserDebugLog,vulkanShim
    char buf[256];
    snprintf(buf, sizeof(buf), "%d,%d,%d,%d,%d,%s,%s,%d,%.4f,%.4f,%d,%d,%d,%.3f,%d,%d,%d,%d", n.memMb, n.cpuCores,
             n.runMode == RunMode::Always ? 1 : 0, n.idleTimeoutSec, n.dataMaxGb,
             n.zramAlg.c_str(), MemPolicyName(n.memPolicy), n.vulkanEnabled ? 1 : 0,
             n.densityK, n.fontScaleK, n.eCores, n.workingSetTrim ? 1 : 0, n.smartIdleSec, n.zramPct,
             n.logEnabled ? 1 : 0, n.browserPassThrough ? 1 : 0, n.browserDebugLog ? 1 : 0,
             n.vulkanShimEnabled ? 1 : 0);
    std::string fspayload = buf;
    fspayload += "|";
    fspayload += FileShareConfigToJson(n.fileShare).dump();
    fspayload += "|";
    fspayload += n.vulkanIcd;
    Enqueue(TaskKind::SetVmConfig, fspayload);
}

void Engine::SetHostDpi(int dpi) {
    if (dpi < 72 || dpi > 960) return;
    int old = hostDpi_.exchange(dpi);
    if (old == dpi) return;
    Logf("HOSTDPI dpi=%d scale=%.3f (was %d)", dpi, dpi / 96.0, old);
    if (worker_.joinable()) Enqueue(TaskKind::ApplyDensity);
}

VmConfig Engine::GetVmConfig() const {
    std::lock_guard<std::mutex> g(mu_);
    return vmConfig_;
}

void Engine::ApplyVmConfigAtBoot() {
    // 内存/CPU 由 QEMU 启动脚本读取环境注入；此处把当前配置写入进程环境，
    // SpawnLauncher 的 CreateProcess 会让子进程继承（随后恢复，避免影响其它子进程）。
    VmConfig c = GetVmConfig();
    char buf[32];
    // 用 P0_QEMU_* 前缀：launch-36-s3f.ps1 会清理 P0_SMP_CORES，但不会碰这两个，
    // 故能可靠地从管理器继承到 run-p0 脚本（run 脚本同时兼容旧的 P0_SMP_CORES）。
    snprintf(buf, sizeof(buf), "%d", c.memMb);
    SetEnvironmentVariableW(L"P0_QEMU_MEM_MB", Utf8ToWide(buf).c_str());
    SetEnvironmentVariableW(L"P0_BALLOON_MAX_MB", Utf8ToWide(buf).c_str());
    snprintf(buf, sizeof(buf), "%d", c.cpuCores + c.eCores);
    SetEnvironmentVariableW(L"P0_QEMU_SMP_CORES", Utf8ToWide(buf).c_str());
    snprintf(buf, sizeof(buf), "%d", c.cpuCores);
    SetEnvironmentVariableW(L"P0_QEMU_CPU_P_CORES", Utf8ToWide(buf).c_str());
    snprintf(buf, sizeof(buf), "%d", c.eCores);
    SetEnvironmentVariableW(L"P0_QEMU_CPU_E_CORES", Utf8ToWide(buf).c_str());
    snprintf(buf, sizeof(buf), "%d", c.dataMaxGb);
    SetEnvironmentVariableW(L"P0_DATA_MAX_GB", Utf8ToWide(buf).c_str());
    SetEnvironmentVariableW(L"P0_ZRAM_ALG", Utf8ToWide(c.zramAlg).c_str());
    SetEnvironmentVariableW(L"P0_MEM_POLICY", Utf8ToWide(MemPolicyName(c.memPolicy)).c_str());
    SetEnvironmentVariableW(L"P0_GFX_VULKAN", c.vulkanEnabled ? L"1" : L"0");
#if defined(_M_ARM64)
    // 兼容包 Vulkan（Doze）兼容修复：仅当 Vulkan 开启、配置开启 shim 且当前选择的 ICD 为兼容包时生效；
    // 选择原生 Vulkan ICD（或原生 Vulkan 不需要 shim）时始终为 0。
    const HostVulkanInfo& vkHost = HostVulkan();
    const bool vkShimOn =
        c.vulkanEnabled && c.vulkanShimEnabled && VulkanIcdSelectionIsCompat(vkHost, c.vulkanIcd);
    SetEnvironmentVariableW(L"P0_VK_YCBCR_SHIM", vkShimOn ? L"1" : L"0");
    // 选中的 Vulkan ICD JSON（launcher 写入 VK_DRIVER_FILES/VK_ICD_FILENAMES 仅给 QEMU 子进程）；
    // 空 = 不强制，交给系统 Vulkan loader 自动选择。
    const std::wstring vkIcdPath = ResolveVulkanIcdPath(vkHost, c.vulkanIcd);
    if (vkIcdPath.empty())
        SetEnvironmentVariableW(L"P0_VK_ICD_PATH", nullptr);
    else
        SetEnvironmentVariableW(L"P0_VK_ICD_PATH", vkIcdPath.c_str());
#else
    // x64 保持原样：不提供 shim/ICD 选择，清掉任何父进程残留，避免误启用。
    SetEnvironmentVariableW(L"P0_VK_YCBCR_SHIM", nullptr);
    SetEnvironmentVariableW(L"P0_VK_ICD_PATH", nullptr);
#endif
    /* 内存优化（virtio-balloon / free-page-reporting）：ARM64 与 x64 均默认开启
       （2026-12-23 用户要求 x64 与 ARM 保持一致；否则普通启动路径下 FPR/RECLAIM
       都会因 balloon 缺失跳过，关窗回收名存实亡）。这里清掉父进程残留的
       P0_BALLOON，再按默认/显式覆盖注入；P0MGR_BALLOON=0 可为 x64 恢复关闭，
       避免外部环境意外影响冷启。FPR / RECLAIM 仍会先探测 QMP balloon 并记录 skip 原因。 */
    const char* balloonDefault = "1";
    if (EnvStr("P0MGR_BALLOON", balloonDefault) == "1") {
        SetEnvironmentVariableW(L"P0_BALLOON", L"1");
    } else {
        SetEnvironmentVariableW(L"P0_BALLOON", nullptr);
    }
}

InstanceSnapshot Engine::GetInstanceSnapshot() {
    InstanceSnapshot s;
    {
        std::lock_guard<std::mutex> g(mu_);
        s.state = instState_;
        s.qemuPid = qemuPid_;
        s.sinceMs = instSinceMs_;
        s.stopping = stopping_;
        s.restarting = restarting_;
        for (const auto& kv : owner_) {
            auto it = state_.find(kv.second);
            if (it == state_.end() || it->second.st != RunState::Live) continue;
            std::string label = kv.second;
            for (const auto& a : apps_)
                if (a.pkg == kv.second) { label = a.label.empty() ? kv.second : a.label; break; }
            s.screens[kv.first] = label;
        }
    }
    s.pidAlive = (s.qemuPid != 0) && IsPidAlive(s.qemuPid);
    // pid 已知且已退出时即时呈现为已停止（worker 随后会做正式收尾）
    if (s.qemuPid != 0 && !s.pidAlive && s.state != InstanceState::Starting) s.state = InstanceState::Stopped;
    if (ready_) s.state = InstanceState::Ready;
    return s;
}

void Engine::NoteQemuPid(DWORD pid) {
    if (pid == 0) return;
    if (qemuPid_ != pid) {
        qemuPid_ = pid;
        instSinceMs_ = NowMs();
        qemuMemPrioPid_ = 0;
        qemuMemPrioValue_ = 0;
    }
}

void Engine::ApplyQemuMemoryPriority(const char* reason) {
    if (qemuPid_ == 0 || !IsPidAlive(qemuPid_)) {
        Logf("MEMPRI skip reason=%s qemu_unavailable", reason);
        return;
    }
    std::string raw = LowerAscii(EnvStr("P0MGR_MEMORY_PRIORITY", "low"));
    if (raw == "0" || raw == "off" || raw == "none" || raw == "disable" || raw == "disabled") {
        Logf("MEMPRI skip reason=%s disabled", reason);
        return;
    }
    ULONG want = MEMORY_PRIORITY_LOW;
    const char* mode = "low";
    if (raw == "verylow" || raw == "very_low" || raw == "1") {
        want = MEMORY_PRIORITY_VERY_LOW;
        mode = "verylow";
    } else if (raw == "normal" || raw == "5") {
        want = MEMORY_PRIORITY_NORMAL;
        mode = "normal";
    } else if (raw == "below_normal" || raw == "belownormal" || raw == "4") {
        want = MEMORY_PRIORITY_BELOW_NORMAL;
        mode = "below_normal";
    }
    if (qemuMemPrioPid_ == qemuPid_ && qemuMemPrioValue_ == want) return;
    ULONG before = 0, after = 0;
    DWORD err = 0;
    bool ok = SetQemuMemoryPriority(qemuPid_, want, before, after, err);
    Logf("MEMPRI %s reason=%s pid=%lu desired=%s(%lu) before=%s(%lu) after=%s(%lu) err=%lu",
         ok ? "run" : "fail", reason, (unsigned long)qemuPid_, mode, (unsigned long)want,
         MemoryPriorityName(before), (unsigned long)before,
         MemoryPriorityName(after), (unsigned long)after, (unsigned long)err);
    if (ok) {
        qemuMemPrioPid_ = qemuPid_;
        qemuMemPrioValue_ = want;
    }
}

void Engine::CloseLinks() {
    CancelDropCache("close-links");
    serial_.Close();
    ctl_.Close();
    agent_.Close();
    helper_.Close();
    helperUsable_ = false;
    rotsCache_.clear();
    lastSentRot_.clear();
    rotsSource_ = false;
}

void Engine::ClearAppStates() {
    std::vector<std::string> pkgs;
    {
        std::lock_guard<std::mutex> g(mu_);
        for (const auto& kv : state_) pkgs.push_back(kv.first);
        for (const auto& kv : snaps_) DeleteFileIfExists(kv.second.bmpPath);
        snaps_.clear();
        owner_.clear();
        lru_.clear();
        dispPowerOn_.clear();  /* guest restarted: displays power up ON by default */
        winMin_.clear();
        compatApplied_.clear();
        h3GuestSize_.clear();
        fixedOrientationActive_ = false;
        for (auto& kv : state_) kv.second = AppRuntime{};
    }
    for (const auto& p : pkgs) Logf("STATE pkg=%s state=NotRunning disp=-1 (instance gone)", p.c_str());
    if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
}

void Engine::OnInstanceLost(const char* reason) {
    Logf("INSTANCE lost: %s pid=%lu", reason, (unsigned long)qemuPid_);
    CloseLinks();
    ready_ = false;
    instState_ = InstanceState::Stopped;
    qemuPid_ = 0;
    instSinceMs_ = 0;
    qemuMemPrioPid_ = 0;
    qemuMemPrioValue_ = 0;
    bootReclaimPending_ = false;
    noWindowSinceMs_ = 0;
    idleReclaimDone_ = false;
    vmPaused_ = false;
    ClearAppStates();
    if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
}

std::vector<CatalogApp> Engine::Apps() {
    std::lock_guard<std::mutex> g(mu_);
    return apps_;
}
AppRuntime Engine::StateOf(const std::string& pkg) {
    std::lock_guard<std::mutex> g(mu_);
    auto it = state_.find(pkg);
    return it == state_.end() ? AppRuntime{} : it->second;
}
std::vector<SnapshotInfo> Engine::Snapshots() {
    std::lock_guard<std::mutex> g(mu_);
    std::vector<SnapshotInfo> v;
    for (auto& kv : snaps_) v.push_back(kv.second);
    return v;
}
bool Engine::HasApp(const std::string& pkg) {
    std::lock_guard<std::mutex> g(mu_);
    return state_.count(pkg) > 0;
}
std::string Engine::TitleOf(const std::string& pkg) {
    std::lock_guard<std::mutex> g(mu_);
    for (auto& a : apps_)
        if (a.pkg == pkg) return a.label;
    return pkg;
}
std::wstring Engine::IcoOf(const std::string& pkg) { return CatalogStore::IcoPath(pkg); }

std::wstring Engine::ConsumeError() {
    std::lock_guard<std::mutex> g(mu_);
    std::wstring e = lastError_;
    lastError_.clear();
    return e;
}

InstallSnapshot Engine::GetInstallSnapshot() {
    std::lock_guard<std::mutex> g(mu_);
    return install_;
}

void Engine::SetState(const std::string& pkg, RunState st, int disp) {
    {
        std::lock_guard<std::mutex> g(mu_);
        state_[pkg] = AppRuntime{st, disp};
        if (st == RunState::NotRunning) {
            for (auto it = owner_.begin(); it != owner_.end();) {
                if (it->second == pkg)
                    it = owner_.erase(it);
                else
                    ++it;
            }
        } else if (disp >= 0) {
            for (auto it = owner_.begin(); it != owner_.end();) {
                if (it->first != disp && it->second == pkg)
                    it = owner_.erase(it);
                else
                    ++it;
            }
            owner_[disp] = pkg;
            lru_[disp] = NowMs();
        }
        if (st == RunState::Snapshot) {
            SnapshotInfo si;
            si.pkg = pkg;
            si.disp = disp;
            si.label = pkg;
            for (auto& a : apps_)
                if (a.pkg == pkg) si.label = a.label;
            si.bmpPath = SnapDir() + L"\\" + Utf8ToWide(pkg) + L".bmp";
            si.icoPath = CatalogStore::IcoPath(pkg);
            snaps_[pkg] = si;
        } else {
            snaps_.erase(pkg);
        }
    }
    static const char* kName[] = {"NotRunning", "Live", "Snapshot"};
    Logf("STATE pkg=%s state=%s disp=%d", pkg.c_str(), kName[(int)st], disp);
    if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
}

static int64_t EngineProcessCpuMs() {
    FILETIME c, e, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return -1;
    uint64_t ticks = (((uint64_t)k.dwHighDateTime << 32) | k.dwLowDateTime) +
                     (((uint64_t)u.dwHighDateTime << 32) | u.dwLowDateTime);
    return (int64_t)(ticks / 10000ULL);
}

static long long EngineHostWallEpochMs() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t ticks = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (long long)((ticks - 116444736000000000ULL) / 10000ULL);
}

void Engine::DetectHostWake() {
    uint64_t wakeMs = hostWakeDetectedMs_.exchange(0);
    if (!wakeMs || !ready_) return;
    wallSyncPending_ = true;
    wallSyncTries_ = 0;
    wallSyncNextTryMs_ = wakeMs + 1500;
}

/* 独立唤醒看门狗：不依赖 worker 当前在等队列还是卡在串口任务里。
 * 宿主睡眠时整个进程冻结，本线程的 500ms 采样间隔在恢复后会变成
 * 一个很大的 gap；进程 CPU 时间几乎不涨即可确认是宿主睡眠。 */
void Engine::HostWakeWatchLoop() {
    uint64_t last = NowMs();
    int64_t lastCpu = EngineProcessCpuMs();
    while (!stop_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        uint64_t now = NowMs();
        int64_t cpu = EngineProcessCpuMs();
        uint64_t gap = now - last;
        int64_t cpuDelta = (cpu >= 0 && lastCpu >= 0) ? cpu - lastCpu : -1;
        last = now;
        lastCpu = cpu;
        if (ready_ && gap >= 5000 && cpuDelta >= 0 && cpuDelta * 2 < (int64_t)gap) {
            Logf("HOSTWAKE gap_ms=%llu cpu_delta_ms=%lld; guest wall-clock sync scheduled",
                 (unsigned long long)gap, (long long)cpuDelta);
            hostWakeDetectedMs_.store(now);
        }
    }
}

void Engine::MaybeSyncGuestWallTime() {
    if (!wallSyncPending_ || !ready_ || !startupDone_ || vmPaused_ || stopping_ || restarting_) return;
    uint64_t now = NowMs();
    if (now < wallSyncNextTryMs_) return;
    long long epochMs = EngineHostWallEpochMs();
    bool ok = false;
    std::string resp;
    if (helperUsable_ && helper_.SetTime(epochMs, resp, 5000)) {
        ok = true;
    } else if (!helperUsable_) {
        /* AmHelper 不在（例如旧实例/禁用）时退回串口 root date；只改墙钟。 */
        std::string cmd = SuPrefix() + " /system/bin/date -s @" +
                          std::to_string(epochMs / 1000LL);
        std::string out = serial_.Run(cmd, 8000, false, 100);
        ok = out.find("date") != std::string::npos || out.find("Mon") != std::string::npos ||
             out.find("Tue") != std::string::npos || out.find("Wed") != std::string::npos ||
             out.find("Thu") != std::string::npos || out.find("Fri") != std::string::npos ||
             out.find("Sat") != std::string::npos || out.find("Sun") != std::string::npos;
        Logf("WALLTIME serial fallback epoch=%lld ok=%d out=[%s]", epochMs, ok ? 1 : 0,
             out.substr(0, 180).c_str());
    }
    if (ok) {
        wallSyncPending_ = false;
        wallSyncTries_ = 0;
        Logf("WALLTIME guest wall clock synced epoch_ms=%lld", epochMs);
    } else if (++wallSyncTries_ >= 3) {
        wallSyncPending_ = false;
        Logf("WALLTIME guest wall clock sync failed after %d tries (wall_stale)", wallSyncTries_);
    } else {
        wallSyncNextTryMs_ = now + 3000;
        Logf("WALLTIME sync retry %d/3 in 3s", wallSyncTries_ + 1);
    }
}

/* 文件共享 p0fsd：对 5 个预设挂载点逐项 `--unmount`（清残留 / 退出链路恢复本地目录）。
 * 在 init mount namespace 里 umount2(MNT_DETACH)，失败忽略；超时短不阻塞退出。 */
static void ShareFsdUnmountAll(SerialConsole& serial, const std::string& su, int timeoutMs) {
    std::string paths;
    for (size_t i = 0; i < SharePresetCount(); ++i) {
        if (!paths.empty()) paths += " ";
        paths += SharePresetAt(i).guestPath;
    }
    std::string script = "if [ -x /data/local/tmp/p0fsd ]; then for p in " + paths +
                         "; do /data/local/tmp/p0fsd --unmount \\$p >/dev/null 2>&1; done; "
                         "for pid in \\$(pidof p0fsd 2>/dev/null); do kill -9 \\$pid >/dev/null 2>&1; done; fi; true";
    serial.Run(su + " sh -c \"" + script + "\"", timeoutMs, false, 0);
}

void Engine::WorkerLoop() {
    LogLine("WORKER start");
    /* 注意：不能写 while(!stop_)。Engine::Stop() 先置 stop_ 再 Enqueue(Shutdown)，
     * 那样队列里的 Shutdown 任务永远得不到执行，p0fsd 挂载就不会在退出时撤掉。
     * 现在 stop_ 只用来停止后台对账/定时工作；退出靠处理到 Shutdown 任务 break。 */
    for (;;) {
        const bool stoppingNow = stop_.load();
        if (!stoppingNow) {
            if (!vmPaused_) {
                MaybeRunScheduledDropCache();
                MaybeMemoryPolicyTriggers();
                /* MaybeMemoryPolicyTriggers 可能在无窗口回收完成后刚把 VM 暂停，
                 * 不能让本轮紧接着的 data resize 再对 paused guest 发串口命令。 */
                if (!vmPaused_) MaybeResizeData();
            }
            DetectHostWake();
        }
        Task t{TaskKind::Reconcile, ""};
        bool got = false;
        {
            std::unique_lock<std::mutex> lk(qmu_);
            const bool fastRot = rotWatchUntilMs_ && NowMs() < rotWatchUntilMs_;
            if (q_.empty()) qcv_.wait_for(lk, std::chrono::milliseconds(fastRot ? 100 : 400));
            if (!q_.empty()) {
                t = q_.front();
                q_.pop_front();
                got = true;
            }
        }
        if (got) {
            if (t.kind == TaskKind::Shutdown) {
                /* 退出链路：撤掉 p0fsd 挂载，恢复 guest 本地目录（串口不可达就留给下次 attach 的 --unmount）。 */
                if (ready_ && serial_.alive()) {
                    LogLine("SHARE fsd unmount on exit");
                    ShareFsdUnmountAll(serial_, SuPrefix(), 3000);
                }
                break;
            }
            try {
                Handle(t);
            } catch (const std::exception& e) {
                Logf("WORKER exception: %s", e.what());
            }
        } else {
            if (stoppingNow) break;
            if (ready_ && startupDone_ && rotWatchUntilMs_ && !vmPaused_) PollRotationWatch();
            if (startupDone_ && instState_ == InstanceState::Stopped && qemuPid_ == 0 &&
                NowMs() - lastAttachTryMs_ >= 5000) {
                // 外部拉起的实例（手动跑启动脚本）出现时收养：发现 pid → Running → attach
                lastAttachTryMs_ = NowMs();
                auto pids = FindQemuPids();
                if (!pids.empty()) {
                    NoteQemuPid(pids[0]);
                    instState_ = InstanceState::Running;
                    Logf("INSTANCE external detected pid=%lu (adopting)", (unsigned long)qemuPid_);
                    if (AttachAll()) instState_ = InstanceState::Ready;
                    if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
                }
            } else if (startupDone_ && qemuPid_ != 0 && !IsPidAlive(qemuPid_)) {
                // QEMU 进程没了（外部关窗/崩溃）：收尾到 Stopped，不再对死串口空转
                OnInstanceLost("qemu process exited");
            } else if (startupDone_ && !ready_ && instState_ == InstanceState::Running &&
                       NowMs() - lastAttachTryMs_ >= 10000) {
                // 实例在跑但还没连上（如开机途中）：周期重试 attach
                lastAttachTryMs_ = NowMs();
                LogLine("INSTANCE retry attach (running but not ready)");
                if (AttachAll()) instState_ = InstanceState::Ready;
            } else if (ready_ && startupDone_ && NowMs() - lastReconMs_ >= 2000) {
                // 定时对账（2s，且不在用户命令期间）；QMP 暂停期间跳过 guest 对账，但仍保留空闲自动关实例计时。
                lastReconMs_ = NowMs();
                if (!vmPaused_ && Reconcile()) lastReconMs_ = NowMs();
                // 按需模式空闲自动关实例：所有受管屏都没有 Live/Snapshot 应用视为“无窗口”。
                // Always 模式与 idleTimeoutSec=0 均禁用。冷启/启动命令在飞行中不计时。
                VmConfig vc = GetVmConfig();
                if (ready_ && !stopping_ && !restarting_ && launching_.empty() && vc.runMode == RunMode::OnDemand &&
                    vc.idleTimeoutSec > 0) {
                    bool anyWindow = false;
                    {
                        std::lock_guard<std::mutex> g(mu_);
                        for (const auto& kv : state_) {
                            if (kv.second.st != RunState::NotRunning) { anyWindow = true; break; }
                        }
                    }
                    if (anyWindow) {
                        idleSinceMs_ = 0;
                    } else {
                        if (idleSinceMs_ == 0) {
                            idleSinceMs_ = NowMs();
                            Logf("IDLE start timeout=%ds (no app windows)", vc.idleTimeoutSec);
                        } else if (NowMs() - idleSinceMs_ >= (uint64_t)vc.idleTimeoutSec * 1000) {
                            Logf("IDLE timeout reached (%ds); auto-stopping instance", vc.idleTimeoutSec);
                            idleSinceMs_ = 0;
                            StopQemu("idle-timeout", 15000);
                        }
                    }
                } else {
                    idleSinceMs_ = 0;
                }
            }
        }
        MaybeSyncGuestWallTime();
    }
    LogLine("WORKER exit");
}

void Engine::Handle(const Task& t) {
    switch (t.kind) {
        case TaskKind::Startup:
            if (!Startup()) {
                LogLine("STARTUP failed");
                if (ui_) PostMessageW(ui_, WM_P0_ERROR, 0, 0);
            }
            startupDone_ = true;
            break;
        case TaskKind::Launch:
            if (exiting_) {
                Logf("LAUNCH dropped pkg=%s (exit in progress)", t.arg.c_str());
                break;
            }
            if (vmPaused_ && !ResumeVm("launch")) {
                Logf("LAUNCH dropped pkg=%s (vm resume failed)", t.arg.c_str());
                break;
            }
            /* 新的启动请求到来时，取消尚未执行的关窗 drop_caches/回收计时，
             * 避免“关 A 后马上开 B”时迟到的 close-minimize 回收拖住 B。 */
            CancelDropCache("launch");
            /* §37 in-flight guard: Enqueue dedup only sees queued tasks;
             * a second click while the first launch is executing used
             * to run a whole duplicate (show-only after, but it also
             * re-activated and churned). Drop duplicates here. */
            if (!launching_.insert(t.arg).second) {
                Logf("LAUNCH duplicate dropped pkg=%s（已在启动中）", t.arg.c_str());
                break;
            }
            DoLaunch(t.arg);
            launching_.erase(t.arg);
            break;
        case TaskKind::Close:
            if (vmPaused_ && !ResumeVm("close")) {
                Logf("CLOSE dropped pkg=%s (vm resume failed)", t.arg.c_str());
                break;
            }
            DoClose(t.arg, "user");
            break;
        case TaskKind::StartInstance:
            if (exiting_) {
                LogLine("INSTANCE start dropped (exit in progress)");
                break;
            }
            if (ready_) {
                if (vmPaused_) {
                    if (ResumeVm("start")) {
                        LogLine("INSTANCE start requested: resumed paused vm");
                    } else {
                        LogLine("INSTANCE start failed: resume paused vm failed");
                        if (ui_) PostMessageW(ui_, WM_P0_ERROR, 0, 0);
                        break;
                    }
                } else {
                    LogLine("INSTANCE start requested but already ready");
                }
            } else if (!EnsureInstance()) {
                LogLine("INSTANCE start failed");
                if (ui_) PostMessageW(ui_, WM_P0_ERROR, 0, 0);
            }
            if (restarting_.exchange(false)) LogLine("INSTANCE restart finished (stop + start)");
            if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
            break;
        case TaskKind::StopInstance: {
            const char* reason = t.arg.empty() ? "user" : t.arg.c_str();
            /* 宿主关机走 WM_ENDSESSION 的 30s 窗口：串口宽限缩短到 6s，
             * 给 QMP quit(5s)+Terminate(5s) 及收尾留足余量；普通停止维持 10s。 */
            const int graceMs = (t.arg == "host-exit") ? 6000 : 10000;
            StopQemu(reason, graceMs);
            {
                std::lock_guard<std::mutex> lk(exitMu_);
                exitStopDone_ = true;
            }
            exitCv_.notify_all();
            break;
        }
        case TaskKind::SetFreezeMask: {
            bool on = (t.arg == "1");
            freezeMask_ = on;
            StoreFreezeMaskSetting(on);
            bool pushed = false;
            if (ready_) pushed = ctl_.SetFreezeMask(on);
            Logf("SETTINGS freezeMask=%d persisted=1 pushed=%d", on ? 1 : 0, pushed ? 1 : 0);
            if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
            break;
        }
        case TaskKind::SetVmConfig: {
            VmConfig n = GetVmConfig();
            int mode = 0, vk = n.vulkanEnabled ? 1 : 0, ec = n.eCores;
            int wt = n.workingSetTrim ? 1 : 0, si = n.smartIdleSec, lg = n.logEnabled ? 1 : 0;
            int bp = n.browserPassThrough ? 1 : 0, bd = n.browserDebugLog ? 1 : 0;
            int vksh = n.vulkanShimEnabled ? 1 : 0;
            double dk = n.densityK, fk = n.fontScaleK, zp = n.zramPct;
            char alg[16] = {0}, pol[16] = {0};
            int got = sscanf_s(t.arg.c_str(), "%d,%d,%d,%d,%d,%15[^,],%15[^,],%d,%lf,%lf,%d,%d,%d,%lf,%d,%d,%d,%d",
                               &n.memMb, &n.cpuCores, &mode, &n.idleTimeoutSec, &n.dataMaxGb,
                               alg, (unsigned)sizeof(alg), pol, (unsigned)sizeof(pol), &vk, &dk, &fk, &ec, &wt, &si, &zp, &lg, &bp, &bd, &vksh);
            if (got >= 5) {
                n.runMode = mode == 1 ? RunMode::Always : RunMode::OnDemand;
                if (got >= 6) n.zramAlg = NormalizeZramAlg(alg);
                if (got >= 7) n.memPolicy = NormalizeMemPolicy(pol);
                if (got >= 8) n.vulkanEnabled = vk != 0;
                if (got >= 9) n.densityK = dk;
                if (got >= 10) n.fontScaleK = fk;
                if (got >= 11) n.eCores = ec;
                if (got >= 12) n.workingSetTrim = wt != 0;
                if (got >= 13) n.smartIdleSec = si;
                if (got >= 14) n.zramPct = zp;
                if (got >= 15) n.logEnabled = lg != 0;
                if (got >= 16) n.browserPassThrough = bp != 0;
                if (got >= 17) n.browserDebugLog = bd != 0;
                if (got >= 18) n.vulkanShimEnabled = vksh != 0;
                /* 第 19 段（第一个 '|' 之后）是 fileShare JSON，第二个 '|' 之后是 vulkanIcd；缺省保留当前值 */
                size_t bar = t.arg.find('|');
                if (bar != std::string::npos) {
                    size_t bar2 = t.arg.find('|', bar + 1);
                    std::string fsPart = (bar2 == std::string::npos)
                                             ? t.arg.substr(bar + 1)
                                             : t.arg.substr(bar + 1, bar2 - bar - 1);
                    Json fsj;
                    if (Json::parse(fsPart, fsj) && fsj.isObj())
                        n.fileShare = FileShareConfigFromJson(fsj);
                    if (bar2 != std::string::npos) n.vulkanIcd = t.arg.substr(bar2 + 1);
                }
            } else {
                n = GetVmConfig();
            }
            const HostCpuTopology topo = GetHostCpuTopology();
            const int pMax = topo.pCores > 0 ? topo.pCores : 1;
            const int eMax = topo.eCores > 0 ? topo.eCores : 0;
            n.memMb = ClampInt(n.memMb, 512, 16384);
            n.cpuCores = ClampInt(n.cpuCores, 1, pMax);
            n.eCores = ClampInt(n.eCores, 0, eMax);
            n.idleTimeoutSec = ClampInt(n.idleTimeoutSec, 0, 86400);
            n.smartIdleSec = ClampInt(n.smartIdleSec, 0, 86400);
            n.dataMaxGb = ClampInt(n.dataMaxGb, 8, 512);
            n.zramAlg = NormalizeZramAlg(n.zramAlg);
            if (n.zramPct < 1.0) n.zramPct = 1.0;
            if (n.zramPct > 150.0) n.zramPct = 150.0;
            n.memPolicy = NormalizeMemPolicy(MemPolicyName(n.memPolicy));
            if (n.densityK < 0.5) n.densityK = 0.5;
            if (n.densityK > 2.0) n.densityK = 2.0;
            if (n.fontScaleK < 0.5) n.fontScaleK = 0.5;
            if (n.fontScaleK > 2.0) n.fontScaleK = 2.0;
#if defined(_M_ARM64)
            // shim 仅对当前选中的兼容包 Vulkan 有效；原生 Vulkan / 未提供兼容包时强制关闭。
            const HostVulkanInfo& vkHost = HostVulkan();
            if (n.vulkanIcd != "compat" && n.vulkanIcd != "auto" && n.vulkanIcd != "native" &&
                (n.vulkanIcd.empty() || !FileExists(Utf8ToWide(n.vulkanIcd)))) {
                n.vulkanIcd = WideToUtf8(DefaultVulkanIcdSelection(vkHost));
            }
            if (!VulkanIcdSelectionIsCompat(vkHost, n.vulkanIcd)) n.vulkanShimEnabled = false;
#else
            n.vulkanIcd = "auto";
            n.vulkanShimEnabled = false;
#endif
            {
                std::lock_guard<std::mutex> g(mu_);
                vmConfig_ = n;
            }
            StoreVmConfig(n);
            SetBrowserPassThrough(n.browserPassThrough);
            SetBrowserDebugLog(n.browserDebugLog);
            SetFileShareConfig(n.fileShare);
            Logf("SETTINGS fileShare enabled=%d recycle=%d debug=%d roots=%zu", n.fileShare.enabled ? 1 : 0,
                 n.fileShare.recycleBin ? 1 : 0, n.fileShare.debugLog ? 1 : 0, BuildShareRoots(n.fileShare).size());
            if (n.logEnabled) {
                SetLogEnabled(true);
                EnsureDir(LogDir());
            }
            ApplyVmConfigAtBoot();  // 下次冷启继承新的内存/CPU
            idleSinceMs_ = 0;
            Logf("SETTINGS vm persisted maxMemMb=%d cpuCores=%d eCores=%d runMode=%s idleTimeoutSec=%d smartIdleSec=%d dataMaxGb=%d zramAlg=%s zramPct=%.2f memPolicy=%s workingSetTrim=%d vulkan=%d vkShim=%d vkIcd=%s densityK=%.2f fontScaleK=%.2f logEnabled=%d browserPassThrough=%d browserDebugLog=%d",
                 n.memMb, n.cpuCores, n.eCores, n.runMode == RunMode::Always ? "always" : "ondemand",
                 n.idleTimeoutSec, n.smartIdleSec, n.dataMaxGb, n.zramAlg.c_str(), n.zramPct, MemPolicyName(n.memPolicy),
                 n.workingSetTrim ? 1 : 0, n.vulkanEnabled ? 1 : 0, n.vulkanShimEnabled ? 1 : 0,
                 n.vulkanIcd.c_str(), n.densityK, n.fontScaleK, n.logEnabled ? 1 : 0,
                 n.browserPassThrough ? 1 : 0, n.browserDebugLog ? 1 : 0);
            if (!n.logEnabled) SetLogEnabled(false);
            /* 显示缩放倍率立即生效：清空缓存，已就绪则马上重算 density + font_scale。 */
            densityState_.clear();
            fontScaleState_ = FontScaleState{};
            if (ready_ && serial_.alive() && !vmPaused_) ApplyAllDisplayDensities("settings");
            else if (ready_ && vmPaused_) LogLine("SETTINGS density apply deferred (vm paused)");
            /* 切到“始终运行”且实例未起：立即拉起；切到“按需”且当前空闲：重置计时即可。 */
            if (n.runMode == RunMode::Always && !ready_ && instState_ == InstanceState::Stopped) {
                LogLine("SETTINGS runMode=always: auto-starting instance");
                if (!EnsureInstance()) LogLine("SETTINGS runMode=always: auto-start failed");
            }
            if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
            break;
        }
        case TaskKind::IdleStop:
            if (ready_ && !stopping_ && !restarting_) StopQemu("idle-timeout-explicit", 15000);
            break;
        case TaskKind::ApplyDensity:
            if (vmPaused_) {
                LogLine("APPLY_DENSITY deferred (vm paused)");
                break;
            }
            ApplyAllDisplayDensities("host-dpi");
            break;
        case TaskKind::BrowserProvision:
            BrowserProvision(t.arg);
            break;
        case TaskKind::ShareProvision:
            ShareProvision(t.arg);
            break;
        case TaskKind::InstallApk:
            if (vmPaused_ && !ResumeVm("install-apk")) {
                LogLine("INSTALL dropped (vm resume failed)");
                break;
            }
            InstallApk(t.arg);
            break;
        case TaskKind::Refresh: {
            if (!ready_) {
                // 实例没起时没有可刷的目录源；用缓存即可，不必等 agent accept 超时
                LogLine("REFRESH skipped: instance not ready (using cache)");
                if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
                break;
            }
            if (vmPaused_ && !ResumeVm("refresh")) {
                LogLine("REFRESH failed: vm resume failed");
                if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
                break;
            }
            const bool force = (t.arg == "1");
            std::vector<CatalogApp> apps;
            std::string err;
            if (agent_.List(apps, err, 90000, force)) {
                bool changed = false;
                {
                    std::lock_guard<std::mutex> g(mu_);
                    changed = !SameCatalog(apps_, apps);
                    for (auto& a : apps) state_.emplace(a.pkg, AppRuntime{});
                    if (changed) apps_ = apps;
                }
                if (changed) {
                    for (auto& a : apps) CatalogStore::WriteIcons(a.pkg, a.iconPng);
                    CatalogStore::Save(apps);
                }
                Logf("REFRESH ok apps=%zu changed=%d force=%d", apps.size(), changed ? 1 : 0,
                     force ? 1 : 0);
            } else {
                Logf("REFRESH failed err=%s", err.c_str());
            }
            if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
            break;
        }
        case TaskKind::Reconcile:
            if (!vmPaused_) Reconcile();
            break;
        case TaskKind::WindowVis: {
            /* arg = "disp|on|pkg"; on=1 restore, 0 minimize. */
            int disp = -1, on = 0;
            char pkg[256] = {0};
            if (vmPaused_) break;
            if (!ready_ || sscanf_s(t.arg.c_str(), "%d|%d|%255[^\r\n]", &disp, &on, pkg,
                                    (unsigned)sizeof(pkg)) < 2)
                break;
            if (disp != 0 && !IsManagedScreen(disp)) break;
            bool match = false;
            {
                std::lock_guard<std::mutex> g(mu_);
                auto oit = owner_.find(disp);
                if (oit != owner_.end() && (pkg[0] == 0 || oit->second == pkg)) {
                    auto sit = state_.find(oit->second);
                    match = sit != state_.end() && sit->second.st == RunState::Live && sit->second.disp == disp;
                }
            }
            if (!match) break;
            Logf("WINDOW %s disp=%d pkg=%s", on ? "RESTORED" : "MINIMIZED", disp, pkg);
            SetWindowMinimized(disp, on == 0);
            break;
        }
        case TaskKind::AppResize: {
            /* arg = "disp|w|h|pkg"; P0 H3 guest wm size + host logical override. */
            int disp = -1, w = 0, h = 0;
            char pkg[256] = {0};
            if (vmPaused_ && !ResumeVm("app-resize")) break;
            if (!ready_ || !serial_.alive() ||
                sscanf_s(t.arg.c_str(), "%d|%d|%d|%255[^\r\n]", &disp, &w, &h, pkg,
                         (unsigned)sizeof(pkg)) < 3)
                break;
            if (disp <= 0 || !IsManagedScreen(disp) || w < 240 || h < 240 || w > 4096 ||
                h > 4096)
                break;
            if (!fixedOrientationActive_) {
                /* H3 (wm size override + host logical remap) is only enabled
                 * for the fixed-orientation pool: rotation/auto-rotate uses the
                 * existing pose/rotation path, and host input H3 mapping assumes
                 * hostRot==0. Release the drag mask instead of leaving it to the
                 * 5s fallback. */
                Logf("APP_RESIZE skip H3 (fixed-orientation off) disp=%d pkg=%s", disp, pkg);
                ctl_.ResizeMaskCancel(disp, pkg);
                break;
            }
            bool stale = false;
            {
                std::lock_guard<std::mutex> g(mu_);
                auto oit = owner_.find(disp);
                if (oit != owner_.end() && pkg[0] != 0 && oit->second != pkg) {
                    Logf("APP_RESIZE skip stale disp=%d owner=%s event=%s", disp,
                         oit->second.c_str(), pkg);
                    stale = true;
                }
            }
            if (stale) {
                /* Never leave the host drag mask wedged if this event no
                 * longer matches the display's owner (no ctl_ call under mu_). */
                ctl_.ResizeMaskCancel(disp, pkg);
                break;
            }
            const bool physicalOk = ApplyDisplayPhysicalSize(disp, w, h, "APP_RESIZE");
            bool maskReady = false, maskCancel = false;
            if (physicalOk) {
                /* QEMU keeps the drag mask until the resized child presents
                 * fresh frames (app relayout complete), then releases it. */
                maskReady = ctl_.ResizeMaskReady(disp, w, h, pkg);
            } else {
                maskCancel = ctl_.ResizeMaskCancel(disp, pkg);
            }
            Logf("APP_RESIZE disp=%d pkg=%s %dx%d physical_ok=%d mask_ready=%d mask_cancel=%d",
                 disp, pkg, w, h, physicalOk ? 1 : 0, maskReady ? 1 : 0, maskCancel ? 1 : 0);
            break;
        }
        default:
            break;
    }
}

// ---------------- 启动编排 ----------------
bool Engine::SpawnLauncher() {
    /* Native C++ launcher: p0mgr directly prepares userdata, assembles the QEMU
     * argv (x64/arm64) and starts QEMU; no powershell.exe / python fhci.py.
     * P0_LOADING_* and P0_MANAGED_BY_P0MGR remain in the child environment for
     * QEMU/guest-side compatibility. */
    EnsureDir(LogDir());
    if (!coldLoadingPkg_.empty()) {
        SetEnvironmentVariableW(L"P0_LOADING_PKG", Utf8ToWide(coldLoadingPkg_).c_str());
        SetEnvironmentVariableW(L"P0_LOADING_TITLE", Utf8ToWide(TitleOf(coldLoadingPkg_)).c_str());
        SetEnvironmentVariableW(L"P0_LOADING_ICON", IcoOf(coldLoadingPkg_).c_str());
    } else {
        SetEnvironmentVariableW(L"P0_LOADING_PKG", nullptr);
        SetEnvironmentVariableW(L"P0_LOADING_TITLE", nullptr);
        SetEnvironmentVariableW(L"P0_LOADING_ICON", nullptr);
    }
    SetEnvironmentVariableW(L"P0_MANAGED_BY_P0MGR", L"1");
    /* Mock acceptance (run_acceptance.py) sets P0MGR_TEST + P0MGR_LAUNCH_SCRIPT to
     * mock-launch.ps1 and expects a marker instead of a real QEMU launch. Keep this
     * path in native C++ too so the runtime never needs PowerShell/Python. */
    if (EnvFlag("P0MGR_TEST") && !EnvStr("P0MGR_LAUNCH_SCRIPT", "").empty()) {
        std::wstring marker = ExeDir() + L"\\mock-launch-invoked.txt";
        SYSTEMTIME st{};
        GetLocalTime(&st);
        char ts[64];
        snprintf(ts, sizeof(ts), "%04d-%02d-%02dT%02d:%02d:%02d.%03d",
                 st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        WriteFileAll(marker, std::string("launcher spawned at ") + ts);
        SetEnvironmentVariableW(L"P0_MANAGED_BY_P0MGR", nullptr);
        if (!coldLoadingPkg_.empty()) {
            SetEnvironmentVariableW(L"P0_LOADING_PKG", nullptr);
            SetEnvironmentVariableW(L"P0_LOADING_TITLE", nullptr);
            SetEnvironmentVariableW(L"P0_LOADING_ICON", nullptr);
        }
        Logf("COLD spawn pid=%lu mode=mock-cpp marker=%s",
             (unsigned long)GetCurrentProcessId(), WideToUtf8(marker).c_str());
        return true;
    }
    LogLine("COLD spawn mode=native-cpp");
    NativeLaunchResult r = LaunchNativeQemu();
    SetEnvironmentVariableW(L"P0_MANAGED_BY_P0MGR", nullptr);
    if (!coldLoadingPkg_.empty()) {
        SetEnvironmentVariableW(L"P0_LOADING_PKG", nullptr);
        SetEnvironmentVariableW(L"P0_LOADING_TITLE", nullptr);
        SetEnvironmentVariableW(L"P0_LOADING_ICON", nullptr);
    }
    if (r.ok) {
        NoteQemuPid(r.pid);
        Logf("COLD spawn pid=%lu mode=native", (unsigned long)r.pid);
        return true;
    }
    Logf("COLD spawn failed native detail=%s", WideToUtf8(r.detail).c_str());
    std::lock_guard<std::mutex> g(mu_);
    lastError_ = L"原生启动 QEMU 失败：" + r.detail;
    return false;
}

bool Engine::ColdBoot() {
    localeAttempted_ = false;  /* 新实例：允许按 host 语言重新对齐一次 guest */
    if (!SpawnLauncher()) return false;
    int port = EnvInt("P0MGR_SERIAL_PORT", 7002);
    int bootTimeout = EnvInt("P0MGR_BOOT_TIMEOUT_SEC", 240);
    uint64_t t0 = NowMs();
    /* Connect p0ctl early (the named pipe is up as soon as QEMU creates its
     * windows, long before guest boot completes) so apps opened during boot
     * can get their own loading windows via LOADING_APP. */
    if (!ctl_.alive()) {
        std::wstring pipe = Utf8ToWide(EnvStr("P0MGR_CTL_PIPE", "\\\\.\\pipe\\p0ctl"));
        uint64_t ct0 = NowMs();
        while (!ctl_.alive() && NowMs() - ct0 < 20000 && !stop_ && !abortBoot_) {
            if (ctl_.Connect(pipe, 1500)) break;
            Sleep(300);
        }
        Logf("COLD ctl early connect=%d", ctl_.alive() ? 1 : 0);
    }
    DrainPendingLoading();
    if (!serial_.Connect(port, bootTimeout * 1000)) {
        std::lock_guard<std::mutex> g(mu_);
        lastError_ = L"串口 7002 连接失败：VM 未就绪。";
        return false;
    }
    /* Do not write to the serial port before the guest console shell is up:
     * GSI's gsi_console starts late (~18-27s guest time); early input breaks
     * the console input channel so every later getprop times out (observed
     * on ARM GSI: p0mgr sent at ~1.5s, guest booted fine but all serial
     * commands got no reply). Wait for the "console:/ $" prompt first. */
    {
        bool promptSeen = serial_.WaitForConsole(bootTimeout > 0 ? bootTimeout * 1000 : 60000);
        Logf("COLD serial console prompt seen=%d", promptSeen ? 1 : 0);
        /* Kernel printk floods ttyS0 during boot: it slows every serial
         * command (console contention) and can splice kernel lines into
         * command output. Drop console verbosity to emerg only; dmesg/logcat
         * still keep everything and serial commands become clean/fast. */
        if (promptSeen) {
            Logf("COLD serial console prompt ready");
        }
    }
    uint64_t nextBootCheck = 0;
    uint64_t nextAliveCheck = 0;
    bool qemuDied = false;
    while (NowMs() - t0 < (uint64_t)bootTimeout * 1000) {
        if (qemuPid_ == 0) {
            auto pids = FindQemuPids();
            if (!pids.empty()) NoteQemuPid(pids[0]);
        }
        /* Fail fast when QEMU dies mid-boot (e.g. startup crash): don't sit on
         * a dead serial port until the 240s boot timeout. */
        if (NowMs() >= nextAliveCheck) {
            nextAliveCheck = NowMs() + 1000;
            if (qemuPid_ != 0 && !IsPidAlive(qemuPid_)) { qemuDied = true; break; }
        }
        DrainPendingLoading();
        if (NowMs() >= nextBootCheck) {
            std::string bv = serial_.Run("getprop sys.boot_completed", 15000, true, 0,
                                         [this] { DrainPendingLoading(); });
            /* Serial Run returns every console line captured since the
             * command was sent. During boot that includes noisy kernel/init
             * logs, so Trim(bv)=="1" often missed until the console went
             * quiet (the old 1500ms + 600ms drain poll could lag 6s+ and
             * made boot_completed look wildly variable). Match a standalone
             * "1" line instead so a quiet gap between logs is enough. */
            bool booted = false;
            for (const auto& l : SplitLines(bv))
                if (Trim(l) == "1") { booted = true; break; }
            if (booted) {
                DrainPendingLoading();
                Logf("COLD boot_completed after %.1fs", (double)(NowMs() - t0) / 1000.0);
                return true;
            }
            nextBootCheck = NowMs() + 600;
        }
        if (stop_ || abortBoot_) return false;
        Sleep(80);
    }
    if (qemuDied) {
        Logf("COLD abort: qemu exited pid=%lu after %.1fs", (unsigned long)qemuPid_,
             (double)(NowMs() - t0) / 1000.0);
        std::lock_guard<std::mutex> g(mu_);
        lastError_ = L"QEMU 进程已退出，冷启动失败（日志目录下 p0-s1-err.txt；需先在设置中启用日志）。";
        return false;
    }
    Logf("COLD boot timeout %.1fs", (double)(NowMs() - t0) / 1000.0);
    std::lock_guard<std::mutex> g(mu_);
    lastError_ = L"等待 sys.boot_completed 超时（240s）。";
    return false;
}

bool Engine::Startup() {
    // 本体冷启不拉实例：QEMU 没在跑就闲置（缓存目录照常画），等快捷方式/GUI 打开应用
    // 或“启动实例”按钮触发 EnsureInstance。P0MGR_FORCE_COLD 已弃用（仅记录）。
    bool forceAttach = EnvFlag("P0MGR_FORCE_ATTACH");
    bool forceColdIgnored = EnvFlag("P0MGR_FORCE_COLD");
    auto pids = FindQemuPids();
    if (!pids.empty()) NoteQemuPid(pids[0]);
    Logf("STARTUP qemuPids=%zu forceAttach=%d forceColdIgnored=%d", pids.size(), forceAttach ? 1 : 0,
         forceColdIgnored ? 1 : 0);
    if (forceAttach || !pids.empty()) {
        instState_ = InstanceState::Running;
        lastAttachTryMs_ = NowMs();
        if (AttachAll()) {
            instState_ = InstanceState::Ready;
            return true;
        }
        if (forceAttach) return false;  // 测试/强制 attach 失败仍按旧语义报错
        // 实例在跑但没连上：不弹窗死等，worker 会周期重试 attach；GUI 保持可用
        LogLine("STARTUP attach failed (instance running); will retry in background");
        std::lock_guard<std::mutex> g(mu_);
        lastError_.clear();  // 不弹模态错误（attach 的具体原因已进日志）
        return true;
    }
    instState_ = InstanceState::Stopped;
    if (vmConfig_.runMode == RunMode::Always) {
        LogLine("STARTUP runMode=always: auto-starting instance");
        if (!EnsureInstance()) {
            LogLine("STARTUP runMode=always: auto-start failed (GUI stays usable)");
            {
                std::lock_guard<std::mutex> g(mu_);
                lastError_.clear();  // 不弹模态错误，详情进日志
            }
        }
        if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
        return true;  // 自启失败不视为启动任务失败（保留 GUI 可操作）
    }
    LogLine("STARTUP idle: no qemu instance (not spawning; launch an app or press Start)");
    if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
    return true;
}

bool Engine::EnsureInstance(const std::string& loadingPkg) {
    if (ready_) return true;
    auto pids = FindQemuPids();
    if (!pids.empty()) NoteQemuPid(pids[0]);
    if (qemuPid_ != 0 && IsPidAlive(qemuPid_)) {
        instState_ = InstanceState::Running;
        lastAttachTryMs_ = NowMs();
        Logf("INSTANCE attach existing pid=%lu", (unsigned long)qemuPid_);
        if (AttachAll()) {
            instState_ = InstanceState::Ready;
            return true;
        }
        {
            std::lock_guard<std::mutex> g(mu_);
            if (lastError_.empty()) lastError_ = L"实例已在运行但连接失败，详见日志。";
        }
        return false;
    }
    instState_ = InstanceState::Starting;
    qemuPid_ = 0;
    instSinceMs_ = 0;
    abortBoot_ = false;
    {
        std::lock_guard<std::mutex> g(mu_);
        lastError_.clear();  // 本次冷启的新错误由 ColdBoot/SpawnLauncher 写入
    }
    coldLoadingPkg_ = loadingPkg;
    if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
    LogLine("INSTANCE cold boot (launch requested)");
    freshColdBoot_ = true;
    bool coldOk = ColdBoot();
    coldLoadingPkg_.clear();
    if (!coldOk) {
        freshColdBoot_ = false;
        instState_ = (qemuPid_ != 0 && IsPidAlive(qemuPid_)) ? InstanceState::Running : InstanceState::Stopped;
        if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
        return false;
    }
    instState_ = InstanceState::Running;
    lastAttachTryMs_ = NowMs();
    bool attached = AttachAll();
    freshColdBoot_ = false;
    if (!attached) {
        if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
        return false;
    }
    ConfigureGuestZram();
    bootReclaimPending_ = true;
    noWindowSinceMs_ = 0;
    idleReclaimDone_ = false;
    instState_ = InstanceState::Ready;
    return true;
}

void Engine::DrainPendingLoading() {
    if (!ctl_.alive()) return;
    for (;;) {
        std::string pkg;
        {
            std::lock_guard<std::mutex> g(pendingLoadingMu_);
            if (pendingLoading_.empty()) return;
            pkg = pendingLoading_.front();
        }
        std::string title = TitleOf(pkg);
        if (title.empty()) title = pkg;
        if (!ctl_.LoadingApp(pkg, title, WideToUtf8(IcoOf(pkg)))) {
            Logf("LOADING_APP failed pkg=%s（稍后重试）", pkg.c_str());
            return;
        }
        Logf("LOADING_APP sent pkg=%s", pkg.c_str());
        {
            std::lock_guard<std::mutex> g(pendingLoadingMu_);
            if (!pendingLoading_.empty()) pendingLoading_.erase(pendingLoading_.begin());
        }
    }
}

void Engine::InstallApk(const std::string& pathUtf8) {
    auto notify = [&]() {
        if (ui_) PostMessageW(ui_, WM_P0_INSTALL, 0, 0);
    };
    auto appendLog = [&](const std::string& line) {
        std::lock_guard<std::mutex> g(mu_);
        if (!install_.output.empty() && install_.output.back() != '\n') install_.output += '\n';
        install_.output += line + "\n";
    };
    auto setStatus = [&](const std::string& status) {
        {
            std::lock_guard<std::mutex> g(mu_);
            install_.statusLine = status;
        }
        notify();
    };
    auto failDetail = [&](const std::string& msg) {
        Logf("INSTALL failed: %s", msg.c_str());
        {
            std::lock_guard<std::mutex> g(mu_);
            if (!install_.output.empty() && install_.output.back() != '\n') install_.output += '\n';
            if (!msg.empty()) install_.output += "\n" + msg + "\n";
            install_.state = InstallState::Failed;
            install_.success = false;
            install_.progress = 1.0f;
            install_.statusLine = "安装失败";
        }
        notify();
    };
    auto fail = [&](const std::wstring& msg) { failDetail(WideToUtf8(msg)); };

    std::wstring wpath = Utf8ToWide(pathUtf8);
    Logf("INSTALL start path=%ls", wpath.c_str());
    {
        std::lock_guard<std::mutex> g(mu_);
        if (install_.state != InstallState::Running || install_.apkPath != pathUtf8) {
            install_ = InstallSnapshot{};
            install_.state = InstallState::Running;
            install_.apkPath = pathUtf8;
            install_.progress = -1.0f;
            install_.statusLine = "正在准备安装…";
            install_.output = "正在准备安装…\nAPK：" + pathUtf8 + "\n";
        }
    }
    notify();

    FILE* fp = nullptr;
    if (_wfopen_s(&fp, wpath.c_str(), L"rb") != 0 || !fp) {
        fail(L"无法打开 APK 文件：" + wpath);
        return;
    }
    _fseeki64(fp, 0, SEEK_END);
    long long fsize = _ftelli64(fp);
    _fseeki64(fp, 0, SEEK_SET);
    if (fsize <= 0) {
        fclose(fp);
        fail(L"APK 文件为空或不可读：" + wpath);
        return;
    }
    {
        std::lock_guard<std::mutex> g(mu_);
        install_.apkSize = fsize;
        install_.output += "文件大小：" + std::to_string(fsize) + " 字节\n";
    }
    notify();
    appendLog("正在检查实例状态…");
    setStatus("正在检查实例状态…");
    if (!EnsureInstance()) {
        fclose(fp);
        std::wstring le;
        {
            std::lock_guard<std::mutex> g(mu_);
            le = lastError_;
        }
        fail(le.empty() ? L"实例未就绪，无法安装 APK。" : L"实例未就绪，无法安装 APK：" + le);
        return;
    }
    if (!ready_) {
        fclose(fp);
        fail(L"实例未连接，无法安装 APK。");
        return;
    }
    if (!serial_.alive()) {
        fclose(fp);
        fail(L"串口不可用，无法安装 APK。");
        return;
    }

    const int port = 18090;
    const std::string gpath = "/data/local/tmp/p0install.apk";
    NetInit();
    SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (srv == INVALID_SOCKET) {
        fclose(fp);
        fail(L"创建本地 TCP 监听失败（APK 传输）。");
        return;
    }
    BOOL reuse = TRUE;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((u_short)port);
    if (bind(srv, (sockaddr*)&addr, sizeof(addr)) != 0 || listen(srv, 1) != 0) {
        closesocket(srv);
        fclose(fp);
        fail(L"绑定本地 TCP 端口 18090 失败（APK 传输）。");
        return;
    }
    std::atomic<bool> transferDone{false};
    std::atomic<bool> transferOk{false};
    std::atomic<long long> sentBytes{0};
    std::thread xfer([&] {
        uint64_t deadline = NowMs() + 120000;
        SOCKET c = INVALID_SOCKET;
        while (!transferDone.load() && NowMs() < deadline) {
            fd_set rd;
            FD_ZERO(&rd);
            FD_SET(srv, &rd);
            timeval tv{0, 200000};
            int n = select(0, &rd, nullptr, nullptr, &tv);
            if (n > 0 && FD_ISSET(srv, &rd)) {
                c = accept(srv, nullptr, nullptr);
                break;
            }
        }
        if (c == INVALID_SOCKET) return;
        std::vector<char> buf(64 * 1024);
        long long total = 0;
        bool ok = true;
        for (;;) {
            size_t got = fread(buf.data(), 1, buf.size(), fp);
            if (got == 0) break;
            if (!SendAll(c, buf.data(), got)) {
                ok = false;
                break;
            }
            total += (long long)got;
            sentBytes.store(total);
        }
        shutdown(c, SD_SEND);
        char drain[1024];
        DWORD tvMs = 3000;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tvMs, sizeof(tvMs));
        while (recv(c, drain, sizeof(drain), 0) > 0) {
        }
        closesocket(c);
        transferOk.store(ok && total == fsize);
        Logf("INSTALL transfer sent=%lld/%lld ok=%d", total, fsize, transferOk.load() ? 1 : 0);
    });
    std::atomic<bool> monitorStop{false};
    std::thread mon([&] {
        while (!monitorStop.load()) {
            Sleep(100);
            long long s = sentBytes.load();
            float p = fsize > 0 ? (float)((double)s / (double)fsize) : 0.0f;
            if (p > 1.0f) p = 1.0f;
            int pct = (int)(p * 100.0f + 0.5f);
            {
                std::lock_guard<std::mutex> g(mu_);
                if (install_.state == InstallState::Running) {
                    install_.sentBytes = s;
                    install_.progress = p;
                    install_.statusLine = "正在推送 APK 到设备… " + std::to_string(pct) + "%";
                }
            }
            notify();
            if (transferDone.load()) break;
        }
    });
    {
        std::lock_guard<std::mutex> g(mu_);
        install_.progress = 0.0f;
        install_.statusLine = "正在推送 APK 到设备… 0%";
    }
    appendLog("正在推送 APK 到设备…");
    notify();

    std::string ncCmd = "rm -f " + gpath + "; nc 10.0.2.2 " + std::to_string(port) + " > " + gpath;
    std::string ncOut = serial_.Run(ncCmd, 180000, false, 0);
    transferDone.store(true);
    if (xfer.joinable()) xfer.join();
    monitorStop.store(true);
    if (mon.joinable()) mon.join();
    closesocket(srv);
    fclose(fp);
    if (!transferOk.load()) {
        Logf("INSTALL nc out=[%s]", ncOut.c_str());
        fail(L"APK 传输到设备失败（本地监听 18090 / guest nc）。");
        return;
    }
    appendLog("APK 已推送到设备（" + std::to_string(fsize) + " 字节）");
    std::string sizeOut = serial_.Run(BuildMarkedSizeCmd("wc -c < " + gpath), 30000, true, 0);
    long long guestSize = -1;
    bool sizeParsed = ParseMarkedSize(sizeOut, guestSize);
    if (!sizeParsed) {
        Logf("INSTALL size check failed reason=parse host=%lld raw=[%s]", fsize,
             sizeOut.substr(0, 400).c_str());
        failDetail("APK 推送后无法确认设备端文件大小（串口输出异常，host " + std::to_string(fsize) +
                   " 字节）。\n串口原始输出（截断）：\n" + sizeOut.substr(0, 300));
        return;
    }
    if (guestSize != fsize) {
        Logf("INSTALL size check failed reason=mismatch host=%lld guest=%lld raw=[%s]", fsize, guestSize,
             sizeOut.substr(0, 400).c_str());
        fail(L"APK 推送后大小不一致（host " + std::to_wstring(fsize) + L" / guest " +
             std::to_wstring(guestSize) + L"）。");
        return;
    }
    Logf("INSTALL pushed %s bytes=%lld", gpath.c_str(), fsize);
    appendLog("正在执行 pm install…");
    setStatus("正在安装 APK…");
    {
        std::lock_guard<std::mutex> g(mu_);
        install_.progress = -1.0f;  // 滚动加载条
    }
    notify();
    std::string pmOut = serial_.Run(
        "pm install -r " + gpath + " </dev/null >/data/local/tmp/p0_pm.log 2>&1; cat /data/local/tmp/p0_pm.log",
        180000, false, 300);
    Logf("INSTALL pm out=[%s]", pmOut.c_str());
    if (!IsPmInstallSuccess(pmOut)) {
        std::string msg = FormatPmInstallFailure(pmOut);
        Logf("INSTALL error detail=[%s]", msg.c_str());
        serial_.Run("rm -f " + gpath + " /data/local/tmp/p0_pm.log", 15000, false, 0);
        failDetail(msg);
        return;
    }
    serial_.Run("rm -f " + gpath + " /data/local/tmp/p0_pm.log", 15000, false, 0);
    {
        std::string detail = ExtractPmInstallOutput(pmOut);
        if (detail.empty()) detail = "Success";
        std::lock_guard<std::mutex> g(mu_);
        if (!install_.output.empty() && install_.output.back() != '\n') install_.output += '\n';
        install_.output += "\n系统返回：\n" + detail + "\n";
        install_.state = InstallState::Success;
        install_.success = true;
        install_.progress = 1.0f;
        install_.statusLine = "安装成功";
    }
    Logf("INSTALL success");
    notify();
    PostRefreshCatalog(true);
}

std::wstring Engine::ResolveBrowserApk() const {
    auto pick = [](const std::wstring& p) -> std::wstring {
        return (!p.empty() && FileExists(p)) ? p : std::wstring();
    };
    const char* env = getenv("P0MGR_BROWSER_APK");
    if (env && *env) {
        std::wstring w = Utf8ToWide(env);
        if (FileExists(w)) return w;
    }
    std::wstring exe = ExeDir();
    std::wstring p = pick(exe + L"\\hostbrowser.apk");
    if (!p.empty()) return p;
    p = pick(exe + L"\\..\\tools\\hostbrowser.apk");
    if (!p.empty()) return p;
    /* F 实验区布局：output\p0\p0mgr\bin\x64 -> output\p0\hostbrowser\hostbrowser.apk */
    p = pick(exe + L"\\..\\..\\..\\hostbrowser\\hostbrowser.apk");
    if (!p.empty()) return p;
    std::wstring root = FindPortableRoot();
    if (!root.empty()) {
        p = pick(root + L"\\tools\\hostbrowser.apk");
        if (!p.empty()) return p;
    }
    return L"";
}

void Engine::PostBrowserProvision(const std::string& op) { Enqueue(TaskKind::BrowserProvision, op.empty() ? "query" : op); }

BrowserCompanionSnapshot Engine::GetBrowserCompanion() {
    std::lock_guard<std::mutex> g(mu_);
    return browserComp_;
}

/* 浏览器直通配套组件（com.p0.hostbrowser）的串口辅助：
 * pm/cmd 输出重定向到 guest 临时文件再 cat，避免 SELinux 拒 tty 的 read/write
 * （AGENTS §6）；块标记便于从内核日志/prompt 噪声中截取。 */
static std::string RunGuestBlock(SerialConsole& serial, const std::string& su, const std::string& inner, int timeoutMs,
                                 int* rcOut) {
    /* 标记在脚本里拆成单引号相邻字符串：终端回显的是 '__P0_BROWSER_''BEGIN__'，
     * 只有真正执行后的 stdout 才是连续的 __P0_BROWSER_BEGIN__，避免把回显误当输出。 */
    static const char* kBegin = "__P0_BROWSER_BEGIN__";
    static const char* kEnd = "__P0_BROWSER_END__";
    static const char* kRcPrefix = "__P0_BROWSER_RC__";
    std::string script = "exec 0</dev/null; " + inner +
                         " >/data/local/tmp/p0_browser.out 2>&1; rc=$?; echo '__P0_BROWSER_''BEGIN__'; "
                         "cat /data/local/tmp/p0_browser.out; echo ''; echo '__P0_BROWSER_''END__'; "
                         "echo '__P0_BROWSER_''RC__'${rc}'__'";
    /* 外层串口 shell 会对双引号内的 $ / ` / \ / " 做一次展开：整段脚本转义后再交给 `su 0 sh -c "..."`，
     * 否则 $d / ${rc} 等会在外层被提前展开成空串（曾导致 share.json 写入假成功）。 */
    std::string esc;
    esc.reserve(script.size() + 32);
    for (char c : script) {
        if (c == '"' || c == '\\' || c == '$' || c == '`') esc += '\\';
        esc += c;
    }
    std::string raw = serial.Run(su + " sh -c \"" + esc + "\"", timeoutMs, false, 0);
    int rc = -1;
    std::string body;
    bool inBlock = false;
    for (const auto& ln : SplitLines(raw)) {
        std::string t = Trim(ln);
        if (t.rfind(kRcPrefix, 0) == 0) {
            rc = atoi(t.c_str() + strlen(kRcPrefix));
            continue;
        }
        if (t == kBegin) {
            inBlock = true;
            continue;
        }
        if (t == kEnd) {
            inBlock = false;
            continue;
        }
        if (inBlock) {
            if (!body.empty()) body += "\n";
            body += ln;
        }
    }
    if (rcOut) *rcOut = rc;
    return body;
}

static void ParseRoleHolders(const std::string& block, std::vector<std::string>& holders, std::string& summary) {
    holders.clear();
    std::string one;
    for (const auto& ln : SplitLines(block)) {
        std::string t = Trim(ln);
        if (t.empty()) continue;
        if (t[0] == '[') continue;                        // kernel log 残留
        if (t.find(' ') != std::string::npos) continue;   // prompt / 说明行 / 错误文本
        if (t.find("console:") != std::string::npos || t.find("cmd:") != std::string::npos) continue;
        bool ok = t.find('.') != std::string::npos && t.size() <= 100;
        for (unsigned char c : t) {
            if (!(isalnum(c) || c == '.' || c == '_' || c == '-')) {
                ok = false;
                break;
            }
        }
        if (!ok) continue;
        holders.push_back(t);
        if (!one.empty()) one += ",";
        one += t;
    }
    summary = one;
}

void Engine::BrowserProvision(const std::string& opIn) {
    std::string op = opIn.empty() ? "query" : opIn;
    if (!ready_ || !serial_.alive()) {
        Logf("BROWSER provision op=%s skipped (not ready)", op.c_str());
        return;
    }
    const std::string su = SuPrefix();
    /* 合批：pm path + 角色查询走 1 次串口（原来每次 attach 要 2~3 次）。 */
    std::string probeOut = RunGuestBlock(
        serial_, su,
        "{ echo __P0BR_APK__; pm path com.p0.hostbrowser 2>/dev/null | head -1; "
        "echo __P0BR_ROLE__; cmd role get-role-holders --user 0 android.app.role.BROWSER; }",
        10000, nullptr);
    std::string apkOut, roleOut;
    int section = 0;
    for (const auto& rawLine : SplitLines(probeOut)) {
        const std::string t = Trim(rawLine);
        if (t == "__P0BR_APK__") {
            section = 1;
            continue;
        }
        if (t == "__P0BR_ROLE__") {
            section = 2;
            continue;
        }
        if (section == 1) apkOut += rawLine + "\n";
        else if (section == 2) roleOut += rawLine + "\n";
    }
    bool apkInstalled = apkOut.find("package:") != std::string::npos;
    std::vector<std::string> holders;
    std::string summary;
    ParseRoleHolders(roleOut, holders, summary);
    auto hasOurs = [&]() {
        for (const auto& h : holders)
            if (h == "com.p0.hostbrowser") return true;
        return false;
    };
    std::string other;
    for (const auto& h : holders)
        if (h != "com.p0.hostbrowser" && other.empty()) other = h;
    std::string result;
    bool roleChanged = false;
    if (op == "auto") {
        if (!apkInstalled) {
            result = "apk_missing";
        } else if (hasOurs()) {
            result = "ok_held";
        } else if (!other.empty()) {
            result = "skip_other:" + other;
        } else {
            int rc = -1;
            std::string addOut = RunGuestBlock(
                serial_, su,
                "cmd role add-role-holder --user 0 android.app.role.BROWSER com.p0.hostbrowser", 15000, &rc);
            result = (rc == 0) ? "added" : ("add_failed_rc" + std::to_string(rc));
            if (rc == 0) roleChanged = true;
            if (rc != 0) Logf("BROWSER provision add out=[%s]", addOut.substr(0, 300).c_str());
        }
    } else if (op == "add") {
        if (!apkInstalled) {
            result = "apk_missing";
        } else {
            int rc = -1;
            std::string addOut = RunGuestBlock(
                serial_, su,
                "cmd role add-role-holder --user 0 android.app.role.BROWSER com.p0.hostbrowser", 15000, &rc);
            result = (rc == 0) ? "added" : ("add_failed_rc" + std::to_string(rc));
            if (rc == 0) roleChanged = true;
            if (rc != 0) Logf("BROWSER provision add out=[%s]", addOut.substr(0, 300).c_str());
        }
    } else if (op == "remove") {
        int rc = -1;
        std::string rmOut = RunGuestBlock(
            serial_, su, "cmd role remove-role-holder --user 0 android.app.role.BROWSER com.p0.hostbrowser", 15000,
            &rc);
        result = (rc == 0) ? "removed" : ("remove_failed_rc" + std::to_string(rc));
        if (rc == 0) roleChanged = true;
        if (rc != 0) Logf("BROWSER provision remove out=[%s]", rmOut.substr(0, 300).c_str());
    } else {
        result = "queried";
    }
    if (roleChanged) {
        /* 只在角色确实变化后重新查询；ok_held/skip_other 不再多占一次串口。 */
        roleOut = RunGuestBlock(serial_, su, "cmd role get-role-holders --user 0 android.app.role.BROWSER", 10000,
                                nullptr);
        ParseRoleHolders(roleOut, holders, summary);
        if (summary.empty() && roleOut.size() > 0) {
            std::string t = Trim(roleOut);
            for (auto& c : t)
                if (c == '\n' || c == '\r') c = ' ';
            if (t.size() > 120) t = t.substr(0, 120);
            summary = t;
        }
    }
    Logf("BROWSER provision op=%s apk=%d holders=[%s] result=%s", op.c_str(), apkInstalled ? 1 : 0, summary.c_str(),
         result.c_str());
    {
        std::lock_guard<std::mutex> g(mu_);
        browserComp_.checked = true;
        browserComp_.apkInstalled = apkInstalled;
        browserComp_.roleHolders = summary;
        browserComp_.lastOp = op;
        browserComp_.lastResult = result;
        browserComp_.atMs = NowMs();
    }
    if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
}

std::wstring Engine::ResolveHostFilesApk() const {
    auto pick = [](const std::wstring& p) -> std::wstring {
        return (!p.empty() && FileExists(p)) ? p : std::wstring();
    };
    const char* env = getenv("P0MGR_HOSTFILES_APK");
    if (env && *env) {
        std::wstring w = Utf8ToWide(env);
        if (FileExists(w)) return w;
    }
    std::wstring exe = ExeDir();
    std::wstring p = pick(exe + L"\\hostfiles.apk");
    if (!p.empty()) return p;
    p = pick(exe + L"\\..\\tools\\hostfiles.apk");
    if (!p.empty()) return p;
    /* F 实验区布局：output\p0\p0mgr\bin\x64 -> output\p0\hostfiles\hostfiles.apk */
    p = pick(exe + L"\\..\\..\\..\\hostfiles\\hostfiles.apk");
    if (!p.empty()) return p;
    std::wstring root = FindPortableRoot();
    if (!root.empty()) {
        p = pick(root + L"\\tools\\hostfiles.apk");
        if (!p.empty()) return p;
    }
    return L"";
}

std::wstring Engine::ResolveP0Fsd(const std::string& arch) const {
    auto pick = [](const std::wstring& p) -> std::wstring {
        return (!p.empty() && FileExists(p)) ? p : std::wstring();
    };
    const std::wstring name = (arch == "arm64") ? L"p0fsd-arm64" : L"p0fsd-x64";
    const char* env = (arch == "arm64") ? getenv("P0MGR_P0FSD_ARM64") : getenv("P0MGR_P0FSD_X64");
    if (env && *env) {
        std::wstring w = Utf8ToWide(env);
        if (FileExists(w)) return w;
    }
    const char* envAny = getenv("P0MGR_P0FSD");
    if (envAny && *envAny) {
        std::wstring w = Utf8ToWide(envAny);
        if (FileExists(w)) return w;
    }
    std::wstring exe = ExeDir();
    std::wstring p = pick(exe + L"\\" + name);
    if (!p.empty()) return p;
    p = pick(exe + L"\\..\\tools\\" + name);
    if (!p.empty()) return p;
    /* F 实验区布局：output\p0\p0mgr\bin\x64 -> output\p0\p0fsd\p0fsd-x64 */
    p = pick(exe + L"\\..\\..\\..\\p0fsd\\" + name);
    if (!p.empty()) return p;
    std::wstring root = FindPortableRoot();
    if (!root.empty()) {
        p = pick(root + L"\\tools\\" + name);
        if (!p.empty()) return p;
    }
    return L"";
}

/* 精简 MD5：校验 guest 侧 p0fsd 与本地一致，避免"大小相同但内容坏"误判为已推送。 */
static std::string Md5HexBytes(const unsigned char* msg, size_t len) {
    static const uint32_t k[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const uint32_t r[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                                   5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
                                   4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                   6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t h0 = 0x67452301, h1 = 0xefcdab89, h2 = 0x98badcfe, h3 = 0x10325476;
    size_t newLen = ((len + 8) / 64 + 1) * 64;
    std::vector<unsigned char> buf(newLen, 0);
    if (len) memcpy(buf.data(), msg, len);
    buf[len] = 0x80;
    uint64_t bits = (uint64_t)len * 8;
    for (int i = 0; i < 8; ++i) buf[newLen - 8 + i] = (unsigned char)(bits >> (8 * i));
    for (size_t off = 0; off < newLen; off += 64) {
        uint32_t w[16];
        for (int i = 0; i < 16; ++i)
            w[i] = (uint32_t)buf[off + 4 * i] | ((uint32_t)buf[off + 4 * i + 1] << 8) |
                   ((uint32_t)buf[off + 4 * i + 2] << 16) | ((uint32_t)buf[off + 4 * i + 3] << 24);
        uint32_t a = h0, b = h1, c = h2, d = h3;
        for (int i = 0; i < 64; ++i) {
            uint32_t f, g;
            if (i < 16) {
                f = (b & c) | (~b & d);
                g = i;
            } else if (i < 32) {
                f = (d & b) | (~d & c);
                g = (5 * i + 1) & 15;
            } else if (i < 48) {
                f = b ^ c ^ d;
                g = (3 * i + 5) & 15;
            } else {
                f = c ^ (b | ~d);
                g = (7 * i) & 15;
            }
            uint32_t tmp = d;
            d = c;
            c = b;
            uint32_t x = a + f + k[i] + w[g];
            b = b + ((x << r[i]) | (x >> (32 - r[i])));
            a = tmp;
        }
        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
    }
    unsigned char out[16];
    uint32_t hs[4] = {h0, h1, h2, h3};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) out[4 * i + j] = (unsigned char)(hs[i] >> (8 * j));
    static const char* hex = "0123456789abcdef";
    std::string s;
    s.reserve(32);
    for (int i = 0; i < 16; ++i) {
        s.push_back(hex[out[i] >> 4]);
        s.push_back(hex[out[i] & 15]);
    }
    return s;
}

static bool Md5HexFile(const std::wstring& path, std::string& outHex) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return false;
    std::vector<unsigned char> data;
    unsigned char tmp[65536];
    size_t n;
    while ((n = fread(tmp, 1, sizeof(tmp), f)) > 0) data.insert(data.end(), tmp, tmp + n);
    fclose(f);
    outHex = Md5HexBytes(data.empty() ? (const unsigned char*)"" : data.data(), data.size());
    return true;
}

/* 经 18091/nc 把宿主文件推给 guest（一次整文件；用于 p0fsd 二进制）。返回推送且大小校验通过。 */
static bool PushFileByNc(SerialConsole& serial, const std::wstring& localW, const std::string& guestPath, int port,
                         int timeoutMs) {
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, localW.c_str(), L"rb") != 0 || !fp) return false;
    _fseeki64(fp, 0, SEEK_END);
    long long fsize = _ftelli64(fp);
    _fseeki64(fp, 0, SEEK_SET);
    if (fsize <= 0) {
        fclose(fp);
        return false;
    }
    NetInit();
    SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (srv == INVALID_SOCKET) {
        fclose(fp);
        return false;
    }
    BOOL reuse = TRUE;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((u_short)port);
    if (bind(srv, (sockaddr*)&addr, sizeof(addr)) != 0 || listen(srv, 1) != 0) {
        closesocket(srv);
        fclose(fp);
        return false;
    }
    std::atomic<bool> stop{false};
    std::atomic<long long> sent{0};
    std::thread xfer([&] {
        uint64_t deadline = NowMs() + (uint64_t)timeoutMs;
        SOCKET c = INVALID_SOCKET;
        while (!stop.load() && NowMs() < deadline) {
            fd_set rd;
            FD_ZERO(&rd);
            FD_SET(srv, &rd);
            timeval tv{0, 200000};
            int n = select(0, &rd, nullptr, nullptr, &tv);
            if (n > 0 && FD_ISSET(srv, &rd)) {
                c = accept(srv, nullptr, nullptr);
                break;
            }
        }
        if (c == INVALID_SOCKET) return;
        std::vector<char> buf(64 * 1024);
        long long total = 0;
        for (;;) {
            size_t got = fread(buf.data(), 1, buf.size(), fp);
            if (got == 0) break;
            if (!SendAll(c, buf.data(), got)) break;
            total += (long long)got;
        }
        shutdown(c, SD_SEND);
        char drain[1024];
        DWORD tvMs = 1500;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tvMs, sizeof(tvMs));
        while (recv(c, drain, sizeof(drain), 0) > 0) {
        }
        closesocket(c);
        sent.store(total);
    });
    std::string ncCmd = "rm -f " + guestPath + "; nc 10.0.2.2 " + std::to_string(port) + " > " + guestPath;
    serial.Run(ncCmd, timeoutMs, false, 0);
    stop.store(true);
    if (xfer.joinable()) xfer.join();
    closesocket(srv);
    fclose(fp);
    if (sent.load() != fsize) {
        Logf("SHARE push sent=%lld/%lld path=%s", sent.load(), fsize, guestPath.c_str());
        return false;
    }
    long long guestSize = -1;
    std::string szOut = serial.Run(BuildMarkedSizeCmd("wc -c < " + guestPath), 15000, true, 0);
    if (!ParseMarkedSize(szOut, guestSize) || guestSize != fsize) {
        Logf("SHARE push verify fail host=%lld guest=%lld path=%s", fsize, guestSize, guestPath.c_str());
        return false;
    }
    Logf("SHARE push ok path=%s bytes=%lld", guestPath.c_str(), fsize);
    return true;
}

void Engine::PostShareProvision(const std::string& op) { Enqueue(TaskKind::ShareProvision, op.empty() ? "query" : op); }

FileCompanionSnapshot Engine::GetFileCompanion() {
    std::lock_guard<std::mutex> g(mu_);
    return fileComp_;
}

/* 文件共享配套组件（com.p0.hostfiles）：确保 APK 已装 + 把 {v,host,port,token} 写进
 * guest 的 app 私有文件 share.json（chown app uid, chmod 600）。复用 RunGuestBlock。 */
void Engine::ShareProvision(const std::string& opIn) {
    std::string op = opIn.empty() ? "query" : opIn;
    if (!ready_ || !serial_.alive()) {
        Logf("SHARE provision op=%s skipped (not ready)", op.c_str());
        return;
    }
    const std::string su = SuPrefix();
    /* 合批预检：APK 是否安装 / 架构 / root / 已部署 p0fsd 大小与 MD5 一次串口取回。
     * 正常热路径只有 1 次往返；仅首次安装或 p0fsd 缺失/不匹配时才走安装/推送。 */
    struct SharePreflight {
        bool apkInstalled = false;
        std::string arch;
        int uid = -1;
        long long fsdSize = -1;
        std::string fsdMd5;
    };
    auto runPreflight = [&]() -> SharePreflight {
        SharePreflight p;
        std::string raw = RunGuestBlock(
            serial_, su,
            "{ echo __P0SH_PRE_BEGIN__; echo APK; pm path com.p0.hostfiles 2>/dev/null | head -1; "
            "echo ARCH; uname -m; echo UID; id -u; echo SIZE; wc -c < /data/local/tmp/p0fsd 2>/dev/null; "
            "echo MD5; md5sum /data/local/tmp/p0fsd 2>/dev/null; echo __P0SH_PRE_END__; }",
            12000, nullptr);
        int sec = 0;
        for (const auto& rawLine : SplitLines(raw)) {
            const std::string t = Trim(rawLine);
            if (t == "__P0SH_PRE_BEGIN__") {
                sec = 1;
                continue;
            }
            if (t == "__P0SH_PRE_END__") break;
            if (t == "APK") {
                sec = 2;
                continue;
            }
            if (t == "ARCH") {
                sec = 3;
                continue;
            }
            if (t == "UID") {
                sec = 4;
                continue;
            }
            if (t == "SIZE") {
                sec = 5;
                continue;
            }
            if (t == "MD5") {
                sec = 6;
                continue;
            }
            if (!sec) continue;
            if (sec == 2) {
                if (t.rfind("package:", 0) == 0) p.apkInstalled = true;
            } else if (sec == 3 && p.arch.empty() && !t.empty()) {
                p.arch = t;
            } else if (sec == 4 && p.uid < 0 && !t.empty()) {
                p.uid = atoi(t.c_str());
            } else if (sec == 5 && p.fsdSize < 0 && !t.empty()) {
                p.fsdSize = _strtoi64(t.c_str(), nullptr, 10);
            } else if (sec == 6 && p.fsdMd5.empty() && t.size() >= 32) {
                p.fsdMd5 = t.substr(0, 32);
            }
        }
        return p;
    };
    SharePreflight pre = runPreflight();
    bool installed = pre.apkInstalled;
    std::string result;
    if (!installed && (op == "auto" || op == "install")) {
        std::wstring apk = ResolveHostFilesApk();
        if (!apk.empty()) {
            Logf("SHARE provision install apk=%ls", apk.c_str());
            InstallApk(WideToUtf8(apk));
            pre = runPreflight();
            installed = pre.apkInstalled;
            if (!installed) result = "install_failed";
        } else {
            result = "apk_missing";
        }
    }
    bool cfgWritten = false;
    if (installed) {
        Json j = Json::Obj();
        j.set("v", Json::Num(1));
        j.set("host", Json::Str("10.0.2.2"));
        j.set("port", Json::Num(EnvInt("P0MGR_FILES_PORT", 17007)));
        j.set("token", Json::Str(ShareToken()));
        std::string content = j.dump();  // 仅数字/字母/{}":,，可直接放进单引号
        /* 写配置 + F8 MANAGE_EXTERNAL_STORAGE 授权合并为 1 次串口；
         * wr 只反映 share.json 写入链，appops 失败不影响 cfgWritten 语义。 */
        std::string inner =
            "{ d=/data/data/com.p0.hostfiles/files; mkdir -p $d && printf '%s' '" + content +
            "' > $d/share.json && u=$(stat -c %u /data/data/com.p0.hostfiles) && chown $u $d $d/share.json && "
            "chmod 600 $d/share.json; wr=$?; echo __P0SH_CFG__$wr; "
            "appops set com.p0.hostfiles MANAGE_EXTERNAL_STORAGE allow; "
            "appops get com.p0.hostfiles MANAGE_EXTERNAL_STORAGE; }";
        std::string cfgOut = RunGuestBlock(serial_, su, inner, 15000, nullptr);
        const std::string cfgMark = "__P0SH_CFG__";
        bool cfgMarker = false;
        std::string appopsOut;
        for (const auto& rawLine : SplitLines(cfgOut)) {
            const std::string t = Trim(rawLine);
            if (t.rfind(cfgMark, 0) == 0) {
                cfgWritten = (atoi(t.c_str() + cfgMark.size()) == 0);
                cfgMarker = true;
                continue;
            }
            if (!t.empty()) {
                if (!appopsOut.empty()) appopsOut += "\n";
                appopsOut += t;
            }
        }
        if (!cfgMarker) cfgWritten = false;
        Logf("SHARE appops out=[%s]", appopsOut.c_str());
        if (result.empty()) result = cfgWritten ? "ok" : "cfg_fail";
    } else if (result.empty()) {
        result = "apk_missing";
    }
    /* ---- Phase 3：p0fsd（guest root 用户态 FUSE）—— 推二进制 + 按启用预设挂/卸 + 探针验证 ----
     * 仅当已启用且配置写入成功时执行；无 root 环境降级为 fsdResult=no_root（SAF 仍可用）。 */
    bool fsdPushed = false;
    std::string fsdArch, fsdResult;
    std::vector<std::string> fsdMounted, fsdFailed;
    if (installed && cfgWritten) {
        if (pre.arch.find("aarch64") != std::string::npos) fsdArch = "arm64";
        else if (pre.arch.find("x86_64") != std::string::npos) fsdArch = "x64";
        if (fsdArch.empty()) {
            fsdResult = "arch_unknown";
            Logf("SHARE fsd arch unknown out=[%s]", pre.arch.c_str());
        } else if (pre.uid != 0) {
            fsdResult = "no_root";
            Logf("SHARE fsd no root uid=[%d]", pre.uid);
        } else {
            std::wstring bin = ResolveP0Fsd(fsdArch);
            if (bin.empty()) {
                fsdResult = "binary_missing";
            } else {
                const std::string remote = "/data/local/tmp/p0fsd";
                long long localSize = 0;
                {
                    FILE* f = nullptr;
                    if (_wfopen_s(&f, bin.c_str(), L"rb") == 0 && f) {
                        _fseeki64(f, 0, SEEK_END);
                        localSize = _ftelli64(f);
                        fclose(f);
                    }
                }
                std::string localMd5;
                bool localMd5Ok = Md5HexFile(bin, localMd5) && !localMd5.empty();
                bool same = localSize > 0 && localMd5Ok && pre.fsdSize == localSize && pre.fsdMd5.size() >= 32 &&
                            _stricmp(pre.fsdMd5.substr(0, 32).c_str(), localMd5.c_str()) == 0;
                if (!same && pre.fsdSize == localSize && localMd5Ok) {
                    Logf("SHARE fsd md5 mismatch local=%s guest=[%s] -> repush", localMd5.c_str(),
                         pre.fsdMd5.substr(0, 40).c_str());
                }
                bool pushedOk = same;
                if (!same) {
                    pushedOk = PushFileByNc(serial_, bin, remote, 18091, 60000);
                    fsdPushed = pushedOk;
                    if (pushedOk) {
                        /* chmod + md5 校验合并为 1 次串口（仅推送后的慢路径）。 */
                        std::string verifyOut = Trim(RunGuestBlock(
                            serial_, su,
                            "{ chmod 755 " + remote + "; md5sum " + remote + "; }", 15000, nullptr));
                        std::string gmd5 = verifyOut;
                        size_t sp = gmd5.find(' ');
                        if (sp != std::string::npos) gmd5 = gmd5.substr(0, sp);
                        if (!localMd5Ok || gmd5.size() < 32 ||
                            _stricmp(gmd5.substr(0, 32).c_str(), localMd5.c_str()) != 0) {
                            Logf("SHARE fsd post-push md5 mismatch guest=[%s]", gmd5.substr(0, 40).c_str());
                            pushedOk = false;
                        }
                    }
                }
                if (!pushedOk) {
                    fsdResult = "push_failed";
                } else {
                    /* 预置挂载：合并清理 + 批量启动 + 批量探针，减少串口往返。
                     * 宿主机先写探针文件，guest 脚本启动 p0fsd 后在 guest 内轮询读回。
                     * 清理/启动/探针脚本按 <=700B 分批，遵守 ttyS0 行缓冲限制。 */
                    const FileShareConfig cfgNow = GetFileShareConfig();
                    const std::vector<ShareRoot> roots = BuildShareRoots(cfgNow);
                    const int fport = EnvInt("P0MGR_FILES_PORT", 17007);
                    const std::string token = ShareToken();
                    struct MountItem {
                        std::string id;
                        std::string guestPath;
                        std::string view;
                        std::string expect;
                        std::wstring hostProbe;
                        bool probeCreated = false;
                        bool ok = false;
                    };
                    std::vector<MountItem> items;
                    for (size_t i = 0; i < SharePresetCount(); ++i) {
                        const SharePresetInfo& pi = SharePresetAt(i);
                        const ShareRoot* rPtr = nullptr;
                        for (const auto& cand : roots)
                            if (cand.id == pi.id) {
                                rPtr = &cand;
                                break;
                            }
                        if (!rPtr) continue;  // 未启用 → 不碰该 guestPath（本地目录原样）
                        MountItem it;
                        it.id = pi.id;
                        it.guestPath = pi.guestPath;
                        const std::string kBase = "/data/media/0/";
                        size_t pos = it.guestPath.find(kBase);
                        it.view = "/storage/emulated/0/" +
                                  (pos == 0 ? it.guestPath.substr(kBase.size()) : it.guestPath);
                        it.expect = std::string("p0fs-ok:") + it.id;
                        it.hostProbe = rPtr->hostPath + L"\\.__p0fs_probe__";
                        HANDLE hf = CreateFileW(it.hostProbe.c_str(), GENERIC_WRITE,
                                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                                nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                        if (hf != INVALID_HANDLE_VALUE) {
                            DWORD wr = 0;
                            WriteFile(hf, it.expect.data(), (DWORD)it.expect.size(), &wr, nullptr);
                            CloseHandle(hf);
                            it.probeCreated = true;
                        }
                        items.push_back(std::move(it));
                    }
                    if (!items.empty()) {
                        const std::string preCmds =
                            "f=/data/local/tmp/p0fsd; t=" + token + "; p=" + std::to_string(fport) +
                            "; h=10.0.2.2; ";
                        std::string unmountCmd = "if [ -x $f ]; then for m in";
                        for (size_t i = 0; i < SharePresetCount(); ++i)
                            unmountCmd += std::string(" ") + SharePresetAt(i).guestPath;
                        unmountCmd +=
                            "; do $f --unmount $m >/dev/null 2>&1; done; for pid in $(pidof p0fsd 2>/dev/null); "
                            "do kill -9 $pid >/dev/null 2>&1; done; fi;";
                        std::vector<std::string> cmds;
                        cmds.push_back(unmountCmd);
                        for (const auto& it : items) {
                            cmds.push_back("mkdir -p " + it.guestPath + "; setsid $f --host $h --port $p --token $t --root " +
                                           it.id + " --mount " + it.guestPath + " >/data/local/tmp/p0fsd-" + it.id +
                                           ".log 2>&1 </dev/null &");
                        }
                        std::string batch = preCmds;
                        auto flushBatch = [&]() {
                            if (batch.size() <= preCmds.size()) return;
                            RunGuestBlock(serial_, su, batch, 12000, nullptr);
                            batch = preCmds;
                        };
                        for (const auto& cmd : cmds) {
                            if (batch.size() > preCmds.size() && batch.size() + cmd.size() + 1 > 700) flushBatch();
                            batch += cmd;
                            batch += " ";
                        }
                        flushBatch();
                        std::map<std::string, std::string> probeGot;
                        const std::string preProbe = "{ " + preCmds;
                        auto flushProbe = [&](std::string& pbat) {
                            if (pbat.size() <= preProbe.size()) return;
                            std::string probeOut = RunGuestBlock(serial_, su, pbat + " }", 12000, nullptr);
                            const std::string mark = "__P0SH_MNT__";
                            for (const auto& rawLine : SplitLines(probeOut)) {
                                const std::string t = Trim(rawLine);
                                if (t.rfind(mark, 0) != 0) continue;
                                size_t eq = t.find('=', mark.size());
                                if (eq == std::string::npos) continue;
                                probeGot[t.substr(mark.size(), eq - mark.size())] = t.substr(eq + 1);
                            }
                            pbat = preProbe;
                        };
                        std::string pbat = preProbe;
                        for (const auto& it : items) {
                            std::string probe =
                                "v=$(cat " + it.view + "/.__p0fs_probe__ 2>/dev/null); "
                                "for k in 1 2 3 4 5 6; do [ \"$v\" = \"" + it.expect + "\" ] && break; "
                                "sleep 0.2; v=$(cat " + it.view + "/.__p0fs_probe__ 2>/dev/null); done; "
                                "echo __P0SH_MNT__" + it.id + "=$v;";
                            if (pbat.size() > preProbe.size() && pbat.size() + probe.size() + 1 > 700)
                                flushProbe(pbat);
                            pbat += probe;
                            pbat += " ";
                        }
                        flushProbe(pbat);
                        for (auto& it : items) {
                            auto g = probeGot.find(it.id);
                            it.ok = it.probeCreated && g != probeGot.end() && g->second == it.expect;
                            if (it.probeCreated) DeleteFileW(it.hostProbe.c_str());
                            if (it.ok) {
                                fsdMounted.push_back(it.id);
                                Logf("SHARE fsd mount ok=1 root=%s path=%s", it.id.c_str(),
                                     it.guestPath.c_str());
                            } else {
                                fsdFailed.push_back(it.id);
                                Logf("SHARE fsd mount ok=0 verify root=%s path=%s", it.id.c_str(),
                                     it.guestPath.c_str());
                            }
                        }
                    }
                    if (fsdFailed.empty()) {
                        fsdResult = "ok";
                    } else {
                        fsdResult = fsdMounted.empty() ? "mount_failed" : "partial";
                    }
                }
            }
        }
    }
    Logf("SHARE provision op=%s apk=%d cfg=%d result=%s arch=%s fsd=%s pushed=%d mounted=%zu failed=%zu", op.c_str(),
         installed ? 1 : 0, cfgWritten ? 1 : 0, result.c_str(), fsdArch.c_str(), fsdResult.c_str(), fsdPushed ? 1 : 0,
         fsdMounted.size(), fsdFailed.size());
    {
        std::lock_guard<std::mutex> g(mu_);
        fileComp_.checked = true;
        fileComp_.apkInstalled = installed;
        fileComp_.cfgWritten = cfgWritten;
        fileComp_.lastOp = op;
        fileComp_.lastResult = result;
        fileComp_.fsdPushed = fsdPushed;
        fileComp_.fsdArch = fsdArch;
        fileComp_.fsdResult = fsdResult;
        fileComp_.fsdMounted = fsdMounted;
        fileComp_.fsdFailed = fsdFailed;
        fileComp_.atMs = NowMs();
    }
    if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
}

// QMP 优雅关机（qemu 命令行 -qmp tcp:127.0.0.1:14466）；失败返回 false 供上层回退强杀
static bool QmpQuit(int port) {
    NetInit();
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    DWORD tv = 2000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port);
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    bool ok = false;
    auto readLine = [&s]() -> std::string {
        std::string out;
        char buf[1024];
        while (out.find('\n') == std::string::npos) {
            int r = recv(s, buf, (int)sizeof(buf), 0);
            if (r <= 0) break;
            out.append(buf, (size_t)r);
            if (out.size() > 65536) break;
        }
        return out;
    };
    if (connect(s, (sockaddr*)&addr, sizeof(addr)) == 0) {
        std::string greet = readLine();
        const char* caps = "{\"execute\":\"qmp_capabilities\"}\r\n";
        const char* quit = "{\"execute\":\"quit\"}\r\n";
        if (greet.find("QMP") != std::string::npos && SendAll(s, caps, (int)strlen(caps))) {
            (void)readLine();
            ok = SendAll(s, quit, (int)strlen(quit));
        }
    }
    closesocket(s);
    return ok;
}

void Engine::StopQemu(const char* reason, int graceMs) {
    CancelDropCache("instance-stop");
    dataResizePending_ = false;
    const bool wasPaused = vmPaused_;
    vmPaused_ = false;
    Logf("INSTANCE stop requested reason=%s pid=%lu grace=%dms paused=%d", reason, (unsigned long)qemuPid_, graceMs,
         wasPaused ? 1 : 0);
    auto pids = FindQemuPids();
    if (qemuPid_ == 0 && !pids.empty()) NoteQemuPid(pids[0]);
    DWORD pid = qemuPid_;
    bool vmResumedForStop = false;
    if (pid != 0 && IsPidAlive(pid)) {
        /* task 3: graceful first -- ask Android to power off cleanly via the
         * serial console (init stops services, syncs, unmounts, then QEMU
         * exits on guest poweroff). Only if that does not stop QEMU within
         * graceMs fall back to QMP quit, then to TerminateProcess.
         * If the VM was paused by idle suspension, resume it first: a QMP
         * stopped vCPU cannot consume the serial console poweroff command. */
        bool cmdSent = false;
        if (wasPaused) {
            int qmpPort = EnvInt("P0MGR_QMP_PORT", 14466);
            QmpBalloonClient qmp;
            std::string st;
            if (qmp.Connect(qmpPort)) {
                uint64_t rt0 = NowMs();
                if (qmp.QueryStatus(st) && st == "running") {
                    vmResumedForStop = true;
                } else if (qmp.ContVm()) {
                    do {
                        if (qmp.QueryStatus(st) && st == "running") {
                            vmResumedForStop = true;
                            break;
                        }
                        Sleep(30);
                    } while (NowMs() - rt0 < 1500);
                }
            }
            if (vmResumedForStop) {
                vmPaused_ = false;
                Logf("INSTANCE paused; resumed vm for graceful guest poweroff status=%s", st.c_str());
            } else {
                LogLine("INSTANCE paused; resume before poweroff failed, skip guest poweroff cmd");
            }
        }
        if ((!wasPaused || vmResumedForStop) && serial_.alive()) {
            serial_.PowerOff();
            cmdSent = true;
            Logf("INSTANCE guest poweroff cmd sent (%s reboot -p) pid=%lu", SuPrefix().c_str(), (unsigned long)pid);
        } else if (!cmdSent) {
            LogLine("INSTANCE serial not connected or vm still paused; skip guest poweroff cmd");
        }
        uint64_t t0 = NowMs();
        while (IsPidAlive(pid) && NowMs() - t0 < (uint64_t)(cmdSent ? graceMs : 0)) Sleep(200);
        if (IsPidAlive(pid)) {
            Logf("INSTANCE guest poweroff did not exit in %dms; fallback QMP quit", graceMs);
            int qmpPort = EnvInt("P0MGR_QMP_PORT", 14466);
            bool graceful = QmpQuit(qmpPort);
            Logf("INSTANCE QMP quit sent=%d port=%d", graceful ? 1 : 0, qmpPort);
            t0 = NowMs();
            while (IsPidAlive(pid) && NowMs() - t0 < 5000) Sleep(200);
        }
        if (IsPidAlive(pid)) {
            LogLine("INSTANCE QMP did not exit in 5s; terminating process");
            HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
            if (h) {
                TerminateProcess(h, 1);
                WaitForSingleObject(h, 5000);
                CloseHandle(h);
            }
        }
    }
    if (qemuPid_ != 0 && IsPidAlive(qemuPid_)) {
        // 仍没死（权限等）：留在 Running，下次可再停；不谎报已停
        Logf("INSTANCE stop FAILED pid=%lu still alive", (unsigned long)qemuPid_);
        vmPaused_ = wasPaused && !vmResumedForStop;
        stopping_ = false;
        stopWatchdogSeq_.fetch_add(1);
        {
            std::lock_guard<std::mutex> g(mu_);
            lastError_ = L"停止实例失败：QEMU 进程仍在运行。";
        }
        if (ui_) PostMessageW(ui_, WM_P0_ERROR, 0, 0);
        return;
    }
    LogLine("INSTANCE stopped");
    CloseLinks();
    ready_ = false;
    instState_ = InstanceState::Stopped;
    qemuPid_ = 0;
    instSinceMs_ = 0;
    qemuMemPrioPid_ = 0;
    qemuMemPrioValue_ = 0;
    stopping_ = false;
    ClearAppStates();
    bootReclaimPending_ = false;
    noWindowSinceMs_ = 0;
    idleReclaimDone_ = false;
    vmPaused_ = false;
    stopWatchdogSeq_.fetch_add(1); /* this stop finished; invalidate its watchdog */
    if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
}

void Engine::KillQemuNow() {
    auto pids = FindQemuPids();
    if (qemuPid_ != 0) {
        if (std::find(pids.begin(), pids.end(), qemuPid_) == pids.end() &&
            IsPidAlive(qemuPid_)) {
            pids.push_back(qemuPid_);
        }
    }
    for (DWORD pid : pids) {
        HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
        if (!h) continue;
        TerminateProcess(h, 1);
        WaitForSingleObject(h, 3000);
        CloseHandle(h);
        Logf("INSTANCE force terminated pid=%lu", (unsigned long)pid);
    }
}

void Engine::ArmStopWatchdog(const char* reason) {
    constexpr int kStopForceTimeoutMs = 30000;
    const uint64_t seq = stopWatchdogSeq_.fetch_add(1) + 1;
    const std::string rsn = (reason && reason[0]) ? reason : "user";
    Logf("INSTANCE stop watchdog armed reason=%s timeout=%dms seq=%llu", rsn.c_str(),
         kStopForceTimeoutMs, (unsigned long long)seq);
    std::thread([this, seq, rsn]() {
        const uint64_t t0 = NowMs();
        while (NowMs() - t0 < (uint64_t)kStopForceTimeoutMs) {
            Sleep(200);
            if (stopWatchdogSeq_.load() != seq) return;
            if (!stopping_.load() && !restarting_.load()) return;
        }
        if (stopWatchdogSeq_.load() != seq) return;
        if (!stopping_.load() && !restarting_.load()) return;
        if (!HasRunningInstance()) {
            Logf("INSTANCE stop watchdog fired reason=%s but instance already gone", rsn.c_str());
            return;
        }
        /* The worker may be blocked inside a 30s serial command (guest
         * binder/window service hung), so the queued StopInstance task cannot
         * run.  Kill QEMU from this independent thread; its sockets close,
         * releasing the worker, which then runs StopQemu and resets state. */
        Logf("INSTANCE stop watchdog TIMEOUT after %dms reason=%s seq=%llu; force terminating qemu",
             kStopForceTimeoutMs, rsn.c_str(), (unsigned long long)seq);
        KillQemuNow();
    }).detach();
}

bool Engine::HasRunningInstance() {
    InstanceSnapshot s = GetInstanceSnapshot();
    if (s.state != InstanceState::Stopped) return true;
    if (s.qemuPid != 0 && s.pidAlive) return true;
    return !FindQemuPids().empty();
}

bool Engine::StopInstanceAndWait(int timeoutMs, const char* reason, bool forceOnTimeout) {
    exiting_.store(true); /* drop queued Launch/StartInstance so shutdown cannot respawn QEMU */
    const char* rsn = (reason && reason[0]) ? reason : "exit";
    if (!worker_.joinable()) return FindQemuPids().empty();
    if (!ready_ && qemuPid_ == 0 && FindQemuPids().empty()) {
        Logf("EXIT no running instance reason=%s", rsn);
        return true;
    }
    Logf("EXIT stop begin reason=%s timeout=%dms ready=%d state=%d", rsn, timeoutMs, ready_ ? 1 : 0,
         (int)instState_);
    abortBoot_ = true; /* unblock a cold-boot wait so the stop task can run */
    std::unique_lock<std::mutex> lk(exitMu_);
    exitStopDone_ = false;
    {
        std::lock_guard<std::mutex> g(qmu_);
        q_.push_front(Task{TaskKind::StopInstance, rsn});
    }
    qcv_.notify_all();
    bool done = exitCv_.wait_for(lk, std::chrono::milliseconds(timeoutMs), [this] { return exitStopDone_; });
    lk.unlock();
    if (!done) {
        Logf("EXIT stop timeout after %dms reason=%s%s", timeoutMs, rsn,
             forceOnTimeout ? "; force terminating qemu" : "");
        if (forceOnTimeout) KillQemuNow();
    } else {
        Logf("EXIT stop task finished reason=%s", rsn);
    }
    DWORD tracked = qemuPid_;
    bool alive = !FindQemuPids().empty() || (tracked != 0 && IsPidAlive(tracked));
    if (alive) {
        Logf("EXIT stop failed reason=%s qemu still alive", rsn);
        exiting_.store(false); /* manager stays resident; allow user to launch/start again */
        return false;
    }
    Logf("EXIT stop success reason=%s", rsn);
    return true;
}

bool Engine::ShutdownForHostExit(int timeoutMs) {
    Logf("HOST_EXIT graceful stop begin timeout=%dms ready=%d state=%d", timeoutMs, ready_ ? 1 : 0,
         (int)instState_);
    if (!StopInstanceAndWait(timeoutMs, "host-exit", true)) {
        LogLine("HOST_EXIT stop failed");
        return false;
    }
    LogLine("HOST_EXIT graceful stop finished");
    return true;
}

/* Free-window / fixed-orientation mode (see docs\待做\P0-自由窗口可调大小-工单.md):
 * pool displays keep ROTATION_0 via ignore-orientation-request; launch-time
 * compat OVERRIDE_ANY_ORIENTATION_TO_USER lets an app lay out for the display
 * user orientation (landscape 1280x720) and fill the screen instead of being
 * letterboxed. Both are best-effort and individually switchable for fallback. */
static bool FixedOrientationMode() {
    static const bool on = (EnvStr("P0MGR_FIXED_ORIENTATION", "1") != "0");
    return on;
}
static bool CompatFillMode() {
    static const bool on = (EnvStr("P0MGR_COMPAT_FILL", "1") != "0");
    return on;
}

void Engine::ApplyFixedOrientation() {
    fixedOrientationActive_ = false;
    if (!FixedOrientationMode()) {
        LogLine("ATTACH fixed-orientation disabled (P0MGR_FIXED_ORIENTATION=0)");
        return;
    }
    const std::string su = SuPrefix();
    /* Single serial round-trip for all pool displays: each separate Run costs
     * ~0.3-0.8s over the serial console; batching the set+get for 2/3/4 cuts
     * the cold-attach fixed-orientation phase from ~3s to one command. */
    const std::string script =
        "exec 0</dev/null; "
        "wm set-ignore-orientation-request -d 2 true; "
        "wm set-ignore-orientation-request -d 3 true; "
        "wm set-ignore-orientation-request -d 4 true; "
        "or=1; "
        "wm get-ignore-orientation-request -d 2 2>/dev/null | "
        "grep -q 'ignoreOrientationRequest true for displayId=2' || or=0; "
        "wm get-ignore-orientation-request -d 3 2>/dev/null | "
        "grep -q 'ignoreOrientationRequest true for displayId=3' || or=0; "
        "wm get-ignore-orientation-request -d 4 2>/dev/null | "
        "grep -q 'ignoreOrientationRequest true for displayId=4' || or=0; "
        "echo P0OR=\\$or";
    bool allOk = false;
    std::string out;
    /* Kernel console logs can splice into the serial output during boot.
     * The guest command echoes a single compact token P0OR=1 only when all
     * three displays verify; retry if the token was mangled. */
    for (int attempt = 0; attempt < 3 && !allOk; ++attempt) {
        out = serial_.Run(su + " sh -c \"" + script + "\"", 20000, false, 0);
        allOk = out.find("P0OR=1") != std::string::npos;
        Logf("ATTACH fixed-orientation verify attempt=%d ok=%d out=[%s]", attempt + 1,
             allOk ? 1 : 0, out.c_str());
        if (!allOk) Sleep(150);
    }
    for (int s : kScreens) Logf("ATTACH fixed-orientation disp=%d ok=%d", s, allOk ? 1 : 0);
    fixedOrientationActive_ = allOk;
    if (allOk) {
        /* Reset any host-side rotation left from an earlier manager/QEMU run. */
        for (int s : kScreens) {
            if (ctl_.SetRotation(s, 0)) lastSentRot_[s] = 0;
        }
    }
    Logf("ATTACH fixed-orientation active=%d (fallback auto-rotation=%d)", allOk ? 1 : 0,
         allOk ? 0 : 1);
}

bool Engine::EnsureCompatFill(const std::string& pkg) {
    if (!CompatFillMode() || pkg.empty()) return false;
    if (compatApplied_.count(pkg)) return true;
    /* Change 310816437: SCREEN_ORIENTATION_USER overrides the Activity's
     * fixed portrait request on ignoreOrientationRequest displays. Enable via
     * shell before start; am compat kills a running copy by default (desired
     * for snapshot relaunch), and p0mgr issues am start right after. */
    std::string out = serial_.Run(
        "am compat enable OVERRIDE_ANY_ORIENTATION_TO_USER " + pkg, 15000, true, 0);
    bool err = (out.find("Error") != std::string::npos ||
                out.find("Exception") != std::string::npos ||
                out.find("Unknown") != std::string::npos ||
                out.find("not found") != std::string::npos);
    Logf("COMPAT_FILL pkg=%s ok=%d out=[%s]", pkg.c_str(), err ? 0 : 1, out.c_str());
    if (!err) compatApplied_.insert(pkg);
    return !err;
}

/* ---------- guest 默认语言跟随 Windows 显示语言（2026-12-25） ----------
 * 目标：默认让 guest 系统语言与 Windows 显示语言一致（中文 Windows → zh-CN）。
 * 机制：API 36 的系统语言以 Settings.System.system_locales 为准、persist.sys.locale 做兼容，
 *       两者仅在启动时读取；因此首次/宿主语言变化时经 root shell 写入两者并重启一次 zygote
 *       （软重启 framework，不重启内核/QEMU），之后 userdata 持久化，后续启动零开销。
 * 状态：/data/local/tmp/p0-locale 记录上次已对齐的宿主语言；用户在 guest 内手动改语言
 *       或宿主语言未变化时不再强制覆盖（只有宿主语言变化/首次才会重新对齐）。
 * 开关：P0MGR_GUEST_LOCALE=host（默认，跟随 Windows）；off/0 禁用；或指定如 zh-CN。 */
static std::string HostGuestLocaleTag() {
    std::string env = Trim(EnvStr("P0MGR_GUEST_LOCALE", "host"));
    std::string low = LowerAscii(env);
    if (low == "off" || low == "0" || low == "none" || low == "disable") return std::string();
    if (low.empty() || low == "host" || low == "auto") {
        wchar_t buf[LOCALE_NAME_MAX_LENGTH] = {};
        LANGID lang = GetUserDefaultUILanguage();
        LCID lcid = MAKELCID(lang, SORT_DEFAULT);
        int n = LCIDToLocaleName(lcid, buf, LOCALE_NAME_MAX_LENGTH, 0);
        if (n <= 0) n = GetUserDefaultLocaleName(buf, LOCALE_NAME_MAX_LENGTH);
        if (n <= 0) return std::string();
        env = WideToUtf8(buf);
    }
    std::string out;
    for (char c : env) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-')
            out.push_back(c);
        else if (c == '_')
            out.push_back('-');
        if (out.size() >= 32) break;
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    return out;
}

/* 归一化为 "语言[-地区]"：忽略大小写/下划线/脚本子标签/en-US,zh-CN 只取首选。 */
static std::string NormalizeLocaleTag(const std::string& raw) {
    std::string s = Trim(raw);
    if (s.empty() || s == "null") return std::string();
    size_t comma = s.find(',');
    if (comma != std::string::npos) s = s.substr(0, comma);
    s = LowerAscii(s);
    for (char& c : s)
        if (c == '_') c = '-';
    std::string lang, region;
    size_t p = 0;
    while (p <= s.size()) {
        size_t q = s.find('-', p);
        std::string part = s.substr(p, q == std::string::npos ? std::string::npos : q - p);
        if (lang.empty())
            lang = part;
        else if (region.empty() && part.size() == 2)
            region = part;
        if (q == std::string::npos) break;
        p = q + 1;
    }
    if (lang.empty()) return std::string();
    return region.empty() ? lang : lang + "-" + region;
}

static std::string LocaleMarkerValue(const std::string& out, const char* key) {
    const size_t klen = strlen(key);
    for (const auto& l : SplitLines(out)) {
        std::string t = Trim(l);
        /* 只认行首标记：串口会回显整条命令行（里面也含 "echo P0LOC_..." 字面量），
         * 若用子串匹配会把回显行误当结果；真实输出行以 marker 开头。 */
        if (t.rfind(key, 0) != 0) continue;
        std::string v = Trim(t.substr(klen));
        /* 启动期 ttyS0 可能混入内核/init 日志（同一行尾部拼接），取首个 token 截断。 */
        size_t sp = v.find_first_of(" \t\r");
        if (sp != std::string::npos) v = v.substr(0, sp);
        return v;
    }
    return std::string();
}

bool Engine::EnsureGuestLocale() {
    if (!serial_.alive()) return false;
    const std::string want = HostGuestLocaleTag();
    if (want.empty()) {
        Logf("LOCALE skip reason=disabled_by_env");
        return true;
    }
    const std::string su = SuPrefix();
    {
        /* Attach 可能落在仍处于启动中的实例上（Startup 收养已有 QEMU）：framework 未起时
         * settings/zygote 都不可用，先确认 boot_completed=1 再动，避免 boot 中途重启 zygote。 */
        std::string bv = serial_.Run("getprop sys.boot_completed", 5000, false, 0);
        bool booted = false;
        for (const auto& l : SplitLines(bv))
            if (Trim(l) == "1") {
                booted = true;
                break;
            }
        if (!booted) {
            Logf("LOCALE skip reason=guest_booting");
            return false;
        }
    }
    const std::string probe = serial_.Run(
        su + " sh -c \"exec 0</dev/null 2>/dev/null; echo 1 > /proc/sys/kernel/printk 2>/dev/null; "
             "echo P0LOC_S=$(settings get system system_locales); "
             "echo P0LOC_P=$(getprop persist.sys.locale); "
             "echo P0LOC_R=$(getprop ro.product.locale); "
             "echo P0LOC_M=$(cat /data/local/tmp/p0-locale 2>/dev/null)\"",
        10000, true, 0);
    std::string sVal = LocaleMarkerValue(probe, "P0LOC_S=");
    std::string pVal = LocaleMarkerValue(probe, "P0LOC_P=");
    std::string rVal = LocaleMarkerValue(probe, "P0LOC_R=");
    std::string mVal = LocaleMarkerValue(probe, "P0LOC_M=");
    if (sVal.empty() && pVal.empty() && rVal.empty() && mVal.empty()) {
        Logf("LOCALE skip reason=probe_failed out=[%s]", probe.substr(0, 200).c_str());
        return false;
    }
    auto valid = [](const std::string& v) { return !v.empty() && v != "null"; };
    const std::string eff = valid(sVal) ? sVal : (valid(pVal) ? pVal : rVal);
    const std::string nwant = NormalizeLocaleTag(want);
    if (NormalizeLocaleTag(mVal) == nwant) {
        Logf("LOCALE skip host=%s guest=%s marker=%s (already aligned earlier)", want.c_str(),
             eff.c_str(), mVal.c_str());
        return true;
    }
    if (NormalizeLocaleTag(eff) == nwant) {
        serial_.Run(su + " sh -c \"mkdir -p /data/local/tmp; echo " + want +
                        " > /data/local/tmp/p0-locale\"",
                    5000, false, 0);
        Logf("LOCALE skip host=%s guest=%s (already aligned, marker written)", want.c_str(), eff.c_str());
        return true;
    }
    if (localeAttempted_) {
        Logf("LOCALE skip host=%s guest=%s (apply already attempted for this instance)", want.c_str(),
             eff.c_str());
        return false;
    }
    localeAttempted_ = true;
    const uint64_t t0 = NowMs();
    Logf("LOCALE apply host=%s guest_before=[%s] settings=[%s] persist=[%s] ro=[%s]", want.c_str(),
         eff.c_str(), sVal.c_str(), pVal.c_str(), rVal.c_str());
    /* 1) 写入 Settings.System.system_locales（API 33+ 权威来源）与 persist.sys.locale（兼容/早期读取） */
    std::string setOut = serial_.Run(
        su + " sh -c \"exec 0</dev/null >/dev/null 2>&1; "
             "settings put system system_locales " + want + "; "
             "setprop persist.sys.locale " + want + "; "
             "echo P0LOCSET\"",
        12000, false, 0);
    std::string rb = serial_.Run(
        su + " sh -c \"exec 0</dev/null 2>/dev/null; echo 1 > /proc/sys/kernel/printk 2>/dev/null; "
             "echo P0LOC2_S=$(settings get system system_locales); "
             "echo P0LOC2_P=$(getprop persist.sys.locale)\"",
        8000, true, 0);
    std::string s2 = LocaleMarkerValue(rb, "P0LOC2_S=");
    std::string p2 = LocaleMarkerValue(rb, "P0LOC2_P=");
    Logf("LOCALE set readback settings=[%s] persist=[%s] setOut=[%s]", s2.c_str(), p2.c_str(),
         setOut.substr(0, 120).c_str());
    if (NormalizeLocaleTag(p2) != nwant) {
        /* setprop 被 SELinux/property_service 拒绝时的兜底：直接写持久属性文件，init 下次启动读取 */
        serial_.Run(
            su + " sh -c \"exec 0</dev/null >/dev/null 2>&1; "
                 "mkdir -p /data/property; printf '%s' " + want +
                 " > /data/property/persist.sys.locale; "
                 "chown system system /data/property/persist.sys.locale; "
                 "chmod 600 /data/property/persist.sys.locale; "
                 "restorecon /data/property/persist.sys.locale 2>/dev/null; true\"",
            8000, false, 0);
        Logf("LOCALE persist fallback file write done (prop=[%s])", p2.c_str());
    }
    if (NormalizeLocaleTag(s2) != nwant)
        Logf("LOCALE warn settings readback=[%s] want=%s (continuing)", s2.c_str(), want.c_str());
    /* 2) 记录旧 system_server pid，soft-restart zygote 让 framework 以新语言启动 */
    std::string oldPidOut = serial_.Run("pidof system_server", 5000, true, 0);
    std::string oldPid;
    for (const auto& l : SplitLines(oldPidOut)) {
        std::string t = Trim(l);
        if (t.empty()) continue;
        bool digits = true;
        for (char c : t)
            if (!isdigit((unsigned char)c)) digits = false;
        if (digits) {
            oldPid = t;
            break;
        }
    }
    std::string rs = serial_.Run(
        su + " sh -c \"exec 0</dev/null >/dev/null 2>&1; setprop ctl.restart zygote; echo P0LOCRST\"",
        8000, false, 0);
    Logf("LOCALE restart request old_system_server=[%s] out=[%s]", oldPid.c_str(), rs.substr(0, 120).c_str());
    /* 3) 等待新 system_server 起来且 settings/persist 已可读为目标语言 */
    const uint64_t deadline = NowMs() + 90000;
    bool ready = false;
    std::string lastS, lastP, lastPid, lastLauncher;
    while (NowMs() < deadline && !stop_) {
        Sleep(1200);
        std::string w = serial_.Run(
            su + " sh -c \"exec 0</dev/null 2>/dev/null; echo 1 > /proc/sys/kernel/printk 2>/dev/null; "
                 "echo P0LOCW_P=$(getprop persist.sys.locale); "
                 "echo P0LOCW_S=$(settings get system system_locales); "
                 "echo P0LOCW_PID=$(pidof system_server); "
                 "echo P0LOCW_L=$(pidof com.android.launcher3)\"",
            8000, false, 0);
        lastP = LocaleMarkerValue(w, "P0LOCW_P=");
        lastS = LocaleMarkerValue(w, "P0LOCW_S=");
        lastPid = LocaleMarkerValue(w, "P0LOCW_PID=");
        lastLauncher = LocaleMarkerValue(w, "P0LOCW_L=");
        bool newServer = !lastPid.empty() && lastPid != oldPid && lastPid.find(' ') == std::string::npos;
        std::string effNow = (lastS != "" && lastS != "null") ? lastS : lastP;
        if (newServer && NormalizeLocaleTag(effNow) == nwant) {
            ready = true;
            break;
        }
    }
    /* 框架已起：最多再等 25s 让 launcher 重新起来（不达标只记日志，不阻塞 attach） */
    if (ready && lastLauncher.empty()) {
        const uint64_t ldeadline = NowMs() + 25000;
        while (NowMs() < ldeadline && !stop_) {
            Sleep(1000);
            std::string lp = serial_.Run("pidof com.android.launcher3", 5000, false, 0);
            for (const auto& l : SplitLines(lp)) {
                std::string t = Trim(l);
                bool digits = !t.empty();
                for (char c : t)
                    if (!isdigit((unsigned char)c)) digits = false;
                if (digits) {
                    lastLauncher = t;
                    break;
                }
            }
            if (!lastLauncher.empty()) break;
        }
    }
    if (ready) {
        serial_.Run(su + " sh -c \"mkdir -p /data/local/tmp; echo " + want +
                        " > /data/local/tmp/p0-locale\"",
                    5000, false, 0);
    }
    Logf("LOCALE restart wait=%s elapsed_ms=%llu system_server=[%s] launcher=[%s] settings=[%s] persist=[%s] host=%s",
         ready ? "OK" : "TIMEOUT", (unsigned long long)(NowMs() - t0), lastPid.c_str(), lastLauncher.c_str(),
         lastS.c_str(), lastP.c_str(), want.c_str());
    return ready;
}

bool Engine::AttachAll() {
    int serialPort = EnvInt("P0MGR_SERIAL_PORT", 7002);
    if (IsM1ConsoleRunning(serialPort)) {
        LogLine("ATTACH abort: m1-console.py holds serial");
        std::lock_guard<std::mutex> g(mu_);
        lastError_ = L"检测到 m1-console.py 正在占用串口 " + std::to_wstring(serialPort) +
                     L"。\n管理器运行期必须是串口唯一客户端，请先停止该脚本再重试（管理器不会强杀它）。";
        return false;
    }
    /* 新管理器接管一个此前停在 idle QMP stop 的实例时，先把 vCPU 恢复，
     * 否则后续串口探测会一直等不到 guest 响应。 */
    {
        int qmpPort = EnvInt("P0MGR_QMP_PORT", 14466);
        QmpBalloonClient qmp;
        std::string st;
        if (qmp.Connect(qmpPort) && qmp.QueryStatus(st) && st == "paused") {
            bool resumed = qmp.ContVm();
            Logf("ATTACH qemu paused -> cont ok=%d", resumed ? 1 : 0);
            if (resumed) Sleep(150);
        }
    }
    std::wstring pipe = Utf8ToWide(EnvStr("P0MGR_CTL_PIPE", "\\\\.\\pipe\\p0ctl"));
    bool ctlOk = ctl_.alive();  /* ColdBoot may have connected early for loading windows */
    uint64_t t0 = NowMs();
    while (!ctlOk && NowMs() - t0 < 30000) {
        if (ctl_.Connect(pipe, 1500)) {
            ctlOk = true;
            break;
        }
        if (stop_) return false;
        Sleep(500);
    }
    if (!ctlOk) {
        Logf("ATTACH abort: p0ctl pipe unavailable %s", WideToUtf8(pipe).c_str());
        std::lock_guard<std::mutex> g(mu_);
        lastError_ = L"无法连接 p0ctl 管道：QEMU 侧管道服务未就绪（TK-C 未合入或实例未启动）。";
        return false;
    }
    /* task 1: push the freeze presentation mode before any window work so
     * QEMU and the manager agree from the first freeze on. Best-effort:
     * an old QEMU without SET_FREEZE_MASK just logs ok=0. */
    Logf("ATTACH freezeMask=%d push=%d", freezeMask_ ? 1 : 0, ctl_.SetFreezeMask(freezeMask_) ? 1 : 0);
    /* task 2: shield guest disp0 (status bar/taskbar screen) in QEMU too:
     * slot0 rejects SET_APP and stays hidden. */
    Logf("ATTACH mainShield push=%d", ctl_.SetMainShield(true) ? 1 : 0);
    ctl_.SetCloseReqHandler([this](int disp, const std::string& pkgIn) {
        std::string pkg = pkgIn;
        if (pkg.empty()) {
            std::lock_guard<std::mutex> g(mu_);
            auto it = owner_.find(disp);
            if (it != owner_.end()) pkg = it->second;
        }
        if (!pkg.empty()) {
            Logf("EVENT CLOSE_REQ disp=%d pkg=%s", disp, pkg.c_str());
            PostClose(pkg);
        } else {
            Logf("EVENT CLOSE_REQ disp=%d (no app)", disp);
        }
    });
    ctl_.SetSnapshotClickHandler([this](int disp, const std::string& pkgIn) {
        /* User clicked / foregrounded a frozen app window: thaw it via the
         * normal launch path (rebinds live in its own frame). */
        std::string pkg = pkgIn;
        if (pkg.empty()) {
            std::lock_guard<std::mutex> g(mu_);
            auto it = owner_.find(disp);
            if (it != owner_.end()) pkg = it->second;
        }
        if (!pkg.empty()) {
            Logf("EVENT SNAPSHOT_CLICK disp=%d pkg=%s", disp, pkg.c_str());
            PostLaunch(pkg);
        } else {
            Logf("EVENT SNAPSHOT_CLICK disp=%d (no app)", disp);
        }
    });
    /* 宿主窗口标题栏左上角返回键：QEMU 已把 KEY_BACK 发给 guest，同时经
     * p0ctl 上报 BACK_KEY。这里只记录证据，退出/不退出由对账 Phase 2 判。 */
    ctl_.SetBackKeyHandler([this](int disp, const std::string& pkgIn) {
        std::string pkg = pkgIn;
        if (pkg.empty()) {
            std::lock_guard<std::mutex> g(mu_);
            auto it = owner_.find(disp);
            if (it != owner_.end()) pkg = it->second;
        }
        Logf("EVENT BACK_KEY disp=%d pkg=%s", disp, pkg.empty() ? "(no app)" : pkg.c_str());
        if (pkg.empty()) return;
        std::lock_guard<std::mutex> g(mu_);
        backKey_[disp] = BackKey{pkg, NowMs()};
    });
    ctl_.SetAppMinimizedHandler([this](int disp, bool minimized, const std::string& pkg) {
        if (disp != 0 && !IsManagedScreen(disp)) return;
        Logf("EVENT %s disp=%d pkg=%s", minimized ? "APP_MINIMIZED" : "APP_RESTORED", disp,
             pkg.empty() ? "(no app)" : pkg.c_str());
        Enqueue(TaskKind::WindowVis,
                std::to_string(disp) + "|" + (minimized ? "0" : "1") + "|" + pkg);
    });
    /* P0 H3: 宿主 P0AppFrame 自由缩放提交（WM_EXITSIZEMOVE / 最大化 / 程序化
     * SetWindowPos）。worker 串口执行 `wm size WxH -d N`，回读确认后下发
     * SET_LOGICAL_SIZE 让 host composer 按逻辑尺寸重映射输出。 */
    ctl_.SetAppResizedHandler([this](int disp, int w, int h, const std::string& pkg) {
        if (disp <= 0 || !IsManagedScreen(disp)) return;
        if (w < 240 || h < 240 || w > 4096 || h > 4096) return;
        Logf("EVENT APP_RESIZED disp=%d w=%d h=%d pkg=%s", disp, w, h,
             pkg.empty() ? "(no app)" : pkg.c_str());
        Enqueue(TaskKind::AppResize,
                std::to_string(disp) + "|" + std::to_string(w) + "|" + std::to_string(h) + "|" + pkg);
    });

    std::vector<CtlWindow> wins;
    if (!ctl_.Enum(wins)) {
        std::lock_guard<std::mutex> g(mu_);
        lastError_ = L"ENUM 失败：无法枚举 QEMU 池窗。";
        return false;
    }
    {
        std::lock_guard<std::mutex> g(mu_);
        wins_ = wins;
    }
    Logf("ATTACH ENUM windows=%zu", wins.size());

    const std::string su = SuPrefix();
    bool serialReused = serial_.alive();
    if (!serialReused) {
        if (!serial_.Connect(serialPort, 30000)) {
            std::lock_guard<std::mutex> g(mu_);
            lastError_ = L"串口 7002 连接失败（实例未起或串口 socket 未开）。";
            return false;
        }
        /* A fresh connection must prove shell semantics before anything else.
         * On cold boot ColdBoot already ran many getprop commands on this
         * socket, so reconnecting and re-probing only wastes ~1s. */
        if (!serial_.Probe()) {
            std::lock_guard<std::mutex> g(mu_);
            lastError_ =
                L"串口探针失败：命令语义不完整。\n常见原因：m1-console.py 或其它进程已占用 7002（管理器运行期须独占）。";
            return false;
        }
    } else {
        Logf("ATTACH serial reuse existing cold-boot link");
    }
    /* Bring up the virtio-net eth0 control path as soon as su is usable:
     * Android's policy rules only lookup per-network/legacy tables for
     * unmarked sockets, and libnetd_client marks Java/app sockets with the
     * WiFi netId once framework brings it up.  A priority-100 rule scoped to
     * 10.0.2.2/32 into table 300 (host route via eth0) beats both and only
     * affects control traffic; ordinary internet/WiFi routing is untouched. */
    bool ethControl = false;
    {
        /* Fast path: vendor init rc p0-eth usually configured eth0 before the
         * serial console is usable. Probe with a plain shell command (no su)
         * so we skip the serial su round-trip entirely. */
        const std::string ethCheck =
            "(ip addr show eth0 2>/dev/null | grep -q '10.0.2.15') && "
            "(ip rule 2>/dev/null | grep -q 'to 10.0.2.2 lookup 300') && "
            "echo P0ET\"\"H_INIT=1 || echo P0ET\"\"H_INIT=0";
        std::string initOut = serial_.Run(ethCheck, 5000, false, 0);
        ethControl = initOut.find("P0ETH_INIT=1") != std::string::npos;
        Logf("ATTACH eth0 init-rc probe ok=%d", ethControl ? 1 : 0);
    }
    if (!ethControl) {
        const std::string ethCmd = su +
            " sh -c 'exec 0</dev/null; "
            "ip link set eth0 up 2>&1; "
            "ip addr add 10.0.2.15/24 dev eth0 2>&1; "
            "ip route replace 10.0.2.2/32 dev eth0 table 300 2>&1; "
            "ip rule | grep -q lookup.300 || "
            "ip rule add priority 100 to 10.0.2.2/32 lookup 300 2>&1; "
            "echo P0ET\"\"H=$(ip rule | grep -c lookup.300); ip rule | head -3'";
        for (int attempt = 0; attempt < 4 && !ethControl; ++attempt) {
            std::string out = serial_.Run(ethCmd, 5000, false, 0);
            ethControl = out.find("P0ETH=1") != std::string::npos;
            std::string tail = out.size() > 420 ? out.substr(out.size() - 420) : out;
            Logf("ATTACH eth0 control fallback attempt=%d ok=%d tail=[%s]", attempt + 1,
                 ethControl ? 1 : 0, tail.c_str());
            if (!ethControl) Sleep(200);
        }
    }
    /* guest 语言默认跟随 Windows 显示语言：已对齐时只多一次轻量查询；首次/语言变化时
     * 写 system_locales + persist.sys.locale 并重启一次 zygote（放在 agent/helper 之前，
     * 避免 zygote 重启打断刚建立的 helper/agent 连接）。 */
    EnsureGuestLocale();
    /* Open the agent listener and send LIST as early as possible: the guest
     * agent dials in on its own 5s schedule, so overlapping the wait with all
     * remaining serial/network attach work removes ~1-3s from GUI_READY. */
    std::vector<CatalogApp> apps;
    std::string err;
    bool agentOk = false;
    std::thread agentTh;
    if (!stop_) {
        agentTh = std::thread([this, &apps, &err, &agentOk] { agentOk = agent_.List(apps, err); });
    }
    /* §43 + refresh-rate: one serial round-trip for both tty baud and the
     * 120Hz framework override (each Run is a full serial write/read cycle). */
    {
        const std::string bootCmd = "stty -F /dev/ttyS0 115200 2>/dev/null; " + su +
            " sh -c \"exec 0</dev/null; "
            "setprop ctl.stop dhcpclient_wifi 2>/dev/null; "
            "cmd wifi connect-network AndroidWifi open </dev/null >/dev/null 2>&1 & "
            "settings put system peak_refresh_rate 120; "
            "settings put system min_refresh_rate 120; echo RATEOK\"";
        std::string br = serial_.Run(bootCmd, 15000, false, 0);
        Logf("ATTACH serial baud -> 115200 refresh-rate peak/min -> 120 ok=%d out=[%s]",
             br.find("RATEOK") != std::string::npos ? 1 : 0, br.c_str());
    }
    /* Fixed-orientation is guest-local and can run while AndroidWifi is still
     * finishing its background p0-wifi oneshot; do it before waiting on the
     * network route so the two overlap. */
    compatApplied_.clear();
    ApplyFixedOrientation();
    /* WiFi prep (ported from api36/wifi-prep.ps1): p0mgr is the sole client
     * of serial 7002, so the standalone script is skipped when p0mgr manages
     * the instance. Stop the vendor dhcpclient (which takes a no-gateway
     * lease), let framework Wifi connect AndroidWifi, then add the fallback
     * default route. Best-effort; do not fail attach if WiFi is unavailable.
     * Faster boot_completed detection lands attach before the guest p0-wifi
     * oneshot finishes: check the route with a lightweight shell command (no
     * su spawn) and let the service settle before kicking connect-network,
     * then fall back to an explicit add. */
    if (!ethControl) {
    {
        uint64_t wt0 = NowMs();
        auto hasRoute = [&](std::string& out) {
            out = serial_.Run("ip route 2>/dev/null | head -5", 5000, false, 0);
            return out.find("default via 10.0.2.2") != std::string::npos;
        };
        const std::string wifiCmd = su +
            " sh -c \"exec 0</dev/null 2>&1; echo 1 > /proc/sys/kernel/printk; "
            "setprop ctl.stop dhcpclient_wifi; "
            "cmd wifi connect-network AndroidWifi open 2>&1 | head -2\"";
        std::string rc;
        if (!hasRoute(rc)) {
            const uint64_t deadline = wt0 + 14000;
            int attempt = 0;
            std::string rr;
            while (NowMs() < deadline) {
                if (attempt < 2) {
                    std::string r = serial_.Run(wifiCmd, 20000, false, 0);
                    Logf("ATTACH wifi kick%d out=[%s]", attempt, r.c_str());
                    Sleep(350);
                }
                rr = serial_.Run(
                    su + " sh -c \"exec 0</dev/null; "
                    "ip route add default via 10.0.2.2 dev wlan0 2>/dev/null; ip route 2>/dev/null | head -3\"",
                    5000, false, 0);
                if (rr.find("default via 10.0.2.2") != std::string::npos) {
                    rc = rr;
                    Logf("ATTACH wifi route ready attempt=%d out=[%s]", attempt, rr.c_str());
                    break;
                }
                ++attempt;
                Sleep(450);
            }
            if (rc.find("default via 10.0.2.2") == std::string::npos) {
                rc = rr;
                Logf("ATTACH wifi route add failed out=[%s]", rr.c_str());
            }
        }
        Logf("ATTACH wifi ready cost=%llums route=%d out=[%s]",
             (unsigned long long)(NowMs() - wt0),
             rc.find("default via 10.0.2.2") != std::string::npos ? 1 : 0, rc.c_str());
    }
    } else {
        Logf("ATTACH wifi wait skipped: eth0 control active (wifi kicked in background)");
    }
    /* §44 Scheme A: deploy/reuse the resident guest helper (app_process
     * in the zygote namespace) so am-start / top queries leave the serial
     * console. Best-effort: any failure keeps the serial paths below. */
    helperUsable_ = helper_.Deploy(serial_, freshColdBoot_);
    Logf("ATTACH amhelper usable=%d", helperUsable_ ? 1 : 0);
    if (helperUsable_) {
        /* 让 guest logcat 持续写到 QEMU 的 hvc1（宿主 log\guest-logcat.txt），
         * 这样 system_server Watchdog / ANR 现场不用 adb 也能留下来。 */
        std::string lcCmd = SuPrefix() +
            " sh -c \"pkill -x logcat 2>/dev/null; "
            "(logcat -b main -b system -b crash -b events -v threadtime >/dev/hvc1 2>&1 </dev/null &)\"";
        std::string lcOut = serial_.Run(lcCmd, 4000, false, 100);
        Logf("ATTACH logcat capture out=[%s]", lcOut.substr(0, 160).c_str());
    }
    // HIDE 全池窗（隐藏启动基线）
    for (const auto& w : wins) ctl_.Hide(w.dispGuest);
    Logf("ATTACH hid %zu pool windows", wins.size());
    /* P2-3: SurfaceFlinger renders every powered display each refresh, even with
     * no activity (guest composer ~66% CPU and external enq/paint ~140/s per
     * idle display, stealing the shared post worker from the active screen).
     * Fresh managed pool displays start empty, so power them OFF until an app is
     * actually bound there; SetDisplayPower(true) happens right before binding.
     * IMPORTANT: scan guest tops BEFORE powering anything off. A display with a
     * live app must stay ON (powering it off removes its topResumedActivity from
     * dumpsys and Reconcile would orphan the app on re-attach). */
    {
        std::map<int, std::string> initTops;
        ScanTops(initTops, true);
        std::set<int> keepOn;
        {
            std::lock_guard<std::mutex> g(mu_);
            dispPowerOn_.clear();
            winMin_.clear();
            for (int s : kScreens) {
                auto it = initTops.find(s);
                bool hasTop = (it != initTops.end() && !it->second.empty() &&
                               it->second.find("launcher") == std::string::npos);
                if (hasTop) {
                    dispPowerOn_[s] = true; /* already ON; do NOT send power command */
                    keepOn.insert(s);
                    Logf("ATTACH keep disp=%d ON (top=%s)", s, it->second.c_str());
                }
            }
        }
        /* Main pool screen is never used by p0mgr; power it OFF too. Verified
         * all displays OFF -> power-reset target -> am start still works.
         * Batch all power-off commands into one serial script (4 separate
         * Runs cost ~0.6-1.5s of serial round-trips at cold attach). */
        std::vector<int> toOff;
        for (int s : kScreens)
            if (!keepOn.count(s)) toOff.push_back(s);
        toOff.push_back(0);
        if (!toOff.empty()) {
            std::string script = "exec 0</dev/null >/dev/null 2>&1; ";
            for (int d : toOff) script += "cmd display power-off " + std::to_string(d) + "; ";
            script += "echo __P0_POWER_OFF__";
            std::string pr = serial_.Run(su + " sh -c \"" + script + "\"", 15000, false, 0);
            {
                std::lock_guard<std::mutex> g(mu_);
                for (int d : toOff) dispPowerOn_[d] = false;
            }
            Logf("ATTACH power off batch n=%zu out=[%s]", toOff.size(), pr.c_str());
        }
    }
    Logf("ATTACH display power synced (main 0 + empty managed displays OFF)");

    if (agentTh.joinable()) agentTh.join();
    if (agentOk) {
        bool changed = false;
        {
            std::lock_guard<std::mutex> g(mu_);
            changed = !SameCatalog(apps_, apps);
            for (auto& a : apps) state_.emplace(a.pkg, AppRuntime{});
            if (changed) apps_ = apps;
        }
        if (changed) {
            for (auto& a : apps) CatalogStore::WriteIcons(a.pkg, a.iconPng);
            CatalogStore::Save(apps);
        }
        Logf("ATTACH catalog apps=%zu changed=%d", apps.size(), changed ? 1 : 0);
    } else {
        Logf("ATTACH agent LIST failed err=%s（先用缓存）", err.c_str());
        std::lock_guard<std::mutex> g(mu_);
        lastError_ = L"目录服务 LIST 失败：" + Utf8ToWide(err) + L"\n已使用本地缓存目录。";
    }
    DrainPendingLoading();
    {
        std::lock_guard<std::mutex> g(pendingLoadingMu_);
        pendingLoading_.clear();
    }
    dataResizePending_ = true;
    dataResizeAttempts_ = 0;
    dataResizeNextMs_ = 0;
    densityState_.clear();
    densityFrameHwnd_.clear();
    fontScaleState_ = FontScaleState{};
    ready_ = true;
    ApplyQemuMemoryPriority("attach");
    ApplyAllDisplayDensities("attach");
    /* 浏览器直通配套：attach 完成后检查 APK 与默认浏览器角色（mock 测试不跑，避免污染串口断言） */
    if (!EnvFlag("P0MGR_TEST") && BrowserPassThrough()) Enqueue(TaskKind::BrowserProvision, "auto");
        if (!EnvFlag("P0MGR_TEST") && GetFileShareConfig().enabled) Enqueue(TaskKind::ShareProvision, "auto");
    Logf("GUI_READY apps=%zu", Apps().size());
    if (ui_) PostMessageW(ui_, WM_P0_READY, 0, 0);
    return true;
}

// ---------------- 生命周期 ----------------
int Engine::PickFreeScreen() {
    std::lock_guard<std::mutex> g(mu_);
    for (int i = 0; i < 3; ++i) {
        int idx = (rr_ + i) % 3;
        int disp = kScreens[idx];
        auto it = owner_.find(disp);
        bool free = (it == owner_.end()) || (state_[it->second].st == RunState::NotRunning);
        if (free) {
            rr_ = (idx + 1) % 3;
            return disp;
        }
    }
    return -1;
}

/* 找一块“不是 exceptDisp”的空闲池屏（跨应用跳转要给新应用另开窗口，
 * 不能抢当前这块）。-1 = 池满。 */
int Engine::PickFreeScreenExcept(int exceptDisp) {
    std::lock_guard<std::mutex> g(mu_);
    for (int i = 0; i < 3; ++i) {
        int idx = (rr_ + i) % 3;
        int disp = kScreens[idx];
        if (disp == exceptDisp) continue;
        auto it = owner_.find(disp);
        bool free = (it == owner_.end()) || (state_[it->second].st == RunState::NotRunning);
        if (free) {
            rr_ = (idx + 1) % 3;
            return disp;
        }
    }
    return -1;
}

std::string Engine::PickLruVictim(const std::string& exclude) {
    std::lock_guard<std::mutex> g(mu_);
    std::string best;
    uint64_t bestT = UINT64_MAX;
    for (const auto& kv : owner_) {
        const std::string& pkg = kv.second;
        if (pkg == exclude) continue;
        auto st = state_.find(pkg);
        if (st == state_.end() || st->second.st != RunState::Live) continue;
        auto lt = lru_.find(kv.first);
        uint64_t t = lt == lru_.end() ? 0 : lt->second;
        if (t < bestT) {
            bestT = t;
            best = pkg;
        }
    }
    return best;
}

void Engine::ActivateApp(const std::string& pkg) {
    /* Foreground the app's OWN frame (per-app windows, lifecycle v2).
     * Refresh ENUM first: a just-created frame is not in wins_ yet. */
    std::vector<CtlWindow> wins;
    std::vector<CtlApp> apps;
    if (!ctl_.Enum(wins, 15000, &apps)) return;
    {
        std::lock_guard<std::mutex> g(mu_);
        wins_ = wins;
    }
    for (const auto& a : apps) {
        if (a.pkg == pkg && a.hwnd) {
            HWND hwnd = (HWND)(uintptr_t)a.hwnd;
            if (IsWindow(hwnd)) {
                if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
                SetForegroundWindow(hwnd);
            }
            if (a.dispGuest >= 0) {
                SetWindowMinimized(a.dispGuest, false);
                SetDisplayPower(a.dispGuest, true);
            }
            break;
        }
    }
}

/* Phase 1 D: after a user-initiated close's force-stop has completed, wait
 * 5s with debounce. Another user close inside the window resets the 5s;
 * once the last close has been quiet for 5s, run guest drop_caches once. */
void Engine::ScheduleDropCache(const std::string& pkg) {
    if (EnvStr("P0MGR_DROPCACHE", "1") == "0") {
        Logf("DROPCACHE disabled pkg=%s", pkg.c_str());
        return;
    }
    bool resetting = dropCacheDueMs_ != 0;
    int delayMs = EnvInt("P0MGR_DROPCACHE_DELAY_MS", 5000);
    if (delayMs < 0) delayMs = 0;
    dropCacheDueMs_ = NowMs() + (uint64_t)delayMs;
    dropCachePkg_ = pkg;
    Logf("DROPCACHE %s pkg=%s delay_ms=%d (force-stop done)",
         resetting ? "reset" : "arm", pkg.c_str(), delayMs);
}

void Engine::CancelDropCache(const char* reason) {
    if (dropCacheDueMs_) {
        dropCacheDueMs_ = 0;
        dropCachePkg_.clear();
        Logf("DROPCACHE cancel reason=%s", reason);
    }
}

void Engine::RunDropCache() {
    uint64_t t0 = NowMs();
    std::string cmd = SuPrefix() +
        " sh -c \"echo 1 > /proc/sys/vm/drop_caches && echo __P0_DROP_OK__\"";
    std::string out = serial_.Run(cmd, 15000, false, 0);
    bool ok = out.find("__P0_DROP_OK__") != std::string::npos;
    Logf("DROPCACHE run ok=%d elapsed_ms=%llu out=[%s]", ok ? 1 : 0,
         (unsigned long long)(NowMs() - t0), out.c_str());
}

bool Engine::HasPendingWork() {
    std::lock_guard<std::mutex> lk(qmu_);
    return !q_.empty();
}

bool Engine::AnyAppWindow() {
    std::lock_guard<std::mutex> g(mu_);
    for (const auto& kv : state_) {
        if (kv.second.st != RunState::NotRunning) return true;
    }
    return false;
}

bool Engine::InterruptibleSleep(int ms, bool abortOnUserActivity) {
    uint64_t end = NowMs() + (uint64_t)(ms > 0 ? ms : 0);
    while (NowMs() < end) {
        if (stop_ || stopping_ || restarting_ || !ready_ || HasPendingWork()) return false;
        if (abortOnUserActivity && (AnyAppWindow() || !launching_.empty())) return false;
        uint64_t left = end - NowMs();
        Sleep((DWORD)(left > 80 ? 80 : left));
    }
    return !(stop_ || stopping_ || restarting_ || !ready_ || HasPendingWork());
}

void Engine::ConfigureGuestZram() {
    VmConfig c = GetVmConfig();
    std::string alg = NormalizeZramAlg(c.zramAlg);
    double pct = c.zramPct;
    if (pct < 1.0) pct = 1.0;
    if (pct > 150.0) pct = 150.0;
    int sizeMb = (int)((double)c.memMb * pct / 100.0 + 0.5);
    const int maxZramMb = (int)((long long)c.memMb * 150 / 100);
    std::string envSize = EnvStr("P0MGR_ZRAM_SIZE_MB", "");
    if (!envSize.empty()) sizeMb = atoi(envSize.c_str());
    if (sizeMb < 128) sizeMb = 128;
    if (sizeMb > maxZramMb) sizeMb = maxZramMb;
    if (sizeMb < 128) sizeMb = 128;
    uint64_t t0 = NowMs();
    std::string cmd = SuPrefix() + " sh -c \""
        "if [ -b /dev/block/zram0 ]; then "
        "swapoff /dev/block/zram0 2>/dev/null; "
        "echo 1 > /sys/block/zram0/reset; "
        "echo " + alg + " > /sys/block/zram0/comp_algorithm; "
        "echo " + std::to_string((long long)sizeMb * 1048576LL) + " > /sys/block/zram0/disksize; "
        "mkswap /dev/block/zram0 >/dev/null 2>&1; "
        "swapon /dev/block/zram0; "
        "echo __P0_ZRAM_OK__; cat /sys/block/zram0/comp_algorithm; "
        "else echo __P0_ZRAM_MISSING__; fi\"";
    std::string out = serial_.Run(cmd, 25000, false, 0);
    bool ok = out.find("__P0_ZRAM_OK__") != std::string::npos;
    Logf("ZRAM configure alg=%s size_mb=%d pct=%.2f max_mb=%d ok=%d elapsed_ms=%llu out=[%s]",
         alg.c_str(), sizeMb, pct, maxZramMb, ok ? 1 : 0,
         (unsigned long long)(NowMs() - t0), out.c_str());
}

/* 完整内存回收：按早期验证过的动态反馈算法压 balloon。
 * 0) 首跳：根据 guest MemAvailable 一次性压到 (MemAvailable - 安全余量)，
 *    把确定为空闲的部分直接吃掉，不再按 128MB 逐步试探；
 * 1) 粗压：每步 CoarseStepMb，直到 guest MemAvailable <= coarseStopAvail；
 * 2) 试探：每步 ProbeStepMb；若本步释放不足（max(dWS,dCM) < max(8, step*0.4)）
 *    则步长减半并计数，连续 2 次弱释放 / 触及 MemAvailable 下限 / 收回量不足
 *    即停；有释放则恢复 ProbeStepMb 并更新 lastGoodInflate；
 * 3) 无论何种停止原因都 deflate 回满内存；期间若用户有新操作则提前中止并 deflate。 */
bool Engine::RunMemoryReclaim(const char* reason, bool* cooldownSkipped) {
    if (cooldownSkipped) *cooldownSkipped = false;
    if (EnvStr("P0MGR_RECLAIM", "1") == "0") {
        Logf("RECLAIM skip reason=%s disabled", reason);
        return false;
    }
    if (!ready_ || stopping_ || restarting_ || !serial_.alive()) {
        Logf("RECLAIM skip reason=%s ready=%d stopping=%d restarting=%d serial=%d", reason,
             ready_ ? 1 : 0, stopping_ ? 1 : 0, restarting_ ? 1 : 0, serial_.alive() ? 1 : 0);
        return false;
    }
    int cooldownMs = EnvInt("P0MGR_RECLAIM_COOLDOWN_SEC", 15) * 1000;
    if (lastReclaimEndMs_ && NowMs() - lastReclaimEndMs_ < (uint64_t)cooldownMs) {
        if (cooldownSkipped) *cooldownSkipped = true;
        Logf("RECLAIM skip reason=%s cooldown_left_ms=%llu", reason,
             (unsigned long long)((uint64_t)cooldownMs - (NowMs() - lastReclaimEndMs_)));
        return false;
    }
    if (HasPendingWork() || !launching_.empty()) {
        Logf("RECLAIM skip reason=%s pending_user_task=1", reason);
        return false;
    }
    /* 宿主低内存压力回收可能发生在有窗口时（smart 策略明确允许）；
     * 其余策略的回收都应在出现新窗口/新启动时让路。 */
    bool abortOnUserActivity = std::string(reason) != "host-low-pressure";
    if (abortOnUserActivity && AnyAppWindow()) {
        Logf("RECLAIM skip reason=%s visible_app=1", reason);
        return false;
    }
    VmConfig vc = GetVmConfig();
    int ramMb = vc.memMb;
    if (ramMb < 512) ramMb = 512;
    /* 最大压入上限只保留 500MB 底线（ramMb-500），不再使用固定 3/4 比例；
     * 实际压到哪里由粗压/probe/MemAvailable.floor 反馈决定。env 覆盖也不得突破该底线。 */
    int maxAllowed = ramMb - 500;
    if (maxAllowed < 0) maxAllowed = 0;
    int defMax = maxAllowed;
    int maxInflate = EnvInt("P0MGR_RECLAIM_MAX_INFLATE_MB", defMax);
    if (maxInflate > maxAllowed) maxInflate = maxAllowed;
    if (maxInflate < 0) maxInflate = 0;
    int coarseStep = EnvInt("P0MGR_RECLAIM_COARSE_MB", 128);
    int probeStep = EnvInt("P0MGR_RECLAIM_PROBE_MB", 128);
    int coarseStopAvail = EnvInt("P0MGR_RECLAIM_COARSE_AVAIL_MB", 300);
    int minAvailFloor = EnvInt("P0MGR_RECLAIM_FLOOR_MB", 40);
    int settleMs = EnvInt("P0MGR_RECLAIM_SETTLE_MS", 200);
    if (coarseStep < 8) coarseStep = 8;
    if (probeStep < 8) probeStep = 8;
    if (settleMs < 100) settleMs = 100;

    uint64_t t0 = NowMs();
    std::string memout = serial_.Run("cat /proc/meminfo", 8000, false, 0);
    GuestMemInfo gm = ParseGuestMemInfo(memout);
    if (!gm.ok) {
        Logf("RECLAIM skip reason=%s guest_meminfo_unavailable", reason);
        return false;
    }
    if (gm.swapTotalMb < 32.0) {
        Logf("RECLAIM skip reason=%s no_swap swap_total_mb=%.1f", reason, gm.swapTotalMb);
        return false;
    }
    int qmpPort = EnvInt("P0MGR_QMP_PORT", 14466);
    QmpBalloonClient qmp;
    if (!qmp.Connect(qmpPort)) {
        Logf("RECLAIM skip reason=%s qmp_connect_failed port=%d", reason, qmpPort);
        return false;
    }
    double actual0 = -1.0;
    if (!qmp.QueryBalloonMb(actual0)) {
        Logf("RECLAIM skip reason=%s qmp_query_failed port=%d", reason, qmpPort);
        return false;
    }
    double prevWS = 0.0;
    bool haveWS = ReadHostQemuWsMb(qemuPid_, prevWS);
    double prevCM = gm.cachedMb + gm.mappedMb;
    double wsStart = haveWS ? prevWS : -1.0;
    GuestMemInfo lastMem = gm;
    Logf("RECLAIM start reason=%s policy=%s ram_mb=%d max_inflate=%d coarse=%d probe=%d coarse_avail=%.0f floor=%d settle_ms=%d balloon_mb=%.1f ws=%.1f memAvail=%.1f cached=%.1f mapped=%.1f swapTotal=%.1f",
         reason, MemPolicyName(vc.memPolicy), ramMb, maxInflate, coarseStep, probeStep,
         (double)coarseStopAvail, minAvailFloor, settleMs, actual0, wsStart,
         gm.availMb, gm.cachedMb, gm.mappedMb, gm.swapTotalMb);

    std::string zs0 = serial_.Run(SuPrefix() + " sh -c \"cat /sys/block/zram0/mm_stat\"", 8000, false, 0);
    long long zOrig0 = -1, zCompr0 = -1, zUsed0 = -1;
    ParseZramStats(zs0, zOrig0, zCompr0, zUsed0);

    int inflate = 0;
    if (actual0 >= 0.0 && actual0 <= (double)ramMb) {
        double curInflate = (double)ramMb - actual0;
        if (curInflate > 0.0) inflate = (int)(curInflate + 0.5);
    }
    if (inflate > maxInflate) inflate = maxInflate;
    int lastGoodInflate = inflate;
    int noRelease = 0;
    int curProbeStep = probeStep;
    std::string stopReason;
    bool haveLastMem = true;

    // Phase 0: one-shot jump to consume clearly-free guest memory (MemAvailable - reserve).
    if (abortOnUserActivity && (HasPendingWork() || !launching_.empty() || AnyAppWindow())) {
        stopReason = "interrupted";
    }
    if (stopReason.empty()) {
        int jumpReserve = EnvInt("P0MGR_RECLAIM_JUMP_RESERVE_MB", 512);
        if (jumpReserve < 64) jumpReserve = 64;
        int jumpTimeoutMs = EnvInt("P0MGR_RECLAIM_JUMP_TIMEOUT_MS", 24000);
        if (jumpTimeoutMs < 1000) jumpTimeoutMs = 1000;
        double candD = gm.availMb - (double)jumpReserve;
        int jumpTarget = candD > 0.0 ? (int)(candD + 0.5) : 0;
        if (jumpTarget > maxInflate) jumpTarget = maxInflate;
        if (jumpTarget > inflate + 32) {
            uint64_t tj = NowMs();
            double actualAvail = -1.0;
            bool setOk = qmp.BalloonSetAvailableMbWait((double)(ramMb - jumpTarget), jumpTimeoutMs, actualAvail);
            if (!setOk) {
                Logf("RECLAIM jump skip reason=qmp_set_failed target=%d timeout_ms=%d", jumpTarget, jumpTimeoutMs);
            } else if (!InterruptibleSleep(settleMs, abortOnUserActivity)) {
                stopReason = "interrupted";
            } else {
                double actualMb = -1.0;
                if (!qmp.QueryBalloonMb(actualMb)) {
                    stopReason = "qmp_query_failed";
                } else {
                    double actualInflate = ramMb - actualMb;
                    gm = ParseGuestMemInfo(serial_.Run("cat /proc/meminfo", 8000, false, 0));
                    double ws = 0.0;
                    haveWS = ReadHostQemuWsMb(qemuPid_, ws);
                    if (!gm.ok) {
                        stopReason = "guest_meminfo_unavailable";
                    } else {
                        int applied = (int)(actualInflate + 0.5);
                        if (applied < 0) applied = 0;
                        if (applied > maxInflate) applied = maxInflate;
                        double dWS = haveWS ? (prevWS - ws) : 0.0;
                        double dCM = prevCM - (gm.cachedMb + gm.mappedMb);
                        Logf("RECLAIM jump target=%d inflate=%d avail=%.1f actual=%.1f dWS=%.1f dCM=%.1f ws=%.1f memAvail=%.1f cached=%.1f mapped=%.1f elapsed_ms=%llu",
                             jumpTarget, applied, (double)(ramMb - jumpTarget), actualMb, dWS, dCM,
                             haveWS ? ws : -1.0, gm.availMb, gm.cachedMb, gm.mappedMb,
                             (unsigned long long)(NowMs() - tj));
                        if (haveWS) prevWS = ws;
                        prevCM = gm.cachedMb + gm.mappedMb;
                        lastMem = gm;
                        haveLastMem = true;
                        inflate = applied;
                        if (actualInflate >= (double)(jumpTarget - 8)) lastGoodInflate = jumpTarget;
                        else if (applied > lastGoodInflate) lastGoodInflate = applied;
                    }
                }
            }
        }
    }

    // Phase 1: coarse inflation until guest MemAvailable <= coarseStopAvail.
    while (stopReason.empty()) {
        if (abortOnUserActivity && (HasPendingWork() || !launching_.empty() || AnyAppWindow())) {
            stopReason = "interrupted";
            break;
        }
        if (inflate >= maxInflate) { stopReason = "max_inflate"; break; }
        if (haveLastMem && lastMem.availMb <= (double)coarseStopAvail) {
            Logf("RECLAIM switch_to_probe memAvail=%.1f <= %.0f", lastMem.availMb, (double)coarseStopAvail);
            break;
        }
        int next = std::min(inflate + coarseStep, maxInflate);
        double actualAvail = -1.0;
        if (!qmp.BalloonSetAvailableMbWait((double)(ramMb - next), 1800, actualAvail)) {
            stopReason = "qmp_set_failed";
            break;
        }
        if (!InterruptibleSleep(settleMs, abortOnUserActivity)) { stopReason = "interrupted"; break; }
        double actualMb = -1.0;
        if (!qmp.QueryBalloonMb(actualMb)) { stopReason = "qmp_query_failed"; break; }
        double actualInflate = ramMb - actualMb;
        gm = ParseGuestMemInfo(serial_.Run("cat /proc/meminfo", 8000, false, 0));
        double ws = 0.0;
        haveWS = ReadHostQemuWsMb(qemuPid_, ws);
        if (!gm.ok) { stopReason = "guest_meminfo_unavailable"; break; }
        double dWS = haveWS ? (prevWS - ws) : 0.0;
        double dCM = prevCM - (gm.cachedMb + gm.mappedMb);
        Logf("RECLAIM coarse inflate=%d avail=%.1f actual=%.1f dWS=%.1f dCM=%.1f ws=%.1f memAvail=%.1f cached=%.1f mapped=%.1f",
             next, (double)(ramMb - next), actualMb, dWS, dCM, haveWS ? ws : -1.0,
             gm.availMb, gm.cachedMb, gm.mappedMb);
        lastMem = gm;
        haveLastMem = true;
        if (actualMb >= 0 && actualInflate < next - 8) {
            stopReason = "inflate_incomplete";
            break;
        }
        if (haveWS) prevWS = ws;
        prevCM = gm.cachedMb + gm.mappedMb;
        lastGoodInflate = next;
        inflate = next;
        if (gm.availMb <= coarseStopAvail) {
            Logf("RECLAIM switch_to_probe memAvail=%.1f <= %.0f", gm.availMb, (double)coarseStopAvail);
            break;
        }
    }

    // Phase 2: small probes; shrink step after a weak release and stop after 2 weak releases.
    while (stopReason.empty()) {
        if (abortOnUserActivity && (HasPendingWork() || !launching_.empty() || AnyAppWindow())) {
            stopReason = "interrupted";
            break;
        }
        if (inflate >= maxInflate) { stopReason = "max_inflate"; break; }
        if (noRelease >= 2) { stopReason = "no_release_plateau"; break; }
        int step = curProbeStep;
        if (haveLastMem) {
            double room = lastMem.availMb - (double)minAvailFloor;
            if (room < 16.0) { stopReason = "memavailable_floor"; break; }
            if ((double)step > room) step = (int)room;
            if (step < 16) step = 16;
        }
        int next = std::min(inflate + step, maxInflate);
        double actualAvail = -1.0;
        if (!qmp.BalloonSetAvailableMbWait((double)(ramMb - next), 1800, actualAvail)) {
            stopReason = "qmp_set_failed";
            break;
        }
        if (!InterruptibleSleep(settleMs, abortOnUserActivity)) { stopReason = "interrupted"; break; }
        double actualMb = -1.0;
        if (!qmp.QueryBalloonMb(actualMb)) { stopReason = "qmp_query_failed"; break; }
        double actualInflate = ramMb - actualMb;
        gm = ParseGuestMemInfo(serial_.Run("cat /proc/meminfo", 8000, false, 0));
        double ws = 0.0;
        haveWS = ReadHostQemuWsMb(qemuPid_, ws);
        if (!gm.ok) { stopReason = "guest_meminfo_unavailable"; break; }
        double dWS = haveWS ? (prevWS - ws) : 0.0;
        double dCM = prevCM - (gm.cachedMb + gm.mappedMb);
        double minRelease = std::max(8.0, step * 0.4);
        double release = std::max(dWS, dCM);
        std::string note;
        if (actualMb >= 0 && actualInflate < next - 8) {
            noRelease = 2;
            note = "inflate_incomplete";
            stopReason = "inflate_incomplete";
        } else if (release < minRelease) {
            ++noRelease;
            char b[128];
            snprintf(b, sizeof(b), "weak_release(score=%.1f<thr=%.1f,noRelease=%d)", release, minRelease, noRelease);
            note = b;
            curProbeStep = std::max(16, step / 2);
        } else {
            noRelease = 0;
            char b[128];
            snprintf(b, sizeof(b), "released(score=%.1f>=thr=%.1f)", release, minRelease);
            note = b;
            lastGoodInflate = next;
            curProbeStep = probeStep;
        }
        Logf("RECLAIM probe inflate=%d step=%d cur=%d avail=%.1f actual=%.1f note=%s dWS=%.1f dCM=%.1f ws=%.1f memAvail=%.1f cached=%.1f mapped=%.1f",
             next, step, curProbeStep, (double)(ramMb - next), actualMb, note.c_str(), dWS, dCM,
             haveWS ? ws : -1.0, gm.availMb, gm.cachedMb, gm.mappedMb);
        if (haveWS) prevWS = ws;
        prevCM = gm.cachedMb + gm.mappedMb;
        lastMem = gm;
        inflate = next;
    }

    double wsEnd = haveLastMem && haveWS ? prevWS : -1.0;
    Logf("RECLAIM stop reason=%s stop_inflate=%d last_good_inflate=%d elapsed_ms=%llu ws_start=%.1f ws_end=%.1f memAvail=%.1f",
         stopReason.empty() ? "unknown" : stopReason.c_str(), inflate, lastGoodInflate,
         (unsigned long long)(NowMs() - t0), wsStart, wsEnd, lastMem.availMb);

    // Always deflate back to full memory.
    uint64_t td = NowMs();
    double defActual = -1.0;
    bool defOk = qmp.BalloonSetAvailableMbWait((double)ramMb, 5000, defActual);
    Logf("RECLAIM deflate ok=%d actual_mb=%.1f elapsed_ms=%llu", defOk ? 1 : 0, defActual,
         (unsigned long long)(NowMs() - td));
    std::string zs1 = serial_.Run(SuPrefix() + " sh -c \"cat /sys/block/zram0/mm_stat\"", 8000, false, 0);
    long long zOrig1 = -1, zCompr1 = -1, zUsed1 = -1;
    ParseZramStats(zs1, zOrig1, zCompr1, zUsed1);
    Logf("RECLAIM zram orig_mb=%.1f compr_mb=%.1f used_mb=%.1f (d_orig_mb=%.1f d_used_mb=%.1f)",
         zOrig1 / 1048576.0, zCompr1 / 1048576.0, zUsed1 / 1048576.0,
         (zOrig1 - zOrig0) / 1048576.0, (zUsed1 - zUsed0) / 1048576.0);
    lastReclaimEndMs_ = NowMs();
    return true;
}

bool Engine::RunWorkingSetTrim(const char* reason, const char* after) {
    if (!vmConfig_.workingSetTrim) {
        Logf("WMTRIM skip reason=%s after=%s disabled", reason, after);
        return false;
    }
    if (!ready_ || stopping_ || restarting_ || qemuPid_ == 0 || !IsPidAlive(qemuPid_)) {
        Logf("WMTRIM skip reason=%s after=%s qemu_unavailable", reason, after);
        return false;
    }
    if (AnyAppWindow() || HasPendingWork() || !launching_.empty()) {
        Logf("WMTRIM skip reason=%s after=%s visible_or_pending=1", reason, after);
        return false;
    }
    uint64_t t0 = NowMs();
    double wsBefore = -1.0, wsAfter = -1.0;
    DWORD lastErr = 0;
    bool ok = TrimQemuWorkingSet(qemuPid_, wsBefore, wsAfter, lastErr);
    Logf("WMTRIM %s reason=%s after=%s ok=%d err=%lu ws_before=%.1f ws_after=%.1f d_ws=%.1f elapsed_ms=%llu",
         ok ? "run" : "fail", reason, after, ok ? 1 : 0, (unsigned long)lastErr,
         wsBefore, wsAfter, (wsBefore >= 0 && wsAfter >= 0) ? (wsBefore - wsAfter) : 0.0,
         (unsigned long long)(NowMs() - t0));
    return ok;
}

bool Engine::PauseVm(const char* reason) {
    if (EnvStr("P0MGR_PAUSE_NO_WINDOW", "1") == "0") {
        Logf("VM_PAUSE skip reason=%s disabled", reason);
        return false;
    }
    if (!ready_ || stopping_ || restarting_ || qemuPid_ == 0 || !IsPidAlive(qemuPid_)) {
        Logf("VM_PAUSE skip reason=%s qemu_unavailable ready=%d pid=%lu", reason,
             ready_ ? 1 : 0, (unsigned long)qemuPid_);
        return false;
    }
    if (vmPaused_) {
        Logf("VM_PAUSE skip reason=%s already_paused=1", reason);
        return true;
    }
    if (AnyAppWindow() || HasPendingWork() || !launching_.empty()) {
        Logf("VM_PAUSE skip reason=%s visible_or_pending=1", reason);
        return false;
    }
    int qmpPort = EnvInt("P0MGR_QMP_PORT", 14466);
    QmpBalloonClient qmp;
    if (!qmp.Connect(qmpPort)) {
        Logf("VM_PAUSE fail reason=%s qmp_connect=0 port=%d", reason, qmpPort);
        return false;
    }
    std::string st;
    if (!qmp.QueryStatus(st)) {
        Logf("VM_PAUSE fail reason=%s query_status=0", reason);
        return false;
    }
    if (st != "running") {
        Logf("VM_PAUSE skip reason=%s status=%s", reason, st.c_str());
        return false;
    }
    uint64_t t0 = NowMs();
    if (!qmp.StopVm()) {
        Logf("VM_PAUSE fail reason=%s qmp_stop=0", reason);
        return false;
    }
    bool confirmed = false;
    do {
        if (qmp.QueryStatus(st) && st == "paused") {
            confirmed = true;
            break;
        }
        Sleep(50);
    } while (NowMs() - t0 < 1200);
    vmPaused_ = true;
    Logf("VM_PAUSE stop reason=%s pid=%lu status=%s confirmed=%d elapsed_ms=%llu",
         reason, (unsigned long)qemuPid_, st.c_str(), confirmed ? 1 : 0,
         (unsigned long long)(NowMs() - t0));
    return true;
}

bool Engine::PauseVmForIdle(const char* reason, bool fullReclaimDone) {
    if (!PauseVm(reason)) {
        if (fullReclaimDone) RunWorkingSetTrim(reason, "reclaim");
        return false;
    }
    if (fullReclaimDone) RunWorkingSetTrim(reason, "stop");
    else Logf("WMTRIM skip reason=%s after=stop full_reclaim=0", reason);
    return true;
}

bool Engine::ResumeVm(const char* reason) {
    if (!vmPaused_) return true;
    if (qemuPid_ == 0 || !IsPidAlive(qemuPid_)) {
        vmPaused_ = false;
        Logf("VM_RESUME skip reason=%s qemu_unavailable", reason);
        return false;
    }
    int qmpPort = EnvInt("P0MGR_QMP_PORT", 14466);
    QmpBalloonClient qmp;
    if (!qmp.Connect(qmpPort)) {
        Logf("VM_RESUME fail reason=%s qmp_connect=0 port=%d", reason, qmpPort);
        return false;
    }
    uint64_t t0 = NowMs();
    std::string st;
    bool ok = false;
    if (qmp.QueryStatus(st) && st == "running") {
        ok = true;
    } else if (qmp.ContVm()) {
        ok = true;
        do {
            if (qmp.QueryStatus(st) && st == "running") break;
            Sleep(30);
        } while (NowMs() - t0 < 1500);
    }
    if (!ok) {
        Logf("VM_RESUME fail reason=%s qmp_cont=0 status=%s", reason, st.c_str());
        return false;
    }
    vmPaused_ = false;
    lastReconMs_ = 0;
    densityState_.clear();
    fontScaleState_ = FontScaleState{};
    /* 恢复后如果仍然没有应用窗口（例如只是刷新目录/手动启动实例），
     * 重新武装空闲计时，让无窗口超时后还能再次执行回收并暂停。 */
    if (!AnyAppWindow()) {
        noWindowSinceMs_ = 0;
        idleReclaimDone_ = false;
    }
    Logf("VM_RESUME cont reason=%s status=%s elapsed_ms=%llu", reason, st.c_str(),
         (unsigned long long)(NowMs() - t0));
    return true;
}

/* 独立 FPR 动作（free-page-reporting）：与 DROPCACHE / RECLAIM 分开记日志。
 * guest 侧 FPR 由 virtio_balloon + page_reporting 内核工作项周期性自动完成
 * （主线 PAGE_REPORTING_DELAY=2s），没有用户态显式触发点；因此本动作：
 *   1) QMP query-balloon 确认 balloon 设备存在（FPR 的前提，未挂 balloon 直接 skip）；
 *   2) guest 侧确认 virtio_balloon 驱动已加载；
 *   3) 等待一个上报周期窗口（可被用户新操作打断），记录宿主 QEMU WS 前后变化。 */
bool Engine::RunFpr(const char* reason) {
    if (EnvStr("P0MGR_FPR", "1") == "0") {
        Logf("FPR skip reason=%s disabled", reason);
        return false;
    }
    if (!ready_ || stopping_ || restarting_ || !serial_.alive()) {
        Logf("FPR skip reason=%s ready=%d stopping=%d restarting=%d serial=%d", reason, ready_ ? 1 : 0,
             stopping_ ? 1 : 0, restarting_ ? 1 : 0, serial_.alive() ? 1 : 0);
        return false;
    }
    if (HasPendingWork() || !launching_.empty()) {
        Logf("FPR skip reason=%s pending_user_task=1", reason);
        return false;
    }
    uint64_t t0 = NowMs();
    int qmpPort = EnvInt("P0MGR_QMP_PORT", 14466);
    QmpBalloonClient qmp;
    if (!qmp.Connect(qmpPort)) {
        Logf("FPR skip reason=%s qmp_connect_failed port=%d (balloon device absent, free-page-reporting inactive)",
             reason, qmpPort);
        return false;
    }
    double actual0 = -1.0;
    if (!qmp.QueryBalloonMb(actual0)) {
        Logf("FPR skip reason=%s qmp_query_failed port=%d balloon_absent=1", reason, qmpPort);
        return false;
    }
    std::string gdrvOut = serial_.Run(
        SuPrefix() + " sh -c \"if [ -d /sys/module/virtio_balloon ]; then echo __P0_VB_YES__; else echo __P0_VB_NO__; fi\"",
        8000, false, 0);
    bool guestDriver = gdrvOut.find("__P0_VB_YES__") != std::string::npos;
    double wsBefore = 0.0, wsAfter = 0.0;
    bool haveWsBefore = ReadHostQemuWsMb(qemuPid_, wsBefore);
    int waitMs = EnvInt("P0MGR_FPR_WAIT_MS", 3000);
    if (waitMs < 0) waitMs = 0;
    if (waitMs > 15000) waitMs = 15000;
    bool interrupted = waitMs > 0 && !InterruptibleSleep(waitMs);
    bool haveWsAfter = ReadHostQemuWsMb(qemuPid_, wsAfter);
    Logf("FPR run reason=%s balloon_present=1 balloon_mb=%.1f guest_driver=%d wait_ms=%d interrupted=%d elapsed_ms=%llu ws_before=%.1f ws_after=%.1f d_ws=%.1f",
         reason, actual0, guestDriver ? 1 : 0, waitMs, interrupted ? 1 : 0,
         (unsigned long long)(NowMs() - t0), haveWsBefore ? wsBefore : -1.0,
         haveWsAfter ? wsAfter : -1.0, (haveWsBefore && haveWsAfter) ? (wsBefore - wsAfter) : 0.0);
    if (!guestDriver)
        Logf("FPR note reason=%s guest_driver_missing (virtio_balloon module not loaded in guest)", reason);
    return true;
}

/* 宿主低内存检测：Windows 低内存通知 + 可用物理内存水位双判，带迟滞避免抖动。
 * 低水位 P0MGR_HOST_LOW_MB（默认 1024，<=0 关闭）；恢复高水位 P0MGR_HOST_HIGH_MB（默认 低+1024）。 */
void Engine::PollHostMemoryPressure() {
    int lowMb = EnvInt("P0MGR_HOST_LOW_MB", 1024);
    if (lowMb <= 0) {
        if (hostPressure_) {
            Logf("HOSTMEM pressure off held_ms=%llu (P0MGR_HOST_LOW_MB=%d disabled)",
                 (unsigned long long)(NowMs() - hostPressureSinceMs_), lowMb);
            hostPressure_ = false;
        }
        return;
    }
    int highMb = EnvInt("P0MGR_HOST_HIGH_MB", lowMb + 1024);
    if (highMb < lowMb) highMb = lowMb;
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return;
    double availMb = (double)ms.ullAvailPhys / 1048576.0;
    BOOL lowEvt = FALSE;
    if (!lowMemNotify_) lowMemNotify_ = CreateMemoryResourceNotification(LowMemoryResourceNotification);
    if (lowMemNotify_ && !QueryMemoryResourceNotification(lowMemNotify_, &lowEvt)) lowEvt = FALSE;
    bool low = lowEvt || availMb <= (double)lowMb;
    if (!hostPressure_ && low) {
        hostPressure_ = true;
        hostPressureSinceMs_ = NowMs();
        hostReclaimNextMs_ = 0;
        Logf("HOSTMEM pressure enter avail_mb=%.0f low_mb=%d high_mb=%d low_event=%d", availMb, lowMb,
             highMb, lowEvt ? 1 : 0);
    } else if (hostPressure_ && !low && availMb >= (double)highMb) {
        Logf("HOSTMEM pressure exit avail_mb=%.0f high_mb=%d low_event=%d held_ms=%llu", availMb, highMb,
             lowEvt ? 1 : 0, (unsigned long long)(NowMs() - hostPressureSinceMs_));
        hostPressure_ = false;
    }
}

void Engine::MaybeMemoryPolicyTriggers() {
    if (!ready_ || !startupDone_ || stopping_ || restarting_ || !serial_.alive() || vmPaused_) return;
    PollHostMemoryPressure();
    VmConfig vc = GetVmConfig();
    bool reclaimEnabled = EnvStr("P0MGR_RECLAIM", "1") != "0";
    bool pending = HasPendingWork();
    bool launching = !launching_.empty();
    if (bootReclaimPending_) {
        if (AnyAppWindow() || launching) {
            bootReclaimPending_ = false;
            Logf("RECLAIM cancel reason=boot-no-window (window_or_launch present)");
        } else if (!pending) {
            bootReclaimPending_ = false;
            if (vc.memPolicy == MemPolicy::Minimize) {
                Logf("RECLAIM trigger reason=boot-no-window policy=minimize action=dropcache+reclaim");
                RunDropCache();
                bool actionOk = false;
                if (reclaimEnabled) actionOk = RunMemoryReclaim("boot-no-window");
                else Logf("RECLAIM skip reason=boot-no-window disabled");
                PauseVmForIdle("boot-no-window", actionOk);
            } else {
                Logf("MEM_POLICY trigger reason=boot-no-window policy=smart action=dropcache+fpr");
                RunDropCache();
                Logf("FPR trigger reason=boot-no-window policy=smart (independent)");
                RunFpr("boot-no-window");
                PauseVmForIdle("boot-no-window", false);
            }
        }
        return;
    }
    if (pending || launching) return;
    bool idleDoneThisTick = false;
    bool anyWindow = AnyAppWindow();
    if (anyWindow) {
        if (noWindowSinceMs_) {
            Logf("MEM_IDLE reset (window present)");
            noWindowSinceMs_ = 0;
        }
        idleReclaimDone_ = false;
    } else {
        int idleSec = vc.smartIdleSec;
        if (idleSec > 0) {
            if (noWindowSinceMs_ == 0) {
                noWindowSinceMs_ = NowMs();
                Logf("MEM_IDLE start idle_sec=%d policy=%s", idleSec, MemPolicyName(vc.memPolicy));
            } else if (!idleReclaimDone_ && NowMs() - noWindowSinceMs_ >= (uint64_t)idleSec * 1000) {
                idleReclaimDone_ = true;
                idleDoneThisTick = true;
                if (vc.memPolicy == MemPolicy::Minimize) {
                    Logf("RECLAIM trigger reason=idle-no-window idle_sec=%d policy=minimize action=dropcache+reclaim",
                         idleSec);
                    RunDropCache();
                    bool actionOk = false;
                    if (reclaimEnabled) {
                        bool cooldownSkipped = false;
                        actionOk = RunMemoryReclaim("idle-no-window", &cooldownSkipped);
                        /* close-minimize 的完整回收可能在本轮无窗口周期内刚完成；
                         * 此时 idle-no-window 因冷却被跳过，不应把它当成“未做完整回收”
                         * 而跳过随后的宿主工作集清空。 */
                        if (!actionOk && cooldownSkipped && lastReclaimEndMs_ &&
                            noWindowSinceMs_ && lastReclaimEndMs_ >= noWindowSinceMs_) {
                            actionOk = true;
                            Logf("RECLAIM reuse reason=idle-no-window last_reclaim_age_ms=%llu (completed in this no-window cycle)",
                                 (unsigned long long)(NowMs() - lastReclaimEndMs_));
                        }
                    } else {
                        Logf("RECLAIM skip reason=idle-no-window disabled");
                    }
                    /* 无窗口超时回收完成后暂停 vCPU；工作集裁剪只在本次确实完成完整回收时执行，
                     * 放到 QMP stop 之后进一步压掉宿主侧 QEMU 进程的驻留工作集。 */
                    PauseVmForIdle("idle-no-window", actionOk);
                } else {
                    Logf("MEM_POLICY trigger reason=idle-no-window idle_sec=%d policy=smart action=dropcache+fpr",
                         idleSec);
                    RunDropCache();
                    Logf("FPR trigger reason=idle-no-window policy=smart (independent)");
                    RunFpr("idle-no-window");
                    PauseVmForIdle("idle-no-window", false);
                }
            }
        }
    }
    /* 宿主低内存（仅智能管理）：与窗口/空闲状态无关；压力持续期间按重试间隔反复尝试，
     * 直到迟滞退出或用户回来操作（pending/launching 时跳过本轮）。 */
    if (vc.memPolicy == MemPolicy::Smart && hostPressure_ && !idleDoneThisTick) {
        if (!reclaimEnabled) return;
        if (NowMs() < hostReclaimNextMs_) return;
        int retrySec = EnvInt("P0MGR_HOST_RECLAIM_RETRY_SEC", 30);
        if (retrySec < 5) retrySec = 5;
        hostReclaimNextMs_ = NowMs() + (uint64_t)retrySec * 1000;
        int lowMb = EnvInt("P0MGR_HOST_LOW_MB", 1024);
        Logf("RECLAIM trigger reason=host-low-pressure policy=smart low_mb=%d held_ms=%llu retry_sec=%d",
             lowMb, (unsigned long long)(NowMs() - hostPressureSinceMs_), retrySec);
        RunDropCache();
        RunMemoryReclaim("host-low-pressure");
    }
}

void Engine::MaybeRunScheduledDropCache() {
    if (!dropCacheDueMs_ || NowMs() < dropCacheDueMs_) return;
    dropCacheDueMs_ = 0;
    std::string pkg = dropCachePkg_;
    dropCachePkg_.clear();
    if (!ready_ || stopping_ || restarting_ || !serial_.alive()) {
        Logf("DROPCACHE skip ready=%d stopping=%d restarting=%d serial=%d", ready_ ? 1 : 0,
             stopping_ ? 1 : 0, restarting_ ? 1 : 0, serial_.alive() ? 1 : 0);
        return;
    }
    VmConfig vc = GetVmConfig();
    if (vc.memPolicy == MemPolicy::Minimize) {
        /* 最小化：每次关窗后完整回收；FPR 合并进该次回收期间一起完成，不单独再发。
         * 但如果此时已有别的应用窗口/快照（典型：关 A 后立刻开 B，B 已 Live 但窗口还没出），
         * 不能启动完整回收，否则 balloon inflate 会把 B 的启动拖住几十秒。 */
        if (EnvStr("P0MGR_RECLAIM", "1") == "0") {
            Logf("RECLAIM skip reason=close-minimize disabled");
            return;
        }
        if (HasPendingWork() || !launching_.empty()) {
            Logf("RECLAIM skip reason=close-minimize pending_user_task=1 pkg=%s", pkg.c_str());
            return;
        }
        if (AnyAppWindow()) {
            Logf("RECLAIM skip reason=close-minimize visible_app=1 pkg=%s", pkg.c_str());
            return;
        }
        RunDropCache();
        Logf("FPR merged reason=close-minimize policy=minimize pkg=%s (during reclaim)", pkg.c_str());
        Logf("RECLAIM trigger reason=close-minimize policy=minimize pkg=%s fpr=merged", pkg.c_str());
        RunMemoryReclaim("close-minimize");
    } else {
        RunDropCache();
        /* 智能：关窗后只做独立 FPR；完整回收仅在宿主低内存时由 MaybeMemoryPolicyTriggers 触发。 */
        Logf("FPR trigger reason=close-smart policy=smart pkg=%s (independent; reclaim only on host low memory)",
             pkg.c_str());
        RunFpr("close-smart");
    }
}

/* Scheme 1 guest-side one-shot ext4 grow: after sys.boot_completed=1, resolve
 * the currently mounted /data block device dynamically (dm-default-key name is
 * not stable) and run online resize2fs. Idempotent: resize2fs is a fast no-op
 * when the filesystem already fills the device. */
void Engine::MaybeResizeData() {
    if (!dataResizePending_ || !ready_ || stopping_ || restarting_) return;
    if (NowMs() < dataResizeNextMs_) return;
    std::string bv = serial_.Run("getprop sys.boot_completed", 8000, false, 0);
    if (Trim(bv) != "1") {
        dataResizeNextMs_ = NowMs() + 3000;
        return;
    }
    dataResizePending_ = false;
    uint64_t t0 = NowMs();
    std::string cmd = SuPrefix() +
        " sh -c 'T=/data/local/tmp/p0e2fs; R=\"resize2fs\"; "
        "if [ -x $T/ld-linux-x86-64.so.2 ] && [ -x $T/resize2fs ]; then "
        "R=\"$T/ld-linux-x86-64.so.2 --library-path $T $T/resize2fs\"; "
        "elif [ -x $T/ld-linux-aarch64.so.1 ] && [ -x $T/resize2fs ]; then "
        "R=\"$T/ld-linux-aarch64.so.1 --library-path $T $T/resize2fs\"; fi; "
        "d=$(grep -m1 \" /data \" /proc/mounts | cut -d\" \" -f1); "
        "if [ -z \"$d\" ]; then echo DATA_RESIZE no_mount; exit 0; fi; "
        "b=$(blockdev --getsize64 \"$d\" 2>/dev/null); "
        "echo DATA_RESIZE dev=$d block=$b; $R \"$d\" 2>&1; df -h /data | tail -1' </dev/null";
    std::string out = serial_.Run(cmd, 120000, false, 0);
    bool ok = out.find("DATA_RESIZE dev=") != std::string::npos &&
              out.find("unsupported feature") == std::string::npos;
    Logf("DATA resize ok=%d elapsed_ms=%llu out=[%s]", ok ? 1 : 0,
         (unsigned long long)(NowMs() - t0), out.c_str());
    if (!ok) {
        // KernelSU's su hook may not be ready in the first seconds after boot;
        // retry a bounded number of times without blocking the UI.
        if (++dataResizeAttempts_ < 18) {
            dataResizePending_ = true;
            dataResizeNextMs_ = NowMs() + 10000;
            Logf("DATA resize retry scheduled attempt=%d", dataResizeAttempts_);
        }
    }
}

bool Engine::ForceStopPkg(const std::string& pkg) {
    /* §44: helper binder forceStopPackage first (~15ms), serial am
     * force-stop as fallback (also the path when helper is unusable). */
    if (helperUsable_) {
        if (helper_.ForceStop(pkg)) {
            Logf("AMHELPER force-stop pkg=%s", pkg.c_str());
            return true;
        }
        Logf("AMHELPER force-stop failed pkg=%s, fallback serial", pkg.c_str());
        helperUsable_ = false;
        helper_.Close();
    }
    serial_.Run("am force-stop " + pkg, 30000, true, 0); /* §40: shell can force-stop (verified) */
    return false;
}

/* System runtime-permission dialog (package varies by build:
 * com.android.permissioncontroller / com.google.android.permissioncontroller).
 * Its activity sits on top INSTEAD of the app's own activity, so top-based
 * checks must recognize it: not a failed launch, and not an app exit. */
static bool IsPermissionDialogPkg(const std::string& pkg) {
    return LowerAscii(pkg).find("permissioncontroller") != std::string::npos;
}

/* 包名前缀匹配（要求 "." 边界）：com.android.settings 匹配自身与子包，
 * 不会误匹配 com.android.settingssomething。 */
static bool PkgHasPrefix(const std::string& pkg, const char* prefix) {
    const size_t n = strlen(prefix);
    if (pkg.size() < n || strncmp(pkg.c_str(), prefix, n) != 0) return false;
    return pkg.size() == n || pkg[n] == '.';
}

/* 用户流程里的“系统中转界面”：从应用内点进设置、装 APK、选文件、分享面板、
 * 证书/VPN 确认、打印、系统权限面板等。它们应当像手机上一样在当前窗口里出现，
 * 而不是把当前应用打成快照、再抢走这块 display 换成一个新窗口。 */
static bool IsTransientTopPkg(const std::string& pkg) {
    static const char* const kPrefixes[] = {
        "com.android.settings",
        "com.google.android.settings",
        "com.android.packageinstaller",
        "com.google.android.packageinstaller",
        "com.android.permissioncontroller",
        "com.google.android.permissioncontroller",
        "com.android.documentsui",
        "com.google.android.documentsui",
        "com.android.intentresolver",
        "com.google.android.intentresolver",
        "com.android.systemui",
        "com.android.certinstaller",
        "com.android.vpndialogs",
        /* P0 浏览器直通代理：透明无界面 Activity，点链接时短暂成为顶屏，
         * 用户关闭链接直通后也可能落到系统选择器；一律沿用当前窗口，不换窗/不判退。 */
        "com.p0.hostbrowser",
            "com.p0.hostfiles",
        "com.android.printspooler",
        "com.android.providers.media.module",
        "com.google.android.providers.media.module",
        "com.android.credentialmanager",
        "android",  /* android/com.android.internal.app.ChooserActivity 等系统组件 */
    };
    for (const char* p : kPrefixes)
        if (PkgHasPrefix(pkg, p)) return true;
    return false;
}

Engine::TopWait Engine::WaitStartTop(int disp, const std::string& pkg,
                                     const std::function<bool()>& issueStart, int timeoutMs,
                                     int& elsewhereDisp) {
    /* §45 supersedes the plain WaitTop poll. Incident (2026-12-15): a
     * Dialer thaw redelivered to its stopped task, the app crashed on
     * relaunch (its own fragment-restore bug), the old code polled the
     * full 6s ("frozen" window), timer-revealed wrong content at 4s,
     * then rollback force-stopped the app. Now: poll-immediately (§40),
     * but (a) if the app surfaces top on ANOTHER display, try one
     * helper moveTaskToDisplay and fail fast (~2.5s) if it sticks;
     * (b) if it shows nowhere for 1.2s, re-issue the start once -- a
     * crash-on-relaunch leaves no task, so the retry is a fresh start
     * that succeeds (verified in prototype for the fresh path). */
    elsewhereDisp = -1;
    uint64_t t0 = NowMs();
    uint64_t deadline = t0 + (uint64_t)timeoutMs;
    bool seenElsewhere = false;
    bool moveTried = false;
    bool retryTried = false;
    while (NowMs() < deadline) {
        std::map<int, std::string> tops;
        if (ScanTops(tops)) {
            auto it = tops.find(disp);
            if (it != tops.end() && it->second == pkg) return TopWait::Ok;
            if (it != tops.end() && IsTransientTopPkg(it->second)) {
                /* App started but a system transient (permission dialog,
                 * settings/installer page...) is on top: the launch itself
                 * succeeded -- do NOT roll back (the old code force-stopped
                 * the app here). */
                Logf("WAITTOP transient-top disp=%d top=%s (app started behind it)", disp,
                     it->second.c_str());
                return TopWait::Ok;
            }
            for (const auto& kv : tops) {
                if (kv.second == pkg && kv.first != disp) {
                    seenElsewhere = true;
                    elsewhereDisp = kv.first;
                }
            }
        }
        uint64_t elapsed = NowMs() - t0;
        if (seenElsewhere) {
            if (!moveTried && helperUsable_) {
                moveTried = true;
                uint64_t mt0 = NowMs();
                bool ok = helper_.MoveTask(pkg, disp);
                Logf("WAITSTART movetask pkg=%s fromDisp=%d toDisp=%d ok=%d cost=%llums", pkg.c_str(),
                     elsewhereDisp, disp, ok ? 1 : 0, (unsigned long long)(NowMs() - mt0));
                if (!ok) {
                    helperUsable_ = false;
                    helper_.Close();
                }
            }
            if (elapsed > 2500) {
                Logf("WAITSTART elsewhere pkg=%s wantDisp=%d topDisp=%d elapsed=%llums", pkg.c_str(),
                     disp, elsewhereDisp, (unsigned long long)elapsed);
                return TopWait::Elsewhere;
            }
        } else if (!retryTried && elapsed > 2500) {
            retryTried = true;
            Logf("WAITSTART no-show pkg=%s disp=%d after %llums, retry start once", pkg.c_str(), disp,
                 (unsigned long long)elapsed);
            issueStart();
        }
        Sleep(50); /* §41: was 150ms; dumpsys itself dominates, keep quantization small */
    }
    Logf("WAITSTART timeout disp=%d pkg=%s seenElsewhere=%d", disp, pkg.c_str(), seenElsewhere ? 1 : 0);
    return seenElsewhere ? TopWait::Elsewhere : TopWait::Never;
}

bool Engine::ScanTops(std::map<int, std::string>& tops, bool force) {
    /* §40: reconcile may reuse a very recent scan (e.g. WaitTop's polls
     * during a launch) instead of paying another ~0.8s dumpsys and
     * blocking click handling behind it. WaitTop always forces fresh. */
    if (!force && !topsCache_.empty() && NowMs() - topsCacheAtMs_ < 600) {
        tops = topsCache_;
        return true;
    }
    tops.clear();
    rotsSource_ = false;
    /* §44: resident helper answers TOPS in-process (~30ms vs serial
     * dumpsys round-trip). First comm failure disables it for this
     * attach and falls through to the serial path below. */
    if (helperUsable_) {
        std::map<int, std::string> ht;
        std::map<int, int> hr;
        if (helper_.Tops(ht, &hr)) {
            tops = ht;
            topsCache_ = tops;
            topsCacheAtMs_ = NowMs();
            rotsCache_ = hr;
            rotsSource_ = true;
            return true;
        }
        Logf("AMHELPER TOPS failed, fallback serial dumpsys");
        helperUsable_ = false;
        helper_.Close();
    }
    uint64_t t0 = NowMs();
    /* §41: shell uid can dump activity directly (verified); dropping
     * "su 0" removes the su spawn from every poll. */
    std::string out = serial_.Run(
        "dumpsys activity activities | grep -E \"Display #|topResumedActivity\"", 30000, true, 0);
    if (NowMs() - t0 > 1200) Logf("ScanTops slow %llums（串口 dumpsys）", (unsigned long long)(NowMs() - t0));
    if (out.empty()) return false;
    int cur = -1;
    for (const auto& raw : SplitLines(out)) {
        std::string line = Trim(raw);
        size_t dp = line.find("Display #");
        if (dp != std::string::npos) {
            size_t p = dp + 9;
            std::string num;
            while (p < line.size() && isdigit((unsigned char)line[p])) num.push_back(line[p++]);
            if (!num.empty()) cur = atoi(num.c_str());
        }
        size_t tp = line.find("topResumedActivity=ActivityRecord{");
        size_t mlen = strlen("topResumedActivity=ActivityRecord{");
        /* Do NOT accept the trailing global summary "ResumedActivity:
         * ActivityRecord{" printed after the last Display section: it is not
         * display-scoped and would be attributed to Display #4, making the
         * manager think the same app is top on two displays simultaneously. */
        if (tp != std::string::npos && cur >= 0) {
            size_t b = tp + mlen;
            // ActivityRecord{<hash> u0 <pkg>/<cls> ...}
            std::string rest = line.substr(b);
            std::vector<std::string> toks;
            std::string t;
            for (char c : rest) {
                if (c == ' ' || c == '}') {
                    if (!t.empty()) toks.push_back(t);
                    t.clear();
                    if (c == '}') break;
                } else {
                    t.push_back(c);
                }
            }
            if (!t.empty()) toks.push_back(t);
            for (const auto& tk : toks) {
                size_t sl = tk.find('/');
                if (sl != std::string::npos && sl > 0) {
                    std::string pkg = tk.substr(0, sl);
                    if (pkg.find('.') != std::string::npos) {
                        tops[cur] = pkg;
                        break;
                    }
                }
            }
        }
    }
    topsCache_ = tops;
    topsCacheAtMs_ = NowMs();
    return true;
}

void Engine::SyncRotation(int disp) {
    if (fixedOrientationActive_) return;  /* fixed-orientation pool: display stays ROTATION_0 */
    /* guest only reports its display rotation; the host (QEMU) owns the
     * window/geometry/transform mapping. No helper v4 scan (mock or serial
     * fallback) means no ctl traffic, keeping existing tests unchanged. */
    if (!rotsSource_) return;
    int guestDeg = 0;
    auto it = rotsCache_.find(disp);
    if (it != rotsCache_.end()) guestDeg = it->second;
    auto sit = lastSentRot_.find(disp);
    if (sit != lastSentRot_.end() && sit->second == guestDeg) return;
    if (ctl_.SetRotation(disp, guestDeg)) {
        lastSentRot_[disp] = guestDeg;
        Logf("ROTATION disp=%d guest=%d", disp, guestDeg);
    } else {
        Logf("ROTATION disp=%d guest=%d send failed", disp, guestDeg);
    }
}

void Engine::PollRotationWatch() {
    /* A freshly installed app often starts on the screen's default landscape
     * orientation and only asks WindowManager to rotate to portrait after its
     * first activity/window is ready (observed: reveal at +0ms, guest 270 at
     * +2.5s). Normal 2s Reconcile polling then leaves the host mapping stale
     * for up to another 2s, showing the portrait composition stretched into
     * the landscape surface. Poll the resident helper at ~100ms for a few
     * seconds after launch and push the rotation immediately. */
    if (!rotWatchUntilMs_) return;
    if (NowMs() >= rotWatchUntilMs_) {
        rotWatchUntilMs_ = 0;
        return;
    }
    if (!helperUsable_) {
        rotWatchUntilMs_ = 0;
        return;
    }
    std::map<int, std::string> tops;
    if (!ScanTops(tops, true)) return;
    for (int s : kScreens) SyncRotation(s);
}

bool Engine::SetDisplayPower(int disp, bool on) {
    /* disp 0 (guest primary) is not a pool screen, but p0mgr keeps the main
     * pool window hidden and runs every app on disp 2/3/4.  If display 0 stays
     * powered ON Android SurfaceFlinger composes+posts it every frame at the
     * same cadence as the active external display (measured 122/s alongside a
     * single active external display), doubling composition and host post
     * work and causing multi-screen stutter.  Allow power control for 0 too. */
    if (disp != 0 && !IsManagedScreen(disp)) return true;
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = dispPowerOn_.find(disp);
        if (it != dispPowerOn_.end() && it->second == on) return true;
    }
    const std::string cmd = SuPrefix() +
        " sh -c \"exec 0</dev/null >/dev/null 2>&1; cmd display " +
        (on ? "power-reset " : "power-off ") + std::to_string(disp) + "\"";
    std::string r = serial_.Run(cmd, 10000, false, 0);
    {
        std::lock_guard<std::mutex> g(mu_);
        dispPowerOn_[disp] = on;
    }
    Logf("POWER disp=%d -> %s out=[%s]", disp, on ? "ON" : "OFF", r.c_str());
    return true;
}

bool Engine::SetWindowMinimized(int disp, bool minimized) {
    if (disp != 0 && !IsManagedScreen(disp)) return true;
    if (minimized) {
        if (winMin_.count(disp)) return true;
        winMin_.insert(disp);
        Logf("WINDOW MINIMIZED disp=%d: host paint skipped (guest activity kept resumed)", disp);
        return true;
    }
    if (winMin_.erase(disp)) {
        Logf("WINDOW RESTORED disp=%d: host paint resumed", disp);
    }
    return true;
}

bool Engine::EnsureWmOverrideReset(int disp) {
    if (wmResetDone_.count(disp)) return true;
    if (!ready_ || !serial_.alive()) return false;
    serial_.Run(SuPrefix() + " sh -c \"exec 0</dev/null >/dev/null 2>&1; wm size reset -d " +
                    std::to_string(disp) + "\"",
                10000, true, 0);
    wmResetDone_.insert(disp);
    Logf("PHYS_RESET_WM disp=%d override cleared", disp);
    return true;
}

bool Engine::ApplyDisplayPhysicalSize(int disp, int w, int h, const char* why) {
    if (disp <= 0 || !IsManagedScreen(disp)) return false;
    if (!ready_ || !serial_.alive()) return false;
    if (w < 240 || h < 240 || w > 4096 || h > 4096) return false;
    if (!EnsureWmOverrideReset(disp)) return false;
    /* guest logical display 2/3/4 -> HWC physical display 1/2/3. */
    const int hwcDisp = disp - 1;
    const int seq = ++resizeSeq_;
    const std::string val = std::to_string(hwcDisp) + " " + std::to_string(w) + " " +
                            std::to_string(h) + " " + std::to_string(seq);
    serial_.Run(SuPrefix() +
                    " sh -c \"exec 0</dev/null >/dev/null 2>&1; setprop vendor.p0.display_resize '" +
                    val + "'\"",
                10000, true, 0);
    const std::string sz = std::to_string(w) + "x" + std::to_string(h);
    const uint64_t deadline = NowMs() + 1200;
    std::string getOut;
    bool applied = false;
    do {
        getOut = serial_.Run(SuPrefix() + " wm size -d " + std::to_string(disp), 5000, true, 0);
        if (getOut.find("Physical size: " + sz) != std::string::npos &&
            getOut.find("Override size:") == std::string::npos) {
            applied = true;
            break;
        }
    } while (NowMs() < deadline);
    if (applied) {
        h3GuestSize_[disp] = {w, h};
    }
    Logf("PHYS_RESIZE disp=%d hwc=%d %s why=%s ok=%d get=[%s]", disp, hwcDisp, sz.c_str(),
         why ? why : "", applied ? 1 : 0, getOut.c_str());
    return applied;
}

bool Engine::ResetDisplayLogicalSize(int disp) {
    if (disp <= 0 || !IsManagedScreen(disp) || !fixedOrientationActive_) return false;
    auto it = h3GuestSize_.find(disp);
    if (it != h3GuestSize_.end() && it->second.first == 1280 && it->second.second == 720) {
        return true;
    }
    if (!ready_ || !serial_.alive()) return false;
    std::string getOut =
        serial_.Run(SuPrefix() + " wm size -d " + std::to_string(disp), 5000, true, 0);
    if (getOut.find("Physical size: 1280x720") != std::string::npos &&
        getOut.find("Override size:") == std::string::npos) {
        h3GuestSize_[disp] = {1280, 720};
        return true;
    }
    const bool ok = ApplyDisplayPhysicalSize(disp, 1280, 720, "RESET");
    if (ok) h3GuestSize_[disp] = {1280, 720};
    return ok;
}

int Engine::HostDpiForDisplay(int disp) {
    auto it = densityFrameHwnd_.find(disp);
    if (it != densityFrameHwnd_.end() && it->second && IsWindow(it->second)) {
        UINT d = QueryWindowDpi(it->second);
        if (d >= 72 && d <= 960) return (int)d;
    }
    int hd = hostDpi_.load();
    return (hd >= 72 && hd <= 960) ? hd : 96;
}

bool Engine::ResetDisplayDensity(int disp, const char* why) {
    if (disp <= 0 || !IsManagedScreen(disp)) return false;
    if (!ready_ || !serial_.alive()) return false;
    const std::string su = SuPrefix();
    const std::string dstr = std::to_string(disp);
    const uint64_t t0 = NowMs();
    std::string cur = serial_.Run(su + " wm density -d " + dstr, 5000, true, 0);
    int phys = -1, over = -1;
    ParseWmDensityOutput(cur, phys, over);
    if (over <= 0) {
        Logf("DENSITY reset-skip disp=%d physical=%d no_override why=%s", disp, phys, why ? why : "");
        return true;
    }
    std::string setOut = serial_.Run(
        su + " sh -c \"exec 0</dev/null >/dev/null 2>&1; wm density reset -d " + dstr + "\"",
        10000, true, 0);
    const uint64_t deadline = NowMs() + 1200;
    std::string getOut = cur;
    int p2 = -1, o2 = -1;
    bool ok = false;
    do {
        getOut = serial_.Run(su + " wm density -d " + dstr, 5000, true, 0);
        ParseWmDensityOutput(getOut, p2, o2);
        if (p2 > 0 && o2 <= 0) {
            ok = true;
            break;
        }
    } while (NowMs() < deadline);
    Logf("DENSITY reset disp=%d physical=%d target=physical ok=%d elapsed_ms=%llu why=%s get=[%s] set=[%s]",
         disp, p2 > 0 ? p2 : phys, ok ? 1 : 0, (unsigned long long)(NowMs() - t0), why ? why : "",
         getOut.c_str(), setOut.c_str());
    return ok;
}

bool Engine::ApplyDisplayDensity(int disp, int hostDpi, double densityK, const char* why, int* outTarget) {
    if (outTarget) *outTarget = -1;
    if (disp <= 0 || !IsManagedScreen(disp)) return false;
    if (!ready_ || !serial_.alive()) return false;
    const std::string su = SuPrefix();
    const std::string dstr = std::to_string(disp);
    const uint64_t t0 = NowMs();
    std::string cur = serial_.Run(su + " wm density -d " + dstr, 5000, true, 0);
    int phys = -1, over = -1;
    ParseWmDensityOutput(cur, phys, over);
    if (phys <= 0) {
        /* fail-open：拿不到物理 density 时不改 guest，也不阻塞启动/窗口路径 */
        Logf("DENSITY skip disp=%d hostdpi=%d reason=no_physical why=%s raw=[%s]", disp, hostDpi,
             why ? why : "", cur.c_str());
        return false;
    }
    double k = densityK;
    if (k < 0.5) k = 0.5;
    if (k > 2.0) k = 2.0;
    const double scale = hostDpi > 0 ? (double)hostDpi / 96.0 : 1.0;
    /* 纯比例、不保基线：density = physical * winScale * densityK。 */
    const double factor = scale * k;
    int target = (int)llround((double)phys * factor);
    if (target < 120) target = 120;
    if (target > 640) target = 640;
    if (outTarget) *outTarget = target;
    const int effective = over > 0 ? over : phys;
    if (target == phys) {
        if (over > 0) {
            Logf("DENSITY clear disp=%d hostdpi=%d k=%.2f physical=%d target=%d old_override=%d why=%s", disp,
                 hostDpi, k, phys, target, over, why ? why : "");
            return ResetDisplayDensity(disp, why);
        }
        Logf("DENSITY skip disp=%d hostdpi=%d k=%.2f physical=%d target=%d actual=%d why=%s (baseline)",
             disp, hostDpi, k, phys, target, effective, why ? why : "");
        return true;
    }
    if (effective == target) {
        Logf("DENSITY skip disp=%d hostdpi=%d k=%.2f physical=%d target=%d actual=%d why=%s (already applied)",
             disp, hostDpi, k, phys, target, effective, why ? why : "");
        return true;
    }
    std::string setOut = serial_.Run(
        su + " sh -c \"exec 0</dev/null >/dev/null 2>&1; wm density " + std::to_string(target) +
            " -d " + dstr + "\"",
        10000, true, 0);
    const uint64_t deadline = NowMs() + 1200;
    std::string getOut = cur;
    int p2 = -1, o2 = -1;
    bool ok = false;
    do {
        getOut = serial_.Run(su + " wm density -d " + dstr, 5000, true, 0);
        ParseWmDensityOutput(getOut, p2, o2);
        int actual = o2 > 0 ? o2 : p2;
        if (actual == target) {
            ok = true;
            break;
        }
    } while (NowMs() < deadline);
    int actual = o2 > 0 ? o2 : p2;
    if (actual <= 0) actual = effective;
    Logf("DENSITY run disp=%d hostdpi=%d k=%.2f physical=%d target=%d actual=%d ok=%d elapsed_ms=%llu why=%s get=[%s] set=[%s]",
         disp, hostDpi, k, phys, target, actual, ok ? 1 : 0, (unsigned long long)(NowMs() - t0),
         why ? why : "", getOut.c_str(), setOut.c_str());
    return ok;
}

static bool ParseFontScaleMarker(const std::string& out, double& value) {
    size_t p = out.find("P0FS:");
    if (p == std::string::npos) return false;
    const char* q = out.c_str() + p + 5;
    while (*q == ' ' || *q == '\t') ++q;
    if (strncmp(q, "null", 4) == 0) {
        value = 1.0;  // 未设置过 font_scale 时系统默认 1.0
        return true;
    }
    char* end = nullptr;
    double v = strtod(q, &end);
    if (!end || end == q) return false;
    value = v;
    return true;
}

static bool QueryGuestFontScale(SerialConsole& serial, const std::string& su, double& value) {
    std::string out = serial.Run(
        su + " sh -c \"exec 0</dev/null 2>/dev/null; echo P0FS:$(settings get system font_scale)\"",
        5000, true, 0);
    return ParseFontScaleMarker(out, value);
}

bool Engine::ApplyAndroidFontScaleSerial(double target, const char* why) {
    if (!ready_ || !serial_.alive()) return false;
    if (target < 0.5) target = 0.5;
    if (target > 2.0) target = 2.0;
    const std::string su = SuPrefix();
    const uint64_t t0 = NowMs();
    double cur = 1.0;
    if (!QueryGuestFontScale(serial_, su, cur)) {
        Logf("FONTSCALE skip reason=no_value target=%.3f why=%s (fail-open)", target, why ? why : "");
        return false;
    }
    if (fabs(cur - target) < 0.005) {
        Logf("FONTSCALE skip target=%.3f actual=%.3f why=%s (already applied)", target, cur, why ? why : "");
        return true;
    }
    char vbuf[32];
    snprintf(vbuf, sizeof(vbuf), "%.3f", target);
    std::string setOut = serial_.Run(
        su + " sh -c \"exec 0</dev/null >/dev/null 2>&1; settings put system font_scale " + std::string(vbuf) + "\"",
        10000, true, 0);
    const uint64_t deadline = NowMs() + 1500;
    double actual = cur;
    bool ok = false;
    do {
        if (QueryGuestFontScale(serial_, su, actual) && fabs(actual - target) < 0.005) {
            ok = true;
            break;
        }
    } while (NowMs() < deadline);
    Logf("FONTSCALE run target=%.3f actual=%.3f ok=%d elapsed_ms=%llu why=%s set=[%s]", target, actual,
         ok ? 1 : 0, (unsigned long long)(NowMs() - t0), why ? why : "", setOut.c_str());
    return ok;
}

void Engine::ApplyAndroidFontScale(double target, const char* why) {
    if (!ready_ || !serial_.alive()) return;
    if (target < 0.5) target = 0.5;
    if (target > 2.0) target = 2.0;
    if (fontScaleState_.target >= 0 && fabs(fontScaleState_.target - target) < 0.0005) {
        if (fontScaleState_.ok) return;
        if (NowMs() - fontScaleState_.attemptMs < 15000) return;
    }
    FontScaleState st;
    st.target = target;
    st.attemptMs = NowMs();
    st.ok = ApplyAndroidFontScaleSerial(target, why);
    fontScaleState_ = st;
}

void Engine::ApplyAllDisplayDensities(const char* why) {
    if (!ready_ || !serial_.alive()) return;
    const VmConfig vc = GetVmConfig();
    for (int s : kScreens) {
        const int hd = HostDpiForDisplay(s);
        auto it = densityState_.find(s);
        if (it != densityState_.end() && it->second.hostDpi == hd &&
            fabs(it->second.densityK - vc.densityK) < 0.0005) {
            if (it->second.ok) continue;
            if (NowMs() - it->second.attemptMs < 15000) continue;
        }
        DensityState st;
        st.hostDpi = hd;
        st.densityK = vc.densityK;
        st.attemptMs = NowMs();
        st.ok = ApplyDisplayDensity(s, hd, vc.densityK, why, &st.target);
        densityState_[s] = st;
    }
    ApplyAndroidFontScale(vc.fontScaleK, why);
}

bool Engine::ApplyFrameLogicalSize(int disp, int w, int h, int nativeW, int nativeH, bool userSized) {
    (void)nativeW;
    (void)nativeH;
    (void)userSized;
    if (disp <= 0 || !IsManagedScreen(disp) || !fixedOrientationActive_) return false;
    if (!ready_ || !serial_.alive()) return false;
    const bool valid = w >= 240 && h >= 240 && w <= 4096 && h <= 4096;
    if (!valid) return ResetDisplayLogicalSize(disp);
    const bool ok = ApplyDisplayPhysicalSize(disp, w, h, "BIND");
    if (ok) Logf("H3 size bind disp=%d %dx%d physical_ok=1", disp, w, h);
    return ok;
}

bool Engine::BindApp(int disp, const std::string& title, const std::string& ico, const std::string& pkg,
                     bool holdReveal) {
    int w = 0, h = 0, nw = 0, nh = 0;
    bool userSized = false;
    if (!ctl_.SetApp(disp, title, ico, pkg, holdReveal, &w, &h, &nw, &nh, &userSized)) return false;
    ApplyFrameLogicalSize(disp, w, h, nw, nh, userSized);
    return true;
}

bool Engine::StartOnScreen(const std::string& pkg, int disp, bool preserveOnFail) {
    std::string label;
    std::string component;
    {
        std::lock_guard<std::mutex> g(mu_);
        for (auto& a : apps_)
            if (a.pkg == pkg) {
                label = a.label;
                component = a.component;
            }
    }
    if (component.empty()) component = pkg + "/" + pkg + ".MainActivity";
    std::string ico = WideToUtf8(CatalogStore::IcoPath(pkg));
    std::string title = label.empty() ? pkg : label;
    Logf("ACT start pkg=%s disp=%d component=%s", pkg.c_str(), disp, component.c_str());

    /* Must be ON before the bind/am start: SF skips OFF displays and a guest
     * launched onto a powered-off display would not present until reset. */
    SetDisplayPower(disp, true);
    SetWindowMinimized(disp, false);

    /* §36: hold the slot input gate from before the bind until the
     * guest top is confirmed and revealed -- clicks in between would
     * land in the previous app still showing on this display. */
    ctl_.InputGate(disp, true);
    if (!BindApp(disp, title, ico, pkg, true)) {  /* binds the screen GL into the app's frame + shows it */
        /* §35: a failed bind must NOT proceed to am start -- the guest
         * top then confirms "Live" while no host window ever appears
         * (the "manager says running, no window" symptom). Abort this
         * attempt visibly; the caller restores any evicted victim. */
        Logf("SET_APP failed pkg=%s disp=%d（窗口未就绪，本次启动中止）", pkg.c_str(), disp);
        ctl_.ClearApp(pkg, disp);
        ctl_.InputGate(disp, false);
        return false;
    }
    /* §43: ActivateApp (ENUM round-trip) moved below the am start
     * issuance so it no longer delays the guest switch. */
    /* §39 tried "am start -W" here: it made WaitTop-confirm slower
     * (bind_age 620ms -> 1300-1800ms), because -W waits for full launch
     * completion while the poll below detects the top switch earlier.
     * Reverted; plain am start + WaitTop poll stands. */
    /* §40: shell uid can am start directly (verified live); dropping
     * "su 0" saves the su spawn on every launch.
     * §44: prefer the resident helper's in-process binder start
     * (prototype: warm 14-44ms vs serial segment ~250ms). Any helper
     * failure (comm or AMS rejection) falls back to serial am below;
     * WaitTop remains the success judge either way. */
    /* §45: issueStart factored out -- WaitStartTop may re-issue it once
     * on a total no-show (crash-on-relaunch recovery). */
    auto issueStart = [&]() -> bool {
        bool sent = false;
        int result = -999;
        if (helperUsable_) {
            uint64_t ht0 = NowMs();
            sent = helper_.Start(component, disp, &result);
            Logf("AMHELPER start pkg=%s disp=%d ok=%d result=%d cost=%llums", pkg.c_str(), disp,
                 sent ? 1 : 0, result, (unsigned long long)(NowMs() - ht0));
            if (!sent) {
                helperUsable_ = false;
                helper_.Close();
            }
        }
        if (!sent) {
            std::string r = serial_.Run("am start -n " + component + " --display " + std::to_string(disp), 30000, true, 0);
            Logf("SERIAL am start out=[%s]", r.c_str());
        }
        return true;
    };
    issueStart();
    ActivateApp(pkg); /* §43: foreground after issuance, before confirm */

    int elsewhereDisp = -1;
    TopWait w = WaitStartTop(disp, pkg, issueStart, 6000, elsewhereDisp);
    if (w == TopWait::Ok) {
        /* §36: guest top confirmed -- report its display rotation first
         * (host adapts window/transform), then reveal the GL child and
         * release input. */
        SyncRotation(disp);
        ctl_.RevealApp(pkg, disp);
        rotWatchUntilMs_ = NowMs() + 8000;
        ctl_.InputGate(disp, false);
        SetState(pkg, RunState::Live, disp);
        return true;
    }
    ctl_.InputGate(disp, false);
    if (w == TopWait::Elsewhere) {
        /* §45: the app is alive and top on another display -- never
         * force-stop it (the old rollback killed healthy apps here).
         * Unbind the wrong slot and adopt it where it actually is;
         * reconcile rebinds its frame on the next cycle. */
        Logf("WAITSTART elsewhere-adopt pkg=%s wantDisp=%d topDisp=%d (no force-stop)", pkg.c_str(),
             disp, elsewhereDisp);
        ResetDisplayLogicalSize(disp);
        ctl_.ClearApp(pkg, disp);
        if (elsewhereDisp >= 0) SetState(pkg, RunState::Live, elsewhereDisp);
        else SetState(pkg, preserveOnFail ? RunState::Snapshot : RunState::NotRunning, preserveOnFail ? disp : -1);
        return false;
    }
    if (preserveOnFail) {
        /* §45 thaw failure (e.g. app crashed on relaunch and the retry
         * also missed): keep the frozen frame bound+held exactly as
         * before the click and restore Snapshot state -- no
         * force-stop, no vanishing window. The evicted victim's guest
         * surface is stolen back by reconcile's PromoteSnapshot. */
        Logf("WAITSTART never pkg=%s disp=%d (preserve snapshot, no force-stop)", pkg.c_str(), disp);
        ResetDisplayLogicalSize(disp);
        ctl_.SetLogicalSize(disp, 0, 0);
        ctl_.CancelReveal(pkg, disp); /* §47: stop QEMU pending reveal/timers; frozen BMP stays */
        SetState(pkg, RunState::Snapshot, disp);
        return false;
    }
    // Fresh-start rollback (unchanged): close frame + force-stop + state rollback
    ResetDisplayLogicalSize(disp);
    ctl_.ClearApp(pkg, disp);
    ForceStopPkg(pkg);
    SetState(pkg, RunState::NotRunning, -1);
    SetDisplayPower(disp, false);
    Logf("ROLLBACK pkg=%s disp=%d", pkg.c_str(), disp);
    return false;
}

bool Engine::SwapOut(const std::string& victim, int disp) {
    EnsureDir(SnapDir());
    std::wstring bmp = SnapDir() + L"\\" + Utf8ToWide(victim) + L".bmp";
    DeleteFileIfExists(bmp);
    bool capOk = false;
    std::string err;
    Logf("ACT swap-out victim=%s disp=%d bmp=%s", victim.c_str(), disp, WideToUtf8(bmp).c_str());
    /* §36: gate the victim's slot input for the whole capture+freeze
     * phase -- clicks now would still drive the victim in the guest. */
    ctl_.InputGate(disp, true);
    if (freezeMask_) {
        /* task 1: mask-mode swap-out -- freeze into the fixed mask
         * (blank + app icon) without any capture/BMP command. */
        if (ctl_.MaskApp(victim, disp)) {
            Logf("SWAP_FREEZE_MASK victim=%s disp=%d（固定遮罩冻帧，不抓帧）", victim.c_str(), disp);
            SetState(victim, RunState::Snapshot, disp);
            return true;
        }
        Logf("SWAP_FREEZE_MASK failed victim=%s disp=%d", victim.c_str(), disp);
        ctl_.InputGate(disp, false);
        return false;
    }
    /* §42 fast path: capture+freeze inside QEMU (no BMP file round-trip).
     * Degraded placeholder freeze also returns ok here (QEMU-side);
     * only a missing frame/export falls through to the file path. */
    if (ctl_.FreezeApp(victim, disp)) {
        Logf("SWAP_FREEZE victim=%s disp=%d（进程内抓帧冻帧）", victim.c_str(), disp);
        SetState(victim, RunState::Snapshot, disp);
        return true;
    }
    Logf("SWAP_FREEZE_DIRECT failed victim=%s disp=%d，回退文件抓帧", victim.c_str(), disp);
    ctl_.Capture(disp, WideToUtf8(bmp), capOk, err);
    if (!capOk) {
        /* Assembly fix: a long-idle main screen may produce no post for
         * the deferred capture to hook (5s timeout in the DLL). Nudge it
         * with a 2px swipe to force frames, then retry once. */
        Logf("SWAP_CAPTURE retry after nudge victim=%s disp=%d err=%s", victim.c_str(), disp, err.c_str());
        serial_.Run("input -d " + std::to_string(disp) + " swipe 640 360 642 360 60", 30000, true, 0); /* §40: shell input works */
        Sleep(900);
        capOk = false;
        ctl_.Capture(disp, WideToUtf8(bmp), capOk, err);
    }
    if (!capOk) {
        /* §35 degraded swap-out: capture failed twice (e.g. the victim
         * was never bound host-side). Aborting here wedged the pool --
         * every retry picked the same LRU victim, failed identically,
         * and the launch queue spun behind it forever. Instead freeze
         * the victim degraded (QEMU placeholder image) and proceed. */
        Logf("SWAP_DEGRADED victim=%s disp=%d err=%s（抓帧失败，降级冻帧继续换入）", victim.c_str(), disp,
             err.c_str());
        if (ctl_.SnapshotApp(victim, disp, WideToUtf8(bmp))) {
            SetState(victim, RunState::Snapshot, disp);
            return true;
        }
        /* Last resort: no frame to freeze at all. Force-stop the victim
         * so its screen frees instead of wedging the pool forever. */
        Logf("SWAP_FORCESTOP victim=%s disp=%d（冻帧不可用，强停释放屏幕）", victim.c_str(), disp);
        ForceStopPkg(victim);
        ctl_.ClearApp(victim, disp);
        SetState(victim, RunState::NotRunning, -1);
        return true;
    }
    /* Freeze the victim in ITS OWN frame: QEMU detaches the GL surface
     * and paints the captured BMP under the same caption. No window is
     * hidden/recreated; the screen is freed internally for the new app. */
    if (!ctl_.SnapshotApp(victim, disp, WideToUtf8(bmp))) {
        Logf("SWAP_ABORT victim=%s disp=%d freeze failed", victim.c_str(), disp);
        ctl_.InputGate(disp, false); /* §36: never leave the slot gated */
        return false;
    }
    SetState(victim, RunState::Snapshot, disp);
    return true;
}

void Engine::PromoteSnapshot(const std::string& pkg) {
    int disp = -1;
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = snaps_.find(pkg);
        if (it != snaps_.end()) {
            disp = it->second.disp;
            DeleteFileIfExists(it->second.bmpPath);
        }
    }
    if (disp < 0) return;
    Logf("ACT snapshot->live pkg=%s disp=%d", pkg.c_str(), disp);
    SetDisplayPower(disp, true);
    /* Rebind the GL surface into this app's own frame (it became top in
     * the guest by itself, e.g. the occupant above it exited). */
    ctl_.InputGate(disp, true); /* §36: gate across the rebind */
    if (!BindApp(disp, TitleOf(pkg), WideToUtf8(IcoOf(pkg)), pkg, true)) {
        Logf("PROMOTE SetApp failed pkg=%s disp=%d（保持快照，下轮对账重试）", pkg.c_str(), disp);
        ctl_.InputGate(disp, false);
        return;
    }
    ctl_.RevealApp(pkg, disp);
    ctl_.InputGate(disp, false);
    ActivateApp(pkg);
    SetState(pkg, RunState::Live, disp);
}

void Engine::DoLaunch(const std::string& pkg) {
    Logf("ACT launch pkg=%s", pkg.c_str());
    if (!ready_) {
        // 快捷方式/GUI 起 APP 是拉实例的触发点：先冷启或 attach，再继续打开
        if (!EnsureInstance(pkg)) {
            Logf("LAUNCH abort pkg=%s: instance not ready", pkg.c_str());
            if (ui_) PostMessageW(ui_, WM_P0_ERROR, 0, 0);
            if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
            return;
        }
    }
    if (exiting_) {
        Logf("LAUNCH drop pkg=%s (exit in progress)", pkg.c_str());
        return;
    }
    AppRuntime cur = StateOf(pkg);
    if (!HasApp(pkg)) {
        Logf("LAUNCH unknown pkg=%s（不在目录内，忽略）", pkg.c_str());
        std::lock_guard<std::mutex> g(mu_);
        lastError_ = L"目录中没有应用：" + Utf8ToWide(pkg) + L"\n请点“刷新列表”后重试。";
        if (ui_) PostMessageW(ui_, WM_P0_ERROR, 0, 0);
        return;
    }
    if (cur.st == RunState::Live) {
        Logf("ACT show-only pkg=%s disp=%d（不重发 am start）", pkg.c_str(), cur.disp);
        if (!ctl_.ShowApp(pkg, cur.disp))
            Logf("SHOW failed pkg=%s disp=%d（框架不存在，下轮对账重绑）", pkg.c_str(), cur.disp);
        ActivateApp(pkg);
        {
            std::lock_guard<std::mutex> g(mu_);
            lru_[cur.disp] = NowMs();
        }
        return;
    }
    /* Fixed-orientation pool: make sure this package uses user orientation
     * (compat fill) before the launch path binds/starts it. Best-effort: on
     * failure keep going so unsupported builds still start letterboxed. */
    EnsureCompatFill(pkg);
    bool fromSnapshot = (cur.st == RunState::Snapshot);
    const int origDisp = fromSnapshot ? cur.disp : -1;
    int target = -1;
    if (origDisp >= 0) {
        /* Return a snapshot app to its ORIGINAL screen when free: the pool
         * window object for that screen never changed, only its content
         * was lent out -- the app goes back to "its" window. */
        std::lock_guard<std::mutex> g(mu_);
        auto oit = owner_.find(origDisp);
        if (oit == owner_.end() || state_[oit->second].st != RunState::Live) target = origDisp;
    }
    if (target < 0) target = PickFreeScreen();
    if (target < 0) {
        /* Evict strictly by history (least recently used live app).
         * Preferring the original screen's occupant made thawing
         * ping-pong between the same two apps forever. */
        std::string victim = PickLruVictim(pkg);
        if (victim.empty()) {
            LogLine("POOL full and no victim; abort");
            return;
        }
        int vdisp = StateOf(victim).disp;
        if (!SwapOut(victim, vdisp)) {
            Logf("POOL full: victim=%s CAPTURE 失败，中止换入（账面不动）", victim.c_str());
            return;
        }
        target = vdisp;
        if (!StartOnScreen(pkg, target, fromSnapshot)) {
            // 换入失败：尝试把 victim 起回原屏，恢复账面
            Logf("RESTORE victim=%s disp=%d", victim.c_str(), vdisp);
            SetState(victim, RunState::NotRunning, -1);
            StartOnScreen(victim, vdisp, true);
            return;
        }
        if (fromSnapshot) {
            std::lock_guard<std::mutex> g(mu_);
            auto it = snaps_.find(pkg);
            if (it != snaps_.end()) {
                DeleteFileIfExists(it->second.bmpPath);
                snaps_.erase(it);
            }
        }
        return;
    }
    if (!StartOnScreen(pkg, target, fromSnapshot)) return;
    if (fromSnapshot) {
        std::lock_guard<std::mutex> g(mu_);
        auto it = snaps_.find(pkg);
        if (it != snaps_.end()) {
            DeleteFileIfExists(it->second.bmpPath);
            snaps_.erase(it);
        }
        if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
    }
}

void Engine::DoClose(const std::string& pkg, const char* reason) {
    int disp = StateOf(pkg).disp;
    Logf("ACT close pkg=%s disp=%d reason=%s", pkg.c_str(), disp, reason);
    if (disp >= 0) SetWindowMinimized(disp, false);
    if (disp >= 0) {
        /* H1: return the physical display to its native size while the app is
         * still top/visible.  If force-stop + display power-off happen first,
         * SurfaceFlinger/WindowManager can defer publishing the new base size
         * for >4s (seen as RESET polling timeout), whereas a live display
         * applies the HWC config change within ~60ms. */
        ResetDisplayLogicalSize(disp);
    }
    ForceStopPkg(pkg);
    /* Every real task-finished path reclaims after force-stop: host titlebar X /
     * manager stop pass reason="user"; guest back, in-app exit and crash/kill
     * all arrive through reconcile-exit. Previously only "user" armed the timer,
     * so closing an app via its own back/exit left host memory untouched. */
    if (reason) ScheduleDropCache(pkg);
    if (disp >= 0) {
        ctl_.ClearApp(pkg, disp);
    }
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = snaps_.find(pkg);
        if (it != snaps_.end()) {
            DeleteFileIfExists(it->second.bmpPath);
            snaps_.erase(it);
        }
    }
    SetState(pkg, RunState::NotRunning, -1);
    bool dispFree = false;
    if (disp >= 0) {
        std::lock_guard<std::mutex> g(mu_);
        auto oit = owner_.find(disp);
        dispFree = (oit == owner_.end() || oit->second.empty());
    }
    if (dispFree) SetDisplayPower(disp, false);
}

/* 跨应用跳转确认窗口：候选新应用要连续两轮对账（≈2s）都是它，才认为这是一次
 * 真正的应用跳转，而不是跑分软件那种一秒钟连跳几个 Activity 的抖动。 */
static const uint64_t kSwitchStableMs = 1200;
/* 退出判定确认窗口：两轮对账（≈2s）都判退才关，滤掉 Activity 切换空窗。
 * 有宿主返回键证据（BACK_KEY）时走这个短确认；没有返回键证据时走下面的
 * kExitSilentMs 长确认（跑分软件切 Activity/启动瞬间 tops 缺屏是常态，不能秒杀）。 */
static const uint64_t kExitStableMs = 1200;
/* 返回键证据窗口：返回键按下后这么久之内的退出候选才算“用户按返回退出”。 */
static const uint64_t kBackExitWindowMs = 5000;
/* 无返回键证据时的静默退出确认时长（默认 8s，测试可用 P0MGR_EXIT_SILENT_MS 收短）。 */
static uint64_t ExitSilentMs() {
    static int cached = -1;
    if (cached < 0) cached = EnvInt("P0MGR_EXIT_SILENT_MS", 8000);
    if (cached < 0) cached = 0;
    return (uint64_t)cached;
}

static bool MoveTaskFake() {
    static int cached = -1;
    if (cached < 0) cached = (EnvStr("P0MGR_MOVETASK_FAKE", "0") == "1") ? 1 : 0;
    return cached == 1;
}

/* 把某个应用的任务挪到指定 display。跟 StartOnScreen 用的是同一个 guest RPC
 * (AmHelper MOVETASK)；没有 helper 时直接失败，让调用方退回旧策略。 */
bool Engine::MoveTaskTo(const std::string& pkg, int disp) {
    if (pkg.empty() || disp < 0) return false;
    if (MoveTaskFake()) {
        Logf("MOVETASK pkg=%s toDisp=%d ok=1 (fake)", pkg.c_str(), disp);
        return true;
    }
    if (!helperUsable_) {
        Logf("MOVETASK pkg=%s toDisp=%d skip=no-helper", pkg.c_str(), disp);
        return false;
    }
    bool ok = helper_.MoveTask(pkg, disp);
    Logf("MOVETASK pkg=%s toDisp=%d ok=%d", pkg.c_str(), disp, ok ? 1 : 0);
    return ok;
}

/* 真正的跨应用跳转（A 里点开 B）：窗口不搬家，只搬 task。
 *   1) B 已有自己的窗口（Live/Snapshot）：把 B 的 task 挪回它自己的屏，
 *      本屏的窗口继续留在 A 上（这就是“原窗口保留”）；
 *   2) B 还没有窗口：找一块别的空闲池屏，把 task 挪过去再绑新窗口；
 *   3) 池满 / 没有 guest helper：返回 false，让调用方走旧的“换 owner”策略。
 * 返回 true 表示本轮已按新语义处理完，本屏 owner 不需要动。 */
bool Engine::SwitchKeepOwner(int disp, const std::string& owner, const std::string& topPkg,
                             std::set<int>& skipExit) {
    if (owner.empty() || topPkg.empty()) return false;
    if (StateOf(owner).st != RunState::Live) return false;
    if (!helperUsable_ && !MoveTaskFake()) return false;

    /* 同一个 (本屏, 新应用) 最多搬 3 次：guest 侧真的搬不动时（helper 缺能力 /
     * task 还没起来），别每轮对账都试，直接退回旧的“换 owner”策略。 */
    const std::string budgetKey = std::to_string(disp) + "|" + topPkg;
    auto moveOnce = [&](int target) -> bool {
        int& n = moveTries_[budgetKey];
        if (n >= 3) return false;
        ++n;
        return MoveTaskTo(topPkg, target);
    };
    auto overBudget = [&]() { return moveTries_[budgetKey] >= 3; };

    AppRuntime top = StateOf(topPkg);
    if (top.st == RunState::Live && top.disp >= 0 && top.disp != disp) {
        bool ok = moveOnce(top.disp);
        Logf("RECON keep-owner disp=%d owner=%s：%s 已有窗口 disp=%d，task 挪回 ok=%d", disp,
             owner.c_str(), topPkg.c_str(), top.disp, ok ? 1 : 0);
        skipExit.insert(top.disp); /* 它的 task 刚被挪回来，别用上一轮的 tops 判它退出 */
        if (!ok && overBudget()) {
            Logf("RECON keep-owner disp=%d：%s 搬不动（已试 %d 次），退回旧策略", disp,
                 topPkg.c_str(), moveTries_[budgetKey]);
            return false;
        }
        return true;
    }
    if (top.st == RunState::Snapshot && top.disp >= 0) {
        bool ok = moveOnce(top.disp);
        if (ok) PromoteSnapshot(topPkg);
        Logf("RECON keep-owner disp=%d owner=%s：%s 有快照窗口 disp=%d，挪回并提升 ok=%d", disp,
             owner.c_str(), topPkg.c_str(), top.disp, ok ? 1 : 0);
        skipExit.insert(top.disp);
        if (!ok && overBudget()) {
            Logf("RECON keep-owner disp=%d：%s 搬不动（已试 %d 次），退回旧策略", disp,
                 topPkg.c_str(), moveTries_[budgetKey]);
            return false;
        }
        return true;
    }

    /* 没有窗口：先挂起一轮，滤掉跳转抖动。 */
    auto it = switchAt_.find(disp);
    if (it == switchAt_.end() || it->second.first != topPkg) {
        switchAt_[disp] = std::make_pair(topPkg, NowMs());
        Logf("RECON switch-pending disp=%d %s -> %s（等下一轮确认再开新窗）", disp, owner.c_str(),
             topPkg.c_str());
        return true;
    }
    if (NowMs() - it->second.second < kSwitchStableMs) return true;
    switchAt_.erase(disp);

    int free = PickFreeScreenExcept(disp);
    if (free < 0) {
        Logf("RECON switch disp=%d %s -> %s：池满，无空闲窗口，退回旧策略", disp, owner.c_str(),
             topPkg.c_str());
        return false;
    }
    SetDisplayPower(free, true);
    if (!moveOnce(free)) {
        Logf("RECON switch disp=%d %s -> %s：MoveTask 失败（已试 %d 次）%s", disp, owner.c_str(),
             topPkg.c_str(), moveTries_[budgetKey],
             overBudget() ? "，退回旧策略" : "，下轮重试");
        return !overBudget();
    }
    std::string label = TitleOf(topPkg);
    if (!BindApp(free, label.empty() ? topPkg : label, WideToUtf8(CatalogStore::IcoPath(topPkg)),
                     topPkg)) {
        /* task 已经挪走，下一轮 phase 3 会把它接管到这块屏上；别再抢原窗口。 */
        Logf("RECON switch new-window bind failed pkg=%s disp=%d（下轮 adopt 重试）", topPkg.c_str(),
             free);
        skipExit.insert(free);
        return true;
    }
    SetState(topPkg, RunState::Live, free);
    skipExit.insert(free); /* 本轮的 tops 是搬 task 之前拍的，别拿它判新窗口退出 */
    ActivateApp(topPkg);
    Logf("RECON switch new-window disp=%d %s -> %s(newDisp=%d)（原窗口保留，新窗口打开）", disp,
         owner.c_str(), topPkg.c_str(), free);
    return true;
}

/* 主屏（disp0，平时屏蔽不用）被应用占用时的兜底：跑分/连跳软件有时会把 task
 * 甩到主屏，原本隐藏的主屏窗口就冒出来了。这里把那个 task 挪回它自己的窗口
 * （或空闲池屏），主屏回到“只有桌面/系统栏”的状态。限频，避免每轮对账都搬。 */
void Engine::MaybeRescueMainScreen(const std::string& pkg) {
    if (pkg.empty()) return;
    if (pkg.find("launcher") != std::string::npos) return;
    if (IsTransientTopPkg(pkg)) return;
    if (!HasApp(pkg)) return; /* 商店/系统组件不管，别乱搬主屏上的东西 */
    if (!helperUsable_ && !MoveTaskFake()) return;
    uint64_t& last = mainRescueAt_[pkg];
    if (last && NowMs() - last < 6000) return;
    last = NowMs();
    AppRuntime st = StateOf(pkg);
    int target = (st.st != RunState::NotRunning && st.disp >= 0) ? st.disp : PickFreeScreen();
    if (target < 0) {
        Logf("RECON mainscreen pkg=%s（没有可用窗口，先不动主屏）", pkg.c_str());
        return;
    }
    SetDisplayPower(target, true);
    bool ok = MoveTaskTo(pkg, target);
    Logf("RECON mainscreen-rescue pkg=%s toDisp=%d ok=%d", pkg.c_str(), target, ok ? 1 : 0);
}

bool Engine::Reconcile() {
    std::map<int, std::string> tops;
    if (!ScanTops(tops, false)) return false; /* §40: reuse <600ms-old scan if available */
    for (auto& kv : tops) Logf("RECON disp=%d top=%s", kv.first, kv.second.c_str());

    /* Phase 1: in-guest app switches on a display. If the top activity
     * changed to another app (opened from the current app, brought
     * front from recents, ...), the previous owner is PRESERVED as a
     * snapshot in its own frame -- never force-stopped -- and the new
     * top app takes its own frame live on that display. Home/launcher
     * tops are exits and fall through to phase 2. */
    std::set<int> keepOwnerDisp; /* 本轮“窗口继续归原应用 / 刚绑定新窗口”的 display（phase 2 不能当退出） */
    for (auto& kv : tops) {
        const int disp = kv.first;
        const std::string& topPkg = kv.second;
        if (!IsManagedScreen(disp)) {
            /* task 2: disp0 shielded（桌面/系统栏留在那里）。兜底：应用被甩到
             * 主屏上时把它挪回受管池屏，否则那块平时不用的窗口会突然冒出来。 */
            if (disp == 0) MaybeRescueMainScreen(topPkg);
            continue;
        }
        if (topPkg.empty() || IsPermissionDialogPkg(topPkg)) continue;
        if (topPkg.find("launcher") != std::string::npos) continue;
        std::string curOwner;
        {
            std::lock_guard<std::mutex> g(mu_);
            auto oit = owner_.find(disp);
            if (oit != owner_.end()) curOwner = oit->second;
        }
        if (curOwner == topPkg) {
            switchAt_.erase(disp);
            moveTries_.erase(std::to_string(disp) + "|" + topPkg);
            topSeen_[disp] = topPkg; /* 亮过相：允许参与 Phase 2 退出判定 */
            continue;
        }
        /* 系统中的转界面（设置/安装器/选文件/分享/权限框…）沿用当前窗口：
         * 不把原应用打成快照，也不给它另开新窗口 —— guest 内容在原窗口里
         * 变化即可，和手机上“从 app 里点进设置”一致。 */
        if (IsTransientTopPkg(topPkg)) {
            switchAt_.erase(disp);
            if (!curOwner.empty()) {
                Logf("RECON transient disp=%d top=%s（沿用 %s 的窗口，不换窗）", disp, topPkg.c_str(),
                     curOwner.c_str());
                keepOwnerDisp.insert(disp);
                continue;
            }
            if (!HasApp(topPkg)) continue;  /* 没有原窗口可沿用的系统 transient：不单独开窗 */
        }
        /* 目录外的顶层（商店、系统组件、别的未管理应用）：当前窗口仍归原应用，
         * 避免每跳一次就抢窗口/换标题/抓帧，跑分软件这类连跳场景尤其明显。 */
        if (!HasApp(topPkg) && !curOwner.empty()) {
            switchAt_.erase(disp);
            Logf("RECON unknown-top disp=%d top=%s（沿用 %s 的窗口，不换窗）", disp, topPkg.c_str(),
                 curOwner.c_str());
            keepOwnerDisp.insert(disp);
            continue;
        }
        /* 真正的应用间跳转：原窗口保留原应用，新应用在自己的窗口里打开。 */
        if (SwitchKeepOwner(disp, curOwner, topPkg, keepOwnerDisp)) {
            keepOwnerDisp.insert(disp);
            continue;
        }
        AppRuntime topSt = StateOf(topPkg);
        if (!curOwner.empty() && StateOf(curOwner).st == RunState::Live) {
            Logf("RECON switch disp=%d %s -> %s (preserve %s as snapshot)", disp, curOwner.c_str(),
                 topPkg.c_str(), curOwner.c_str());
            SetState(curOwner, RunState::Snapshot, disp);
        }
        if (topSt.st == RunState::Snapshot) {
            PromoteSnapshot(topPkg); /* rebinds GL into its own frame */
        } else if (topSt.st == RunState::Live) {
            /* Guest moved this live task across displays: rebind here;
             * SetState's owner cleanup drops its old display entry. */
            SetDisplayPower(disp, true);
            if (!BindApp(disp, TitleOf(topPkg), WideToUtf8(IcoOf(topPkg)), topPkg)) {
                Logf("RECON rebind failed pkg=%s disp=%d（下轮对账重试）", topPkg.c_str(), disp);
                continue;
            }
            SetState(topPkg, RunState::Live, disp);
        } else {
            std::string label = TitleOf(topPkg);
            Logf("ADOPT pkg=%s disp=%d（guest 已在跑，接管）", topPkg.c_str(), disp);
            SetDisplayPower(disp, true);
            if (!BindApp(disp, label.empty() ? topPkg : label, WideToUtf8(CatalogStore::IcoPath(topPkg)),
                             topPkg)) {
                Logf("ADOPT SetApp failed pkg=%s disp=%d（下轮对账重试）", topPkg.c_str(), disp);
                continue;
            }
            SetState(topPkg, RunState::Live, disp);
        }
    }

    /* Phase 2: exits (live owners recomputed after phase 1). */
    std::vector<std::pair<int, std::string>> live;
    {
        std::lock_guard<std::mutex> g(mu_);
        for (const auto& kv : owner_) {
            auto it = state_.find(kv.second);
            if (it != state_.end() && it->second.st == RunState::Live) live.emplace_back(kv.first, kv.second);
        }
    }
    for (auto& lv : live) {
        auto it = tops.find(lv.first);
        bool topKnown = (it != tops.end());
        bool sameTop = (topKnown && it->second == lv.second);
        if (sameTop) {
            topSeen_[lv.first] = lv.second; /* 亮过相：允许参与退出判定 */
            exitAt_.erase(lv.first);
            continue;
        }
        /* 本轮 phase 1 已判定“窗口继续归原应用”（transient 盖顶 / 目录外顶层 /
         * 跳转确认期 / 新应用开新窗）：不是退出，别 close。 */
        if (keepOwnerDisp.count(lv.first)) {
            exitAt_.erase(lv.first);
            continue;
        }
        if (winMin_.count(lv.first)) {
            exitAt_.erase(lv.first);
            continue;
        }
        /* Permission dialog over the app: still foreground-behind-dialog,
         * not an exit. Closing here force-stops apps like Contacts the
         * moment their first-run dialog appears. Same for every system
         * transient screen (settings/installer/picker/share sheet): the
         * app is only covered for a moment, its window must survive. */
        if (topKnown && IsTransientTopPkg(it->second)) {
            exitAt_.erase(lv.first);
            continue;
        }
        bool elsewhere = false;
        for (auto& t : tops)
            if (t.second == lv.second) elsewhere = true;
        if (elsewhere) {
            exitAt_.erase(lv.first);
            continue;
        }
        /* 刚绑定、还没在这块屏见过 top 的窗口（启动瞬间 tops 里可能根本没这块屏）
         * 不判退出：那是启动路径的事，Phase 2 只管“已经在屏上亮过相、后来消失”。 */
        auto ts = topSeen_.find(lv.first);
        if (ts == topSeen_.end() || ts->second != lv.second) {
            exitAt_.erase(lv.first);
            continue;
        }
        /* 退出判定分两档（防误杀跑分软件连跳/切 Activity 空窗 —— 真机上那种
         * 时候 tops 里常常整块屏都没有条目，或者顶上是桌面）：
         *  - 有宿主返回键证据（BACK_KEY：本屏、同一 pkg、5s 内）：用户确实按了
         *    窗口左上角的返回键 → 短确认（下一轮 + 临关强制重扫）就关；
         *  - 没有返回键证据：必须连续做退出候选满 ExitSilentMs（默认 8s）且临关
         *    重扫仍不在任何屏的 top 上才关。 */
        bool backEvidence = false;
        {
            std::lock_guard<std::mutex> g(mu_);
            auto bit = backKey_.find(lv.first);
            if (bit != backKey_.end() && bit->second.pkg == lv.second &&
                NowMs() - bit->second.ms <= kBackExitWindowMs)
                backEvidence = true;
        }
        auto ea = exitAt_.find(lv.first);
        if (ea == exitAt_.end() || ea->second.first != lv.second) {
            exitAt_[lv.first] = std::make_pair(lv.second, NowMs());
            Logf("RECON exit-pending pkg=%s disp=%d top=%s back=%d（等确认，不立即关）", lv.second.c_str(),
                 lv.first, topKnown ? it->second.c_str() : "(none)", backEvidence ? 1 : 0);
            continue;
        }
        const uint64_t waitMs = backEvidence ? kExitStableMs : ExitSilentMs();
        if (NowMs() - ea->second.second < waitMs) continue;
        /* 临关重扫：不信任这一轮可能 600ms 内的缓存快照。 */
        std::map<int, std::string> fresh;
        if (!ScanTops(fresh, true)) {
            Logf("RECON exit defer pkg=%s disp=%d（重扫失败，下轮再判）", lv.second.c_str(), lv.first);
            continue;
        }
        auto fit = fresh.find(lv.first);
        if (fit != fresh.end() && (fit->second == lv.second || IsTransientTopPkg(fit->second))) {
            Logf("RECON exit cancel pkg=%s disp=%d（重扫发现 top=%s，判退撤销）", lv.second.c_str(),
                 lv.first, fit->second.c_str());
            exitAt_.erase(lv.first);
            continue;
        }
        bool stillElsewhere = false;
        for (auto& t : fresh)
            if (t.second == lv.second) stillElsewhere = true;
        if (stillElsewhere) {
            Logf("RECON exit cancel pkg=%s disp=%d（重扫发现它在别的屏仍是 top）", lv.second.c_str(),
                 lv.first);
            exitAt_.erase(lv.first);
            continue;
        }
        exitAt_.erase(lv.first);
        Logf("RECON exit pkg=%s disp=%d（%s，判定退出）", lv.second.c_str(), lv.first,
             backEvidence ? "返回键证据+重扫复核" : "静默确认+重扫复核");
        DoClose(lv.second, "reconcile-exit");
    }
    /* Assembly fix: adopt apps already running on a display that this
     * manager instance did not launch (e.g. after a manager restart
     * against a live guest). Without this the book says "free" while
     * the screen is occupied, and launches collide with the running
     * app (WAITTOP rollback over it, stray permission dialogs). */
    for (auto& kv : tops) {
        const int disp = kv.first;
        const std::string& pkg = kv.second;
        if (!IsManagedScreen(disp)) continue;  /* task 2: never adopt/bind on shielded main screen */
        if (pkg.empty() || !HasApp(pkg)) continue;
        AppRuntime cur = StateOf(pkg);
        if (cur.st != RunState::NotRunning) continue;  /* Live/Snapshot handled above */
        bool dispBusy = false;
        {
            std::lock_guard<std::mutex> g(mu_);
            auto oit = owner_.find(disp);
            if (oit != owner_.end() && oit->second != pkg) dispBusy = true;
        }
        if (dispBusy) continue;
        std::string label;
        {
            std::lock_guard<std::mutex> g(mu_);
            for (auto& a : apps_)
                if (a.pkg == pkg) label = a.label;
        }
        Logf("ADOPT pkg=%s disp=%d（guest 已在跑，接管）", pkg.c_str(), disp);
        SetDisplayPower(disp, true);
        if (!BindApp(disp, label.empty() ? pkg : label, WideToUtf8(CatalogStore::IcoPath(pkg)), pkg)) {
            Logf("ADOPT SetApp failed pkg=%s disp=%d（下轮对账重试）", pkg.c_str(), disp);
            continue;
        }
        SetState(pkg, RunState::Live, disp);
    }
    /* Portrait adaptation: keep each managed display's reported rotation in
     * sync (covers in-app orientation changes and guest-driven switches). */
    if (rotsSource_) {
        for (int s : kScreens) SyncRotation(s);
    }
    /* Minimized host window: its display is still logically ON in Android so
     * the activity stays resumed, but SF/HWC must not compose/present it.
     * Never use DMS power-off here -- that stops/removes the activity from
     * the display and restoring cannot resume it in place. */
    {
        std::vector<CtlWindow> wins;
        std::vector<CtlApp> apps;
        if (ctl_.Enum(wins, 3000, &apps)) {
            std::set<int> minDisp;
            for (const auto& a : apps)
                if (a.dispGuest >= 0 && a.minimized) minDisp.insert(a.dispGuest);
            /* Per-monitor DPI: remember each managed display's P0AppFrame HWND
             * so density follows the window's actual monitor scale. */
            densityFrameHwnd_.clear();
            for (const auto& a : apps) {
                if (a.hwnd && IsManagedScreen(a.dispGuest))
                    densityFrameHwnd_[a.dispGuest] = (HWND)(uintptr_t)a.hwnd;
            }
            std::vector<std::pair<int, std::string>> lives;
            {
                std::lock_guard<std::mutex> g(mu_);
                for (const auto& kv : state_)
                    if (kv.second.st == RunState::Live && IsManagedScreen(kv.second.disp))
                        lives.emplace_back(kv.second.disp, kv.first);
            }
            for (const auto& lv : lives)
                SetWindowMinimized(lv.first, minDisp.count(lv.first) != 0);
        }
    }
    ApplyAllDisplayDensities("reconcile");
    return true;
}

}  // namespace p0
