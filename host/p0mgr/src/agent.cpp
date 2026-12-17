#include "agent.h"

#include "common.h"
#include "json.h"

namespace p0 {

void AgentClient::RequestStop() {
    closing_.store(true);
    conn_.Close();
    SOCKET ls = listen_.exchange(INVALID_SOCKET);
    if (ls != INVALID_SOCKET) closesocket(ls);
}

bool AgentClient::EnsureConnected(int timeoutMs) {
    if (closing_.load()) return false;
    if (conn_.alive()) return true;
    /* Guest-initiated link (assembly fix): the agent dials OUT to us
     * (10.0.2.2:port from the guest) -- the reliable direction in this
     * stack, same as HostIME 17001. Host->guest connections through
     * slirp hostfwd proved unreliable (repeated connects hang), so the
     * manager listens and accepts instead of connecting. The agent
     * retries every 5s from boot, so accept lands quickly. */
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) return false;
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port_);
    addr.sin_addr.s_addr = inet_addr(host_.c_str());
    if (addr.sin_addr.s_addr == INADDR_NONE) addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR || listen(ls, 1) == SOCKET_ERROR) {
        Logf("AGENT listen %s:%d failed err=%d", host_.c_str(), port_, WSAGetLastError());
        closesocket(ls);
        return false;
    }
    listen_.store(ls);
    if (closing_.load()) {
        SOCKET expected = ls;
        if (listen_.compare_exchange_strong(expected, INVALID_SOCKET)) closesocket(ls);
        return false;
    }
    fd_set rf;
    FD_ZERO(&rf);
    FD_SET(ls, &rf);
    timeval tv{};
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    int sel = select(0, &rf, nullptr, nullptr, &tv);
    SOCKET cs = INVALID_SOCKET;
    if (sel > 0 && !closing_.load()) cs = accept(ls, nullptr, nullptr);
    SOCKET expected = ls;
    if (listen_.compare_exchange_strong(expected, INVALID_SOCKET)) closesocket(ls);
    if (cs == INVALID_SOCKET) {
        if (!closing_.load()) Logf("AGENT accept timeout %s:%d", host_.c_str(), port_);
        return false;
    }
    if (closing_.load()) {
        closesocket(cs);
        return false;
    }
    conn_.Adopt(cs);
    Logf("AGENT accepted guest link");
    return true;
}

bool AgentClient::List(std::vector<CatalogApp>& apps, std::string& err, int timeoutMs, bool force) {
    apps.clear();
    err.clear();
    bool sendForce = force;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (closing_.load()) {
            err = "agent stopping";
            return false;
        }
        if (!EnsureConnected(timeoutMs)) {
            err = "agent connect failed";
            if (closing_.load()) return false;
            for (int i = 0; i < 10 && !closing_.load(); ++i) Sleep(500);  // 断线后 5s 重连，可中断
            continue;
        }
        if (!conn_.SendFrame(sendForce ? "LIST_FORCE" : "LIST")) {
            conn_.Close();
            err = "agent send failed";
            continue;
        }
        std::string frame;
        if (!conn_.RecvFrame(frame, (DWORD)timeoutMs)) {
            conn_.Close();
            err = "agent recv failed";
            continue;
        }
        Json j;
        if (!Json::parse(frame, j)) {
            err = "agent bad json";
            continue;
        }
        if (j["error"].asStr() != "") {
            err = j["error"].asStr();
            /* Older guest APK only knows LIST: transparently fall back so
             * a mixed manager/agent pair still works. */
            if (sendForce && err == "unknown request") {
                sendForce = false;
                continue;
            }
            return false;
        }
        for (const auto& a : j["apps"].arr()) {
            CatalogApp ca;
            ca.pkg = a["pkg"].asStr();
            ca.label = a["label"].asStr();
            ca.component = a["component"].asStr();
            std::string b64 = a["icon"].asStr();
            if (!b64.empty() && !Base64Decode(b64, ca.iconPng)) ca.iconPng.clear();
            if (!ca.pkg.empty()) apps.push_back(std::move(ca));
        }
        Logf("AGENT %s ok apps=%zu count=%d", sendForce ? "LIST_FORCE" : "LIST", apps.size(),
             j["count"].asInt((int)apps.size()));
        return true;
    }
    return false;
}

}  // namespace p0
