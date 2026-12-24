// AmHelper 客户端（方案 A，§44）：guest 内常驻 app_process 助手
// （com.p0.hostime.AmHelper，uid 0，经 zygote mount namespace 启动）
// 反向拨入 127.0.0.1:17004，与目录 agent 同方向。帧格式同接口 1。
// 助手进程内反射 IActivityManager.startActivityAsUser 发起指定屏启动、
// 进程内 exec dumpsys 查各屏 top、binder forceStopPackage，替代串口
// 上的 am/dumpsys 往返（原型实测：START 暖态 14-44ms、TOPS 往返 ~30ms、
// FORCESTOP ~17ms；串口路径分别为 ~250ms / ~300-800ms / ~250ms）。
// 部署：manager 一次性服务 p0am.dex + 启动脚本，guest 经 nc 拉取后
// su+nsenter 进 zygote namespace 起 app_process（shell namespace 下
// app_process 因 apex 库不可见无法链接，必须如此）。
// 环境变量：P0MGR_DISABLE_AMHELPER=1 禁用（mock 验收用），
// P0MGR_AMHELPER_PORT / P0MGR_AMHELPER_SERVE_PORT 覆盖端口，
// P0MGR_AMHELPER_DEX 指定 dex 路径（默认 exe 同目录 p0am.dex）。
#pragma once
#include <map>
#include <string>

#include "ipc.h"
#include "serial.h"

namespace p0 {

class AmHelperClient {
public:
    /* Attach 时调用：已连接且版本匹配直接复用；否则经串口拉文件部署并
     * 起助手、等连入。best-effort：任何失败返回 false，引擎走串口回退。 */
    bool Deploy(SerialConsole& serial, bool coldBoot = false);
    bool Ping(std::string& info, int timeoutMs = 5000);
    bool Start(const std::string& component, int disp, int* resultOut = nullptr);
    bool MoveTask(const std::string& pkg, int disp);  /* §45: move existing task to display */
    bool Tops(std::map<int, std::string>& tops, std::map<int, int>* rotations = nullptr);
    bool ForceStop(const std::string& pkg);
    bool SetTime(long long epochMs, std::string& resp, int timeoutMs = 5000);
    void Close() { conn_.Close(); }

private:
    void InitEnv();
    bool EnsureConnected(int timeoutMs);
    bool Rpc(const std::string& req, std::string& resp, int timeoutMs);
    bool ServePull(SerialConsole& serial, const std::string& bytes, const std::string& guestPath);
    std::string LoadDexBytes();

    std::string host_ = "127.0.0.1";
    int port_ = 17004;       /* helper -> manager */
    int servePort_ = 17005;  /* manager -> guest nc pull */
    bool disabled_ = false;
    bool envInit_ = false;
    std::string dexOverride_;
    TcpConn conn_;
};

}  // namespace p0
