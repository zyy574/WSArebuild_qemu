#include "serial.h"

#include <cstring>
#include <vector>

#include "common.h"

namespace p0 {

static const char* kTail = "__M1END__";
// 回显文本拆成 "__M1""END__"（shell 拼接后输出仍为 __M1END__），
// 这样串口终端回显的整条命令里不会出现连续 kTail，避免误判命令已完成。
static const char* SplitTailEcho() { return "__M1\"\"END__"; }

// BUG-01: 尺寸标记。命令里写成 printf '__P0SZ_%s__\n' B，回显命令行中只含
// '%s' 占位，不含完整标记字面量；实际输出才是 __P0SZ_B__ / __P0SZ_E__。
static const char* kSizeBegin = "__P0SZ_B__";
static const char* kSizeEnd = "__P0SZ_E__";

std::string BuildMarkedSizeCmd(const std::string& shellExpr) {
    return "printf '__P0SZ_%s__\\n' B; " + shellExpr + "; printf '__P0SZ_%s__\\n' E";
}

bool ParseMarkedSize(const std::string& out, long long& value) {
    return ParseMarkedInt64(out, kSizeBegin, kSizeEnd, value);
}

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
        erased_ = 0;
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
            if (buf_.size() > 2u * 1024u * 1024u) {
                size_t n = buf_.size() / 2;
                erased_ += n;
                buf_.erase(0, n);
            }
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
        unsigned long long base = 0;
        {
            std::lock_guard<std::mutex> gb(bufMu_);
            base = erased_ + buf_.size();
        }
        std::string wrapped = "{ " + Trim(cmd) +
                              " ; } </dev/null >/data/local/tmp/m1.out 2>&1; cat /data/local/tmp/m1.out "
                              "2>/dev/null; echo " + SplitTailEcho() + "\r\n";
        /* ttyS0 行缓冲只有 ~4096B：超长单行会被截断，shell 停在未闭合引号里，整条串口控制
         * 通道卡死（后续所有命令超时）。宁可拒绝也不要发出去把控制台弄死。 */
        if (wrapped.size() > 3000) {
            Logf("SERIAL cmd too long len=%zu refused cmd_head=[%.80s]", wrapped.size(), cmd.c_str());
            return "";
        }
        SOCKET s = conn_.raw();
        if (!SendAll(s, wrapped.data(), wrapped.size())) {
            Logf("SERIAL send failed cmd=%s", cmd.c_str());
            return "";
        }
        uint64_t deadline = NowMs() + (uint64_t)timeoutMs;
        uint64_t tailAt = 0;
        bool hit = false;
        std::string cur, hitCur;
        uint64_t lastPoll = 0;
        while (NowMs() < deadline) {
            if (onWait && NowMs() - lastPoll >= 50) {
                lastPoll = NowMs();
                onWait();
            }
            {
                std::lock_guard<std::mutex> gb(bufMu_);
                unsigned long long endAbs = erased_ + buf_.size();
                if (endAbs > base) {
                    size_t start = base > erased_ ? (size_t)(base - erased_) : 0;
                    cur = buf_.substr(start);
                }
            }
            if (!hit) {
                // 回显已被拆开，连续 marker 只会来自命令实际输出（mock 也会回 __M1END__）。
                int cnt = 0;
                size_t pos = 0;
                std::string flat = ReplaceAll(cur, "\r", "");
                while ((pos = flat.find(kTail, pos)) != std::string::npos) {
                    ++cnt;
                    pos += strlen(kTail);
                }
                if (cnt >= 1) {
                    hit = true;
                    tailAt = NowMs();
                    hitCur = cur;
                    /* For drainMs=0 return the exact snapshot containing the
                     * marker: boot-log floods can push the 2MB cap past the
                     * output lines during the 25ms poll otherwise. */
                    if (drainMs <= 0) break;
                }
            } else if (NowMs() > tailAt + (uint64_t)drainMs) {
                break;
            }
            Sleep(25); /* §37: was 150ms poll quantization on every command */
        }
        std::string out;
        std::string src = (hit && !hitCur.empty()) ? hitCur : cur;
        std::string flat = ReplaceAll(src, "\r", "");
        for (const auto& l : SplitLines(flat)) {
            if (StartsWith(l, "console:")) continue;
            if (l.find("m1.out") != std::string::npos) continue;  // 回显的包装命令行
            if (l.find(kTail) != std::string::npos) continue;
            if (IsKernelLogLine(l)) continue;  // BUG-01: 异步内核 printk 行不进入命令结果
            out += l;
            out += "\n";
        }
        out = Trim(out);
        if (hit) {
            return out;
        }
        Logf("SERIAL timeout cmd=[%s] err=%s attempt=%d", cmd.c_str(), hit ? "0" : "timeout", attempt + 1);
        /* 超时后发 Ctrl-C 打断可能仍在执行/续行的命令，让 shell 回到提示符，
         * 避免一次超时把后续所有命令永久卡死。 */
        const char* intr = "\x03\r\n";
        SendAll(conn_.raw(), intr, 2);
        Sleep(80);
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
