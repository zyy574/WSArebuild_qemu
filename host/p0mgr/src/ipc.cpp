#include "ipc.h"

#include <ws2tcpip.h>

#include <cstring>
#include <vector>

#include "common.h"

#pragma comment(lib, "ws2_32.lib")

namespace p0 {

void NetInit() {
    static bool init = false;
    if (init) return;
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    init = true;
}

bool RecvAll(SOCKET s, void* buf, size_t n) {
    char* p = (char*)buf;
    size_t got = 0;
    while (got < n) {
        int r = recv(s, p + got, (int)(n - got), 0);
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

bool SendAll(SOCKET s, const void* buf, size_t n) {
    const char* p = (const char*)buf;
    size_t sent = 0;
    while (sent < n) {
        int r = send(s, p + sent, (int)(n - sent), 0);
        if (r <= 0) return false;
        sent += (size_t)r;
    }
    return true;
}

static void PutLen(std::string& out, uint32_t n) {
    out.push_back((char)(n & 0xFF));
    out.push_back((char)((n >> 8) & 0xFF));
    out.push_back((char)((n >> 16) & 0xFF));
    out.push_back((char)((n >> 24) & 0xFF));
}

static std::string MakeFrame(const std::string& payload) {
    std::string f;
    f.reserve(payload.size() + 4);
    PutLen(f, (uint32_t)payload.size());
    f += payload;
    return f;
}

// ---------------- TcpConn ----------------
TcpConn::~TcpConn() { Close(); }

bool TcpConn::Connect(const std::string& host, int port, int timeoutMs) {
    NetInit();
    Close();
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    char portbuf[16];
    snprintf(portbuf, sizeof(portbuf), "%d", port);
    if (getaddrinfo(host.c_str(), portbuf, &hints, &res) != 0) return false;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        freeaddrinfo(res);
        return false;
    }
    // 非阻塞 connect + select 超时
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    int rc = connect(s, res->ai_addr, (int)res->ai_addrlen);
    freeaddrinfo(res);
    bool ok = false;
    if (rc == 0) {
        ok = true;
    } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
        fd_set wf, ef;
        FD_ZERO(&wf);
        FD_SET(s, &wf);
        FD_ZERO(&ef);
        FD_SET(s, &ef);
        timeval tv{};
        tv.tv_sec = timeoutMs / 1000;
        tv.tv_usec = (timeoutMs % 1000) * 1000;
        int sel = select(0, nullptr, &wf, &ef, &tv);
        ok = (sel > 0 && FD_ISSET(s, &wf));
        if (ok) {
            int err = 0;
            int len = sizeof(err);
            getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&err, &len);
            ok = (err == 0);
        }
    }
    if (!ok) {
        closesocket(s);
        return false;
    }
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    BOOL nodelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay, sizeof(nodelay));
    s_ = s;
    return true;
}

void TcpConn::Adopt(SOCKET s)
{
    Close();
    s_ = s;
    BOOL nodelay = TRUE;
    setsockopt(s_, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay, sizeof(nodelay));
}

void TcpConn::Close() {
    if (s_ != INVALID_SOCKET) {
        closesocket(s_);
        s_ = INVALID_SOCKET;
    }
}

bool TcpConn::SendFrame(const std::string& payload) {
    if (s_ == INVALID_SOCKET) return false;
    std::string f = MakeFrame(payload);
    return SendAll(s_, f.data(), f.size());
}

bool TcpConn::RecvFrame(std::string& payload, DWORD timeoutMs) {
    if (s_ == INVALID_SOCKET) return false;
    DWORD tv = timeoutMs;
    setsockopt(s_, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    unsigned char hdr[4];
    if (!RecvAll(s_, hdr, 4)) return false;
    uint32_t n = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) | ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
    if (n > 32u * 1024u * 1024u) return false;
    payload.resize(n);
    if (n && !RecvAll(s_, payload.data(), n)) return false;
    return true;
}

// ---------------- PipeClient ----------------
PipeClient::~PipeClient() { Close(); }

bool PipeClient::Connect(const std::wstring& name, int timeoutMs) {
    Close();
    uint64_t t0 = NowMs();
    while (NowMs() - t0 < (uint64_t)timeoutMs) {
        HANDLE h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                               FILE_FLAG_OVERLAPPED, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD mode = PIPE_READMODE_BYTE;
            SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
            h_ = h;
            return true;
        }
        DWORD e = GetLastError();
        if (e == ERROR_PIPE_BUSY) {
            WaitNamedPipeW(name.c_str(), 200);
        } else {
            Sleep(100);
        }
    }
    return false;
}

void PipeClient::Close() {
    if (h_ != INVALID_HANDLE_VALUE) {
        CancelIoEx(h_, nullptr);
        CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
    }
}

bool PipeClient::SendFrame(const std::string& payload) {
    if (h_ == INVALID_HANDLE_VALUE) return false;
    std::string f = MakeFrame(payload);
    std::lock_guard<std::mutex> g(wmu_);
    // 每次写用独立事件：与读线程并发时不能共用同一个事件对象
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) return false;
    DWORD wrote = 0;
    OVERLAPPED ov{};
    ov.hEvent = ev;
    BOOL ok = WriteFile(h_, f.data(), (DWORD)f.size(), nullptr, &ov);
    bool good = false;
    if (!ok) {
        if (GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(ev, 15000) == WAIT_OBJECT_0)
                good = GetOverlappedResult(h_, &ov, &wrote, FALSE) && wrote == f.size();
            else
                CancelIoEx(h_, &ov);
        }
    } else {
        GetOverlappedResult(h_, &ov, &wrote, TRUE);
        good = (wrote == f.size());
    }
    CloseHandle(ev);
    return good;
}

bool PipeClient::RecvFrame(std::string& payload, DWORD timeoutMs) {
    if (h_ == INVALID_HANDLE_VALUE) {
        LogLine("PIPE recv: invalid handle");
        return false;
    }
    // 每次读独立事件；超时会 CancelIoEx，调用方应尽量传 INFINITE（关闭时由 Close() 打断）
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) {
        Logf("PIPE recv: CreateEvent failed err=%lu", (unsigned long)GetLastError());
        return false;
    }
    const DWORD waitMs = (timeoutMs == INFINITE) ? INFINITE : timeoutMs;
    auto readExact = [&](void* buf, DWORD n) -> bool {
        DWORD got = 0;
        while (got < n) {
            ResetEvent(ev);
            OVERLAPPED ov{};
            ov.hEvent = ev;
            DWORD chunk = 0;
            BOOL ok = ReadFile(h_, (char*)buf + got, n - got, nullptr, &ov);
            if (!ok) {
                if (GetLastError() != ERROR_IO_PENDING) {
                    Logf("PIPE read fail err=%lu n=%lu", (unsigned long)GetLastError(), (unsigned long)n);
                    return false;
                }
                DWORD w = WaitForSingleObject(ev, waitMs);
                if (w != WAIT_OBJECT_0) {
                    CancelIoEx(h_, &ov);
                    return false;
                }
                if (!GetOverlappedResult(h_, &ov, &chunk, FALSE) || chunk == 0) {
                    Logf("PIPE read ovl fail err=%lu chunk=%lu", (unsigned long)GetLastError(), (unsigned long)chunk);
                    return false;
                }
            } else {
                GetOverlappedResult(h_, &ov, &chunk, TRUE);
                if (chunk == 0) {
                    Logf("PIPE recv: sync chunk0 n=%lu err=%lu", (unsigned long)n, (unsigned long)GetLastError());
                    return false;
                }
            }
            got += chunk;
        }
        return true;
    };
    unsigned char hdr[4] = {0, 0, 0, 0};
    bool ok = readExact(hdr, 4);
    if (!ok) Logf("PIPE recv: header read failed err=%lu", (unsigned long)GetLastError());
    uint32_t n = 0;
    if (ok) {
        n = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) | ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
        if (n > 32u * 1024u * 1024u) ok = false;
    }
    if (ok) {
        payload.resize(n);
        if (n) ok = readExact(payload.data(), n);
    }
    CloseHandle(ev);
    return ok;
}

// ---------------- 服务端 ----------------
bool PipeReadFrame(HANDLE h, std::string& payload) {
    auto readExact = [&](void* buf, DWORD n) -> bool {
        DWORD got = 0;
        while (got < n) {
            DWORD chunk = 0;
            if (!ReadFile(h, (char*)buf + got, n - got, &chunk, nullptr) || chunk == 0) return false;
            got += chunk;
        }
        return true;
    };
    unsigned char hdr[4];
    if (!readExact(hdr, 4)) return false;
    uint32_t n = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) | ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
    if (n > 64u * 1024u * 1024u) return false;
    payload.resize(n);
    if (n && !readExact(payload.data(), n)) return false;
    return true;
}

bool PipeWriteFrame(HANDLE h, const std::string& payload) {
    std::string f = MakeFrame(payload);
    DWORD wrote = 0;
    size_t off = 0;
    while (off < f.size()) {
        if (!WriteFile(h, f.data() + off, (DWORD)(f.size() - off), &wrote, nullptr) || wrote == 0) return false;
        off += wrote;
    }
    return true;
}

PipeServer::~PipeServer() { Stop(); }

bool PipeServer::MakeInstance() {
    if (name_.empty()) return false;
    // 阻塞实例（不用 OVERLAPPED）：服务端读用同步 ReadFile，避免 overlapped 句柄上
    // ReadFile(lpOverlapped=nullptr) 在部分版本上立刻返回 0 字节的历史坑。
    h_ = CreateNamedPipeW(name_.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                          PIPE_UNLIMITED_INSTANCES, 1 << 20, 1 << 20, 0, nullptr);
    return h_ != INVALID_HANDLE_VALUE;
}

bool PipeServer::Create(const std::wstring& name) {
    Stop();
    name_ = name;
    return MakeInstance();
}

HANDLE PipeServer::Accept() {
    if (h_ == INVALID_HANDLE_VALUE && !MakeInstance()) return INVALID_HANDLE_VALUE;
    HANDLE conn = h_;
    BOOL cn = ConnectNamedPipe(conn, nullptr);
    Logf("PIPE accept conn=%p ok=%d err=%lu", (void*)conn, (int)cn, (unsigned long)GetLastError());
    if (!cn) {
        DWORD e = GetLastError();
        if (e != ERROR_PIPE_CONNECTED) {
            CloseHandle(conn);
            h_ = INVALID_HANDLE_VALUE;
            return INVALID_HANDLE_VALUE;
        }
    }
    h_ = INVALID_HANDLE_VALUE;
    MakeInstance();  // 预建下一个实例供后续 Accept
    return conn;
}

void PipeServer::Stop() {
    if (name_.empty()) return;
    // 唤醒可能阻塞在 ConnectNamedPipe 的线程：自连一次
    HANDLE w = CreateFileW(name_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (w != INVALID_HANDLE_VALUE) {
        Sleep(30);
        CloseHandle(w);
    }
    if (h_ != INVALID_HANDLE_VALUE) {
        CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
    }
    Sleep(20);
}

}  // namespace p0
