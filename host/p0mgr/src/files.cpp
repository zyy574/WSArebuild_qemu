#ifndef _CRT_RAND_S
#define _CRT_RAND_S
#endif
#include "files.h"

#include <winsock2.h>
#include <windows.h>
#include <knownfolders.h>
#include <shlobj.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "common.h"
#include "ipc.h"

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace p0 {

namespace {

const uint32_t kCtrlMaxFrame = 1024 * 1024 + 64;
const uint32_t kStreamMaxFrame = 512 * 1024 + 64;
const uint32_t kChunk = 256 * 1024;
const int kMaxConns = 16;
const int kMaxStreams = 32;
const size_t kMaxListEntries = 10000;
const DWORD kCtrlTimeoutMs = 5000;
const DWORD kStreamTimeoutMs = 600000;  // 10 min idle → close

std::string NewShareTokenInternal() {
    unsigned int v[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; ++i) rand_s(&v[i]);
    char b[40];
    snprintf(b, sizeof(b), "%08x%08x%08x%08x", v[0], v[1], v[2], v[3]);
    return b;
}

std::wstring LowerW(const std::wstring& w) {
    std::wstring o = w;
    if (!o.empty()) CharLowerBuffW(&o[0], (DWORD)o.size());
    return o;
}

std::wstring LongPath(const std::wstring& p) {
    if (p.rfind(L"\\\\?\\", 0) == 0) return p;
    if (p.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + p.substr(2);
    return L"\\\\?\\" + p;
}

std::wstring StripLongPrefix(const std::wstring& p) {
    if (p.rfind(L"\\\\?\\UNC\\", 0) == 0) return L"\\\\" + p.substr(8);
    if (p.rfind(L"\\\\?\\", 0) == 0) return p.substr(4);
    return p;
}

std::wstring TrimTrailingSep(std::wstring p) {
    while (p.size() > 7 && p.back() == L'\\') p.pop_back();
    return p;
}

uint64_t FileTimeMs(const LARGE_INTEGER& li) {
    if (li.QuadPart <= 0) return 0;
    uint64_t t = (uint64_t)li.QuadPart / 10000ULL;
    return t > 11644473600000ULL ? t - 11644473600000ULL : 0;
}

// "a/b/c" -> ("a/b", "c")
void SplitParent(const std::string& rel, std::string& parent, std::string& leaf) {
    size_t p = rel.rfind('/');
    if (p == std::string::npos) {
        parent.clear();
        leaf = rel;
    } else {
        parent = rel.substr(0, p);
        leaf = rel.substr(p + 1);
    }
}

std::string BasenameUtf8(const std::string& rel) {
    size_t p = rel.rfind('/');
    return p == std::string::npos ? rel : rel.substr(p + 1);
}

std::atomic<bool> g_debugLog{false};

std::string LogPathStr(const std::string& rootId, const std::string& rel) {
    if (g_debugLog.load()) return rootId + ":" + rel;
    // 默认脱敏：只打 root 与前 2 段
    std::string out = rootId + ":";
    size_t pos = 0;
    int segs = 0;
    bool more = false;
    while (pos < rel.size() && segs < 2) {
        size_t e = rel.find('/', pos);
        if (e == std::string::npos) e = rel.size();
        if (!out.empty() && out.back() != ':') out.push_back('/');
        out.append(rel, pos, e - pos);
        pos = e + 1;
        ++segs;
        if (pos < rel.size()) more = true;
    }
    if (more) out += "/…";
    return out;
}

// ---------- token / config globals ----------
std::mutex g_tokMu;
std::string g_token;

std::mutex g_cfgMu;
bool g_cfgInit = false;
FileShareConfig g_cfg;
std::vector<ShareRoot> g_roots;
std::atomic<bool> g_enabled{true};
std::atomic<bool> g_recycle{true};

std::vector<ShareRoot> RootsSnapshot() {
    std::lock_guard<std::mutex> lk(g_cfgMu);
    return g_roots;
}

// ---------- service globals ----------
std::mutex g_lifeMu;
std::atomic<bool> g_started{false};
std::atomic<bool> g_stop{false};
std::atomic<int> g_conns{0};
std::atomic<int> g_streams{0};
std::atomic<uint32_t> g_nextStream{1};
SOCKET g_listen = INVALID_SOCKET;
std::thread g_acceptThread;

std::mutex g_sockMu;
std::set<SOCKET> g_socks;

std::mutex g_streamMu;
std::set<SOCKET> g_streamSocks;

void TrackSock(SOCKET s) {
    std::lock_guard<std::mutex> lk(g_sockMu);
    g_socks.insert(s);
}
void UntrackSock(SOCKET s) {
    std::lock_guard<std::mutex> lk(g_sockMu);
    g_socks.erase(s);
    std::lock_guard<std::mutex> lk2(g_streamMu);
    g_streamSocks.erase(s);
}
void MarkStreamSock(SOCKET s) {
    std::lock_guard<std::mutex> lk(g_streamMu);
    g_streamSocks.insert(s);
}

// ---------- frame io ----------
bool RecvExact(SOCKET s, void* buf, size_t n) {
    char* p = (char*)buf;
    while (n > 0) {
        int r = recv(s, p, (int)(n > 0x40000000 ? 0x40000000 : n), 0);
        if (r <= 0) return false;
        p += r;
        n -= (size_t)r;
    }
    return true;
}

bool SendExact(SOCKET s, const void* buf, size_t n) {
    const char* p = (const char*)buf;
    while (n > 0) {
        int r = send(s, p, (int)(n > 0x40000000 ? 0x40000000 : n), 0);
        if (r <= 0) return false;
        p += r;
        n -= (size_t)r;
    }
    return true;
}

bool RecvFrameRaw(SOCKET s, std::string& body, uint32_t maxLen) {
    unsigned char hdr[4];
    if (!RecvExact(s, hdr, 4)) return false;
    uint32_t n = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) | ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
    if (n == 0 || n > maxLen) return false;
    body.resize(n);
    return RecvExact(s, &body[0], n);
}

bool SendFrameRaw(SOCKET s, const char* data, size_t n) {
    uint32_t len = (uint32_t)n;
    unsigned char hdr[4] = {(unsigned char)(len & 0xFF), (unsigned char)((len >> 8) & 0xFF),
                            (unsigned char)((len >> 16) & 0xFF), (unsigned char)((len >> 24) & 0xFF)};
    return SendExact(s, hdr, 4) && (n == 0 || SendExact(s, data, n));
}

bool SendCtrlJson(SOCKET s, const std::string& jsonText) {
    std::string body;
    body.reserve(jsonText.size() + 1);
    body.push_back((char)0x01);
    body += jsonText;
    return SendFrameRaw(s, body.data(), body.size());
}

std::string ErrJson(const std::string& err, const std::string& detail = "") {
    Json j = Json::Obj();
    j.set("ok", Json::Bool(false));
    j.set("err", Json::Str(err));
    if (!detail.empty()) j.set("detail", Json::Str(detail));
    return j.dump();
}

std::string OkJson() {
    Json j = Json::Obj();
    j.set("ok", Json::Bool(true));
    return j.dump();
}

bool TokenEqual(const std::string& a, const std::string& b) {
    if (a.size() != b.size() || a.empty()) return false;
    unsigned char d = 0;
    for (size_t i = 0; i < a.size(); ++i) d |= (unsigned char)(a[i] ^ b[i]);
    return d == 0;
}

// ---------- path / handle helpers ----------
bool HandleInsideRoot(const std::wstring& rootLower, HANDLE h) {
    wchar_t buf[32768];
    DWORD n = GetFinalPathNameByHandleW(h, buf, 32767, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n == 0 || n >= 32768) return false;
    std::wstring fin = TrimTrailingSep(buf);
    return ShareContains(rootLower, fin);
}

bool HandleIsReparse(HANDLE h) {
    BY_HANDLE_FILE_INFORMATION bi{};
    if (!GetFileInformationByHandle(h, &bi)) return true;  // fail-closed
    return (bi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool HandleFinalPath(HANDLE h, std::wstring& out) {
    wchar_t buf[32768];
    DWORD n = GetFinalPathNameByHandleW(h, buf, 32767, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n == 0 || n >= 32768) return false;
    out = TrimTrailingSep(buf);
    return true;
}

// 打开已存在项并验证（不跟随重解析点）；成功返回 ""，否则协议错误码
std::string OpenExistingChecked(const std::wstring& rootLower, const std::wstring& full, DWORD access, HANDLE& out,
                                bool* isDir = nullptr) {
    HANDLE h = CreateFileW(full.c_str(), access | FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return "not_found";
        if (e == ERROR_ACCESS_DENIED) return "denied";
        return ShareErrno(e);
    }
    if (HandleIsReparse(h)) {
        CloseHandle(h);
        return "escape";
    }
    if (!HandleInsideRoot(rootLower, h)) {
        CloseHandle(h);
        return "escape";
    }
    if (isDir) {
        BY_HANDLE_FILE_INFORMATION bi{};
        *isDir = GetFileInformationByHandle(h, &bi) && (bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }
    out = h;
    return "";
}

std::string ResolveRoot(const ShareRoot& r, std::wstring& finalDir, std::wstring& finalLower) {
    HANDLE h = CreateFileW(LongPath(r.hostPath).c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return "no_root";
        return ShareErrno(e);
    }
    BY_HANDLE_FILE_INFORMATION bi{};
    bool isDir = GetFileInformationByHandle(h, &bi) && (bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!isDir) {
        CloseHandle(h);
        return "no_root";
    }
    bool ok = HandleFinalPath(h, finalDir);
    CloseHandle(h);
    if (!ok) return "io";
    finalLower = LowerW(finalDir);
    return "";
}

std::wstring BuildFullW(const std::wstring& finalDir, const std::string& rel, bool* ok) {
    if (ok) *ok = true;
    if (rel.empty()) return finalDir;
    std::wstring w = Utf8ToWide(rel);
    for (auto& c : w)
        if (c == L'/') c = L'\\';
    return finalDir + L"\\" + w;
}

Json StJsonFromHandle(HANDLE h, const std::string& name) {
    BY_HANDLE_FILE_INFORMATION bi{};
    GetFileInformationByHandle(h, &bi);
    Json st = Json::Obj();
    st.set("name", Json::Str(name));
    st.set("isDir", Json::Bool((bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0));
    uint64_t size = ((uint64_t)bi.nFileSizeHigh << 32) | bi.nFileSizeLow;
    st.set("size", Json::Str(std::to_string(size)));
    LARGE_INTEGER lw{};
    lw.LowPart = bi.ftLastWriteTime.dwLowDateTime;
    lw.HighPart = bi.ftLastWriteTime.dwHighDateTime;
    st.set("mtimeMs", Json::Str(std::to_string(FileTimeMs(lw))));
    uint64_t fid = ((uint64_t)bi.nFileIndexHigh << 32) | bi.nFileIndexLow;
    char b[32];
    snprintf(b, sizeof(b), "%016llx", (unsigned long long)fid);
    st.set("fileId", Json::Str(b));
    return st;
}

// 验证 parent rel 目录存在且在 root 内；返回其规范 final 路径（带 \\?\）与错误码
std::string ResolveDirChecked(const std::wstring& rootLower, const std::wstring& rootFinal, const std::string& parentRel,
                              std::wstring& canonDir) {
    std::wstring pfull = BuildFullW(rootFinal, parentRel, nullptr);
    HANDLE h = INVALID_HANDLE_VALUE;
    bool isDir = false;
    std::string err = OpenExistingChecked(rootLower, pfull, FILE_LIST_DIRECTORY, h, &isDir);
    if (!err.empty()) return err;
    if (!isDir) {
        CloseHandle(h);
        return "not_dir";
    }
    bool ok = HandleFinalPath(h, canonDir);
    CloseHandle(h);
    return ok ? "" : "io";
}

}  // namespace

// ======================================================================
// 配置模型
// ======================================================================
FileShareConfig DefaultFileShareConfig() {
    FileShareConfig c;
    c.enabled = true;
    c.recycleBin = true;
    c.debugLog = false;
    c.downloads.enabled = true;
    c.downloads.mode = "rw";
    c.documents.enabled = false;
    c.documents.mode = "ro";
    c.pictures = SharePresetCfg{false, "ro"};
    c.music = SharePresetCfg{false, "ro"};
    c.videos = SharePresetCfg{false, "ro"};
    c.custom = ShareCustomCfg{false, "", "", "ro"};
    return c;
}

static std::string NormMode(const std::string& m, const std::string& defv) {
    std::string v = LowerAscii(m);
    if (v == "rw" || v == "readwrite" || v == "rw") return "rw";
    if (v == "ro" || v == "readonly") return "ro";
    return defv;
}

FileShareConfig FileShareConfigFromJson(const Json& j) {
    FileShareConfig c = DefaultFileShareConfig();
    if (!j.isObj()) return c;
    c.enabled = j["enabled"].asBool(c.enabled);
    c.recycleBin = j["recycleBin"].asBool(c.recycleBin);
    c.debugLog = j["debugLog"].asBool(c.debugLog);
    const Json& pr = j["presets"];
    auto readPreset = [&](const char* key, SharePresetCfg& out) {
        const Json& p = pr[key];
        if (!p.isObj()) return;
        out.enabled = p["enabled"].asBool(out.enabled);
        out.mode = NormMode(p["mode"].asStr(out.mode), out.mode);
    };
    readPreset("downloads", c.downloads);
    readPreset("documents", c.documents);
    readPreset("pictures", c.pictures);
    readPreset("music", c.music);
    readPreset("videos", c.videos);
    const Json& cu = j["custom"];
    if (cu.isObj()) {
        c.custom.enabled = cu["enabled"].asBool(c.custom.enabled);
        c.custom.name = cu["name"].asStr(c.custom.name);
        c.custom.hostPath = cu["hostPath"].asStr(c.custom.hostPath);
        c.custom.mode = NormMode(cu["mode"].asStr(c.custom.mode), c.custom.mode);
    }
    return c;
}

Json FileShareConfigToJson(const FileShareConfig& c) {
    Json j = Json::Obj();
    j.set("enabled", Json::Bool(c.enabled));
    j.set("recycleBin", Json::Bool(c.recycleBin));
    j.set("debugLog", Json::Bool(c.debugLog));
    Json pr = Json::Obj();
    auto put = [&](const char* key, const SharePresetCfg& p) {
        Json o = Json::Obj();
        o.set("enabled", Json::Bool(p.enabled));
        o.set("mode", Json::Str(NormMode(p.mode, "ro")));
        pr.set(key, o);
    };
    put("downloads", c.downloads);
    put("documents", c.documents);
    put("pictures", c.pictures);
    put("music", c.music);
    put("videos", c.videos);
    j.set("presets", pr);
    Json cu = Json::Obj();
    cu.set("enabled", Json::Bool(c.custom.enabled));
    cu.set("name", Json::Str(c.custom.name));
    cu.set("hostPath", Json::Str(c.custom.hostPath));
    cu.set("mode", Json::Str(NormMode(c.custom.mode, "ro")));
    j.set("custom", cu);
    return j;
}

// ---------- 预设表 ----------
static const SharePresetInfo kPresets[5] = {
    {"downloads", "下载", "/data/media/0/Download", "rw", "Downloads", 0},
    {"documents", "文档", "/data/media/0/Documents", "ro", "Documents", 1},
    {"pictures", "图片", "/data/media/0/Pictures", "ro", "Pictures", 2},
    {"music", "音乐", "/data/media/0/Music", "ro", "Music", 3},
    {"videos", "视频", "/data/media/0/Movies", "ro", "Videos", 4},
};

size_t SharePresetCount() { return 5; }
const SharePresetInfo& SharePresetAt(size_t i) { return kPresets[i < 5 ? i : 0]; }

std::wstring ResolveSharePresetPath(size_t idx) {
    if (idx >= 5) return L"";
    std::string testBase = EnvStr("P0MGR_SHARE_TEST_BASE", "");
    if (!testBase.empty()) {
        std::wstring p = Utf8ToWide(testBase) + L"\\" + Utf8ToWide(kPresets[idx].envSub);
        CreateDirectoryW(p.c_str(), nullptr);
        return p;
    }
    static const KNOWNFOLDERID* kIds[5] = {&FOLDERID_Downloads, &FOLDERID_Documents, &FOLDERID_Pictures,
                                           &FOLDERID_Music, &FOLDERID_Videos};
    PWSTR psz = nullptr;
    if (FAILED(SHGetKnownFolderPath(*kIds[idx], 0, nullptr, &psz)) || !psz) return L"";
    std::wstring out = psz;
    CoTaskMemFree(psz);
    return out;
}

bool ShareValidateCustomDir(const std::wstring& pathIn) {
    std::wstring p = pathIn;
    while (p.size() > 1 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    if (p.empty() || p.size() <= 2) return false;
    // 盘符根："C:" 或 "C:\" 风格
    if (p.size() == 2 && p[1] == L':') return false;
    std::wstring lower = LowerW(p);
    // 用户目录根及其祖先禁止
    wchar_t prof[MAX_PATH * 2];
    DWORD pn = GetEnvironmentVariableW(L"USERPROFILE", prof, (DWORD)(sizeof(prof) / sizeof(prof[0])));
    if (pn > 0 && pn < (DWORD)(sizeof(prof) / sizeof(prof[0]))) {
        std::wstring pl = LowerW(TrimTrailingSep(prof));
        if (!pl.empty()) {
            if (lower == pl) return false;                      // 用户目录本身
            if (pl.rfind(lower + L"\\", 0) == 0) return false;  // 用户目录的祖先
        }
    }
    return true;
}

std::vector<ShareRoot> BuildShareRoots(const FileShareConfig& cfg) {
    std::vector<ShareRoot> out;
    const SharePresetCfg* cfgs[5] = {&cfg.downloads, &cfg.documents, &cfg.pictures, &cfg.music, &cfg.videos};
    for (size_t i = 0; i < 5; ++i) {
        if (!cfgs[i]->enabled) continue;
        std::wstring p = ResolveSharePresetPath(i);
        if (p.empty()) {
            Logf("SHARE root missing id=%s reason=path", kPresets[i].id);
            continue;
        }
        DWORD a = GetFileAttributesW(p.c_str());
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) {
            Logf("SHARE root missing id=%s", kPresets[i].id);
            continue;
        }
        ShareRoot r;
        r.id = kPresets[i].id;
        r.name = kPresets[i].name;
        r.hostPath = p;
        r.mode = NormMode(cfgs[i]->mode, kPresets[i].defMode);
        out.push_back(std::move(r));
    }
    if (cfg.custom.enabled && !cfg.custom.hostPath.empty()) {
        std::wstring p = Utf8ToWide(cfg.custom.hostPath);
        if (!ShareValidateCustomDir(p)) {
            LogLine("SHARE root reject id=custom reason=broad_root");
        } else {
            DWORD a = GetFileAttributesW(p.c_str());
            if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) {
                LogLine("SHARE root missing id=custom");
            } else {
                ShareRoot r;
                r.id = "custom";
                if (!cfg.custom.name.empty()) {
                    r.name = cfg.custom.name;
                } else {
                    size_t s = p.find_last_of(L"\\/");
                    r.name = WideToUtf8(s == std::wstring::npos ? p : p.substr(s + 1));
                }
                r.hostPath = p;
                r.mode = NormMode(cfg.custom.mode, "ro");
                out.push_back(std::move(r));
            }
        }
    }
    return out;
}

// ======================================================================
// 纯函数
// ======================================================================
std::string ShareValidateRel(const std::string& rel, bool allowEmpty) {
    if (rel.empty() || rel == "/") return allowEmpty ? "" : "bad_name";
    if (rel.size() > 32700) return "bad_name";
    if (rel[0] == '/' || rel[0] == '\\') return "bad_name";
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, rel.data(), (int)rel.size(), nullptr, 0);
    if (n <= 0) return "bad_name";
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, rel.data(), (int)rel.size(), &w[0], n);
    static const wchar_t* kRes[] = {L"CON",  L"PRN",  L"AUX",  L"NUL",  L"COM1", L"COM2", L"COM3",
                                    L"COM4", L"COM5", L"COM6", L"COM7", L"COM8", L"COM9", L"LPT1",
                                    L"LPT2", L"LPT3", L"LPT4", L"LPT5", L"LPT6", L"LPT7", L"LPT8",
                                    L"LPT9"};
    size_t pos = 0;
    for (;;) {
        size_t e = w.find(L'/', pos);
        if (e == std::wstring::npos) e = w.size();
        std::wstring seg = w.substr(pos, e - pos);
        if (seg.empty() || seg == L"." || seg == L"..") return "bad_name";
        if (seg.size() > 255) return "bad_name";
        for (wchar_t c : seg) {
            if (c < 0x20 || c == L'<' || c == L'>' || c == L':' || c == L'"' || c == L'|' || c == L'?' ||
                c == L'*' || c == L'\\' || c == L'/')
                return "bad_name";
        }
        if (seg.back() == L'.' || seg.back() == L' ') return "bad_name";
        std::wstring base = seg;
        size_t d = base.find(L'.');
        if (d != std::wstring::npos) base = base.substr(0, d);
        while (!base.empty() && base.back() == L' ') base.pop_back();
        std::wstring up = base;
        if (!up.empty()) CharUpperBuffW(&up[0], (DWORD)up.size());
        for (const wchar_t* r : kRes)
            if (up == r) return "bad_name";
        if (e == w.size()) break;
        pos = e + 1;
    }
    return "";
}

bool ShareContains(const std::wstring& rootFinal, const std::wstring& finalPath) {
    std::wstring r = LowerW(TrimTrailingSep(rootFinal));
    std::wstring f = LowerW(TrimTrailingSep(finalPath));
    if (f == r) return true;
    if (f.size() > r.size() + 1 && f.compare(0, r.size(), r) == 0 && f[r.size()] == L'\\') return true;
    return false;
}

std::string ShareErrno(unsigned long e) {
    switch (e) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
            return "not_found";
        case ERROR_ALREADY_EXISTS:
        case ERROR_FILE_EXISTS:
            return "exists";
        case ERROR_DIR_NOT_EMPTY:
            return "not_empty";
        case ERROR_ACCESS_DENIED:
            return "denied";
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
            return "busy";
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL:
            return "nospc";
        default:
            return "io";
    }
}

// ======================================================================
// token / config API
// ======================================================================
std::string NewShareToken() { return NewShareTokenInternal(); }

std::string ShareToken() {
    std::lock_guard<std::mutex> lk(g_tokMu);
    if (g_token.empty()) {
        std::string e = EnvStr("P0MGR_SHARE_TOKEN", "");
        g_token = e.empty() ? NewShareTokenInternal() : e;
    }
    return g_token;
}

FileShareConfig GetFileShareConfig() {
    std::lock_guard<std::mutex> lk(g_cfgMu);
    return g_cfg;
}

// ======================================================================
// CTRL 操作
// ======================================================================
namespace {

Json RootsJson() {
    Json arr = Json::Arr();
    for (const auto& r : RootsSnapshot()) {
        std::wstring fd, fl;
        if (!ResolveRoot(r, fd, fl).empty()) {
            Logf("SHARE root missing id=%s", r.id.c_str());
            continue;
        }
        ULARGE_INTEGER avail{}, total{}, freeTotal{};
        uint64_t availB = 0;
        if (GetDiskFreeSpaceExW(fd.c_str(), &avail, &total, &freeTotal)) availB = avail.QuadPart;
        Json o = Json::Obj();
        o.set("id", Json::Str(r.id));
        o.set("name", Json::Str(r.name));
        o.set("mode", Json::Str(r.mode == "rw" ? "rw" : "ro"));
        o.set("availBytes", Json::Str(std::to_string(availB)));
        arr.push(o);
    }
    return arr;
}

// 取 root + 校验 rel → 得到 rootFinal 与 full path；err 非空即失败
struct RootCtx {
    ShareRoot root;
    std::wstring finalDir;
    std::wstring finalLower;
    std::wstring full;  // rel 为空时 = finalDir
};

std::string PreparePath(const Json& j, const std::string& relField, bool allowEmpty, RootCtx& cx, std::string& relOut) {
    std::string rootId = j["root"].asStr("");
    std::string rel = j[relField].asStr("");
    if (rel == "/") rel.clear();
    std::string verr = ShareValidateRel(rel, allowEmpty);
    if (!verr.empty()) return verr;
    bool found = false;
    for (const auto& r : RootsSnapshot()) {
        if (r.id == rootId) {
            cx.root = r;
            found = true;
            break;
        }
    }
    if (!found) return "no_root";
    std::string err = ResolveRoot(cx.root, cx.finalDir, cx.finalLower);
    if (!err.empty()) return err;
    std::wstring w = rel.empty() ? L"" : Utf8ToWide(rel);
    for (auto& c : w)
        if (c == L'/') c = L'\\';
    cx.full = rel.empty() ? cx.finalDir : (cx.finalDir + L"\\" + w);
    relOut = rel;
    return "";
}

bool RootWritable(const RootCtx& cx) { return cx.root.mode == "rw"; }

std::string OpStat(const Json& j) {
    RootCtx cx;
    std::string rel;
    std::string err = PreparePath(j, "path", true, cx, rel);
    if (!err.empty()) return ErrJson(err);
    HANDLE h = INVALID_HANDLE_VALUE;
    bool isDir = false;
    err = OpenExistingChecked(cx.finalLower, cx.full, FILE_READ_ATTRIBUTES, h, &isDir);
    if (!err.empty()) return ErrJson(err);
    std::string name = rel.empty() ? cx.root.name : BasenameUtf8(rel);
    Json st = StJsonFromHandle(h, name);
    CloseHandle(h);
    Json resp = Json::Obj();
    resp.set("ok", Json::Bool(true));
    resp.set("st", st);
    return resp.dump();
}

std::string OpList(const Json& j) {
    RootCtx cx;
    std::string rel;
    std::string err = PreparePath(j, "path", true, cx, rel);
    if (!err.empty()) return ErrJson(err);
    std::wstring canonDir;
    err = ResolveDirChecked(cx.finalLower, cx.finalDir, rel, canonDir);
    if (!err.empty()) return ErrJson(err);
    HANDLE dh = CreateFileW(canonDir.c_str(), FILE_LIST_DIRECTORY,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (dh == INVALID_HANDLE_VALUE) return ErrJson(ShareErrno(GetLastError()));
    struct Ent {
        std::string name;
        bool isDir;
        uint64_t size;
        uint64_t mtime;
        uint64_t fid;
    };
    std::vector<Ent> ents;
    bool truncated = false;
    std::vector<unsigned char> buf(64 * 1024);
    for (;;) {
        if (ents.size() >= kMaxListEntries) {
            truncated = true;
            break;
        }
        if (!GetFileInformationByHandleEx(dh, FileIdBothDirectoryInfo, buf.data(), (DWORD)buf.size())) {
            DWORD e = GetLastError();
            if (e == ERROR_NO_MORE_FILES) break;
            CloseHandle(dh);
            return ErrJson(ShareErrno(e));
        }
        for (unsigned char* p = buf.data();;) {
            auto* di = (FILE_ID_BOTH_DIR_INFO*)p;
            std::wstring nm(di->FileName, di->FileNameLength / sizeof(wchar_t));
            if (nm != L"." && nm != L".." && !(di->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                if (ents.size() >= kMaxListEntries) {
                    truncated = true;
                    break;
                }
                Ent e;
                e.name = WideToUtf8(nm);
                e.isDir = (di->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                e.size = (uint64_t)di->EndOfFile.QuadPart;
                e.mtime = FileTimeMs(di->LastWriteTime);
                e.fid = (uint64_t)di->FileId.QuadPart;
                ents.push_back(std::move(e));
            }
            if (di->NextEntryOffset == 0) break;
            p += di->NextEntryOffset;
        }
        if (truncated) break;
    }
    CloseHandle(dh);
    std::sort(ents.begin(), ents.end(), [](const Ent& a, const Ent& b) { return a.name < b.name; });
    Json arr = Json::Arr();
    for (const auto& e : ents) {
        Json o = Json::Obj();
        o.set("name", Json::Str(e.name));
        o.set("isDir", Json::Bool(e.isDir));
        o.set("size", Json::Str(std::to_string(e.size)));
        o.set("mtimeMs", Json::Str(std::to_string(e.mtime)));
        char b[32];
        snprintf(b, sizeof(b), "%016llx", (unsigned long long)e.fid);
        o.set("fileId", Json::Str(b));
        arr.push(o);
    }
    Json resp = Json::Obj();
    resp.set("ok", Json::Bool(true));
    resp.set("entries", arr);
    if (truncated) resp.set("truncated", Json::Bool(true));
    return resp.dump();
}

std::string OpCreate(const Json& j) {
    RootCtx cx;
    std::string rel;
    std::string err = PreparePath(j, "path", false, cx, rel);
    if (!err.empty()) return ErrJson(err);
    if (!RootWritable(cx)) return ErrJson("read_only");
    std::string kind = j["kind"].asStr("file");
    if (kind != "file" && kind != "dir") return ErrJson("bad_op");
    std::string parentRel, leaf;
    SplitParent(rel, parentRel, leaf);
    std::wstring canonParent;
    err = ResolveDirChecked(cx.finalLower, cx.finalDir, parentRel, canonParent);
    if (!err.empty()) return ErrJson(err);
    std::wstring target = canonParent + L"\\" + Utf8ToWide(leaf);
    DWORD existing = GetFileAttributesW(target.c_str());
    if (existing != INVALID_FILE_ATTRIBUTES) return ErrJson("exists");
    if (kind == "dir") {
        if (!CreateDirectoryW(target.c_str(), nullptr)) {
            DWORD e = GetLastError();
            if (e == ERROR_ALREADY_EXISTS) return ErrJson("exists");
            if (e == ERROR_PATH_NOT_FOUND) return ErrJson("not_found");
            return ErrJson(ShareErrno(e));
        }
        HANDLE h = INVALID_HANDLE_VALUE;
        err = OpenExistingChecked(cx.finalLower, target, FILE_READ_ATTRIBUTES, h);
        if (!err.empty()) return ErrJson(err);
        Json st = StJsonFromHandle(h, leaf);
        CloseHandle(h);
        Json resp = Json::Obj();
        resp.set("ok", Json::Bool(true));
        resp.set("st", st);
        return resp.dump();
    }
    HANDLE h = CreateFileW(target.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS) return ErrJson("exists");
        if (e == ERROR_PATH_NOT_FOUND) return ErrJson("not_found");
        return ErrJson(ShareErrno(e));
    }
    Json st = StJsonFromHandle(h, leaf);
    CloseHandle(h);
    Json resp = Json::Obj();
    resp.set("ok", Json::Bool(true));
    resp.set("st", st);
    return resp.dump();
}

std::string OpUnlink(const Json& j) {
    RootCtx cx;
    std::string rel;
    std::string err = PreparePath(j, "path", false, cx, rel);
    if (!err.empty()) return ErrJson(err);
    if (!RootWritable(cx)) return ErrJson("read_only");
    HANDLE h = INVALID_HANDLE_VALUE;
    bool isDir = false;
    err = OpenExistingChecked(cx.finalLower, cx.full, FILE_READ_ATTRIBUTES, h, &isDir);
    if (!err.empty()) return ErrJson(err);
    CloseHandle(h);
    if (isDir) return ErrJson("is_dir");
    if (g_recycle.load()) {
        // 回收站走 Shell：不接受 \\?\ 前缀
        std::wstring plain = StripLongPrefix(cx.full);
        std::vector<wchar_t> from(plain.begin(), plain.end());
        from.push_back(0);
        from.push_back(0);
        SHFILEOPSTRUCTW op{};
        op.wFunc = FO_DELETE;
        op.pFrom = from.data();
        op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
        int rc = SHFileOperationW(&op);
        if (rc != 0 || op.fAnyOperationsAborted) {
            Logf("SHARE recycle fail rc=%d aborted=%d", rc, op.fAnyOperationsAborted ? 1 : 0);
            return ErrJson("io");
        }
        return OkJson();
    }
    if (!DeleteFileW(cx.full.c_str())) return ErrJson(ShareErrno(GetLastError()));
    return OkJson();
}

std::string OpRmdir(const Json& j) {
    RootCtx cx;
    std::string rel;
    std::string err = PreparePath(j, "path", false, cx, rel);
    if (!err.empty()) return ErrJson(err);
    if (!RootWritable(cx)) return ErrJson("read_only");
    HANDLE h = INVALID_HANDLE_VALUE;
    bool isDir = false;
    err = OpenExistingChecked(cx.finalLower, cx.full, FILE_READ_ATTRIBUTES, h, &isDir);
    if (!err.empty()) return ErrJson(err);
    CloseHandle(h);
    if (!isDir) return ErrJson("not_dir");
    if (!RemoveDirectoryW(cx.full.c_str())) {
        DWORD e = GetLastError();
        if (e == ERROR_DIR_NOT_EMPTY) return ErrJson("not_empty");
        return ErrJson(ShareErrno(e));
    }
    return OkJson();
}

std::string OpRename(const Json& j) {
    RootCtx cx;
    std::string fromRel, toRel;
    std::string err = PreparePath(j, "from", false, cx, fromRel);
    if (!err.empty()) return ErrJson(err);
    if (!RootWritable(cx)) return ErrJson("read_only");
    std::string to = j["to"].asStr("");
    if (to == "/") to.clear();
    err = ShareValidateRel(to, false);
    if (!err.empty()) return ErrJson(err);
    toRel = to;
    std::wstring fromFull = cx.finalDir;
    {
        std::wstring w = Utf8ToWide(fromRel);
        for (auto& c : w)
            if (c == L'/') c = L'\\';
        fromFull += L"\\" + w;
    }
    HANDLE h = INVALID_HANDLE_VALUE;
    err = OpenExistingChecked(cx.finalLower, fromFull, FILE_READ_ATTRIBUTES, h);
    if (!err.empty()) return ErrJson(err);
    CloseHandle(h);
    std::string parentRel, leaf;
    SplitParent(toRel, parentRel, leaf);
    std::wstring canonParent;
    err = ResolveDirChecked(cx.finalLower, cx.finalDir, parentRel, canonParent);
    if (!err.empty()) return ErrJson(err);
    std::wstring toFull = canonParent + L"\\" + Utf8ToWide(leaf);
    bool replace = j["replace"].asBool(false);
    DWORD ta = GetFileAttributesW(toFull.c_str());
    if (ta != INVALID_FILE_ATTRIBUTES) {
        if (ta & FILE_ATTRIBUTE_REPARSE_POINT) return ErrJson("escape");
        if (!replace) return ErrJson("exists");
    }
    DWORD flags = replace ? MOVEFILE_REPLACE_EXISTING : 0;
    if (!MoveFileExW(fromFull.c_str(), toFull.c_str(), flags)) {
        DWORD e = GetLastError();
        if (!replace && (e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS || e == ERROR_ACCESS_DENIED))
            return ErrJson("exists");
        return ErrJson(ShareErrno(e));
    }
    return OkJson();
}

std::string OpTruncate(const Json& j) {
    RootCtx cx;
    std::string rel;
    std::string err = PreparePath(j, "path", false, cx, rel);
    if (!err.empty()) return ErrJson(err);
    if (!RootWritable(cx)) return ErrJson("read_only");
    unsigned long long size = strtoull(j["size"].asStr("0").c_str(), nullptr, 10);
    HANDLE h = INVALID_HANDLE_VALUE;
    err = OpenExistingChecked(cx.finalLower, cx.full, GENERIC_WRITE, h);
    if (!err.empty()) return ErrJson(err);
    LARGE_INTEGER li{};
    li.QuadPart = (long long)size;
    BOOL ok = SetFilePointerEx(h, li, nullptr, FILE_BEGIN) && SetEndOfFile(h);
    DWORD e = ok ? 0 : GetLastError();
    CloseHandle(h);
    if (!ok) return ErrJson(ShareErrno(e));
    return OkJson();
}

std::string OpStatfs(const Json& j) {
    std::string rootId = j["root"].asStr("");
    ShareRoot r;
    bool found = false;
    for (const auto& x : RootsSnapshot()) {
        if (x.id == rootId) {
            r = x;
            found = true;
            break;
        }
    }
    if (!found) return ErrJson("no_root");
    std::wstring fd, fl;
    std::string err = ResolveRoot(r, fd, fl);
    if (!err.empty()) return ErrJson(err);
    ULARGE_INTEGER avail{}, total{}, freeTotal{};
    if (!GetDiskFreeSpaceExW(fd.c_str(), &avail, &total, &freeTotal)) return ErrJson(ShareErrno(GetLastError()));
    Json resp = Json::Obj();
    resp.set("ok", Json::Bool(true));
    resp.set("totalBytes", Json::Str(std::to_string((unsigned long long)total.QuadPart)));
    resp.set("availBytes", Json::Str(std::to_string((unsigned long long)avail.QuadPart)));
    return resp.dump();
}

// 打开（可选创建/截断）；成功返回 "" 并输出 handle 与可写标志
std::string DoOpen(const Json& j, HANDLE& outH, bool& writable, std::string& relOut) {
    RootCtx cx;
    std::string err = PreparePath(j, "path", false, cx, relOut);
    if (!err.empty()) return err;
    std::string mode = LowerAscii(j["mode"].asStr("r"));
    if (mode != "r" && mode != "w" && mode != "rw") return "bad_op";
    bool wantWrite = mode != "r";
    if (wantWrite && !RootWritable(cx)) return "read_only";
    bool trunc = j["trunc"].asBool(false);
    HANDLE h = INVALID_HANDLE_VALUE;
    if (!wantWrite) {
        err = OpenExistingChecked(cx.finalLower, cx.full, GENERIC_READ, h);
        if (!err.empty()) return err;
    } else {
        err = OpenExistingChecked(cx.finalLower, cx.full, GENERIC_READ | GENERIC_WRITE, h);
        if (err == "not_found") {
            std::string parentRel, leaf;
            SplitParent(relOut, parentRel, leaf);
            std::wstring canonParent;
            err = ResolveDirChecked(cx.finalLower, cx.finalDir, parentRel, canonParent);
            if (!err.empty()) return err;
            std::wstring target = canonParent + L"\\" + Utf8ToWide(leaf);
            h = CreateFileW(target.c_str(), GENERIC_READ | GENERIC_WRITE | FILE_READ_ATTRIBUTES,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                DWORD e = GetLastError();
                if (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS) return "exists";
                return ShareErrno(e);
            }
            if (trunc) {
                SetEndOfFile(h);
            }
            outH = h;
            writable = true;
            return "";
        }
        if (!err.empty()) return err;
        if (trunc) {
            LARGE_INTEGER zero{};
            SetFilePointerEx(h, zero, nullptr, FILE_BEGIN);
            SetEndOfFile(h);
        }
    }
    outH = h;
    writable = wantWrite;
    return "";
}

void StreamLoop(SOCKET cs, HANDLE h, bool writable, uint32_t streamId) {
    DWORD tv = kStreamTimeoutMs;
    setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    std::string frame;
    uint64_t totalRead = 0, totalWrite = 0;
    for (;;) {
        if (g_stop.load()) break;
        if (!RecvFrameRaw(cs, frame, kStreamMaxFrame)) break;
        unsigned char kind = (unsigned char)frame[0];
        if (kind == 0x02) {
            if (frame.size() < 17) break;
            const unsigned char* p = (const unsigned char*)frame.data() + 1;
            uint32_t sid;
            memcpy(&sid, p, 4);
            uint64_t off;
            memcpy(&off, p + 4, 8);
            uint32_t n;
            memcpy(&n, p + 12, 4);
            if (frame.size() < 17 + (size_t)n || sid != streamId) break;
            if (!writable) {
                SendCtrlJson(cs, ErrJson("read_only"));
                continue;
            }
            LARGE_INTEGER li{};
            li.QuadPart = (long long)off;
            DWORD wrote = 0;
            BOOL ok = SetFilePointerEx(h, li, nullptr, FILE_BEGIN) &&
                      WriteFile(h, p + 16, n, &wrote, nullptr) && wrote == n;
            if (!ok) {
                SendCtrlJson(cs, ErrJson(ShareErrno(GetLastError())));
                continue;
            }
            totalWrite += n;
            Json o = Json::Obj();
            o.set("ok", Json::Bool(true));
            o.set("n", Json::Str(std::to_string((unsigned long long)n)));
            SendCtrlJson(cs, o.dump());
            continue;
        }
        if (kind != 0x01) break;
        Json j;
        if (!Json::parse(frame.substr(1), j) || !j.isObj()) {
            SendCtrlJson(cs, ErrJson("bad_json"));
            continue;
        }
        std::string op = j["op"].asStr("");
        if (op == "read") {
            unsigned long long off = strtoull(j["off"].asStr("0").c_str(), nullptr, 10);
            unsigned long long len = strtoull(j["len"].asStr("0").c_str(), nullptr, 10);
            if (len > kChunk) len = kChunk;
            LARGE_INTEGER li{};
            li.QuadPart = (long long)off;
            if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) {
                SendCtrlJson(cs, ErrJson(ShareErrno(GetLastError())));
                continue;
            }
            std::string body;
            body.resize(17 + (size_t)len);
            body[0] = (char)0x02;
            memcpy(&body[1], &streamId, 4);
            memcpy(&body[5], &off, 8);
            DWORD got = 0;
            BOOL ok = len == 0 ? TRUE : ReadFile(h, &body[17], (DWORD)len, &got, nullptr);
            if (!ok) {
                SendCtrlJson(cs, ErrJson(ShareErrno(GetLastError())));
                continue;
            }
            uint32_t n32 = got;
            memcpy(&body[13], &n32, 4);
            totalRead += got;
            body.resize(17 + (size_t)got);
            if (!SendFrameRaw(cs, body.data(), body.size())) break;
            continue;
        }
        if (op == "truncate") {
            if (!writable) {
                SendCtrlJson(cs, ErrJson("read_only"));
                continue;
            }
            unsigned long long size = strtoull(j["size"].asStr("0").c_str(), nullptr, 10);
            LARGE_INTEGER li{};
            li.QuadPart = (long long)size;
            BOOL ok = SetFilePointerEx(h, li, nullptr, FILE_BEGIN) && SetEndOfFile(h);
            if (!ok) {
                SendCtrlJson(cs, ErrJson(ShareErrno(GetLastError())));
                continue;
            }
            SendCtrlJson(cs, OkJson());
            continue;
        }
        if (op == "fsync") {
            if (writable) FlushFileBuffers(h);
            SendCtrlJson(cs, OkJson());
            continue;
        }
        if (op == "close") {
            SendCtrlJson(cs, OkJson());
            break;
        }
        SendCtrlJson(cs, ErrJson("bad_op"));
    }
    CloseHandle(h);
    g_streams.fetch_sub(1);
    Logf("SHARE stream close id=%u read=%llu write=%llu", streamId, (unsigned long long)totalRead,
         (unsigned long long)totalWrite);
}

std::string ProcessCtl(const Json& j) {
    std::string op = j["op"].asStr("");
    if (op == "roots") {
        Json resp = Json::Obj();
        resp.set("ok", Json::Bool(true));
        resp.set("roots", RootsJson());
        return resp.dump();
    }
    if (op == "stat") return OpStat(j);
    if (op == "list") return OpList(j);
    if (op == "create") return OpCreate(j);
    if (op == "unlink") return OpUnlink(j);
    if (op == "rmdir") return OpRmdir(j);
    if (op == "rename") return OpRename(j);
    if (op == "truncate") return OpTruncate(j);
    if (op == "statfs") return OpStatfs(j);
    if (op == "watch") return ErrJson("bad_op");
    return ErrJson("bad_op");
}

void HandleConn(SOCKET cs) {
    struct ConnGuard {
        SOCKET s;
        ~ConnGuard() {
            UntrackSock(s);
            closesocket(s);
            g_conns.fetch_sub(1);
        }
    } guard{cs};
    DWORD tv = kCtrlTimeoutMs;
    setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    DWORD stv = 60000;
    setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, (const char*)&stv, sizeof(stv));
    int one = 1;
    setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one));

    std::string frame;
    bool authed = false;
    for (;;) {
        if (g_stop.load()) return;
        if (!RecvFrameRaw(cs, frame, kCtrlMaxFrame)) {
            LogLine("SHARE reject reason=bad_frame");
            return;
        }
        if ((unsigned char)frame[0] != 0x01) {
            SendCtrlJson(cs, ErrJson("bad_json"));
            LogLine("SHARE reject reason=bad_frame");
            return;
        }
        Json j;
        if (!Json::parse(frame.substr(1), j) || !j.isObj()) {
            SendCtrlJson(cs, ErrJson("bad_json"));
            LogLine("SHARE reject reason=bad_json");
            return;
        }
        if (!authed) {
            std::string tok = j["token"].asStr("");
            if (!TokenEqual(tok, ShareToken())) {
                SendCtrlJson(cs, ErrJson("auth"));
                LogLine("SHARE reject reason=auth");
                return;
            }
            authed = true;
        }
        std::string op = j["op"].asStr("");
        if (op == "hello") {
            Json resp = Json::Obj();
            resp.set("ok", Json::Bool(true));
            resp.set("v", Json::Num(1));
            Json feats = Json::Arr();
            feats.push(Json::Str("stream"));
            feats.push(Json::Str("watch"));
            resp.set("features", feats);
            if (!SendCtrlJson(cs, resp.dump())) return;
            continue;  // hello 后可继续同一连接发业务 op
        }
        if (op == "open") {
            HANDLE h = INVALID_HANDLE_VALUE;
            bool writable = false;
            std::string rel;
            std::string err = DoOpen(j, h, writable, rel);
            std::string rootId = j["root"].asStr("");
            if (!err.empty()) {
                Logf("SHARE deny op=open reason=%s path=%s", err.c_str(), LogPathStr(rootId, rel).c_str());
                SendCtrlJson(cs, ErrJson(err));
                return;
            }
            if (g_streams.load() >= kMaxStreams) {
                CloseHandle(h);
                SendCtrlJson(cs, ErrJson("too_many_open"));
                return;
            }
            uint32_t sid = g_nextStream.fetch_add(1);
            g_streams.fetch_add(1);
            MarkStreamSock(cs);
            Logf("SHARE open ok=1 root=%s path=%s mode=%s stream=%u", rootId.c_str(), LogPathStr(rootId, rel).c_str(),
                 writable ? "w" : "r", sid);
            Json resp = Json::Obj();
            resp.set("ok", Json::Bool(true));
            resp.set("stream", Json::Num((double)sid));
            if (!SendCtrlJson(cs, resp.dump())) {
                CloseHandle(h);
                g_streams.fetch_sub(1);
                return;
            }
            StreamLoop(cs, h, writable, sid);
            return;
        }
        std::string resp;
        try {
            resp = ProcessCtl(j);
        } catch (...) {
            resp = ErrJson("internal");
        }
        SendCtrlJson(cs, resp);
        return;  // 控制面短连接
    }
}

void AcceptLoop(int port) {
    for (;;) {
        if (g_stop.load()) break;
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(g_listen, &rf);
        timeval tv{};
        tv.tv_usec = 200 * 1000;
        int sel = select(0, &rf, nullptr, nullptr, &tv);
        if (sel < 0) {
            if (g_stop.load()) break;
            Sleep(50);
            continue;
        }
        if (sel == 0) continue;
        SOCKET c = accept(g_listen, nullptr, nullptr);
        if (c == INVALID_SOCKET) continue;
        if (g_conns.load() >= kMaxConns) {
            LogLine("SHARE reject reason=busy");
            closesocket(c);
            continue;
        }
        g_conns.fetch_add(1);
        TrackSock(c);
        std::thread(HandleConn, c).detach();
    }
    Logf("SHARE listen closed port=%d", port);
}

bool EnvOffName(const char* name) {
    const char* e = getenv(name);
    if (!e || !*e) return false;
    std::string v = LowerAscii(e);
    return v == "0" || v == "false" || v == "off" || v == "no";
}

}  // namespace

// ======================================================================
// 服务
// ======================================================================
void StartFileService() {
    std::lock_guard<std::mutex> lk(g_lifeMu);
    if (g_started.load()) return;
    if (EnvOffName("P0MGR_FILES")) {
        LogLine("SHARE skip disabled env");
        return;
    }
    if (!g_enabled.load()) {
        LogLine("SHARE skip disabled");
        return;
    }
    NetInit();
    int port = EnvInt("P0MGR_FILES_PORT", 17007);
    g_stop.store(false);
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) {
        Logf("SHARE listen fail port=%d err=%d", port, WSAGetLastError());
        return;
    }
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR || listen(ls, 32) == SOCKET_ERROR) {
        Logf("SHARE listen fail port=%d err=%d", port, WSAGetLastError());
        closesocket(ls);
        return;
    }
    g_listen = ls;
    std::string tok = ShareToken();
    Logf("SHARE listen ok=1 port=%d roots=%zu token=%s…", port, RootsSnapshot().size(),
         tok.size() >= 4 ? tok.substr(0, 4).c_str() : "");
    g_started.store(true);
    g_acceptThread = std::thread(AcceptLoop, port);
}

void StopFileService() {
    std::lock_guard<std::mutex> lk(g_lifeMu);
    if (!g_started.load()) return;
    g_stop.store(true);
    if (g_acceptThread.joinable()) g_acceptThread.join();
    if (g_listen != INVALID_SOCKET) {
        closesocket(g_listen);
        g_listen = INVALID_SOCKET;
    }
    {
        std::lock_guard<std::mutex> slk(g_sockMu);
        for (SOCKET s : g_socks) shutdown(s, SD_BOTH);
    }
    uint64_t t0 = NowMs();
    while (g_conns.load() > 0 && NowMs() - t0 < 2000) Sleep(20);
    g_started.store(false);
    Logf("SHARE stop conns=%d", g_conns.load());
}

void SetFileShareConfig(const FileShareConfig& c) {
    bool wasEnabled = g_enabled.load();
    std::vector<ShareRoot> roots = BuildShareRoots(c);
    {
        std::lock_guard<std::mutex> lk(g_cfgMu);
        g_cfg = c;
        g_roots = std::move(roots);
        g_cfgInit = true;
        g_enabled.store(c.enabled);
        g_recycle.store(c.recycleBin);
        g_debugLog.store(c.debugLog);
    }
    if (c.enabled) {
        if (!g_started.load()) {
            StartFileService();
        } else {
            Logf("SHARE config roots=%zu enabled=%d recycle=%d", RootsSnapshot().size(), c.enabled ? 1 : 0,
                 c.recycleBin ? 1 : 0);
        }
    } else if (wasEnabled || g_started.load()) {
        StopFileService();
        LogLine("SHARE skip disabled");
    }
}

}  // namespace p0