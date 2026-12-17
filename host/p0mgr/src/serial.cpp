#include "serial.h"

#include <cstring>
#include <vector>

#include "common.h"

namespace p0 {

static const char* kTail = "__M1END__";

SerialConsole::~SerialConsole() { Close(); }

bool SerialConsole::Connect(int port, int waitMs) {
    Close();
    stop_ = false;
    uint64_t t0 = NowMs();
    bool ok = false;
    while (NowMs() - t0 < (uint64_t)waitMs) {
        if (conn_.Connect("127.0.0.1", port, 2000)) {
            ok = true;
            break;
        }
        Sleep(2000);
    }
    if (!ok) {
        Logf("SERIAL connect failed port=%d", port);
        return false;
    }
    {
        std::lock_guard<std::mutex> g(bufMu_);
        buf_.clear();
    }
    stop_ = false;
    reader_ = std::thread([this] { ReaderLoop(); });
    Sleep(300);
    Logf("SERIAL connected port=%d after %.0fms", port, (double)(NowMs() - t0));
    return true;
}

void SerialConsole::Close() {
    stop_ = true;
    conn_.Close();
    if (reader_.joinable()) {
        if (reader_.get_id() == std::this_thread::get_id())
            reader_.detach();
        else
            reader_.join();
    }
}

bool SerialConsole::alive() { return conn_.alive() && !stop_; }

bool SerialConsole::WaitForConsole(int timeoutMs) {
    uint64_t t0 = NowMs();
    while (NowMs() - t0 < (uint64_t)timeoutMs) {
        {
            std::lock_guard<std::mutex> g(bufMu_);
            if (buf_.find("console:/ $") != std::string::npos ||
                buf_.find("console:/ #") != std::string::npos)
                return true;
        }
        if (!alive()) return false;
        Sleep(100);
    }
    return false;
}

void SerialConsole::ReaderLoop() {
    SOCKET s = conn_.raw();
    if (s == INVALID_SOCKET) return;
    DWORD tv = 500;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    std::vector<char> tmp(65536);
    while (!stop_) {
        int r = recv(s, tmp.data(), (int)tmp.size(), 0);
        if (r > 0) {
            std::lock_guard<std::mutex> g(bufMu_);
            buf_.append(tmp.data(), (size_t)r);
            if (buf_.size() > 2u * 1024u * 1024u) buf_ = buf_.substr(buf_.size() / 2);
        } else if (r == 0) {
            break;
        } else {
            int e = WSAGetLastError();
            if (e == WSAETIMEDOUT || e == WSAEWOULDBLOCK) continue;
            break;
        }
    }
    LogLine("SERIAL reader exit");
}

std::string SerialConsole::Run(const std::string& cmd, int timeoutMs, bool retryOnce, int drainMs,
                               const std::function<void()>& onWait) {
    std::lock_guard<std::mutex> g(cmdMu_);
    for (int attempt = 0; attempt < (retryOnce ? 2 : 1); ++attempt) {
        if (!alive()) {
            Logf("SERIAL not alive, cmd=%s", cmd.c_str());
            return "";
        }
        size_t base = 0;
        {
            std::lock_guard<std::mutex> gb(bufMu_);
            base = buf_.size();
        }
        std::string wrapped = "{ " + Trim(cmd) +
                              " ; } </dev/null >/data/local/tmp/m1.out 2>&1; cat /data/local/tmp/m1.out "
                              "2>/dev/null; echo " +
                              kTail + "\r\n";
        SOCKET s = conn_.raw();
        if (!SendAll(s, wrapped.data(), wrapped.size())) {
            Logf("SERIAL send failed cmd=%s", cmd.c_str());
            return "";
        }
        uint64_t deadline = NowMs() + (uint64_t)timeoutMs;
        uint64_t tailAt = 0;
        bool hit = false;
        std::string cur;
        uint64_t lastPoll = 0;
        while (NowMs() < deadline) {
            if (onWait && NowMs() - lastPoll >= 50) {
                lastPoll = NowMs();
                onWait();
            }
            {
                std::lock_guard<std::mutex> gb(bufMu_);
                if (buf_.size() > base) cur = buf_.substr(base);
            }
            if (!hit) {
                // 与 m1-console.py 同判据：整行 marker / 出现两次 / 提示符+marker
                int cnt = 0;
                size_t pos = 0;
                std::string flat = ReplaceAll(cur, "\r", "");
                while ((pos = flat.find(kTail, pos)) != std::string::npos) {
                    ++cnt;
                    pos += strlen(kTail);
                }
                bool exactLine = false;
                for (const auto& l : SplitLines(flat))
                    if (Trim(l) == kTail) exactLine = true;
                bool promptHit = flat.find("console:/ $") != std::string::npos && cnt >= 1;
                if (exactLine || cnt >= 2 || promptHit) {
                    hit = true;
                    tailAt = NowMs();
                }
            } else if (NowMs() > tailAt + (uint64_t)drainMs) {
                break;
            }
            Sleep(25); /* §37: was 150ms poll quantization on every command */
        }
        std::string out;
        std::string flat = ReplaceAll(cur, "\r", "");
        for (const auto& l : SplitLines(flat)) {
            if (StartsWith(l, "console:")) continue;
            if (l.find(kTail) != std::string::npos) continue;
            out += l;
            out += "\n";
        }
        out = Trim(out);
        if (hit) {
            return out;
        }
        Logf("SERIAL timeout cmd=[%s] err=%s attempt=%d", cmd.c_str(), hit ? "0" : "timeout", attempt + 1);
    }
    return "";
}

bool SerialConsole::Probe() {
    std::string r = Run("echo __P0OK__", 15000, false);
    bool ok = r.find("__P0OK__") != std::string::npos;
    Logf("SERIAL probe %s out=[%s]", ok ? "PASS" : "FAIL", r.c_str());
    return ok;
}

std::string SerialConsole::GetProp(const std::string& key) {
    if (key == "sys.boot_completed") {
        std::string v = Run("getprop sys.boot_completed", 15000, true);
        for (const auto& l : SplitLines(v)) {
            std::string t = Trim(l);
            if (!t.empty()) return t;
        }
        return "";
    }
    return Trim(Run("getprop " + key, 15000, true));
}

bool SerialConsole::BootCompleted() {
    std::string v = GetProp("sys.boot_completed");
    return Trim(v) == "1";
}

void SerialConsole::PowerOff() {
    std::lock_guard<std::mutex> g(cmdMu_);
    if (!alive()) return;
    std::string prefix = SuPrefix();
    std::string cmd = prefix + " sh -c \"reboot -p\" </dev/null >/dev/null 2>&1\r\n";
    SOCKET s = conn_.raw();
    bool ok = SendAll(s, cmd.c_str(), (int)cmd.size());
    Logf("SERIAL poweroff cmd sent=%d suPrefix=[%s]", ok ? 1 : 0, prefix.c_str());
}

}  // namespace p0
