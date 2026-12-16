// 帧编解码 + TCP/命名管道传输。帧 = 4 字节 LE 长度 N + N 字节 UTF-8（接口 1/2 冻结格式）。
#pragma once
#include <winsock2.h>
#include <windows.h>
#include <mutex>
#include <string>

namespace p0 {

void NetInit();

// 同步读满 n 字节（阻塞 socket，已设 SO_RCVTIMEO 时超时返回 false）
bool RecvAll(SOCKET s, void* buf, size_t n);
bool SendAll(SOCKET s, const void* buf, size_t n);

class TcpConn {
public:
    ~TcpConn();
    bool Connect(const std::string& host, int port, int timeoutMs);
    void Adopt(SOCKET s);  /* take ownership of an accepted socket (guest-initiated link) */
    void Close();
    bool alive() const { return s_ != INVALID_SOCKET; }
    SOCKET raw() const { return s_; }
    bool SendFrame(const std::string& payload);
    // timeoutMs: 单帧等待上限（含 4 字节头）
    bool RecvFrame(std::string& payload, DWORD timeoutMs);

private:
    SOCKET s_ = INVALID_SOCKET;
};

class PipeClient {
public:
    ~PipeClient();
    // 在 timeoutMs 内重试 CreateFile（QEMU 未起/管道未建时可等到就绪）
    bool Connect(const std::wstring& name, int timeoutMs);
    void Close();
    bool alive() const { return h_ != INVALID_HANDLE_VALUE; }
    bool SendFrame(const std::string& payload);
    bool RecvFrame(std::string& payload, DWORD timeoutMs);

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
    std::mutex wmu_;
};

// 阻塞式管道服务端（单实例转发 / mock 控制通道用）
class PipeServer {
public:
    ~PipeServer();
    bool Create(const std::wstring& name);
    // 阻塞等到一个客户端；Stop() 后返回 INVALID_HANDLE_VALUE
    HANDLE Accept();
    void Stop();
    bool valid() const { return h_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
    std::wstring name_;
    bool MakeInstance();
};

// 服务端单连接上的帧收发（同步阻塞）
bool PipeReadFrame(HANDLE h, std::string& payload);
bool PipeWriteFrame(HANDLE h, const std::string& payload);

}  // namespace p0
