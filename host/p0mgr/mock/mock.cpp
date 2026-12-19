// p0mock.exe：离线 mock 假服务端（假 Agent / 假 p0ctl / 假串口 / 控制管道 + JSONL trace）。
// 仅用于 TK-S4-A 的 mock 验收，不参与真机链路。
#include <atomic>
#include <exception>
#include <stdexcept>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../src/common.h"
#include "../src/ipc.h"
#include "../src/json.h"
#include "icons_gen.h"

using namespace p0;

namespace {

std::string g_lastSerialResp;  // 串口回包（单连接单线程）

struct WinState {
    int dispGuest = 0;
    int dispGfx = 0;
    unsigned long long hwnd = 0;
    bool visible = false;
    bool hasApp = false;
    std::string title;
};

std::mutex g_mu;
std::map<int, std::string> g_tops;   // guest disp -> pkg
std::map<int, WinState> g_wins;      // dispGuest -> state
bool g_failCapture = false;
bool g_freezeMask = false;   /* task 1: SET_FREEZE_MASK state */
bool g_mainShield = false;   /* task 2: SET_MAIN_SHIELD state */
std::vector<int> g_bootSeq{1};
size_t g_bootIdx = 0;
FILE* g_trace = nullptr;
int g_seq = 0;
std::atomic<bool> g_stop{false};
std::vector<HANDLE> g_ctlClients;  // 用于异步事件投递
std::mutex g_cliMu;
std::mutex g_writeMu;  // 同一管道连接的帧写入串行化（响应与异步事件不能交错）
std::mutex g_traceMu;  // trace 序号与写文件

std::string JsonLine(const Json& j) { return j.dump(); }

void Trace(const char* src, const char* cmd, const Json& args, const char* result) {
    // 注意：Trace 会被持 g_mu 的分支调用（ENUM/SET_APP 等），故用独立 trace 锁，避免自锁死。
    std::lock_guard<std::mutex> g(g_traceMu);
    Json j = Json::Obj();
    j.set("seq", Json::Num(++g_seq));
    j.set("t", Json::Num((double)NowMs()));
    j.set("src", Json::Str(src));
    j.set("cmd", Json::Str(cmd));
    j.set("args", args);
    j.set("result", Json::Str(result));
    std::string line = JsonLine(j) + "\n";
    if (g_trace) {
        fputs(line.c_str(), g_trace);
        fflush(g_trace);
    }
    printf("TRACE %s\n", line.c_str());
    fflush(stdout);
}

// ---- socket 帧 ----
bool SockReadFrame(SOCKET s, std::string& payload) {
    unsigned char hdr[4];
    if (!RecvAll(s, hdr, 4)) return false;
    uint32_t n = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) | ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
    if (n > 8u * 1024u * 1024u) return false;
    payload.resize(n);
    return n == 0 || RecvAll(s, payload.data(), n);
}

bool SockWriteFrame(SOCKET s, const std::string& payload) {
    std::string f;
    uint32_t n = (uint32_t)payload.size();
    f.push_back((char)(n & 0xFF));
    f.push_back((char)((n >> 8) & 0xFF));
    f.push_back((char)((n >> 16) & 0xFF));
    f.push_back((char)((n >> 24) & 0xFF));
    f += payload;
    return SendAll(s, f.data(), f.size());
}

SOCKET ListenOn(int port) {
    NetInit();
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    BOOL reuse = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((u_short)port);
    if (bind(s, (sockaddr*)&a, sizeof(a)) != 0 || listen(s, 8) != 0) {
        Logf("MOCK listen %d failed err=%d", port, WSAGetLastError());
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

// ---- 假 Agent ----
void AgentConnThread(SOCKET c) {
    std::string frame;
    while (SockReadFrame(c, frame)) {
        Json j;
        std::string resp;
        if (frame == "LIST" || frame == "LIST_FORCE") {
            const bool force = frame == "LIST_FORCE";
            Json o = Json::Obj();
            Json arr = Json::Arr();
            for (int i = 0; i < p0mock::kMockAppCount; ++i) {
                const auto& a = p0mock::kMockApps[i];
                Json app = Json::Obj();
                app.set("pkg", Json::Str(a.pkg));
                app.set("label", Json::Str(a.label));
                app.set("component", Json::Str(std::string(a.pkg) + "/.MainActivity"));
                app.set("icon", Json::Str(a.b64));
                arr.push(std::move(app));
            }
            o.set("apps", std::move(arr));
            o.set("count", Json::Num(p0mock::kMockAppCount));
            resp = o.dump();
            Trace("agent", force ? "LIST_FORCE" : "LIST", Json::Obj(), "ok");
        } else if (frame == "PING") {
            resp = "PONG";
            Trace("agent", "PING", Json::Obj(), "ok");
        } else {
            Json jp;
            Json e = Json::Obj();
            e.set("error", Json::Str("unknown request"));
            resp = e.dump();
            Trace("agent", "UNKNOWN", Json::Obj(), "err");
        }
        if (!SockWriteFrame(c, resp)) break;
    }
    closesocket(c);
}

void AgentServer(int port) {
    /* Assembly flip: dial OUT to the manager's listener (mirrors the real
     * agent's guest-initiated link). Retries until the manager listens. */
    Logf("MOCK agent dialing 127.0.0.1:%d", port);
    while (!g_stop) {
        SOCKET c = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (c == INVALID_SOCKET) {
            Sleep(500);
            continue;
        }
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons((u_short)port);
        if (connect(c, (sockaddr*)&a, sizeof(a)) != 0) {
            closesocket(c);
            Sleep(500);
            continue;
        }
        Logf("MOCK agent connected to manager");
        AgentConnThread(c);  /* serves until disconnect (closes c) */
        Sleep(500);
    }
}

// ---- 假串口 ----
void SerialHandleLine(const std::string& line0) {
    std::string line = ReplaceAll(line0, "\r", "");
    size_t b = line.find("{ ");
    size_t e = line.find(" ; }");
    std::string cmd;
    if (b != std::string::npos && e != std::string::npos && e > b) cmd = Trim(line.substr(b + 2, e - b - 2));
    if (cmd.empty()) return;

    std::string out;
    std::string tag = "CMD";
    Json args = Json::Obj();
    if (StartsWith(cmd, "getprop sys.boot_completed")) {
        tag = "GETPROP";
        int v = 1;
        {
            std::lock_guard<std::mutex> g(g_mu);
            if (g_bootIdx < g_bootSeq.size())
                v = g_bootSeq[g_bootIdx++];
            else if (!g_bootSeq.empty())
                v = g_bootSeq.back();
        }
        out = std::to_string(v);
        args.set("value", Json::Num(v));
    } else if (StartsWith(cmd, "echo ")) {
        tag = "ECHO";
        out = cmd.substr(5);
    } else if (cmd.find("am start ") != std::string::npos && cmd.find(" -n ") != std::string::npos) {
        tag = "AM_START"; /* §39: manager now sends "am start -W -n ..." */
        size_t p = cmd.find(" -n ") + strlen(" -n ");
        std::string rest = cmd.substr(p);
        size_t sp = rest.find(' ');
        std::string comp = sp == std::string::npos ? rest : rest.substr(0, sp);
        int disp = 0;
        size_t dp = cmd.find("--display ");
        if (dp != std::string::npos) disp = atoi(cmd.c_str() + dp + strlen("--display "));
        std::string pkg = comp.substr(0, comp.find('/'));
        {
            std::lock_guard<std::mutex> g(g_mu);
            g_tops[disp] = pkg;
        }
        args.set("disp", Json::Num(disp));
        args.set("pkg", Json::Str(pkg));
        args.set("component", Json::Str(comp));
        out = "Starting: Intent { cmp=" + comp + " }";
    } else if (cmd.find("am force-stop ") != std::string::npos) {
        tag = "AM_FORCE_STOP";
        size_t p = cmd.find("am force-stop ") + strlen("am force-stop ");
        std::string pkg = Trim(cmd.substr(p));
        {
            std::lock_guard<std::mutex> g(g_mu);
            for (auto it = g_tops.begin(); it != g_tops.end();) {
                if (it->second == pkg)
                    it = g_tops.erase(it);
                else
                    ++it;
            }
        }
        args.set("pkg", Json::Str(pkg));
    } else if (cmd.find("dumpsys activity activities") != std::string::npos) {
        tag = "DUMPSYS";
        std::lock_guard<std::mutex> g(g_mu);
        std::string s;
        for (auto& kv : g_tops) {
            s += "Display #" + std::to_string(kv.first) + " (activities from top to bottom):\n";
            s += "  * Task{8a1 u0 Task t" + std::to_string(10 + kv.first) + "}\n";
            s += "    topResumedActivity=ActivityRecord{1a2b3c u0 " + kv.second + "/.MainActivity t" +
                 std::to_string(10 + kv.first) + "}\n";
        }
        out = s;
    } else if (cmd.find("resize2fs") != std::string::npos) {
        tag = "DATA_RESIZE";
        out = "DATA_RESIZE_MOCK_OK";
    } else if (cmd.find("drop_caches") != std::string::npos) {
        tag = "DROP_CACHES";
        out = "__P0_DROP_OK__";
    } else {
        tag = "OTHER";
    }
    Trace("serial", tag.c_str(), args, "ok");
    // 回包：输出 + marker + 提示符
    std::string resp;
    if (!out.empty()) resp += out + "\r\n";
    resp += "__M1END__\r\nconsole:/ $ ";
    g_lastSerialResp = resp;
}

void SerialServer(int port) {
    SOCKET l = ListenOn(port);
    if (l == INVALID_SOCKET) return;
    Logf("MOCK serial listening %d", port);
    while (!g_stop) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(l, &rf);
        timeval tv{0, 200000};
        int sel = select(0, &rf, nullptr, nullptr, &tv);
        if (sel <= 0) continue;
        SOCKET c = accept(l, nullptr, nullptr);
        if (c == INVALID_SOCKET) continue;
        Logf("MOCK serial client connected");
        // 模拟 GSI 控制台提示符（p0mgr ColdBoot 先 WaitForConsole 等 console prompt 再发命令）
        SendAll(c, "console:/ $ ", 12);
        std::string buf;
        char tmp[8192];
        while (!g_stop) {
            int r = recv(c, tmp, sizeof(tmp), 0);
            if (r <= 0) break;
            buf.append(tmp, (size_t)r);
            size_t pos;
            while ((pos = buf.find('\n')) != std::string::npos) {
                std::string line = buf.substr(0, pos);
                buf.erase(0, pos + 1);
                if (line.find("{ ") == std::string::npos) continue;
                SerialHandleLine(line);
                const std::string& resp = g_lastSerialResp;
                if (!resp.empty()) SendAll(c, resp.data(), resp.size());
            }
        }
        closesocket(c);
        Logf("MOCK serial client gone");
    }
    closesocket(l);
}

// ---- 假 p0ctl ----
// 服务端用 OVERLAPPED：同上一个连接上"读线程阻塞在 ReadFile、另一线程写事件"会被
// Windows 同步句柄的 I/O 串行化卡死（实测写阻塞 5s 后 ERROR_NO_DATA），必须重叠 I/O。
void WriteMockBmp(const std::wstring& path) {
    const int W = 640, H = 360;
    int rowBytes = (W * 3 + 3) & ~3;
    int dataSize = rowBytes * H;
    std::string blob;
    blob.resize(54 + dataSize);
    auto* bf = (BITMAPFILEHEADER*)blob.data();
    auto* bi = (BITMAPINFOHEADER*)(blob.data() + 14);
    bf->bfType = 0x4D42;
    bf->bfOffBits = 54;
    bf->bfSize = 54 + dataSize;
    bi->biSize = 40;
    bi->biWidth = W;
    bi->biHeight = H;
    bi->biPlanes = 1;
    bi->biBitCount = 24;
    bi->biSizeImage = dataSize;
    for (int y = 0; y < H; ++y) {
        unsigned char* row = (unsigned char*)blob.data() + 54 + (size_t)(H - 1 - y) * rowBytes;
        for (int x = 0; x < W; ++x) {
            row[x * 3 + 0] = (unsigned char)(60 + x * 120 / W);
            row[x * 3 + 1] = (unsigned char)(40 + y * 120 / H);
            row[x * 3 + 2] = 160;
        }
    }
    WriteFileAll(path, blob);
}

std::string HandleCtlCommand(const std::string& frame, HANDLE conn) {
    (void)conn;
    Json req;
    if (!Json::parse(frame, req)) return "{\"ok\":false,\"error\":\"bad json\"}";
    std::string cmd = req["cmd"].asStr();
    int disp = req["dispGuest"].asInt(-1);
    Json resp = Json::Obj();
    Json args = Json::Obj();
    args.set("dispGuest", Json::Num(disp));
    if (cmd == "ENUM") {
        std::lock_guard<std::mutex> g(g_mu);
        Json arr = Json::Arr();
        for (auto& kv : g_wins) {
            Json w = Json::Obj();
            w.set("dispGuest", Json::Num(kv.second.dispGuest));
            w.set("dispGfx", Json::Num(kv.second.dispGfx));
            char h[16];
            snprintf(h, sizeof(h), "0x%llx", kv.second.hwnd);
            w.set("hwnd", Json::Str(h));
            w.set("w", Json::Num(1280));
            w.set("h", Json::Num(720));
            w.set("visible", Json::Bool(kv.second.visible));
            w.set("hasApp", Json::Bool(kv.second.hasApp));
            arr.push(std::move(w));
        }
        resp.set("ok", Json::Bool(true));
        resp.set("windows", std::move(arr));
        resp.set("apps", Json::Arr());  /* lifecycle v2: per-app frames live in QEMU; mock has none */
        Trace("ctl", "ENUM", args, "ok");
        return resp.dump();
    }
    if (cmd == "SET_APP") {
        std::lock_guard<std::mutex> g(g_mu);
        if (g_mainShield && disp == 0) {
            resp.set("ok", Json::Bool(false));
            resp.set("error", Json::Str("main screen shielded"));
            Trace("ctl", "SET_APP", args, "err");
            return resp.dump();
        }
        if (!g_wins.count(disp)) {
            resp.set("ok", Json::Bool(false));
            resp.set("error", Json::Str("no such disp"));
            Trace("ctl", "SET_APP", args, "err");
            return resp.dump();
        }
        g_wins[disp].hasApp = true;
        g_wins[disp].title = req["title"].asStr();
        args.set("title", Json::Str(req["title"].asStr()));
        args.set("iconPath", Json::Str(req["iconPath"].asStr()));
        args.set("pkg", Json::Str(req["pkg"].asStr()));
        resp.set("ok", Json::Bool(true));
        Trace("ctl", "SET_APP", args, "ok");
        return resp.dump();
    }
    if (cmd == "CLEAR_APP") {
        args.set("pkg", Json::Str(req["pkg"].asStr()));
        std::lock_guard<std::mutex> g(g_mu);
        if (g_wins.count(disp)) {
            g_wins[disp].hasApp = false;
            g_wins[disp].title.clear();
        }
        resp.set("ok", Json::Bool(true));
        Trace("ctl", "CLEAR_APP", args, "ok");
        return resp.dump();
    }
    if (cmd == "SHOW" || cmd == "HIDE") {
        args.set("pkg", Json::Str(req["pkg"].asStr()));
        std::lock_guard<std::mutex> g(g_mu);
        if (g_wins.count(disp)) g_wins[disp].visible = (cmd == "SHOW");
        resp.set("ok", Json::Bool(true));
        Trace("ctl", cmd.c_str(), args, "ok");
        return resp.dump();
    }
    if (cmd == "SNAPSHOT_APP") {
        args.set("pkg", Json::Str(req["pkg"].asStr()));
        args.set("bmpPath", Json::Str(req["bmpPath"].asStr()));
        resp.set("ok", Json::Bool(true));
        Trace("ctl", "SNAPSHOT_APP", args, "ok");
        return resp.dump();
    }
    if (cmd == "SET_FREEZE_MASK") { /* task 1: global freeze presentation mode */
        std::lock_guard<std::mutex> g(g_mu);
        g_freezeMask = req["on"].asInt() != 0;
        args.set("on", Json::Num(g_freezeMask ? 1 : 0));
        resp.set("ok", Json::Bool(true));
        Trace("ctl", "SET_FREEZE_MASK", args, "ok");
        return resp.dump();
    }
    if (cmd == "SET_MAIN_SHIELD") { /* task 2: main screen shielded (never binds apps) */
        std::lock_guard<std::mutex> g(g_mu);
        g_mainShield = req["on"].asInt() != 0;
        if (g_mainShield && g_wins.count(0)) g_wins[0].visible = false;
        args.set("on", Json::Num(g_mainShield ? 1 : 0));
        resp.set("ok", Json::Bool(true));
        Trace("ctl", "SET_MAIN_SHIELD", args, "ok");
        return resp.dump();
    }
    if (cmd == "MASK_APP") { /* task 1: mask-mode freeze -- no capture/BMP */
        args.set("pkg", Json::Str(req["pkg"].asStr()));
        std::lock_guard<std::mutex> g(g_mu);
        if (!g_wins.count(disp)) {
            resp.set("ok", Json::Bool(false));
            resp.set("error", Json::Str("no such disp"));
            Trace("ctl", "MASK_APP", args, "err");
            return resp.dump();
        }
        resp.set("ok", Json::Bool(true));
        Trace("ctl", "MASK_APP", args, "ok");
        return resp.dump();
    }
    if (cmd == "FREEZE_APP") { /* §42 in-process capture+freeze; honors failcapture like CAPTURE */
        args.set("pkg", Json::Str(req["pkg"].asStr()));
        bool fail;
        {
            std::lock_guard<std::mutex> g(g_mu);
            fail = g_failCapture;
        }
        if (fail) {
            resp.set("ok", Json::Bool(false));
            resp.set("error", Json::Str("capture unsupported (TK-D pending)"));
            Trace("ctl", "FREEZE_APP", args, "err");
            return resp.dump();
        }
        resp.set("ok", Json::Bool(true));
        Trace("ctl", "FREEZE_APP", args, "ok");
        return resp.dump();
    }
    if (cmd == "INPUT_GATE") { /* §36 switch input gate (manager-held) */
        args.set("on", Json::Num(req["on"].asInt()));
        resp.set("ok", Json::Bool(true));
        Trace("ctl", "INPUT_GATE", args, "ok");
        return resp.dump();
    }
    if (cmd == "REVEAL_APP") { /* §36: guest top confirmed, reveal GL */
        args.set("pkg", Json::Str(req["pkg"].asStr()));
        resp.set("ok", Json::Bool(true));
        Trace("ctl", "REVEAL_APP", args, "ok");
        return resp.dump();
    }
    if (cmd == "CANCEL_REVEAL") { /* §47: preserve-rollback cancels pending reveal */
        args.set("pkg", Json::Str(req["pkg"].asStr()));
        resp.set("ok", Json::Bool(true));
        Trace("ctl", "CANCEL_REVEAL", args, "ok");
        return resp.dump();
    }
    if (cmd == "CAPTURE") {
        bool fail;
        {
            std::lock_guard<std::mutex> g(g_mu);
            fail = g_failCapture;
        }
        args.set("bmpPath", Json::Str(req["bmpPath"].asStr()));
        if (fail) {
            resp.set("ok", Json::Bool(false));
            resp.set("error", Json::Str("capture unsupported (TK-D pending)"));
            Trace("ctl", "CAPTURE", args, "err");
            return resp.dump();
        }
        WriteMockBmp(Utf8ToWide(req["bmpPath"].asStr()));
        resp.set("ok", Json::Bool(true));
        Trace("ctl", "CAPTURE", args, "ok");
        return resp.dump();
    }
    resp.set("ok", Json::Bool(false));
    resp.set("error", Json::Str("unknown cmd"));
    Trace("ctl", "UNKNOWN", args, "err");
    return resp.dump();
}

static std::string Frame4(const std::string& payload) {
    std::string f;
    uint32_t n = (uint32_t)payload.size();
    f.push_back((char)(n & 0xFF));
    f.push_back((char)((n >> 8) & 0xFF));
    f.push_back((char)((n >> 16) & 0xFF));
    f.push_back((char)((n >> 24) & 0xFF));
    f += payload;
    return f;
}

struct CtlConn {
    HANDLE h = INVALID_HANDLE_VALUE;
    std::mutex qmu;
    std::string outq;
    std::mutex wmu;
};

std::vector<CtlConn*> g_conns;

static bool OvWrite(HANDLE h, std::mutex& mu, const void* data, size_t n) {
    std::lock_guard<std::mutex> g(mu);
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) return false;
    OVERLAPPED ov{};
    ov.hEvent = ev;
    bool good = false;
    DWORD wrote = 0;
    BOOL ok = WriteFile(h, data, (DWORD)n, nullptr, &ov);
    if (!ok) {
        DWORD e0 = GetLastError();
        if (e0 == ERROR_IO_PENDING) {
            if (WaitForSingleObject(ev, 5000) == WAIT_OBJECT_0)
                good = GetOverlappedResult(h, &ov, &wrote, FALSE) && wrote == n;
            else
                CancelIoEx(h, &ov);
        } else {
            Logf("MOCK write immediate fail err=%lu", (unsigned long)e0);
        }
    } else {
        GetOverlappedResult(h, &ov, &wrote, TRUE);
        good = wrote == n;
    }
    if (!good) Logf("MOCK write fail n=%zu wrote=%lu err=%lu", n, (unsigned long)wrote, (unsigned long)GetLastError());
    CloseHandle(ev);
    return good;
}

static void FlushOut(CtlConn* c) {
    std::string pending;
    {
        std::lock_guard<std::mutex> g(c->qmu);
        pending.swap(c->outq);
    }
    if (pending.empty()) return;
    std::string framed = Frame4(pending);
    bool ok = OvWrite(c->h, c->wmu, framed.data(), framed.size());
    Logf("MOCK ctl flush event bytes=%zu ok=%d", pending.size(), (int)ok);
}

static void CtlServeConn(CtlConn* c) {
    Logf("MOCK ctl client accepted");
    std::string stream;
    std::vector<char> buf(65536);
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    while (!g_stop) {
        ResetEvent(ev);
        OVERLAPPED ov{};
        ov.hEvent = ev;
        BOOL ok = ReadFile(c->h, buf.data(), (DWORD)buf.size(), nullptr, &ov);
        if (!ok && GetLastError() != ERROR_IO_PENDING) break;
        DWORD got = 0;
        bool done = false;
        while (true) {
            DWORD w = WaitForSingleObject(ev, 200);
            if (w == WAIT_OBJECT_0) {
                if (!GetOverlappedResult(c->h, &ov, &got, FALSE)) {
                    Logf("MOCK ctl conn read end err=%lu", (unsigned long)GetLastError());
                    done = true;
                }
                break;
            }
            FlushOut(c);  // 空闲切片里把待发事件送出去（CLOSE_REQ 等）
            if (g_stop) { done = true; break; }
        }
        if (done) break;
        if (got == 0) {
            Logf("MOCK ctl conn eof");
            break;
        }
        stream.append(buf.data(), got);
        // 解析完整帧
        size_t off = 0;
        while (stream.size() - off >= 4) {
            uint32_t n = (uint32_t)(unsigned char)stream[off] | ((uint32_t)(unsigned char)stream[off + 1] << 8) |
                         ((uint32_t)(unsigned char)stream[off + 2] << 16) |
                         ((uint32_t)(unsigned char)stream[off + 3] << 24);
            if (n > 8u * 1024u * 1024u) { done = true; break; }
            if (stream.size() - off - 4 < n) break;
            std::string frame = stream.substr(off + 4, n);
            off += 4 + n;
                std::string resp;
            try {
                resp = HandleCtlCommand(frame, c->h);
            } catch (const std::exception& e) {
                Logf("MOCK ctl handler exception: %s", e.what());
                continue;
            }
            std::string framed = Frame4(resp);
            bool wok = OvWrite(c->h, c->wmu, framed.data(), framed.size());
            if (!wok) {
                done = true;
                break;
            }
            FlushOut(c);
        }
        if (off) stream.erase(0, off);
        if (done) break;
    }
    CloseHandle(ev);
}

void CtlServerThread(std::wstring name) {
    while (!g_stop) {
        HANDLE h = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, PIPE_UNLIMITED_INSTANCES,
                                    1 << 20, 1 << 20, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            Logf("MOCK ctl CreateNamedPipe failed err=%lu", (unsigned long)GetLastError());
            Sleep(200);
            continue;
        }
        HANDLE cev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        OVERLAPPED ov{};
        ov.hEvent = cev;
        BOOL ok = ConnectNamedPipe(h, &ov);
        bool connected = ok != 0;
        if (!ok) {
            DWORD e = GetLastError();
            if (e == ERROR_IO_PENDING) {
                if (WaitForSingleObject(cev, INFINITE) == WAIT_OBJECT_0) {
                    DWORD d = 0;
                    connected = GetOverlappedResult(h, &ov, &d, FALSE) != 0;
                }
            } else if (e == ERROR_PIPE_CONNECTED) {
                connected = true;
            }
        }
        CloseHandle(cev);
        if (!connected) {
            CloseHandle(h);
            if (g_stop) break;
            continue;
        }
        auto* c = new CtlConn();
        c->h = h;
        {
            std::lock_guard<std::mutex> g(g_cliMu);
            g_conns.push_back(c);
            g_ctlClients.push_back(h);
        }
        CtlServeConn(c);
        {
            std::lock_guard<std::mutex> g(g_cliMu);
            for (auto it = g_conns.begin(); it != g_conns.end(); ++it)
                if (*it == c) {
                    g_conns.erase(it);
                    break;
                }
            for (auto it = g_ctlClients.begin(); it != g_ctlClients.end(); ++it)
                if (*it == h) {
                    g_ctlClients.erase(it);
                    break;
                }
        }
        DisconnectNamedPipe(h);
        CloseHandle(h);
        delete c;
    }
}

// ---- 控制管道 ----
std::string HandleControl(const std::string& frame, bool& quit) {
    Json req;
    Json resp = Json::Obj();
    if (!Json::parse(frame, req)) {
        resp.set("ok", Json::Bool(false));
        return resp.dump();
    }
    std::string op = req["op"].asStr();
    if (op == "ping") {
        resp.set("ok", Json::Bool(true));
    } else if (op == "state") {
        std::lock_guard<std::mutex> g(g_mu);
        Json tops = Json::Obj();
        for (auto& kv : g_tops) tops.set(std::to_string(kv.first), Json::Str(kv.second));
        Json wins = Json::Obj();
        for (auto& kv : g_wins) {
            Json w = Json::Obj();
            w.set("visible", Json::Bool(kv.second.visible));
            w.set("hasApp", Json::Bool(kv.second.hasApp));
            w.set("title", Json::Str(kv.second.title));
            wins.set(std::to_string(kv.first), w);
        }
        resp.set("ok", Json::Bool(true));
        resp.set("tops", tops);
        resp.set("windows", wins);
        resp.set("failCapture", Json::Bool(g_failCapture));
        resp.set("freezeMask", Json::Bool(g_freezeMask));
        resp.set("mainShield", Json::Bool(g_mainShield));
    } else if (op == "settop") {
        std::lock_guard<std::mutex> g(g_mu);
        int d = req["disp"].asInt(-1);
        std::string p = req["pkg"].asStr();
        if (d >= 0 && !p.empty()) g_tops[d] = p;
        resp.set("ok", Json::Bool(true));
    } else if (op == "cleartop") {
        std::lock_guard<std::mutex> g(g_mu);
        int d = req["disp"].asInt(-1);
        g_tops.erase(d);
        resp.set("ok", Json::Bool(true));
    } else if (op == "failcapture") {
        std::lock_guard<std::mutex> g(g_mu);
        g_failCapture = req["on"].asBool(false);
        resp.set("ok", Json::Bool(true));
    } else if (op == "bootseq") {
        std::lock_guard<std::mutex> g(g_mu);
        g_bootSeq.clear();
        g_bootIdx = 0;
        for (auto& s : SplitLines(ReplaceAll(req["seq"].asStr(), ",", "\n"))) {
            std::string t = Trim(s);
            if (!t.empty()) g_bootSeq.push_back(atoi(t.c_str()));
        }
        resp.set("ok", Json::Bool(true));
    } else if (op == "emit") {
        std::string ev = req["event"].asStr();
        int d = req["disp"].asInt(-1);
        Json e = Json::Obj();
        e.set("event", Json::Str(ev));
        e.set("dispGuest", Json::Num(d));
        std::string evpkg = req["pkg"].asStr();
        if (!evpkg.empty()) e.set("pkg", Json::Str(evpkg));
        std::string payload = e.dump();
        int n = 0;
        {
            std::lock_guard<std::mutex> g(g_cliMu);
            for (CtlConn* c : g_conns) {
                std::lock_guard<std::mutex> gq(c->qmu);
                c->outq += payload;
                ++n;
            }
        }
        Logf("MOCK emit event=%s disp=%d queued=%d", ev.c_str(), d, n);
        Json args = Json::Obj();
        args.set("event", Json::Str(ev));
        args.set("disp", Json::Num(d));
        args.set("delivered", Json::Num(n));
        Trace("mock", "EMIT", args, n ? "ok" : "nodeliver");
        resp.set("ok", Json::Bool(n > 0));
        resp.set("delivered", Json::Num(n));
    } else if (op == "quit") {
        resp.set("ok", Json::Bool(true));
        quit = true;
    } else {
        resp.set("ok", Json::Bool(false));
        resp.set("error", Json::Str("unknown op"));
    }
    return resp.dump();
}

void ControlServerTcp(int port) {
    SOCKET l = ListenOn(port);
    if (l == INVALID_SOCKET) return;
    Logf("MOCK control listening %d", port);
    while (!g_stop) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(l, &rf);
        timeval tv{0, 200000};
        int sel = select(0, &rf, nullptr, nullptr, &tv);
        if (sel <= 0) continue;
        SOCKET c = accept(l, nullptr, nullptr);
        if (c == INVALID_SOCKET) continue;
        std::string buf;
        char tmp[4096];
        bool quit = false;
        while (!g_stop) {
            int r = recv(c, tmp, sizeof(tmp), 0);
            if (r <= 0) break;
            buf.append(tmp, (size_t)r);
            size_t pos;
            while ((pos = buf.find('\n')) != std::string::npos) {
                std::string line = Trim(buf.substr(0, pos));
                buf.erase(0, pos + 1);
                if (line.empty()) continue;
                std::string resp = HandleControl(line, quit);
                std::string out = resp + "\n";
                if (!SendAll(c, out.data(), out.size())) break;
                if (quit) break;
            }
            if (quit) break;
        }
        closesocket(c);
        if (quit) {
            g_stop = true;
            LogLine("MOCK quit requested");
            Sleep(200);
            ExitProcess(0);
        }
    }
    closesocket(l);
}

}  // namespace

static LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep) {
    char buf[256];
    snprintf(buf, sizeof(buf), "MOCK CRASH code=%08lx addr=%p\n",
             (unsigned long)(ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionCode : 0),
             ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionAddress : nullptr);
    HANDLE h = CreateFileW((ExeDir() + L"\\mock-crash.txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(h, buf, (DWORD)strlen(buf), &w, nullptr);
        CloseHandle(h);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

int main(int argc, char** argv) {
    SetUnhandledExceptionFilter(CrashFilter);
    std::set_terminate([] {
        HANDLE h = CreateFileW((ExeDir() + L"\\mock-crash.txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            const char* m = "MOCK std::terminate (unhandled C++ exception)\n";
            DWORD w = 0;
            WriteFile(h, m, (DWORD)strlen(m), &w, nullptr);
            CloseHandle(h);
        }
        abort();
    });
    LogInitFile(ExeDir() + L"\\mock.log");
    LogInit();
    int agentPort = 17003, serialPort = 7002;
    std::wstring ctlPipe = L"\\\\.\\pipe\\p0ctl";
    int ctrlPort = 17004;
    std::wstring tracePath = ExeDir() + L"\\mock-trace.jsonl";
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return (i + 1 < argc) ? std::string(argv[++i]) : std::string(); };
        if (a == "--agent-port") agentPort = atoi(next().c_str());
        else if (a == "--serial-port") serialPort = atoi(next().c_str());
        else if (a == "--ctl-pipe") ctlPipe = Utf8ToWide(next());
        else if (a == "--ctrl-port") ctrlPort = atoi(next().c_str());
        else if (a == "--trace") tracePath = Utf8ToWide(next());
    }
    g_trace = _wfsopen(tracePath.c_str(), L"w+", _SH_DENYWR);
    g_wins[0] = WinState{0, 0, 0x1000, false, false, ""};
    g_wins[2] = WinState{2, 6, 0x1001, false, false, ""};
    g_wins[3] = WinState{3, 7, 0x1002, false, false, ""};
    g_wins[4] = WinState{4, 8, 0x1003, false, false, ""};  /* task 2: 4th screen (pool 2/3/4, disp0 shielded) */

    LogLine("MOCK starting");
    std::thread(AgentServer, agentPort).detach();
    std::thread(SerialServer, serialPort).detach();
    std::thread(ControlServerTcp, ctrlPort).detach();

    // p0ctl 主服务（独立线程，OVERLAPPED）
    std::thread(CtlServerThread, ctlPipe).detach();
    printf("MOCK_READY agent=%d serial=%d ctl=%s ctrlPort=%d trace=%s\n", agentPort, serialPort,
           WideToUtf8(ctlPipe).c_str(), ctrlPort, WideToUtf8(tracePath).c_str());
    fflush(stdout);

    while (!g_stop) Sleep(200);
    Sleep(200);
    return 0;
}
