#include "common.h"

#include <tlhelp32.h>
#include <winternl.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <share.h>
#include <sys/stat.h>

namespace p0 {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string Trim(const std::string& s) {
    size_t a = 0, b = s.size();
    const char* ws = " \t\r\n";
    while (a < b && strchr(ws, s[a])) ++a;
    while (b > a && strchr(ws, s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::string LowerAscii(std::string s) {
    for (auto& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

bool StartsWith(const std::string& s, const std::string& p) {
    return s.size() >= p.size() && memcmp(s.data(), p.data(), p.size()) == 0;
}
bool EndsWith(const std::string& s, const std::string& p) {
    return s.size() >= p.size() && memcmp(s.data() + s.size() - p.size(), p.data(), p.size()) == 0;
}

std::vector<std::string> SplitLines(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == '\n') {
            if (!cur.empty() && cur.back() == '\r') cur.pop_back();
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) {
        if (!cur.empty() && cur.back() == '\r') cur.pop_back();
        out.push_back(cur);
    }
    return out;
}

std::string ReplaceAll(std::string s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

bool IsKernelLogLine(const std::string& line) {
    size_t i = 0, n = line.size();
    while (i < n && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i >= n || line[i] != '[') return false;
    ++i;
    while (i < n && (line[i] == ' ' || line[i] == '\t')) ++i;
    size_t d0 = i;
    while (i < n && line[i] >= '0' && line[i] <= '9') ++i;
    if (i == d0 || i >= n || line[i] != '.') return false;
    ++i;
    size_t f0 = i;
    while (i < n && line[i] >= '0' && line[i] <= '9') ++i;
    if (i == f0 || i >= n || line[i] != ']') return false;
    return true;
}

bool ParseMarkedInt64(const std::string& text, const std::string& beginMarker,
                      const std::string& endMarker, long long& out) {
    bool in = false, endSeen = false, found = false;
    long long val = 0;
    for (const auto& raw : SplitLines(text)) {
        std::string l = Trim(raw);
        if (!in) {
            if (l == beginMarker) in = true;
            continue;
        }
        if (l == endMarker) {
            endSeen = true;
            break;
        }
        if (l.empty() || IsKernelLogLine(l)) continue;
        bool digits = true;
        for (char c : l) {
            if (c < '0' || c > '9') {
                digits = false;
                break;
            }
        }
        if (!digits) continue;  // 噪声行（非纯数字）忽略
        if (found) return false;  // 标记块内出现多个数字行：不可信
        val = strtoll(l.c_str(), nullptr, 10);
        found = true;
    }
    if (!in || !endSeen || !found) return false;
    out = val;
    return true;
}

bool ReadFileAll(const std::wstring& path, std::string& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz)) {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)sz.QuadPart);
    DWORD done = 0;
    bool ok = out.empty();
    if (!out.empty()) ok = ReadFile(h, out.data(), (DWORD)out.size(), &done, nullptr) && done == out.size();
    CloseHandle(h);
    return ok;
}

bool WriteFileAll(const std::wstring& path, const void* data, size_t n) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD done = 0;
    bool ok = (n == 0) || (WriteFile(h, data, (DWORD)n, &done, nullptr) && done == n);
    CloseHandle(h);
    return ok;
}
bool WriteFileAll(const std::wstring& path, const std::string& s) { return WriteFileAll(path, s.data(), s.size()); }

bool FileExists(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

bool EnsureDir(const std::wstring& path) {
    if (path.empty()) return false;
    DWORD a = GetFileAttributesW(path.c_str());
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) return true;
    // 逐级创建
    std::wstring cur;
    for (size_t i = 0; i < path.size(); ++i) {
        wchar_t c = path[i];
        cur.push_back(c);
        if (c == L'\\' || c == L'/') {
            if (cur.size() > 3) CreateDirectoryW(cur.c_str(), nullptr);
        }
    }
    CreateDirectoryW(path.c_str(), nullptr);
    a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool DeleteFileIfExists(const std::wstring& path) {
    if (!FileExists(path)) return true;
    return DeleteFileW(path.c_str()) != 0;
}

std::wstring ExePath() {
    wchar_t buf[32768];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)_countof(buf));
    if (n == 0 || n >= _countof(buf)) return L".";
    return std::wstring(buf, n);
}

std::wstring ExeDir() {
    std::wstring p = ExePath();
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : p.substr(0, pos);
}

std::wstring FindPortableRoot() {
    // 便携发行根：根目录有 wsarebuild.json；P0MGR_ROOT 可显式覆盖。
    wchar_t buf[32768];
    auto full = [&](const std::wstring& p) -> std::wstring {
        DWORD n = GetFullPathNameW(p.c_str(), (DWORD)_countof(buf), buf, nullptr);
        return n ? std::wstring(buf, n) : p;
    };
    std::string over = EnvStr("P0MGR_ROOT", "");
    if (!over.empty()) {
        std::wstring r = full(Utf8ToWide(over));
        if (FileExists(r + L"\\wsarebuild.json")) return r;
    }
    std::wstring cur = full(ExeDir());
    for (int i = 0; i < 10; ++i) {
        if (FileExists(cur + L"\\wsarebuild.json")) return cur;
        size_t pos = cur.find_last_of(L"\\/");
        if (pos == std::wstring::npos) break;
        if (pos == 2 && cur.size() >= 3 && cur[1] == L':') { cur = cur.substr(0, 3); break; }
        std::wstring up = cur.substr(0, pos);
        if (up == cur) break;
        cur = up;
    }
    return L"";
}

std::wstring DataDir() {
    std::wstring r = FindPortableRoot();
    return r.empty() ? ExeDir() + L"\\data" : r + L"\\data";
}
std::wstring IconDir() { return DataDir() + L"\\icons"; }
std::wstring LogDir() {
    std::wstring r = FindPortableRoot();
    return r.empty() ? ExeDir() + L"\\logs" : r + L"\\logs";
}
std::wstring SnapDir() {
    std::wstring r = FindPortableRoot();
    return r.empty() ? ExeDir() + L"\\snaps" : r + L"\\snaps";
}
std::wstring CatalogPath() { return DataDir() + L"\\catalog.json"; }
std::wstring LogPath() { return LogDir() + L"\\p0mgr.log"; }

int HostTotalMemMb() {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return 8192;
    unsigned long long mb = ms.ullTotalPhys / (1024ULL * 1024ULL);
    return mb > 1048576 ? 1048576 : (int)mb;
}

static int PopCountAffinity(KAFFINITY mask) {
    int n = 0;
    while (mask) {
        n += (int)(mask & 1);
        mask >>= 1;
    }
    return n;
}

HostCpuTopology GetHostCpuTopology() {
    static const HostCpuTopology cached = []() {
        HostCpuTopology t;
        DWORD logical = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        t.logicalCores = (int)logical;
        DWORD len = 0;
        GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
        std::vector<unsigned char> buf(len);
        if (len == 0 || !GetLogicalProcessorInformationEx(
                            RelationProcessorCore,
                            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len)) {
            t.pCores = (int)(logical ? logical : 4);
            t.physicalCores = t.pCores;
            t.logicalCores = t.pCores;
            return t;
        }
        std::map<unsigned char, int> physByClass;
        std::map<unsigned char, int> extraByClass;
        int totalPhys = 0, totalLog = 0;
        DWORD off = 0;
        while (off + sizeof(DWORD) * 2 <= len) {
            auto* e = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
            if (e->Size < sizeof(DWORD) * 2 || off + e->Size > len) break;
            if (e->Relationship == RelationProcessorCore) {
                const unsigned char cls = e->Processor.EfficiencyClass;
                int coreLog = 0;
                for (WORD g = 0; g < e->Processor.GroupCount; ++g)
                    coreLog += PopCountAffinity(e->Processor.GroupMask[g].Mask);
                if (coreLog < 1) coreLog = 1;
                ++physByClass[cls];
                extraByClass[cls] += coreLog - 1;
                ++totalPhys;
                totalLog += coreLog;
            }
            off += e->Size;
        }
        if (totalPhys <= 0) {
            t.pCores = (int)(logical ? logical : 4);
            t.physicalCores = t.pCores;
            t.logicalCores = t.pCores;
            return t;
        }
        t.physicalCores = totalPhys;
        t.logicalCores = totalLog > 0 ? totalLog : (int)logical;
        for (const auto& kv : extraByClass) t.htThreads += kv.second;
        if (physByClass.size() <= 1) {
            t.pCores = totalPhys;  // 非异构：物理核心数即 P 核总数
            return t;
        }
        // EfficiencyClass 数值越高性能越高：最高=P，次高=E，其余=LPE。
        std::vector<unsigned char> classes;
        for (const auto& kv : physByClass) classes.push_back(kv.first);
        t.pCores = physByClass[classes.back()];
        t.eCores = physByClass[classes[classes.size() - 2]];
        for (size_t i = 0; i + 2 < classes.size(); ++i) t.lpeCores += physByClass[classes[i]];
        return t;
    }();
    return cached;
}

int HostPhysicalCoreCount() { return GetHostCpuTopology().physicalCores; }

int HostPCoreCount() { return GetHostCpuTopology().pCores; }

int HostDefaultMemMb() {
    int total = HostTotalMemMb();
    int mem = (total > 16 * 1024) ? 8192 : (total / 2);
    mem = (mem / 256) * 256;
    if (mem < 1024) mem = 1024;
    if (mem > 8192) mem = 8192;
    return mem;
}

int HostDefaultCpuCores() {
    int p = HostPCoreCount();
    if (p < 1) p = 1;
    if (p > 6) p = 6;
    return p;
}

int HostDefaultECores() {
    int e = GetHostCpuTopology().eCores;
    if (e < 0) e = 0;
    if (e > 4) e = 4;
    return e;
}

std::wstring ResolveLaunchScript() {
    const std::string over = EnvStr("P0MGR_LAUNCH_SCRIPT", "");
    if (!over.empty()) return Utf8ToWide(over);
    const std::wstring base = ExeDir();
    const std::wstring rel = L"api36\\launch-36-s3f.ps1";
    const std::wstring cands[] = {base + L"\\..\\" + rel, base + L"\\..\\..\\" + rel, base + L"\\..\\..\\..\\" + rel,
                                  base + L"\\..\\..\\..\\..\\" + rel};
    for (const auto& c : cands)
        if (FileExists(c)) return c;
    return base + L"\\..\\" + rel;  // 不存在也返回约定路径，由启动时报错
}

static CRITICAL_SECTION g_logCs;
static bool g_logInit = false;
static FILE* g_logFp = nullptr;
static std::wstring g_logOverride;
static std::atomic<bool> g_logEnabled{false};  // 默认关闭，由设置页 logEnabled / P0MGR_LOG 打开
static bool g_logForced = false;               // LogInitFile（mock/测试）强制打开

bool LogEnabled() { return g_logEnabled.load(); }
void SetLogEnabled(bool on) {
    if (!g_logForced) g_logEnabled.store(on);
}

void LogInitFile(const std::wstring& path) {
    g_logOverride = path;
    g_logForced = true;
    g_logEnabled.store(true);
}

static bool ParseLogEnvFlag(const char* e) {
    if (!e || !*e) return false;
    std::string v(e);
    for (auto& c : v) c = (char)tolower((unsigned char)c);
    return !(v == "0" || v == "false" || v == "off" || v == "no");
}

void LogInit() {
    if (g_logInit) return;
    InitializeCriticalSection(&g_logCs);
    g_logInit = true;
    if (!g_logForced) {
        // 离线验收（P0MGR_TEST）依赖扫描 p0mgr 日志断言，测试期强制开启，不改变真实默认值。
        const char* testEnv = getenv("P0MGR_TEST");
        if (testEnv && *testEnv && strcmp(testEnv, "0") != 0) {
            g_logForced = true;
            g_logEnabled.store(true);
        } else {
            std::string e = EnvStr("P0MGR_LOG", "");
            if (!e.empty()) g_logEnabled.store(ParseLogEnvFlag(e.c_str()));
        }
    }
}

static void LogOpenLocked() {
    EnsureDir(LogDir());
    // 单文件追加；超过 8MB 轮转一次
    std::wstring p = g_logOverride.empty() ? LogPath() : g_logOverride;
    struct _stat64 st{};
    if (_wstat64(p.c_str(), &st) == 0 && st.st_size > 8 * 1024 * 1024) DeleteFileW(p.c_str());
    g_logFp = _wfsopen(p.c_str(), L"a+", _SH_DENYNO);
    if (!g_logFp) {
        // 退化到临时目录
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        std::wstring alt = std::wstring(tmp) + L"p0mgr.log";
        g_logFp = _wfsopen(alt.c_str(), L"a+", _SH_DENYNO);
    }
}

void LogLine(const std::string& s) {
    if (!LogEnabled()) return;
    if (!g_logInit) LogInit();
    SYSTEMTIME st;
    GetLocalTime(&st);
    char head[64];
    snprintf(head, sizeof(head), "%02d-%02d %02d:%02d:%02d.%03d ", st.wMonth, st.wDay, st.wHour, st.wMinute,
             st.wSecond, st.wMilliseconds);
    // 单次 fwrite 整行：GUI 与 --launch 转发进程会同时追加同一个日志文件，
    // 分多次 fputs/fflush 会把一行拆开与别的进程交错（mock 验收曾因此偶发漏读 ACT 行）。
    char line[4608];
    int n = snprintf(line, sizeof(line), "%s%s\n", head, s.c_str());
    if (n < 0) n = 0;
    if ((size_t)n >= sizeof(line)) n = (int)sizeof(line) - 1;
    EnterCriticalSection(&g_logCs);
    if (!g_logFp) LogOpenLocked();
    if (g_logFp) {
        fwrite(line, 1, (size_t)n, g_logFp);
        fflush(g_logFp);
    }
    LeaveCriticalSection(&g_logCs);
}

void Logf(const char* fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    LogLine(buf);
}

static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string Base64Encode(const void* data, size_t n) {
    const unsigned char* p = (const unsigned char*)data;
    std::string out;
    out.reserve((n + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < n; i += 3) {
        unsigned v = (p[i] << 16) | (p[i + 1] << 8) | p[i + 2];
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back(kB64[(v >> 6) & 63]);
        out.push_back(kB64[v & 63]);
    }
    if (i < n) {
        unsigned v = p[i] << 16;
        if (i + 1 < n) v |= p[i + 1] << 8;
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back(i + 1 < n ? kB64[(v >> 6) & 63] : '=');
        out.push_back('=');
    }
    return out;
}

bool Base64Decode(const std::string& in, std::vector<unsigned char>& out) {
    static int8_t tab[256];
    static bool init = false;
    if (!init) {
        memset(tab, -1, sizeof(tab));
        for (int i = 0; i < 64; ++i) tab[(unsigned char)kB64[i]] = (int8_t)i;
        init = true;
    }
    out.clear();
    out.reserve(in.size() * 3 / 4 + 4);
    unsigned acc = 0;
    int bits = 0;
    for (unsigned char c : in) {
        if (c == '=' || c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
        int v = tab[c];
        if (v < 0) return false;
        acc = (acc << 6) | (unsigned)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((unsigned char)((acc >> bits) & 0xFF));
        }
    }
    return true;
}

uint64_t NowMs() {
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1000.0 / (double)freq.QuadPart);
}

std::string EnvStr(const char* name, const char* defv) {
    wchar_t buf[4096];
    DWORD n = GetEnvironmentVariableW(Utf8ToWide(name).c_str(), buf, (DWORD)_countof(buf));
    if (n == 0 || n >= _countof(buf)) return defv ? defv : "";
    return WideToUtf8(std::wstring(buf, n));
}

int EnvInt(const char* name, int defv) {
    std::string s = EnvStr(name, "");
    if (s.empty()) return defv;
    return atoi(s.c_str());
}

bool EnvFlag(const char* name) {
    std::string s = LowerAscii(Trim(EnvStr(name, "")));
    return s == "1" || s == "true" || s == "yes" || s == "on";
}

void LoadEnvDefaults() {
    std::string text;
    if (!ReadFileAll(DataDir() + L"\\env.txt", text)) return;
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB &&
        (unsigned char)text[2] == 0xBF)
        text.erase(0, 3);
    for (const std::string& raw : SplitLines(text)) {
        std::string line = Trim(raw);
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = Trim(line.substr(0, eq));
        std::string val = Trim(line.substr(eq + 1));
        if (key.empty()) continue;
        std::wstring wkey = Utf8ToWide(key);
        if (GetEnvironmentVariableW(wkey.c_str(), nullptr, 0) > 0) continue;  // 显式 env 优先
        SetEnvironmentVariableW(wkey.c_str(), Utf8ToWide(val).c_str());
    }
}

std::string SuPrefix() {
    static const std::string prefix = [] {
        std::string v = Trim(EnvStr("P0MGR_SU_PREFIX", "su 0"));
        return v.empty() ? std::string("su 0") : v;
    }();
    return prefix;
}

static bool NameContains(const wchar_t* name, const std::wstring& sub) {
    return std::wstring(name).find(sub) != std::wstring::npos;
}

bool IsProcessRunningName(const std::wstring& substrLower) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            std::wstring n = pe.szExeFile;
            for (auto& c : n) c = (wchar_t)towlower(c);
            if (n.find(substrLower) != std::wstring::npos) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

// 进程命令行（Win8.1+ ProcessCommandLineInformation），失败返回空
std::wstring ProcessCommandLine(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return L"";
    typedef LONG(WINAPI * PFN_NtQIP)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static PFN_NtQIP pfn = (PFN_NtQIP)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess");
    std::wstring out;
    if (pfn) {
        // ProcessCommandLineInformation = 60
        ULONG need = 0;
        pfn(h, 60, nullptr, 0, &need);
        if (need > 0 && need < 65536) {
            std::vector<unsigned char> buf(need + sizeof(wchar_t) * 2);
            ULONG got = 0;
            auto* us = (UNICODE_STRING*)buf.data();
            if (pfn(h, 60, buf.data(), (ULONG)buf.size(), &got) == 0 && us->Buffer && us->Length > 0) {
                out.assign(us->Buffer, us->Length / sizeof(wchar_t));
            }
        }
    }
    CloseHandle(h);
    return out;
}

bool IsM1ConsoleRunning(int port) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            std::wstring n = pe.szExeFile;
            for (auto& c : n) c = (wchar_t)towlower(c);
            if (n.find(L"python") == std::wstring::npos && n.find(L"py.exe") == std::wstring::npos) continue;
            std::wstring cl = ProcessCommandLine(pe.th32ProcessID);
            if (cl.find(L"m1-console") != std::wstring::npos) {
                // 只有它监听同一个串口才算占用（--port N，缺省 7002）
                int p = 7002;
                size_t at = cl.find(L"--port");
                if (at != std::wstring::npos) p = _wtoi(cl.c_str() + at + 6);
                if (p == port) {
                    found = true;
                    break;
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

bool IsQemuRunning() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            std::wstring n = pe.szExeFile;
            for (auto& c : n) c = (wchar_t)towlower(c);
            if (n.find(L"qemu-system") != std::wstring::npos) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

// 进程映像路径，失败返回空
std::wstring ProcessImagePath(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return L"";
    wchar_t buf[32768];
    DWORD sz = (DWORD)(sizeof(buf) / sizeof(buf[0]));
    std::wstring out;
    if (QueryFullProcessImageNameW(h, 0, buf, &sz)) out.assign(buf, sz);
    CloseHandle(h);
    return out;
}

std::vector<DWORD> FindQemuPids() {
    std::vector<DWORD> out;
    // Release layout: <pkgRoot>\p0mgr\bin\<x64|arm64>\p0mgr.exe and
    // <pkgRoot>\bin\qemu-system-*.exe. Compute <pkgRoot>\bin\qemu-system.
    std::wstring modRoot;
    {
        wchar_t mbuf[32768];
        DWORD mn = GetModuleFileNameW(nullptr, mbuf, (DWORD)(sizeof(mbuf) / sizeof(mbuf[0])));
        if (mn > 0) {
            modRoot.assign(mbuf, mn);
            for (int i = 0; i < 4; ++i) {  // strip exe name + bin + p0mgr + arch (3 dirs)
                size_t p = modRoot.find_last_of(L"\\/");
                if (p != std::wstring::npos) modRoot.resize(p);
            }
            for (auto& c : modRoot) c = (wchar_t)towlower(c);
            modRoot += L"\\bin\\qemu-system";
        }
    }
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            std::wstring n = pe.szExeFile;
            for (auto& c : n) c = (wchar_t)towlower(c);
            if (n.find(L"qemu-system") == std::wstring::npos) continue;
            // 只认本机实例，不误认官方 emulator 等其它 QEMU：
            // 1) 发布包布局：可执行文件位于本包根目录 bin\qemu-system*.exe；
            // 2) 开发布局：命令行含 api36 / run-p0 / 旧分支路径。
            std::wstring img = ProcessImagePath(pe.th32ProcessID);
            for (auto& c : img) c = (wchar_t)towlower(c);
            if ((!modRoot.empty() && img.rfind(modRoot, 0) == 0) ||
                img.find(L"\\share\\qemu\\") != std::wstring::npos) {
                out.push_back(pe.th32ProcessID);
                continue;
            }
            std::wstring cl = ProcessCommandLine(pe.th32ProcessID);
            for (auto& c : cl) c = (wchar_t)towlower(c);
            if (cl.find(L"api36") != std::wstring::npos || cl.find(L"run-p0") != std::wstring::npos ||
                cl.find(L"branches\\ksu-common") != std::wstring::npos ||
                cl.find(L"branches\\playstore-ksu") != std::wstring::npos ||
                cl.find(L"branches\\gsi-ksu") != std::wstring::npos)
                out.push_back(pe.th32ProcessID);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return out;
}

bool IsPidAlive(DWORD pid) {
    if (pid == 0) return false;
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    DWORD w = WaitForSingleObject(h, 0);
    CloseHandle(h);
    return w == WAIT_TIMEOUT;  // 尚未退出
}

namespace {

std::wstring LowerWide(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

bool PackageHasDznManifest(const std::wstring& root) {
    if (root.empty()) return false;
    return FileExists(root + L"\\dzn_icd.arm64.json") || FileExists(root + L"\\dzn_icd.x64.json");
}

// 当前用户已安装 Microsoft.D3DMappingLayers（OpenCL/OpenGL 兼容包自带的 Doze Vulkan）时，
// HKCU AppModel Repository 里会有包项且 PackageRootFolder 下存在 dzn_icd.*.json。
// 该路径普通用户可读（WindowsApps 目录本身不可枚举，但包根目录内文件可访问）。
bool DetectCompatPackageDir(std::wstring& outDir) {
    const wchar_t* kPath =
        L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppModel"
        L"\\Repository\\Packages";
    HKEY base = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kPath, 0, KEY_READ, &base) != ERROR_SUCCESS) return false;
    bool found = false;
    for (DWORD i = 0;; ++i) {
        wchar_t name[512];
        DWORD n = (DWORD)_countof(name);
        LONG r = RegEnumKeyExW(base, i, name, &n, nullptr, nullptr, nullptr, nullptr);
        if (r == ERROR_NO_MORE_ITEMS) break;
        if (r != ERROR_SUCCESS) continue;
        if (LowerWide(name).rfind(L"microsoft.d3dmappinglayers", 0) != 0) continue;
        HKEY sub = nullptr;
        if (RegOpenKeyExW(base, name, 0, KEY_READ, &sub) != ERROR_SUCCESS) continue;
        wchar_t root[1024] = {};
        DWORD bytes = sizeof(root);
        DWORD type = 0;
        if (RegQueryValueExW(sub, L"PackageRootFolder", nullptr, &type, reinterpret_cast<LPBYTE>(root), &bytes) ==
                ERROR_SUCCESS &&
            type == REG_SZ) {
            std::wstring dir(root);
            if (PackageHasDznManifest(dir)) {
                outDir = dir;
                found = true;
            }
        }
        RegCloseKey(sub);
        if (found) break;
    }
    RegCloseKey(base);
    return found;
}

// 官方 Khronos ICD 注册（HKLM\SOFTWARE\Khronos\Vulkan\Drivers）里指向真实文件的非兼容包 JSON。
std::vector<std::wstring> DetectNativeIcds() {
    std::vector<std::wstring> out;
    HKEY base = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\Vulkan\\Drivers", 0, KEY_READ, &base) !=
        ERROR_SUCCESS)
        return out;
    for (DWORD i = 0;; ++i) {
        wchar_t name[1024];
        DWORD n = (DWORD)_countof(name);
        LONG r = RegEnumValueW(base, i, name, &n, nullptr, nullptr, nullptr, nullptr);
        if (r == ERROR_NO_MORE_ITEMS) break;
        if (r != ERROR_SUCCESS) continue;
        std::wstring path(name);
        if (path.empty()) continue;
        std::wstring low = LowerWide(path);
        if (low.find(L"d3dmappinglayers") != std::wstring::npos) continue;
        if (low.find(L"\\dzn_") != std::wstring::npos) continue;
        if (FileExists(path)) out.push_back(path);
    }
    RegCloseKey(base);
    return out;
}

struct alignas(8) VkAppInfoMin {
    uint32_t sType;
    const void* pNext;
    const char* pApplicationName;
    uint32_t applicationVersion;
    const char* pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
};
struct alignas(8) VkInstCreateInfoMin {
    uint32_t sType;
    const void* pNext;
    uint32_t flags;
    const VkAppInfoMin* pApplicationInfo;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
};
// VkPhysicalDeviceProperties 前缀（只读 deviceName）+ 足够大的尾部占位，避免按旧头文件尺寸写越界。
struct alignas(8) VkPhysDevPropsMin {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
    unsigned char extra[1028];  // 使整体 >= sizeof(VkPhysicalDeviceProperties)（约 824B）且 8 字节对齐
};

}  // namespace

HostVulkanInfo ProbeHostVulkan() {
    HostVulkanInfo info;
    std::wstring pkgDir;
    const bool pkgCompat = DetectCompatPackageDir(pkgDir);
    if (pkgCompat) {
        std::wstring armJson = pkgDir + L"\\dzn_icd.arm64.json";
        std::wstring x64Json = pkgDir + L"\\dzn_icd.x64.json";
        if (FileExists(armJson))
            info.compatIcdPath = armJson;
        else if (FileExists(x64Json))
            info.compatIcdPath = x64Json;
    }
    info.nativeIcdPaths = DetectNativeIcds();
    const bool regNative = !info.nativeIcdPaths.empty();

    HMODULE vk = LoadLibraryW(L"vulkan-1.dll");
    if (vk) {
        using CreateFn = int32_t (*)(const VkInstCreateInfoMin*, const void*, void**);
        using EnumFn = int32_t (*)(void*, uint32_t*, void**);
        using PropsFn = void (*)(void*, VkPhysDevPropsMin*);
        using DestroyFn = void (*)(void*, const void*);
        auto create = reinterpret_cast<CreateFn>(GetProcAddress(vk, "vkCreateInstance"));
        auto enumerate = reinterpret_cast<EnumFn>(GetProcAddress(vk, "vkEnumeratePhysicalDevices"));
        auto props = reinterpret_cast<PropsFn>(GetProcAddress(vk, "vkGetPhysicalDeviceProperties"));
        auto destroy = reinterpret_cast<DestroyFn>(GetProcAddress(vk, "vkDestroyInstance"));
        if (create && enumerate) {
            VkAppInfoMin app{};
            app.sType = 0;  // VK_STRUCTURE_TYPE_APPLICATION_INFO
            app.pApplicationName = "WSArebuild";
            app.applicationVersion = 1;
            app.pEngineName = "WSArebuild";
            app.engineVersion = 1;
            app.apiVersion = (1u << 22);  // 1.0
            VkInstCreateInfoMin ci{};
            ci.sType = 1;  // VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO
            ci.pApplicationInfo = &app;
            void* inst = nullptr;
            if (create(&ci, nullptr, &inst) == 0 && inst) {
                uint32_t n = 0;
                if (enumerate(inst, &n, nullptr) == 0) {
                    info.enumerated = true;
                    if (n > 0 && n <= 64) {
                        void* devs[64] = {};
                        uint32_t got = n;
                        if (enumerate(inst, &got, devs) == 0) {
                            for (uint32_t i = 0; i < got && i < 64; ++i) {
                                std::string devName;
                                if (props && devs[i]) {
                                    VkPhysDevPropsMin p{};
                                    props(devs[i], &p);
                                    p.deviceName[255] = 0;
                                    devName = p.deviceName;
                                }
                                info.devices++;
                                info.deviceNames.push_back(Utf8ToWide(devName));
                                if (LowerAscii(devName).rfind("microsoft direct3d12", 0) == 0)
                                    info.compatDevices++;
                                else
                                    info.nativeDevices++;
                            }
                        }
                    }
                }
                if (destroy) destroy(inst, nullptr);
            }
        }
        FreeLibrary(vk);
    }
    info.compatible = info.compatDevices > 0 || pkgCompat;
    info.native = info.nativeDevices > 0 || regNative;
    return info;
}

const HostVulkanInfo& HostVulkan() {
    static const HostVulkanInfo cached = ProbeHostVulkan();
    return cached;
}

std::wstring DefaultVulkanIcdSelection(const HostVulkanInfo& info) {
    // 既有兼容包 Vulkan 又有原生 Vulkan 时，默认配置按兼容包 Vulkan 算。
    if (info.compatible) return L"compat";
    if (!info.nativeIcdPaths.empty()) return info.nativeIcdPaths.front();
    if (info.native) return L"native";
    return L"auto";
}

std::wstring ResolveVulkanIcdPath(const HostVulkanInfo& info, const std::string& setting) {
    if (setting.empty() || setting == "auto") return L"";
    if (setting == "compat") return info.compatIcdPath;
    if (setting == "native") return L"";
    std::wstring p = Utf8ToWide(setting);
    if (!p.empty() && FileExists(p)) return p;
    // 记录的原生 ICD 路径已失效（驱动更新等）：按当前主机默认回退。
    if (info.compatible) return info.compatIcdPath;
    if (!info.nativeIcdPaths.empty()) return info.nativeIcdPaths.front();
    return L"";
}

bool VulkanIcdSelectionIsCompat(const HostVulkanInfo& info, const std::string& setting) {
    if (!info.compatible) return false;
    if (setting == "compat") return true;
    if (setting.empty() || setting == "auto") return !info.native && info.nativeIcdPaths.empty();
    return false;
}

void MessageBoxInfo(const std::wstring& text) { MessageBoxW(nullptr, text.c_str(), L"P0 管理器", MB_OK | MB_ICONINFORMATION); }
void MessageBoxErr(const std::wstring& text) { MessageBoxW(nullptr, text.c_str(), L"P0 管理器 - 错误", MB_OK | MB_ICONERROR); }

}  // namespace p0
