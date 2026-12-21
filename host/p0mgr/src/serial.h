// 串口协议客户端（接口 3）：TCP 127.0.0.1:7002，规范行为移植自 output\p0\m1-console.py。
// 命令统一包 `{ cmd ; } </dev/null >/data/local/tmp/m1.out 2>&1; cat …; echo __M1END__`，
// 并以后台读线程持续排空串口（否则 isa-serial 回压会卡死 guest 控制台写者）。
#pragma once
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "ipc.h"

namespace p0 {

// BUG-01: 带标记的整数命令（如 wc -c）。shell 用 printf '__P0SZ_%s__\n' B / E
// 拼接标记，回显的命令行里只有 '%s' 不会出现完整标记字面量；解析只认两条
// 标记行之间唯一的纯数字行，内核日志/回声/噪声行一律忽略。
std::string BuildMarkedSizeCmd(const std::string& shellExpr);
bool ParseMarkedSize(const std::string& out, long long& value);

class SerialConsole {
public:
    ~SerialConsole();

    // waitMs 内反复尝试连接（VM 冷启期串口未就绪）
    bool Connect(int port, int waitMs);
    void Close();
    bool alive();

    // Wait until the guest console prompt ("console:/ $") has been seen in
    // the serial stream. Writing commands before the console shell is up
    // (e.g. GSI gsi_console starts ~18-27s after kernel start) loses/breaks
    // the console input channel on GSI, so cold boot must wait for this.
    bool WaitForConsole(int timeoutMs);

    // 无害探针：验证 session 语义（命令回显 + marker）完整后才接管
    bool Probe();

    // 单命令（内部单飞）；timeoutMs 后超时，retryOnce 时重试一次
    // drainMs: marker 命中后继续排空的等待（默认 600ms 保守）；输出已完整的命令可传 0 立即返回（§37 提速）
    // onWait: 等回复期间每 ~50ms 调一次（冷启 getprop 阻塞时保持新应用加载窗口请求可响应）
    std::string Run(const std::string& cmd, int timeoutMs = 30000, bool retryOnce = true, int drainMs = 600,
                    const std::function<void()>& onWait = {});

    std::string GetProp(const std::string& key);
    bool BootCompleted();  // "1" 才算完成

    // 正常关机：向 guest 发 `su 0 reboot -p`（Android 走 init 干净关机流程：
    // 停服务/同步/卸载后再断电），不等 marker（串口可能先断）。
    void PowerOff();

private:
    void ReaderLoop();

    TcpConn conn_;
    std::thread reader_;
    std::atomic<bool> stop_{false};
    std::mutex bufMu_;
    std::string buf_;
    unsigned long long erased_ = 0;  // bytes dropped from front when buf_ was capped
    std::mutex cmdMu_;  // 单飞
};

}  // namespace p0
