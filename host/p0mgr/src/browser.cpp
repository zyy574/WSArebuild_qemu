#include "browser.h"

#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include "common.h"
#include "ipc.h"
#include "json.h"

namespace p0 {

static const uint32_t kBrowserMaxFrame = 16384;
static const size_t kBrowserMaxUrl = 8192;
static const int kBrowserMaxConns = 8;

static std::atomic<bool> g_passThrough{true};
static std::atomic<bool> g_debugLog{false};
static std::atomic<bool> g_stop{false};
static std::atomic<bool> g_started{false};
static std::atomic<int> g_conns{0};
static SOCKET g_listen = INVALID_SOCKET;
static std::thread g_acceptThread;
static std::mutex g_lifeMu;

static bool EnvOff(const char* name) {
    const char* e = getenv(name);
    if (!e || !*e) return false;
    std::string v = LowerAscii(e);
    return v == "0" || v == "false" || v == "off" || v == "no";
}

bool BrowserPassThrough() {
    /* Env override for tests/deployment has priority over settings.json. */
    const char* e = getenv("P0MGR_BROWSER");
    if (e && *e) return !EnvOff("P0MGR_BROWSER");
    return g_passThrough.load();
}

void SetBrowserPassThrough(bool on) { g_passThrough.store(on); }

bool BrowserDebugLog() { return g_debugLog.load(); }

void SetBrowserDebugLog(bool on) { g_debugLog.store(on); }

static bool Utf8ToWideStrict(const std::string& s, std::wstring& out) {
    out.clear();
    if (s.empty()) return true;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return false;
    out.resize((size_t)n);
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), &out[0], n) == n;
}

static bool MatchSchemePrefix(const std::string& url, size_t& hostStart) {
    auto ieqAt = [&](size_t pos, const char* lit) {
        size_t n = strlen(lit);
        if (url.size() < pos + n) return false;
        for (size_t i = 0; i < n; ++i) {
            char a = (char)tolower((unsigned char)url[pos + i]);
            if (a != lit[i]) return false;
        }
        return true;
    };
    if (ieqAt(0, "http://")) {
        hostStart = 7;
        return true;
    }
    if (ieqAt(0, "https://")) {
        hostStart = 8;
        return true;
    }
    return false;
}

std::string BrowserValidateUrl(const std::string& raw) {
    std::string url = Trim(raw);
    if (url.empty()) return "bad_url";
    if (url.size() > kBrowserMaxUrl) return "too_long";
    for (unsigned char c : url) {
        if (c < 0x20 || c == 0x7F) return "bad_url";
    }
    std::wstring w;
    if (!Utf8ToWideStrict(url, w)) return "bad_url";
    size_t hostStart = 0;
    if (!MatchSchemePrefix(url, hostStart)) return "bad_scheme";
    if (url.size() <= hostStart) return "bad_url";
    char c0 = url[hostStart];
    if (c0 == '/' || c0 == '?' || c0 == '#' || c0 == ' ' || c0 == '\t') return "bad_url";
    return "";
}

namespace {

struct UrlParts {
    std::string scheme;
    std::string host;
    std::string path;
    size_t qlen = 0;
    size_t flen = 0;
};

UrlParts SplitUrl(const std::string& url) {
    UrlParts p;
    size_t ss = url.find("://");
    if (ss == std::string::npos) {
        p.host = "?";
        return p;
    }
    p.scheme = LowerAscii(url.substr(0, ss));
    size_t a = ss + 3;
    size_t ae = url.size();
    for (size_t i = a; i < url.size(); ++i) {
        char c = url[i];
        if (c == '/' || c == '?' || c == '#') {
            ae = i;
            break;
        }
    }
    p.host = url.substr(a, ae - a);
    size_t pe = url.size();
    for (size_t i = ae; i < url.size(); ++i) {
        if (url[i] == '?' || url[i] == '#') {
            pe = i;
            break;
        }
    }
    p.path = url.substr(ae, pe - ae);
    size_t q = url.find('?', pe);
    size_t h = url.find('#', pe);
    if (q != std::string::npos) {
        size_t qe = (h != std::string::npos && h > q) ? h : url.size();
        p.qlen = qe - q - 1;
    }
    if (h != std::string::npos) p.flen = url.size() - h - 1;
    if (p.host.size() > 200) p.host = p.host.substr(0, 200);
    if (p.path.size() > 300) p.path = p.path.substr(0, 300);
    return p;
}

std::string SanitizeToken(const std::string& s, size_t maxLen) {
    std::string o;
    for (unsigned char c : s) {
        if (o.size() >= maxLen) break;
        if (isalnum(c) || c == '.' || c == '_' || c == '-' || c == ':' || c == '/') o.push_back((char)c);
    }
    return o;
}

struct DedupeEntry {
    std::string key;
    uint64_t atMs = 0;
};
std::mutex g_dedupeMu;
std::deque<DedupeEntry> g_dedupe;

bool IsDuplicateOpen(const std::string& pkg, const std::string& url) {
    const uint64_t now = NowMs();
    const std::string key = pkg + "\n" + url;
    std::lock_guard<std::mutex> lk(g_dedupeMu);
    while (!g_dedupe.empty() && now - g_dedupe.front().atMs > 2000) g_dedupe.pop_front();
    for (const auto& e : g_dedupe) {
        if (e.key == key && now - e.atMs <= 500) return true;
    }
    DedupeEntry ne;
    ne.key = key;
    ne.atMs = now;
    g_dedupe.push_back(std::move(ne));
    while (g_dedupe.size() > 8) g_dedupe.pop_front();
    return false;
}

std::string OpenResult(const std::string& url, std::string& detail) {
    detail.clear();
    std::string dry = EnvStr("P0MGR_BROWSER_DRYRUN", "");
    if (!dry.empty()) {
        if (dry == "1") return "";
        if (dry.rfind("fail:", 0) == 0) {
            int code = atoi(dry.c_str() + 5);
            if (code == 31) return "no_browser";
            char b[32];
            snprintf(b, sizeof(b), "%d", code);
            detail = b;
            return "open_failed";
        }
    }
    std::wstring wurl;
    if (!Utf8ToWideStrict(url, wurl)) return "bad_url";
    HINSTANCE r = ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    INT_PTR code = (INT_PTR)r;
    if (code > 32) return "";
    if (code == SE_ERR_NOASSOC) return "no_browser";
    char b[32];
    snprintf(b, sizeof(b), "%lld", (long long)code);
    detail = b;
    return "open_failed";
}

std::string JsonResp(bool ok, const std::string& err, const std::string& detail, bool dup) {
    Json j = Json::Obj();
    j.set("ok", Json::Bool(ok));
    if (!ok) j.set("err", Json::Str(err));
    if (!err.empty() && !detail.empty()) j.set("detail", Json::Str(detail));
    if (dup) j.set("dup", Json::Bool(true));
    return j.dump();
}

std::string ProcessRequest(const std::string& frame) {
    Json j;
    if (!Json::parse(frame, j) || !j.isObj()) {
        LogLine("BROWSER reject reason=bad_json");
        return JsonResp(false, "bad_json", "", false);
    }
    int ver = j["v"].asInt(0);
    if (ver != 1) {
        LogLine("BROWSER reject reason=bad_version");
        return JsonResp(false, "bad_version", "", false);
    }
    std::string op = j["op"].asStr("");
    if (op != "open") {
        LogLine("BROWSER reject reason=bad_op");
        return JsonResp(false, "bad_op", "", false);
    }
    std::string pkg = SanitizeToken(j["pkg"].asStr(""), 80);
    if (pkg.empty()) pkg = "?";
    if (!BrowserPassThrough()) {
        Logf("BROWSER reject reason=disabled pkg=%s", pkg.c_str());
        return JsonResp(false, "disabled", "", false);
    }
    std::string raw = j["url"].asStr("");
    std::string verr = BrowserValidateUrl(raw);
    if (!verr.empty()) {
        Logf("BROWSER reject reason=%s pkg=%s len=%zu", verr.c_str(), pkg.c_str(), raw.size());
        return JsonResp(false, verr, "", false);
    }
    std::string url = Trim(raw);
    if (IsDuplicateOpen(pkg, url)) {
        UrlParts pp = SplitUrl(url);
        Logf("BROWSER dup pkg=%s host=%s", pkg.c_str(), pp.host.c_str());
        return JsonResp(true, "", "", true);
    }
    UrlParts p = SplitUrl(url);
    std::string detail;
    std::string oerr = OpenResult(url, detail);
    if (oerr.empty()) {
        if (BrowserDebugLog()) {
            Logf("BROWSER open ok=1 pkg=%s host=%s path=%s qlen=%zu flen=%zu len=%zu url=%s", pkg.c_str(),
                 p.host.c_str(), p.path.c_str(), p.qlen, p.flen, url.size(), url.c_str());
        } else {
            Logf("BROWSER open ok=1 pkg=%s host=%s path=%s qlen=%zu flen=%zu len=%zu", pkg.c_str(), p.host.c_str(),
                 p.path.c_str(), p.qlen, p.flen, url.size());
        }
        return JsonResp(true, "", "", false);
    }
    Logf("BROWSER open ok=0 pkg=%s host=%s err=%s detail=%s", pkg.c_str(), p.host.c_str(), oerr.c_str(),
         detail.c_str());
    return JsonResp(false, oerr, detail, false);
}

bool ReadFrameLimited(SOCKET s, std::string& payload, uint32_t maxLen, DWORD timeoutMs) {
    DWORD tv = timeoutMs;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    unsigned char hdr[4];
    if (!RecvAll(s, hdr, 4)) return false;
    uint32_t n = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) | ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
    if (n == 0 || n > maxLen) return false;
    payload.resize(n);
    return RecvAll(s, payload.data(), n);
}

bool SendFrameLimited(SOCKET s, const std::string& payload) {
    DWORD tv = 3000;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));
    uint32_t n = (uint32_t)payload.size();
    unsigned char hdr[4] = {(unsigned char)(n & 0xFF), (unsigned char)((n >> 8) & 0xFF),
                            (unsigned char)((n >> 16) & 0xFF), (unsigned char)((n >> 24) & 0xFF)};
    return SendAll(s, hdr, 4) && SendAll(s, payload.data(), n);
}

void HandleConn(SOCKET cs) {
    std::string req;
    /* Must outlast the guest's parallel candidate probe: it connects to every candidate first and may spend up to TOTAL_RESPONSE_BUDGET_MS (4.5s) on an earlier port before writing our frame. */
    if (!ReadFrameLimited(cs, req, kBrowserMaxFrame, 8000)) {
        LogLine("BROWSER reject reason=bad_frame");
        closesocket(cs);
        g_conns.fetch_sub(1);
        return;
    }
    std::string resp;
    try {
        resp = ProcessRequest(req);
    } catch (...) {
        resp = JsonResp(false, "internal", "", false);
    }
    SendFrameLimited(cs, resp);
    shutdown(cs, SD_BOTH);
    closesocket(cs);
    g_conns.fetch_sub(1);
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
        SetHandleInformation((HANDLE)c, HANDLE_FLAG_INHERIT, 0);
        if (c == INVALID_SOCKET) continue;
        int cur = g_conns.load();
        if (cur >= kBrowserMaxConns) {
            LogLine("BROWSER reject reason=busy");
            closesocket(c);
            continue;
        }
        g_conns.fetch_add(1);
        std::thread(HandleConn, c).detach();
    }
    Logf("BROWSER listen closed port=%d", port);
}

}  // namespace

void StartBrowserBridge() {
    std::lock_guard<std::mutex> lk(g_lifeMu);
    if (g_started.exchange(true)) return;
    NetInit();
    g_stop.store(false);
    /* Port candidates: must stay in sync with BrowserBridgeClient.java.
     * Windows can reserve arbitrary excluded port ranges (e.g. winnat/Hyper-V
     * grabbing 17002-17101 on ARM64). Try the preferred port first, then
     * spaced fallbacks; the guest probes the same candidate list in parallel. */
    std::vector<int> ports;
    int envPort = EnvInt("P0MGR_BROWSER_PORT", 0);
    if (envPort > 0) {
        ports.push_back(envPort);
    } else {
        for (int i = 0; i < 50; ++i) ports.push_back(17006 + i * 10);
    }
    int lastErr = 0;
    for (size_t pi = 0; pi < ports.size(); ++pi) {
        int port = ports[pi];
        SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (ls == INVALID_SOCKET) {
            lastErr = WSAGetLastError();
            break;
        }
        int one = 1;
        /* Never let QEMU (spawned after the bridge starts) inherit this socket, or a later
         * p0mgr restart would see a ghost listener on a dead port. SO_EXCLUSIVEADDRUSE
         * also makes an already-occupied port fail the bind instead of silently sharing it. */
        SetHandleInformation((HANDLE)ls, HANDLE_FLAG_INHERIT, 0);
        setsockopt(ls, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons((u_short)port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(ls, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR || listen(ls, 8) == SOCKET_ERROR) {
            lastErr = WSAGetLastError();
            closesocket(ls);
            continue;
        }
        g_listen = ls;
        Logf("BROWSER listen ok=1 port=%d try_no=%d", port, (int)pi);
        g_acceptThread = std::thread(AcceptLoop, port);
        return;
    }
    Logf("BROWSER listen fail ports=%zu..%d err=%d", ports.size(), ports.empty() ? 0 : ports.back(), lastErr);
    g_started.store(false);
}

void StopBrowserBridge() {
    std::lock_guard<std::mutex> lk(g_lifeMu);
    if (!g_started.load()) return;
    g_stop.store(true);
    if (g_acceptThread.joinable()) g_acceptThread.join();
    if (g_listen != INVALID_SOCKET) {
        closesocket(g_listen);
        g_listen = INVALID_SOCKET;
    }
    g_started.store(false);
}

}  // namespace p0