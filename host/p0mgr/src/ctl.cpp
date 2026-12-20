#include "ctl.h"

#include <chrono>

#include "common.h"

namespace p0 {

CtlClient::~CtlClient() { Close(); }

bool CtlClient::Connect(const std::wstring& pipeName, int timeoutMs) {
    Close();
    if (!pipe_.Connect(pipeName, timeoutMs)) {
        Logf("CTL connect failed %s", WideToUtf8(pipeName).c_str());
        return false;
    }
    {
        std::lock_guard<std::mutex> g(mu_);
        respQ_.clear();
    }
    reader_ = std::thread([this] { ReaderLoop(); });
    Logf("CTL connected %s", WideToUtf8(pipeName).c_str());
    return true;
}

void CtlClient::Close() {
    pipe_.Close();
    if (reader_.joinable()) {
        if (reader_.get_id() == std::this_thread::get_id())
            reader_.detach();
        else
            reader_.join();
    }
}

bool CtlClient::alive() { return pipe_.alive(); }

void CtlClient::ReaderLoop() {
    while (pipe_.alive()) {
        std::string frame;
        if (!pipe_.RecvFrame(frame, INFINITE)) break;  // 阻塞读；Close() 打断
        Json j;
        if (!Json::parse(frame, j)) {
            Logf("CTL bad frame len=%zu", frame.size());
            continue;
        }
        if (j["event"].asStr() != "") {
            std::string ev = j["event"].asStr();
            int disp = j["dispGuest"].asInt(-1);
            Logf("CTL event %s disp=%d", ev.c_str(), disp);
            if (ev == "CLOSE_REQ" && onClose_ && disp >= 0) onClose_(disp, j["pkg"].asStr());
            if (ev == "SNAPSHOT_CLICK" && onSnap_) onSnap_(disp, j["pkg"].asStr());
            if (ev == "BACK_KEY" && onBack_ && disp >= 0) onBack_(disp, j["pkg"].asStr());
            if (ev == "APP_MINIMIZED" && onMin_ && disp >= 0) onMin_(disp, true, j["pkg"].asStr());
            if (ev == "APP_RESTORED" && onMin_ && disp >= 0) onMin_(disp, false, j["pkg"].asStr());
            if (ev == "APP_RESIZED" && onResize_ && disp >= 0)
                onResize_(disp, j["w"].asInt(0), j["h"].asInt(0), j["pkg"].asStr());
            continue;
        }
        {
            std::lock_guard<std::mutex> g(mu_);
            respQ_.push_back(std::move(j));
        }
        cv_.notify_all();
    }
    LogLine("CTL reader exit");
}

bool CtlClient::Request(const Json& req, Json& resp, int timeoutMs) {
    if (!pipe_.alive()) return false;
    {
        std::lock_guard<std::mutex> g(mu_);
        respQ_.clear();
    }
    if (!pipe_.SendFrame(req.dump())) {
        Logf("CTL send failed cmd=%s", req["cmd"].asStr().c_str());
        return false;
    }
    std::unique_lock<std::mutex> lk(mu_);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (respQ_.empty()) {
        if (!pipe_.alive()) return false;
        if (cv_.wait_until(lk, deadline) == std::cv_status::timeout && respQ_.empty()) {
            Logf("CTL timeout cmd=%s", req["cmd"].asStr().c_str());
            return false;
        }
    }
    resp = respQ_.front();
    respQ_.pop_front();
    return true;
}

bool CtlClient::Enum(std::vector<CtlWindow>& wins, int timeoutMs, std::vector<CtlApp>* apps) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("ENUM"));
    Json resp;
    if (!Request(req, resp, timeoutMs)) return false;
    if (!resp["ok"].asBool(false)) return false;
    wins.clear();
    for (const auto& w : resp["windows"].arr()) {
        CtlWindow cw;
        cw.dispGuest = w["dispGuest"].asInt(-1);
        cw.dispGfx = w["dispGfx"].asInt(-1);
        std::string h = w["hwnd"].asStr("0");
        cw.hwnd = strtoull(h.c_str(), nullptr, 0);
        cw.visible = w["visible"].asBool(false);
        cw.hasApp = w["hasApp"].asBool(false);
        wins.push_back(cw);
    }
    if (apps) {
        apps->clear();
        for (const auto& a : resp["apps"].arr()) {
            CtlApp ca;
            ca.pkg = a["pkg"].asStr();
            std::string h = a["hwnd"].asStr("0");
            ca.hwnd = strtoull(h.c_str(), nullptr, 0);
            ca.dispGuest = a["dispGuest"].asInt(-1);
            ca.frozen = a["frozen"].asBool(false);
            ca.visible = a["visible"].asBool(false);
            ca.minimized = a["minimized"].asBool(false);
            if (!ca.pkg.empty()) apps->push_back(ca);
        }
    }
    return true;
}

bool CtlClient::SetApp(int dispGuest, const std::string& title, const std::string& icoPath, const std::string& pkg,
                       bool holdReveal, int* outW, int* outH, int* outNativeW, int* outNativeH,
                       bool* outUserSized) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("SET_APP"));
    req.set("dispGuest", Json::Num(dispGuest));
    req.set("title", Json::Str(title));
    req.set("iconPath", Json::Str(icoPath));
    if (holdReveal) req.set("holdReveal", Json::Num(1)); /* §36: reveal after WaitTop, not on paint count */
    if (!pkg.empty()) req.set("pkg", Json::Str(pkg));  /* per-app taskbar identity (AUMID) on the QEMU side */
    Json resp;
    if (!Request(req, resp)) return false;
    if (!resp["ok"].asBool(false)) return false;
    if (outW) *outW = (int)resp["w"].asNum(0);
    if (outH) *outH = (int)resp["h"].asNum(0);
    if (outNativeW) *outNativeW = (int)resp["nativeW"].asNum(0);
    if (outNativeH) *outNativeH = (int)resp["nativeH"].asNum(0);
    if (outUserSized) *outUserSized = resp["userSized"].asBool(false);
    return true;
}

bool CtlClient::ClearApp(const std::string& pkg, int dispGuest) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("CLEAR_APP"));
    req.set("dispGuest", Json::Num(dispGuest));
    req.set("pkg", Json::Str(pkg));
    Json resp;
    if (!Request(req, resp)) return false;
    return resp["ok"].asBool(false);
}

bool CtlClient::SnapshotApp(const std::string& pkg, int dispGuest, const std::string& bmpPath) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("SNAPSHOT_APP"));
    req.set("dispGuest", Json::Num(dispGuest));
    req.set("pkg", Json::Str(pkg));
    req.set("bmpPath", Json::Str(bmpPath));
    Json resp;
    if (!Request(req, resp)) return false;
    return resp["ok"].asBool(false);
}

bool CtlClient::InputGate(int dispGuest, bool on) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("INPUT_GATE"));
    req.set("dispGuest", Json::Num(dispGuest));
    req.set("on", Json::Num(on ? 1 : 0));
    Json resp;
    if (!Request(req, resp)) return false;
    return resp["ok"].asBool(false);
}

bool CtlClient::RevealApp(const std::string& pkg, int dispGuest) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("REVEAL_APP"));
    req.set("dispGuest", Json::Num(dispGuest));
    req.set("pkg", Json::Str(pkg));
    Json resp;
    if (!Request(req, resp)) return false;
    return resp["ok"].asBool(false);
}

bool CtlClient::FreezeApp(const std::string& pkg, int dispGuest) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("FREEZE_APP"));
    req.set("dispGuest", Json::Num(dispGuest));
    req.set("pkg", Json::Str(pkg));
    Json resp;
    if (!Request(req, resp)) return false;
    return resp["ok"].asBool(false);
}

bool CtlClient::MaskApp(const std::string& pkg, int dispGuest) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("MASK_APP"));
    req.set("dispGuest", Json::Num(dispGuest));
    req.set("pkg", Json::Str(pkg));
    Json resp;
    if (!Request(req, resp)) return false;
    return resp["ok"].asBool(false);
}

bool CtlClient::SetFreezeMask(bool on) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("SET_FREEZE_MASK"));
    req.set("on", Json::Num(on ? 1 : 0));
    Json resp;
    if (!Request(req, resp)) return false;
    return resp["ok"].asBool(false);
}

bool CtlClient::SetMainShield(bool on) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("SET_MAIN_SHIELD"));
    req.set("on", Json::Num(on ? 1 : 0));
    Json resp;
    if (!Request(req, resp)) return false;
    return resp["ok"].asBool(false);
}

bool CtlClient::SetRotation(int dispGuest, int guestDeg) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("SET_ROTATION"));
    req.set("dispGuest", Json::Num(dispGuest));
    req.set("rotation", Json::Num(guestDeg));
    Json resp;
    if (!Request(req, resp)) return false;
    return resp["ok"].asBool(false);
}

bool CtlClient::SetLogicalSize(int dispGuest, int w, int h) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("SET_LOGICAL_SIZE"));
    req.set("dispGuest", Json::Num(dispGuest));
    req.set("w", Json::Num(w));
    req.set("h", Json::Num(h));
    Json resp;
    if (!Request(req, resp)) return false;
    return resp["ok"].asBool(false);
}

bool CtlClient::ResizeMaskReady(int dispGuest, int w, int h, const std::string& pkg) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("RESIZE_MASK_READY"));
    req.set("dispGuest", Json::Num(dispGuest));
    req.set("w", Json::Num(w));
    req.set("h", Json::Num(h));
    if (!pkg.empty()) req.set("pkg", Json::Str(pkg));
    Json resp;
    if (!Request(req, resp)) return false;
    if (resp["stale"].asBool(false)) return false;
    return resp["ok"].asBool(false);
}

bool CtlClient::ResizeMaskCancel(int dispGuest, const std::string& pkg) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("RESIZE_MASK_CANCEL"));
    req.set("dispGuest", Json::Num(dispGuest));
    if (!pkg.empty()) req.set("pkg", Json::Str(pkg));
    Json resp;
    if (!Request(req, resp)) return false;
    return resp["ok"].asBool(false);
}

bool CtlClient::LoadingApp(const std::string& pkg, const std::string& title, const std::string& icoPath) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("LOADING_APP"));
    req.set("pkg", Json::Str(pkg));
    req.set("title", Json::Str(title));
    req.set("iconPath", Json::Str(icoPath));
    Json resp;
    if (!Request(req, resp)) return false;
    return resp["ok"].asBool(false);
}

bool CtlClient::ShowApp(const std::string& pkg, int dispGuest) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("SHOW"));
    req.set("dispGuest", Json::Num(dispGuest));
    req.set("pkg", Json::Str(pkg));
    Json resp;
    if (!Request(req, resp)) return false;
    return resp["ok"].asBool(false);
}

bool CtlClient::CancelReveal(const std::string& pkg, int dispGuest) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("CANCEL_REVEAL"));
    req.set("dispGuest", Json::Num(dispGuest));
    req.set("pkg", Json::Str(pkg));
    Json resp;
    if (!Request(req, resp)) return false;
    return resp["ok"].asBool(false);
}

bool CtlClient::Hide(int dispGuest) {
    Json req = Json::Obj();
    req.set("cmd", Json::Str("HIDE"));
    req.set("dispGuest", Json::Num(dispGuest));
    Json resp;
    if (!Request(req, resp)) return false;
    return resp["ok"].asBool(false);
}

bool CtlClient::Capture(int dispGuest, const std::string& bmpPath, bool& captureOk, std::string& err) {
    captureOk = false;
    err.clear();
    Json req = Json::Obj();
    req.set("cmd", Json::Str("CAPTURE"));
    req.set("dispGuest", Json::Num(dispGuest));
    req.set("bmpPath", Json::Str(bmpPath));
    Json resp;
    if (!Request(req, resp, 20000)) {
        err = "pipe unavailable";
        return false;
    }
    if (!resp["ok"].asBool(false)) {
        err = resp["error"].asStr("capture failed");
        return true;  // 管道正常、CAPTURE 明确失败
    }
    captureOk = true;
    return true;
}

}  // namespace p0
