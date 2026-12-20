// p0ctl 管道客户端（接口 2）：\\.\pipe\p0ctl，同帧格式 + UTF-8 JSON。
// 单飞请求/响应；异步事件（CLOSE_REQ）由读线程回调。
#pragma once
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "ipc.h"
#include "json.h"

namespace p0 {

struct CtlWindow {
    int dispGuest = -1;
    int dispGfx = -1;
    unsigned long long hwnd = 0;
    bool visible = false;
    bool hasApp = false;
};

/* Per-app host window (lifecycle v2: one window per app, QEMU-managed). */
struct CtlApp {
    std::string pkg;
    unsigned long long hwnd = 0;
    int dispGuest = -1;
    bool frozen = false;
    bool visible = false;
    bool minimized = false;
};

class CtlClient {
public:
    ~CtlClient();

    bool Connect(const std::wstring& pipeName, int timeoutMs);
    void Close();
    bool alive();

    void SetCloseReqHandler(std::function<void(int dispGuest, const std::string& pkg)> h) { onClose_ = std::move(h); }
    void SetSnapshotClickHandler(std::function<void(int dispGuest, const std::string& pkg)> h) { onSnap_ = std::move(h); }
    /* 宿主窗口标题栏返回键按下（QEMU appframe 上报，guest 也同时收到了 KEY_BACK）。 */
    void SetBackKeyHandler(std::function<void(int dispGuest, const std::string& pkg)> h) { onBack_ = std::move(h); }
    /* 宿主 appframe 最小化/还原（WM_SIZE iconic 变化，QEMU 上报）。 */
    void SetAppMinimizedHandler(std::function<void(int dispGuest, bool minimized, const std::string& pkg)> h) {
        onMin_ = std::move(h);
    }
    /* P0 H3: 宿主 appframe 自由缩放提交（QEMU 上报拖拽后的内容尺寸）。 */
    void SetAppResizedHandler(std::function<void(int dispGuest, int w, int h, const std::string& pkg)> h) {
        onResize_ = std::move(h);
    }

    bool Request(const Json& req, Json& resp, int timeoutMs = 15000);

    bool Enum(std::vector<CtlWindow>& wins, int timeoutMs = 15000, std::vector<CtlApp>* apps = nullptr);
    bool SetApp(int dispGuest, const std::string& title, const std::string& icoPath, const std::string& pkg = "",
                bool holdReveal = false, int* outW = nullptr, int* outH = nullptr,
                int* outNativeW = nullptr, int* outNativeH = nullptr, bool* outUserSized = nullptr);
    bool ClearApp(const std::string& pkg, int dispGuest);
    bool SnapshotApp(const std::string& pkg, int dispGuest, const std::string& bmpPath);
    bool ShowApp(const std::string& pkg, int dispGuest);
    bool InputGate(int dispGuest, bool on);                    /* §36: hold/release switch input gate */
    bool RevealApp(const std::string& pkg, int dispGuest);    /* §36: guest confirmed top; reveal GL */
    bool FreezeApp(const std::string& pkg, int dispGuest);    /* §42: in-process capture+freeze (no BMP file) */
    bool MaskApp(const std::string& pkg, int dispGuest);      /* task 1: mask-mode freeze (no capture/BMP) */
    bool SetFreezeMask(bool on);                              /* task 1: global freeze presentation mode */
    bool SetMainShield(bool on);                              /* task 2: main screen never binds an app frame */
    bool SetRotation(int dispGuest, int guestDeg);            /* portrait app: report guest display rotation (0/90/180/270) */
    bool SetLogicalSize(int dispGuest, int w, int h);         /* P0 H3: host logical output override (0x0 clears) */
    bool ResizeMaskReady(int dispGuest, int w, int h, const std::string& pkg); /* H3 drag mask: release after guest relayout + fresh presents */
    bool ResizeMaskCancel(int dispGuest, const std::string& pkg);              /* H3 drag mask: commit failed/stale, release now */
    bool LoadingApp(const std::string& pkg, const std::string& title, const std::string& icoPath); /* cold-boot loading window */
    bool CancelReveal(const std::string& pkg, int dispGuest); /* §47: preserve-rollback keeps frozen frame; stop QEMU reveal timers */
    bool Hide(int dispGuest);
    // captureOk=false 表示 CAPTURE 未成功（含 ERR 与管道不可用），调用方据此中止换入
    bool Capture(int dispGuest, const std::string& bmpPath, bool& captureOk, std::string& err);

private:
    void ReaderLoop();

    PipeClient pipe_;
    std::thread reader_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Json> respQ_;
    std::function<void(int, const std::string&)> onClose_;
    std::function<void(int, const std::string&)> onSnap_;
    std::function<void(int, const std::string&)> onBack_;
    std::function<void(int, bool, const std::string&)> onMin_;
    std::function<void(int, int, int, const std::string&)> onResize_;
};

}  // namespace p0
