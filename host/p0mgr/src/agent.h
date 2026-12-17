// Agent 目录协议客户端（接口 1）：guest 反向拨入、管理器在 127.0.0.1:17003
// 监听接受（组装修正：slirp hostfwd 宿主->guest 多次建连不可靠，改 guest 主动连，
// 与 HostIME 17001 同模式），4 字节 LE 长度帧 + UTF-8。
// 连接可复用多轮；断线后 5s 重连。测试环境可用 P0MGR_AGENT_HOST/PORT 覆盖。
#pragma once
#include <atomic>
#include <string>
#include <vector>

#include "ipc.h"

namespace p0 {

struct CatalogApp {
    std::string pkg;
    std::string label;
    std::string component;
    std::vector<unsigned char> iconPng;
};

class AgentClient {
public:
    void SetEndpoint(const std::string& host, int port) {
        host_ = host;
        port_ = port;
    }
    /* 90s: the agent's first (cold) catalog build renders every icon and
     * can take tens of seconds. force=true sends LIST_FORCE to bypass the
     * guest cache (falls back to LIST for older guests). */
    bool List(std::vector<CatalogApp>& apps, std::string& err, int timeoutMs = 90000, bool force = false);

    void Close() { conn_.Close(); }
    /* Interrupt an in-flight accept()/LIST from another thread so GUI close
     * does not wait out the full 90s catalog timeout. */
    void RequestStop();

private:
    bool EnsureConnected(int timeoutMs);
    std::string host_ = "127.0.0.1";
    int port_ = 17003;
    TcpConn conn_;
    std::atomic<bool> closing_{false};
    std::atomic<SOCKET> listen_{INVALID_SOCKET};
};

}  // namespace p0
