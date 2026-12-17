// 生命周期引擎（计划 §6 状态机）：未运行 / Live / Snapshot + 2s 对账 + 单飞串行命令队列。
// 线程模型：唯一 worker 线程执行所有串口/管道命令（天然单飞），UI 只读快照并收通知。
#pragma once
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "agent.h"
#include "amhelper.h"
#include "catalog.h"
#include "ctl.h"
#include "serial.h"

namespace p0 {

enum class RunState { NotRunning, Live, Snapshot };

// QEMU 实例运行模式（data\settings.json 持久化，env 可覆盖用于测试）
//   OnDemand：管理器启动不自启实例；无任何应用窗口持续 idleTimeoutSec 后自动关实例（0=禁用）
//   Always  ：管理器启动即拉起实例；无窗口也不自动关闭
enum class RunMode { OnDemand, Always };

// 实例/VM 配置（选项页编辑，写入 data\settings.json）
struct VmConfig {
    int memMb = 3072;          // QEMU -m（guest 内存上限 MB）
    int cpuCores = 4;          // QEMU -smp cores
    RunMode runMode = RunMode::OnDemand;
    int idleTimeoutSec = 300;  // 按需模式无窗口多久自动关实例；0=禁用
    int dataMaxGb = 64;        // data 分区虚拟容量上限 GiB（稀疏 qcow2；下次启动生效，缩小需重置）
};

// QEMU 实例状态（管理器本体冷启不拉实例；仅起 APP（快捷方式/GUI 打开）或按“启动实例”时拉起）
enum class InstanceState { Stopped, Starting, Running, Ready };

struct InstanceSnapshot {
    InstanceState state = InstanceState::Stopped;
    DWORD qemuPid = 0;            // 0 = 未知（mock 或未发现）
    uint64_t sinceMs = 0;         // 首次观测到该 pid 的时刻（NowMs 尺度），仅展示用
    bool pidAlive = false;
    bool stopping = false;        // 用户已点击“停止实例”，优雅关机流程进行中
    std::map<int, std::string> screens;  // guest disp -> 应用 label（Live 占用）
};

struct AppRuntime {
    RunState st = RunState::NotRunning;
    int disp = -1;
};

struct SnapshotInfo {
    std::string pkg;
    std::string label;
    int disp = -1;
    std::wstring bmpPath;
    std::wstring icoPath;
};

// APK 安装弹窗状态（UI 只读快照）
enum class InstallState { None, Running, Success, Failed };
struct InstallSnapshot {
    InstallState state = InstallState::None;
    std::string apkPath;
    long long apkSize = 0;
    long long sentBytes = 0;
    float progress = -1.0f;   // <0 滚动加载条；0..1 确定进度
    std::string statusLine;   // 正在准备 / 正在推送 / 正在安装 / 安装成功 / 安装失败
    std::string output;       // 完整输出信息（逐步追加；失败时含完整错误/系统返回）
    bool success = false;
};

// UI 通知消息
#define WM_P0_REFRESH (WM_APP + 11)
#define WM_P0_READY (WM_APP + 12)
#define WM_P0_ERROR (WM_APP + 13)
#define WM_P0_INFO (WM_APP + 14)
#define WM_P0_INSTALL (WM_APP + 15)

class Engine {
public:
    ~Engine();

    bool Start(HWND ui);
    void Stop();

    void PostLaunch(const std::string& pkg);
    void PostClose(const std::string& pkg);
    void PostRefreshCatalog(bool force = false);
    void PostStartInstance();
    void PostStopInstance();
    void PostRestartInstance();
    void ShutdownForHostExit(int timeoutMs);  /* graceful guest poweroff on Windows shutdown/logoff only (not GUI close) */
    void PostSetFreezeMask(bool on);   /* task 1: freeze presentation switch (persist + push to QEMU) */
    bool FreezeMask() const { return freezeMask_; }
    void PostSetVmConfig(const VmConfig& c);  /* 选项页：内存/CPU/运行模式/空闲超时（持久化，部分重启生效） */
    VmConfig GetVmConfig() const;             /* 加锁拷贝，供 UI 显示 */
    void ApplyVmConfigAtBoot();               /* 把内存/CPU 写入当前进程环境，供 SpawnLauncher 继承 */
    void PostInstallApk(const std::wstring& apkPath); /* install an APK into the guest and refresh catalog */
    std::wstring ConsumeInfo();       /* worker -> UI toast/info text (cleared on read) */

    // --- UI 查询（加锁拷贝） ---
    std::vector<CatalogApp> Apps();
    AppRuntime StateOf(const std::string& pkg);
    std::vector<SnapshotInfo> Snapshots();
    bool HasApp(const std::string& pkg);
    std::string TitleOf(const std::string& pkg);
    std::wstring IcoOf(const std::string& pkg);
    bool Ready() const { return ready_; }
    InstanceSnapshot GetInstanceSnapshot();
    std::wstring ConsumeError();
    InstallSnapshot GetInstallSnapshot();

private:
    enum class TaskKind { Startup, Launch, Close, Refresh, StartInstance, StopInstance, RestartInstance, SetFreezeMask, SetVmConfig, IdleStop, InstallApk, Reconcile, Shutdown };
    struct Task {
        TaskKind kind;
        std::string arg;
    };

    // worker
    void WorkerLoop();
    void Handle(const Task& t);
    void Enqueue(TaskKind k, const std::string& arg = "");

    bool Startup();
    bool EnsureInstance(const std::string& loadingPkg = "");   // 未就绪则冷启/attach，直到 Ready；loadingPkg 非空时冷启期间宿主提前显示加载窗口
    void StopQemu(const char* reason, int graceMs = 15000);   /* task 3: guest poweroff -> QMP quit -> TerminateProcess */
    void KillQemuNow();
    void OnInstanceLost(const char* reason);
    void CloseLinks();
    void ClearAppStates();
    void NoteQemuPid(DWORD pid);
    bool ColdBoot();
    bool SpawnLauncher();
    bool AttachAll();
    bool Reconcile();
    void DrainPendingLoading();
    void InstallApk(const std::string& pathUtf8);
    bool ScanTops(std::map<int, std::string>& tops, bool force = true); /* §40: force=false may reuse a <600ms cache */
    void SyncRotation(int disp); /* portrait app: push guest display rotation to QEMU (host maps it) */
    void PollRotationWatch();    /* fast post-launch rotation poll (cold start may rotate late) */
    enum class TopWait { Ok, Elsewhere, Never };
    /* §45: start-confirm wait with elsewhere-detection, one movetask,
     * and one retry-start on total no-show (crash-on-relaunch recovery). */
    TopWait WaitStartTop(int disp, const std::string& pkg, const std::function<bool()>& issueStart,
                         int timeoutMs, int& elsewhereDisp);

    void DoLaunch(const std::string& pkg);
    void DoClose(const std::string& pkg, const char* reason);
    bool StartOnScreen(const std::string& pkg, int disp, bool preserveOnFail);
    bool SwapOut(const std::string& victim, int disp);
    void PromoteSnapshot(const std::string& pkg);

    void MaybeRunScheduledDropCache();
    void ScheduleDropCache(const std::string& pkg);
    void CancelDropCache(const char* reason);
    void RunDropCache();
    void MaybeResizeData();
    int PickFreeScreen();
    std::string PickLruVictim(const std::string& exclude);
    void SetState(const std::string& pkg, RunState st, int disp);
    void ActivateApp(const std::string& pkg);
    bool ForceStopPkg(const std::string& pkg);  /* §44: helper first, serial fallback */

    // 状态
    HWND ui_ = nullptr;
    std::thread worker_;
    std::mutex qmu_;
    std::condition_variable qcv_;
    std::deque<Task> q_;
    std::set<std::string> launching_; /* worker-only: pkgs with a launch in flight (§37) */
    std::map<int, std::string> topsCache_; /* §40: last ScanTops result (worker-only) */
    uint64_t topsCacheAtMs_ = 0;
    std::atomic<bool> stop_{false};
    std::atomic<bool> abortBoot_{false};   /* task 3: host-exit stop aborts a cold boot wait */
    std::atomic<bool> ready_{false};
    std::atomic<bool> stopping_{false};    /* UI: user stop in flight -> show "正在停止" + spinner */
    std::atomic<bool> freezeMask_{false};  /* task 1: true = fixed mask (blank + icon), false = real frame */
    VmConfig vmConfig_;                    /* worker 写入/UI 拷贝；内存/CPU 下次冷启生效，模式/超时即时生效 */
    uint64_t idleSinceMs_ = 0;             /* worker-only: 首个“无任何应用窗口”的时刻；0=尚未进入空闲 */
    uint64_t dropCacheDueMs_ = 0;          /* worker-only: D 的延迟 drop_caches 到期时刻；0=无待办 */
    bool dataResizePending_ = false;       /* worker-only: 本实例本次启动后尚未检查 /data 扩容 */
    int dataResizeAttempts_ = 0;           /* worker-only: 本次启动扩容尝试次数 */
    uint64_t dataResizeNextMs_ = 0;        /* worker-only: 下次检查/重试扩容的时刻 */
    bool startupDone_ = false;
    uint64_t lastReconMs_ = 0;
    uint64_t rotWatchUntilMs_ = 0; /* worker-only: deadline for fast rotation polling after launch */
    uint64_t busyUntilMs_ = 0;
    InstanceState instState_ = InstanceState::Stopped;
    DWORD qemuPid_ = 0;
    std::string coldLoadingPkg_;  /* worker-only: pkg whose cold-boot loading window is requested */
    std::mutex pendingLoadingMu_; /* UI PostLaunch adds, worker DrainPendingLoading sends */
    std::vector<std::string> pendingLoading_;
    std::wstring lastInfo_;       /* protected by mu_ */
    uint64_t instSinceMs_ = 0;
    uint64_t lastAttachTryMs_ = 0;
    std::mutex exitMu_;
    std::condition_variable exitCv_;
    bool exitStopDone_ = false;

    mutable std::mutex mu_;  // 保护以下（const getter 也需加锁拷贝）
    std::vector<CatalogApp> apps_;
    std::map<std::string, AppRuntime> state_;
    std::map<int, std::string> owner_;      // dispGuest -> pkg
    std::map<int, uint64_t> lru_;           // dispGuest -> 最近使用 ms
    std::map<std::string, SnapshotInfo> snaps_;
    std::wstring lastError_;
    InstallSnapshot install_;   // 安装流程当前状态（受 mu_ 保护）
    std::vector<CtlWindow> wins_;
    int rr_ = 0;  // 空闲屏轮转

    SerialConsole serial_;
    CtlClient ctl_;
    AgentClient agent_;
    AmHelperClient helper_;
    bool helperUsable_ = false;  /* §44: guest AmHelper verified at attach; cleared on first comm failure */
    std::map<int, int> rotsCache_;    /* dispGuest -> guest display rotation degrees (AmHelper v4 TOPS) */
    std::map<int, int> lastSentRot_;  /* dispGuest -> guest rotation degrees last accepted by QEMU */
    bool rotsSource_ = false;         /* true when rotsCache_ came from an AmHelper v4 scan */
};

}  // namespace p0
