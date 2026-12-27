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
#include "files.h"
#include "serial.h"

namespace p0 {

enum class RunState { NotRunning, Live, Snapshot };

// QEMU 实例运行模式（data\settings.json 持久化，env 可覆盖用于测试）
//   OnDemand：管理器启动不自启实例；无任何应用窗口持续 idleTimeoutSec 后自动关实例（0=禁用）
//   Always  ：管理器启动即拉起实例；无窗口也不自动关闭
enum class RunMode { OnDemand, Always };

// 内存管理偏好（UI 可选项，立即生效；持久化到 data\settings.json 的 memPolicy）
//   Smart   ：智能管理（默认）。关窗 / 无窗口启动完成 / 连续 90 秒无窗口时只做
//             drop_caches + FPR；完整压缩回收只在宿主可用内存低于低水位时执行。
//   Minimize：最小化内存占用。每次用户关闭应用后都执行 drop_caches + 完整压缩回收
//             （FPR 随该次回收一并完成，不单独再发）。
enum class MemPolicy { Smart, Minimize };

// 实例/VM 配置（选项页编辑，写入 data\settings.json）
struct VmConfig {
    int memMb = 3072;          // 最大内存（guest 最大内存 / balloon 上限 MB，QEMU -m）
    int cpuCores = 4;          // P 核 vCPU 数（QEMU -smp cores 的一部分；双簇 big 簇）
    int eCores = 4;            // E 核 vCPU 数（双簇 little 簇）；0=仅 P 核/单簇
    RunMode runMode = RunMode::Always;
    int idleTimeoutSec = 300;  // 按需模式无窗口多久自动关实例；0=禁用
    int dataMaxGb = 64;        // data 分区虚拟容量上限 GiB（稀疏 qcow2；下次启动生效，缩小需重置）
    std::string zramAlg = "lz4"; // guest zram 压缩算法："lz4" / "zstd"（下次启动生效）
    double zramPct = 100.0;      // guest zram 容量占最大内存的百分比（1..150；默认 100%，8GB 时约 8192MB（最低 128MB，最高 150%））
    MemPolicy memPolicy = MemPolicy::Smart; // 内存管理偏好（立即生效）
    bool workingSetTrim = true;             // 总开关：完整回收后无窗口暂停时清空 QEMU 宿主工作集（立即生效，默认开）
    int smartIdleSec = 90;                  // 无窗口连续多久触发 idle-no-window 内存动作并暂停 VM（0=禁用）
    // 显示缩放（混合模式，立即生效）：
    //   densityK  : Android display density = 物理 density × Windows 缩放比例 × densityK
    //   fontScaleK: Android font_scale（在 density 缩放之外额外只缩放文字）
    double densityK = 0.65;   // 默认：200% Windows 缩放时 213*2*0.65≈277（等比例锚定 277）
    double fontScaleK = 1.05;
    // 全局 Vulkan 开关（P0_GFX_VULKAN=1/0；下次启动实例生效）
    // ARM64 默认值按宿主 Vulkan 提供方决定：兼容包 Vulkan（D3DMappingLayers/Doze）→ 开 + shim 开；
    // 原生 Vulkan 或未检测到 → 关（原生 Vulkan 未测试，可在管理器手动开启尝试）；x64 默认开。
#if defined(_M_ARM64)
    bool vulkanEnabled = false;
    // 兼容包 Vulkan 兼容修复（P0_VK_YCBCR_SHIM；仅 ARM64 兼容包 Vulkan 使用，原生 Vulkan 不需要）
    bool vulkanShimEnabled = false;
    // 选择的 Vulkan ICD：L"compat"=兼容包 Doze ICD；L"native"/L"auto" 或原生 ICD JSON 完整路径
    // （UTF-8 存储；仅 ARM64 使用，x64 不提供该选项）
    std::string vulkanIcd = "auto";
#else
    bool vulkanEnabled = true;
    bool vulkanShimEnabled = false;  // x64 不提供 shim 选项，恒为 false
    std::string vulkanIcd = "auto";  // x64 不提供 ICD 选项，忽略
#endif
    // 全局日志开关（默认关闭）：关闭时不写 p0mgr.log、p0mgr-crash.txt、QEMU/guest/gfx 日志；
    // 管理器自身日志立即生效，QEMU/guest 日志在下次启动实例时生效。
    bool logEnabled = false;
    // P0-浏览器内链直通：应用内 http/https 链接交给 Windows 默认浏览器（默认开，立即生效）
    bool browserPassThrough = true;
    bool browserDebugLog = false;   // 日志记录完整 URL（默认脱敏查询串）
    // P0-文件系统共享：宿主文件服务 + 预设/自定义共享目录（默认仅「下载」开/rw）
    FileShareConfig fileShare = DefaultFileShareConfig();
};

// QEMU 实例状态（管理器本体冷启不拉实例；仅起 APP（快捷方式/GUI 打开）或按“启动实例”时拉起）
enum class InstanceState { Stopped, Starting, Running, Ready };

struct InstanceSnapshot {
    InstanceState state = InstanceState::Stopped;
    DWORD qemuPid = 0;            // 0 = 未知（mock 或未发现）
    uint64_t sinceMs = 0;         // 首次观测到该 pid 的时刻（NowMs 尺度），仅展示用
    bool pidAlive = false;
    bool stopping = false;        // 用户已点击“停止实例”，优雅关机流程进行中
    bool restarting = false;      // 用户已点击“重启实例”，停止+启动流程进行中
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

// 浏览器直通配套组件状态（UI 只读快照）：com.p0.hostbrowser 安装与 ROLE_BROWSER 持有情况
struct BrowserCompanionSnapshot {
    bool checked = false;
    bool apkInstalled = false;
    std::string roleHolders;   // get-role-holders 摘要（单行）
    std::string lastOp;        // auto / add / remove / query
    std::string lastResult;    // ok / skipped / error 摘要
    uint64_t atMs = 0;
};

struct FileCompanionSnapshot {
    bool checked = false;
    bool apkInstalled = false;
    bool cfgWritten = false;
    std::string lastOp;      // auto / install / query / apply
    std::string lastResult;  // ok / apk_missing / cfg_fail / skipped ...
    /* p0fsd（guest root 用户态 FUSE 挂载）结果 */
    bool fsdPushed = false;
    std::string fsdArch;                   // x64 / arm64
    std::string fsdResult;                 // ok / partial / mount_failed / no_root / binary_missing / push_failed / arch_unknown
    std::vector<std::string> fsdMounted;   // 已验证挂载的 root id
    std::vector<std::string> fsdFailed;    // 挂载验证失败的 root id
    uint64_t atMs = 0;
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
    bool ShutdownForHostExit(int timeoutMs);  /* graceful guest poweroff on Windows shutdown/logoff only (not GUI close) */
    void ClearExiting() { exiting_.store(false); }  /* host-exit was canceled: allow relaunch */
    bool StopInstanceAndWait(int timeoutMs, const char* reason, bool forceOnTimeout);
    bool HasRunningInstance();                /* 供托盘“彻底退出”确认：受管实例或本机 QEMU 存在即 true */
    void PostSetFreezeMask(bool on);   /* task 1: freeze presentation switch (persist + push to QEMU) */
    bool FreezeMask() const { return freezeMask_; }
    void PostSetVmConfig(const VmConfig& c);  /* 选项页：最大内存/CPU/运行模式/空闲超时/data 上限/ZRAM 算法与容量/内存偏好（持久化，部分重启生效） */
    /* 宿主窗口 effective DPI（WM_DPICHANGED / GetDpiForWindow）；用于 Android display density 跟随 Windows 缩放。 */
    void SetHostDpi(int dpi);
    VmConfig GetVmConfig() const;             /* 加锁拷贝，供 UI 显示 */
    void ApplyVmConfigAtBoot();               /* 把内存/CPU/ZRAM/内存偏好写入当前进程环境，供 SpawnLauncher 继承 */
    void PostInstallApk(const std::wstring& apkPath); /* install an APK into the guest and refresh catalog */
    void PostBrowserProvision(const std::string& op = "query"); /* query/add/remove ROLE_BROWSER + apk status */
    BrowserCompanionSnapshot GetBrowserCompanion();             /* UI 只读快照 */
    std::wstring ResolveBrowserApk() const;                     /* 打包/开发布局下 hostbrowser.apk 路径（空=未找到） */
    void PostShareProvision(const std::string& op = "query");   /* 文件共享组件 com.p0.hostfiles：查询/安装/写配置 */
    FileCompanionSnapshot GetFileCompanion();                   /* UI 只读快照 */
    std::wstring ResolveHostFilesApk() const;                   /* hostfiles.apk 路径（空=未找到） */
    std::wstring ResolveP0Fsd(const std::string& arch) const;  /* p0fsd-x64 / p0fsd-arm64 路径（空=未找到） */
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
    enum class TaskKind { Startup, Launch, Close, Refresh, StartInstance, StopInstance, SetFreezeMask, SetVmConfig, IdleStop, InstallApk, Reconcile, WindowVis, AppResize, ApplyDensity, Shutdown, BrowserProvision, ShareProvision };
    struct Task {
        TaskKind kind;
        std::string arg;
    };

    // worker
    void WorkerLoop();
    void HostWakeWatchLoop();
    void Handle(const Task& t);
    void Enqueue(TaskKind k, const std::string& arg = "");

    bool Startup();
    bool EnsureInstance(const std::string& loadingPkg = "");   // 未就绪则冷启/attach，直到 Ready；loadingPkg 非空时冷启期间宿主提前显示加载窗口
    void StopQemu(const char* reason, int graceMs = 15000);   /* task 3: guest poweroff -> QMP quit -> TerminateProcess */
    void KillQemuNow();
    void ArmStopWatchdog(const char* reason); /* manual stop/restart: force-kill if worker cannot finish in 30s */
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
    void BrowserProvision(const std::string& op);
    void ShareProvision(const std::string& op);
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
    /* P0 H3: every SET_APP bind goes through here so the per-display guest
     * logical size and host override always match the bound app frame's own
     * geometry (and never inherit a previous owner's override). */
    bool BindApp(int disp, const std::string& title, const std::string& ico, const std::string& pkg,
                 bool holdReveal = false);
    bool ApplyFrameLogicalSize(int disp, int w, int h, int nativeW, int nativeH, bool userSized);
    bool ResetDisplayLogicalSize(int disp);
    /* P0 H1: true physical 1:1 external display mode via guest HWC3 property. */
    bool EnsureWmOverrideReset(int disp);
    bool ApplyDisplayPhysicalSize(int disp, int w, int h, const char* why);
    /* 混合显示缩放：density 按 Windows 缩放纯比例计算，font_scale 独立乘字体倍率；
     * 两者都在 attach / DPI 变化 / 设置变化 / 对账时幂等下发。 */
    void ApplyAllDisplayDensities(const char* why);
    bool ApplyDisplayDensity(int disp, int hostDpi, double densityK, const char* why, int* outTarget = nullptr);
    bool ResetDisplayDensity(int disp, const char* why);
    void ApplyAndroidFontScale(double target, const char* why);
    bool ApplyAndroidFontScaleSerial(double target, const char* why);
    int HostDpiForDisplay(int disp);
    bool SetDisplayPower(int disp, bool on); /* managed external display power on/off (guest SF skips OFF displays) */
    /* Host appframe minimized/restored: SF-only display power so the guest
     * activity stays resumed while SF/HWC stops composing that screen. */
    bool SetWindowMinimized(int disp, bool minimized);
    bool SwapOut(const std::string& victim, int disp);
    void PromoteSnapshot(const std::string& pkg);

    void MaybeRunScheduledDropCache();
    void ScheduleDropCache(const std::string& pkg);
    void CancelDropCache(const char* reason);
    void RunDropCache();
    void ConfigureGuestZram();
    void ApplyQemuMemoryPriority(const char* reason);
    bool RunMemoryReclaim(const char* reason, bool* cooldownSkipped = nullptr);
    bool RunWorkingSetTrim(const char* reason, const char* after);
    bool PauseVmForIdle(const char* reason, bool fullReclaimDone);
    bool PauseVm(const char* reason);
    bool ResumeVm(const char* reason);
    bool RunFpr(const char* reason);            /* 独立 FPR 动作：确认 balloon/FPR 可用并等待一次上报窗口 */
    void PollHostMemoryPressure();              /* 宿主低内存检测（通知 + 可用物理内存水位，带迟滞） */
    void MaybeMemoryPolicyTriggers();
    bool AnyAppWindow();
    bool HasPendingWork();
    bool InterruptibleSleep(int ms, bool abortOnUserActivity = false);
    void MaybeResizeData();
    void DetectHostWake();
    void MaybeSyncGuestWallTime();
    int PickFreeScreen();
    int PickFreeScreenExcept(int exceptDisp);
    std::string PickLruVictim(const std::string& exclude);
    void SetState(const std::string& pkg, RunState st, int disp);
    void ActivateApp(const std::string& pkg);
    bool EnsureCompatFill(const std::string& pkg); /* fixed-orientation pool: enable OVERRIDE_ANY_ORIENTATION_TO_USER before start */
    void ApplyFixedOrientation();                  /* attach: set-ignore-orientation-request true on pool displays */
    bool EnsureGuestLocale();                      /* attach: align guest language with Windows host UI language (default) */
    /* 跨应用跳转：窗口不搬家，只搬 task（原窗口保留原应用，新应用去自己的窗口）。 */
    bool SwitchKeepOwner(int disp, const std::string& owner, const std::string& topPkg,
                         std::set<int>& skipExit);
    bool MoveTaskTo(const std::string& pkg, int disp);
    void MaybeRescueMainScreen(const std::string& pkg);
    bool ForceStopPkg(const std::string& pkg);  /* §44: helper first, serial fallback */

    // 状态
    HWND ui_ = nullptr;
    std::thread worker_;
    std::thread wakeWatch_;
    /* 独立唤醒看门狗线程写、worker 读：醒来时刻（NowMs），0 表示无待处理唤醒。 */
    std::atomic<uint64_t> hostWakeDetectedMs_{0};
    std::mutex qmu_;
    std::condition_variable qcv_;
    std::deque<Task> q_;
    std::set<std::string> launching_; /* worker-only: pkgs with a launch in flight (§37) */
    std::map<int, std::string> topsCache_; /* §40: last ScanTops result (worker-only) */
    uint64_t topsCacheAtMs_ = 0;
    std::atomic<bool> stop_{false};
    std::atomic<bool> abortBoot_{false};   /* task 3: host-exit stop aborts a cold boot wait */
    std::atomic<bool> exiting_{false};     /* tray/host exit in progress: drop queued/new launches */
    std::atomic<bool> ready_{false};
    std::atomic<int> hostDpi_{96};         /* UI thread 写入；worker 读取，计算 density 目标 */
    struct DensityState {
        int hostDpi = -1;
        int target = -1;
        double densityK = -1.0;
        bool ok = false;
        uint64_t attemptMs = 0;
    };
    std::map<int, DensityState> densityState_;      /* worker-only: 上次成功下发/校验的 density */
    std::map<int, HWND> densityFrameHwnd_;          /* worker-only: disp -> P0AppFrame HWND（用于 per-monitor DPI） */
    struct FontScaleState {
        double target = -1.0;
        bool ok = false;
        uint64_t attemptMs = 0;
    };
    FontScaleState fontScaleState_;                 /* worker-only: 上次成功下发/校验的 Android font_scale */
    std::atomic<bool> stopping_{false};    /* UI: user stop in flight -> show "正在停止" + spinner */
    std::atomic<bool> restarting_{false};  /* UI: restart = stop then start in flight -> "正在重启" + spinner */
    std::atomic<uint64_t> stopWatchdogSeq_{0}; /* invalidates old stop watchdog threads */
    bool freshColdBoot_ = false;           /* worker-only: current AttachAll follows a cold boot */
    bool localeAttempted_ = false;         /* worker-only: 本次实例已尝试对齐 guest 语言（避免失败时反复重启 zygote） */
    std::atomic<bool> freezeMask_{true};  /* 默认勾选：true = 固定遮罩（不抓帧），false = 实时帧 */
    VmConfig vmConfig_;                    /* worker 写入/UI 拷贝；内存/CPU 下次冷启生效，模式/超时即时生效 */
    uint64_t idleSinceMs_ = 0;             /* worker-only: 首个“无任何应用窗口”的时刻；0=尚未进入空闲 */
    uint64_t dropCacheDueMs_ = 0;          /* worker-only: D 的延迟 drop_caches 到期时刻；0=无待办 */
    std::string dropCachePkg_;             /* worker-only: 排队中的关窗应用包名 */
    uint64_t lastReclaimEndMs_ = 0;        /* worker-only: 上次完整内存回收结束时刻 */
    bool hostPressure_ = false;            /* worker-only: 宿主处于低内存压力状态（迟滞后的状态位） */
    uint64_t hostPressureSinceMs_ = 0;     /* worker-only: 进入宿主低内存压力状态的时刻 */
    uint64_t hostReclaimNextMs_ = 0;       /* worker-only: 下次允许因宿主低内存触发回收的时刻（重试节流） */
    HANDLE lowMemNotify_ = nullptr;        /* CreateMemoryResourceNotification(LowMemoryResourceNotification) */
    bool bootReclaimPending_ = false;      /* worker-only: 本次实例启动后尚未做“无窗口启动完成”回收 */
    uint64_t noWindowSinceMs_ = 0;         /* worker-only: 本次连续无应用窗口起点（用于智能管理空闲触发） */
    bool idleReclaimDone_ = false;         /* worker-only: 本次连续无窗口期间已触发过空闲回收 */
    bool vmPaused_ = false;                /* worker-only: 无窗口回收后由 QMP stop 暂停 vCPU */
    bool dataResizePending_ = false;       /* worker-only: 本实例本次启动后尚未检查 /data 扩容 */
    int dataResizeAttempts_ = 0;           /* worker-only: 本次启动扩容尝试次数 */
    uint64_t dataResizeNextMs_ = 0;        /* worker-only: 下次检查/重试扩容的时刻 */
    bool startupDone_ = false;
    uint64_t lastReconMs_ = 0;
    /* 宿主 Modern Standby 唤醒后同步 guest 墙钟（只改 CLOCK_REALTIME）。 */
    uint64_t hostWakeLastMs_ = 0;
    int64_t hostWakeLastCpuMs_ = -1;
    bool wallSyncPending_ = false;
    uint64_t wallSyncNextTryMs_ = 0;
    int wallSyncTries_ = 0;
    /* worker-only: disp -> (候选新应用, 首次看到时刻)。用来滤掉跑分软件那种
     * 一秒钟连跳多个 Activity 的抖动，确认稳定后才给新应用开窗口。 */
    std::map<int, std::pair<std::string, uint64_t>> switchAt_;
    /* worker-only: 主屏（disp0）被应用占用时，上一次尝试把它挪回去的时刻。 */
    std::map<std::string, uint64_t> mainRescueAt_;
    /* worker-only: "disp|pkg" -> 已尝试搬 task 的次数（防止 guest 侧搬不动时每轮死循环）。 */
    std::map<std::string, int> moveTries_;
    /* worker-only: disp -> (pkg, 首次判退时刻)。退出判定要连续两轮确认，
     * 避免跑分软件连跳时某一轮恰好拍到桌面/空窗就误杀应用。 */
    std::map<int, std::pair<std::string, uint64_t>> exitAt_;
    /* worker-only: disp -> 曾在该屏见过“它的 owner 就是 top”的包名。刚绑定、
     * 还没出过 top 的应用窗口不参与 Phase 2 退出判定（否则启动瞬间看不到
     * top 就被当退出杀掉——跑分软件启动/切 Activity 空窗实测踩过）。 */
    std::map<int, std::string> topSeen_;
    uint64_t rotWatchUntilMs_ = 0; /* worker-only: deadline for fast rotation polling after launch */
    uint64_t busyUntilMs_ = 0;
    InstanceState instState_ = InstanceState::Stopped;
    DWORD qemuPid_ = 0;
    DWORD qemuMemPrioPid_ = 0;   /* worker-only: 已成功设置内存优先级的 QEMU pid */
    ULONG qemuMemPrioValue_ = 0; /* worker-only: 已设置的 ProcessMemoryPriority 值 */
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
std::map<int, bool> dispPowerOn_;       // dispGuest -> last applied display power state (受 mu_ 保护)
    std::set<int> winMin_;                  // worker-only: displays whose SF power mode is OFF due to minimized frame
    std::map<int, uint64_t> lru_;           // dispGuest -> 最近使用 ms
    /* 返回键证据（读线程 SET_BACK_KEY 写，worker 读，受 mu_ 保护）：
     * dispGuest -> (pkg, 最近一次宿主标题栏返回键按下的时刻)。 */
    struct BackKey {
        std::string pkg;
        uint64_t ms = 0;
    };
    std::map<int, BackKey> backKey_;
    std::map<std::string, SnapshotInfo> snaps_;
    std::wstring lastError_;
    InstallSnapshot install_;   // 安装流程当前状态（受 mu_ 保护）
    BrowserCompanionSnapshot browserComp_;  // 浏览器直通配套组件状态（受 mu_ 保护）
    FileCompanionSnapshot fileComp_;        // 文件共享配套组件状态（受 mu_ 保护）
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
    bool fixedOrientationActive_ = false; /* worker-only: attach confirmed ignore-orientation-request=true */
    std::set<std::string> compatApplied_; /* worker-only: pkgs already given OVERRIDE_ANY_ORIENTATION_TO_USER this instance */
    std::map<int, std::pair<int, int>> h3GuestSize_; /* worker-only: applied guest physical display size per disp */
    std::set<int> wmResetDone_;                       /* worker-only: wm size override cleared this session */
    int resizeSeq_ = 0;                               /* worker-only: monotonic vendor.p0.display_resize seq */
};

}  // namespace p0
