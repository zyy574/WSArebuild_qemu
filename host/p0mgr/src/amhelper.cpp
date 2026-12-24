#include "amhelper.h"

#include <atomic>
#include <cstdlib>
#include <fstream>
#include <thread>

#include "common.h"

namespace p0 {

/* Guest launcher, pulled at attach time. Run as root inside the zygote
 * mount namespace (su+nsenter): BOOTCLASSPATH/DEX2OATBOOTCLASSPATH are
 * taken from the live zygote environ. NO LD_LIBRARY_PATH: inflating it
 * made ART segfault in JVM_NativeLoad during RuntimeInit (prototype
 * tombstone_06) -- the zygote-namespace linker already resolves apex. */
static const char* kRunSh =
    "#!/system/bin/sh\n"
    "set -- $(pidof zygote64); ZPID=$1\n"
    "BCP=$(tr '\\0' '\\n' < /proc/$ZPID/environ | grep '^BOOTCLASSPATH=' | cut -d= -f2-)\n"
    "DCP=$(tr '\\0' '\\n' < /proc/$ZPID/environ | grep '^DEX2OATBOOTCLASSPATH=' | cut -d= -f2-)\n"
    "export BOOTCLASSPATH=$BCP\n"
    "export DEX2OATBOOTCLASSPATH=$DCP\n"
    "export ANDROID_ROOT=/system\n"
    "export ANDROID_DATA=/data\n"
    "exec app_process -Djava.class.path=/data/local/tmp/p0am.dex /system/bin com.p0.hostime.AmHelper\n";

void AmHelperClient::InitEnv() {
    if (envInit_) return;
    envInit_ = true;
    auto envInt = [](const char* name, int dflt) {
        const char* v = std::getenv(name);
        if (!v || !*v) return dflt;
        int n = atoi(v);
        return n > 0 ? n : dflt;
    };
    if (const char* v = std::getenv("P0MGR_DISABLE_AMHELPER")) disabled_ = std::string(v) == "1";
    port_ = envInt("P0MGR_AMHELPER_PORT", port_);
    servePort_ = envInt("P0MGR_AMHELPER_SERVE_PORT", servePort_);
    if (const char* v = std::getenv("P0MGR_AMHELPER_DEX")) dexOverride_ = v;
}

bool AmHelperClient::EnsureConnected(int timeoutMs) {
    if (conn_.alive()) return true;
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
        Logf("AMHELPER listen %s:%d failed err=%d", host_.c_str(), port_, WSAGetLastError());
        closesocket(ls);
        return false;
    }
    fd_set rf;
    FD_ZERO(&rf);
    FD_SET(ls, &rf);
    timeval tv{};
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    int sel = select(0, &rf, nullptr, nullptr, &tv);
    if (sel <= 0) {
        closesocket(ls);
        return false;
    }
    SOCKET cs = accept(ls, nullptr, nullptr);
    closesocket(ls);
    if (cs == INVALID_SOCKET) return false;
    conn_.Adopt(cs);
    Logf("AMHELPER accepted guest link");
    return true;
}

bool AmHelperClient::Rpc(const std::string& req, std::string& resp, int timeoutMs) {
    resp.clear();
    if (!conn_.alive()) return false;
    if (!conn_.SendFrame(req)) {
        conn_.Close();
        return false;
    }
    if (!conn_.RecvFrame(resp, (DWORD)timeoutMs)) {
        conn_.Close();
        return false;
    }
    return true;
}

bool AmHelperClient::Ping(std::string& info, int timeoutMs) {
    info.clear();
    if (!Rpc("PING", info, timeoutMs)) return false;
    return StartsWith(info, "PONG P0AM1 v4");
}

bool AmHelperClient::Start(const std::string& component, int disp, int* resultOut) {
    std::string resp;
    if (!Rpc("START " + component + " " + std::to_string(disp), resp, 10000)) {
        Logf("AMHELPER START no response component=%s disp=%d", component.c_str(), disp);
        return false;
    }
    const std::string pre = "OK START result=";
    if (!StartsWith(resp, pre)) {
        Logf("AMHELPER START err component=%s disp=%d resp=[%s]", component.c_str(), disp,
             resp.substr(0, 140).c_str());
        return false;
    }
    int result = atoi(resp.c_str() + pre.size());
    if (resultOut) *resultOut = result;
    if (result < 0) {
        Logf("AMHELPER START rejected component=%s disp=%d result=%d resp=[%s]", component.c_str(),
             disp, result, resp.substr(0, 160).c_str());
        return false;
    }
    return true;
}

bool AmHelperClient::MoveTask(const std::string& pkg, int disp) {
    std::string resp;
    if (!Rpc("MOVETASK " + pkg + " " + std::to_string(disp), resp, 10000)) {
        Logf("AMHELPER MOVETASK no response pkg=%s disp=%d", pkg.c_str(), disp);
        return false;
    }
    if (!StartsWith(resp, "OK MOVETASK")) {
        Logf("AMHELPER MOVETASK err pkg=%s disp=%d resp=[%s]", pkg.c_str(), disp,
             resp.substr(0, 160).c_str());
        return false;
    }
    return true;
}

bool AmHelperClient::Tops(std::map<int, std::string>& tops, std::map<int, int>* rotations) {
    tops.clear();
    if (rotations) rotations->clear();
    std::string resp;
    if (!Rpc("TOPS", resp, 10000)) return false;
    if (!StartsWith(resp, "OK TOPS")) {
        Logf("AMHELPER TOPS err resp=[%s]", resp.substr(0, 140).c_str());
        return false;
    }
    for (const auto& tok : SplitLines(ReplaceAll(resp, " ", "\n"))) {
        std::string t = Trim(tok);
        size_t eq = t.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        std::string key = t.substr(0, eq);
        std::string val = t.substr(eq + 1);
        if (key.size() > 3 && key.compare(0, 3, "rot") == 0) {
            /* rot<dispGuest>=<guest degrees> from AmHelper v4 TOPS. */
            bool dnum = true;
            for (size_t i = 3; i < key.size(); ++i)
                if (!isdigit((unsigned char)key[i])) dnum = false;
            if (dnum && rotations) (*rotations)[atoi(key.c_str() + 3)] = atoi(val.c_str());
            continue;
        }
        bool numeric = true;
        for (char c : key)
            if (!isdigit((unsigned char)c)) numeric = false;
        if (!numeric) continue;  /* ms=.. */
        if (!val.empty()) tops[atoi(key.c_str())] = val;
    }
    return true;
}

bool AmHelperClient::ForceStop(const std::string& pkg) {
    std::string resp;
    if (!Rpc("FORCESTOP " + pkg, resp, 10000)) {
        Logf("AMHELPER FORCESTOP no response pkg=%s", pkg.c_str());
        return false;
    }
    return StartsWith(resp, "OK FORCESTOP");
}

bool AmHelperClient::SetTime(long long epochMs, std::string& resp, int timeoutMs) {
    resp.clear();
    if (!Rpc("SETTIME " + std::to_string(epochMs), resp, timeoutMs)) {
        Logf("AMHELPER SETTIME no response");
        return false;
    }
    if (!StartsWith(resp, "OK SETTIME")) {
        Logf("AMHELPER SETTIME err resp=[%s]", resp.substr(0, 160).c_str());
        return false;
    }
    Logf("AMHELPER SETTIME ok resp=[%s]", resp.substr(0, 120).c_str());
    return true;
}

std::string AmHelperClient::LoadDexBytes() {
    auto readFile = [](const std::wstring& path) -> std::string {
        std::ifstream f(path, std::ios::binary);
        if (!f) return "";
        return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    };
    if (!dexOverride_.empty()) {
        std::string b = readFile(Utf8ToWide(dexOverride_));
        if (!b.empty()) return b;
        Logf("AMHELPER dex override not readable: %s", dexOverride_.c_str());
    }
    wchar_t exePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
        std::wstring dir(exePath);
        size_t slash = dir.find_last_of(L"\\");
        if (slash != std::wstring::npos) {
            std::string b = readFile(dir.substr(0, slash) + L"\\p0am.dex");
            if (!b.empty()) return b;
        }
    }
    return readFile(L"p0am.dex");
}

bool AmHelperClient::ServePull(SerialConsole& serial, const std::string& bytes,
                               const std::string& guestPath) {
    std::atomic<bool> ready{false};
    std::atomic<bool> sentOk{false};
    std::atomic<bool> cancel{false};
    int port = servePort_;
    std::thread th([bytes, port, &ready, &sentOk, &cancel]() {
        SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (ls == INVALID_SOCKET) return;
        int one = 1;
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons((u_short)port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(ls, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR || listen(ls, 1) == SOCKET_ERROR) {
            Logf("AMHELPER serve listen %d failed err=%d", port, WSAGetLastError());
            closesocket(ls);
            return;
        }
        ready = true;
        while (!cancel.load()) {
            fd_set rf;
            FD_ZERO(&rf);
            FD_SET(ls, &rf);
            timeval tv{};
            tv.tv_usec = 200 * 1000;  /* wake every 200ms so a failed guest nc returns immediately */
            int sel = select(0, &rf, nullptr, nullptr, &tv);
            if (sel > 0) {
                SOCKET cs = accept(ls, nullptr, nullptr);
                if (cs != INVALID_SOCKET) {
                    sentOk = SendAll(cs, bytes.data(), bytes.size());
                    shutdown(cs, SD_SEND);
                    closesocket(cs);
                }
                break;
            }
            if (sel < 0) break;
        }
        closesocket(ls);
    });
    uint64_t t0 = NowMs();
    while (!ready.load() && NowMs() - t0 < 5000) Sleep(10);
    std::string cmd = "nc -w 12 10.0.2.2 " + std::to_string(servePort_) + " > " + guestPath;
    std::string out = serial.Run(cmd, 30000, false, 0);
    Logf("AMHELPER pull %s serial out=[%s]", guestPath.c_str(),
         out.substr(0, 200).c_str());
    cancel.store(true);
    th.join();
    Logf("AMHELPER serve-pull %s bytes=%zu ok=%d", guestPath.c_str(), bytes.size(),
         sentOk.load() ? 1 : 0);
    return sentOk.load();
}

bool AmHelperClient::Deploy(SerialConsole& serial, bool coldBoot) {
    InitEnv();
    if (disabled_) {
        Logf("AMHELPER disabled by P0MGR_DISABLE_AMHELPER");
        return false;
    }
    /* Fast path: helper already resident in the guest (e.g. manager
     * restarted against a live instance; it redials every 3s).  Skip on a
     * fresh cold boot: guest just restarted so no helper can be resident,
     * and waiting out the 3s accept window only delays attach. */
    std::string info;
    if (!coldBoot && EnsureConnected(3000) && Ping(info, 3000)) {
        Logf("AMHELPER reuse resident helper: %s", info.c_str());
        return true;
    }
    Close();
    std::string dex = LoadDexBytes();
    if (dex.empty()) {
        Logf("AMHELPER p0am.dex not found (exe dir / P0MGR_AMHELPER_DEX); serial path kept");
        return false;
    }
    Logf("AMHELPER deploying dex bytes=%zu", dex.size());
    /* Pull each file with size verification + one retry: the first guest
     * connection right after boot_completed can miss (cold slirp path);
     * a pull that "succeeded" socket-wise but wrote 0 bytes must not be
     * mistaken for a deployed dex. */
    auto pullVerified = [this, &serial](const std::string& bytes, const std::string& guestPath) {
        for (int attempt = 0; attempt < 4; ++attempt) {
            if (ServePull(serial, bytes, guestPath)) {
                // BUG-01: 标记块内只取唯一纯数字行，内核日志/噪声不会污染尺寸校验。
                std::string sz = serial.Run(BuildMarkedSizeCmd("wc -c < " + guestPath), 15000, false, 0);
                long long n = -1;
                if (!ParseMarkedSize(sz, n)) {
                    Logf("AMHELPER pull verify %s size_parse_failed out=[%s] attempt=%d", guestPath.c_str(),
                         sz.substr(0, 200).c_str(), attempt + 1);
                } else if (n == (long long)bytes.size()) {
                    return true;
                } else {
                    Logf("AMHELPER pull verify %s size=%lld want=%zu attempt=%d", guestPath.c_str(), n,
                         bytes.size(), attempt + 1);
                }
            }
            Sleep(300);
        }
        return false;
    };
    if (!pullVerified(dex, "/data/local/tmp/p0am.dex")) return false;
    if (!pullVerified(std::string(kRunSh), "/data/local/tmp/p0am-run.sh")) return false;
    const std::string su = SuPrefix();
    Logf("AMHELPER su prefix [%s]", su.c_str());
    /* Start the helper through one root shell so pidof/nsenter and the
     * background job share the same expansion; retry once when the zygote
     * mount namespace is not ready yet right after boot_completed (eth0
     * control path lets attach land ~7s earlier than the WiFi path). */
    const std::string startCmd = su +
        " sh -c 'pkill -f AmHelpe[r]; set -- $(pidof zygote64); ZPID=$1; echo P0ZPID=$ZPID; "
        "nsenter -t $ZPID -m -- /system/bin/sh /data/local/tmp/p0am-run.sh "
        "</dev/null >/data/local/tmp/p0am.log 2>&1 & echo P0AMSTARTED'";
    bool connected = false;
    for (int attempt = 0; attempt < 2 && !connected; ++attempt) {
        std::string r = serial.Run(startCmd, 20000, false, 0);
        Logf("AMHELPER start attempt=%d out=[%s]", attempt + 1, r.c_str());
        connected = EnsureConnected(attempt == 0 ? 6000 : 25000);
        if (!connected) {
            std::string gl = serial.Run("cat /data/local/tmp/p0am.log", 8000, false, 0);
            Logf("AMHELPER attempt=%d p0am.log=[%s]", attempt + 1, gl.c_str());
            Sleep(400);
        }
    }
    if (!connected) {
        Logf("AMHELPER connect timeout after start (see guest /data/local/tmp/p0am.log)");
        return false;
    }
    if (!Ping(info, 5000)) {
        Logf("AMHELPER ping failed after connect");
        Close();
        return false;
    }
    Logf("AMHELPER ready: %s", info.c_str());
    return true;
}

}  // namespace p0
