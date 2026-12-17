#include "engine.h"

#include <algorithm>
#include <exception>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>

#include "apk_error.h"
#include "common.h"

namespace p0 {

/* task 2 (2026-12-15): four-screen boot (guest 0/2/3/4, gfx 0/6/7/8).
 * disp0 (launcher + SystemUI status bar/taskbar) is SHIELDED: never
 * assigned an app; the pool is the three external screens 2/3/4. */
static const int kScreens[3] = {2, 3, 4};
static bool IsManagedScreen(int disp) {
    for (int s : kScreens)
        if (s == disp) return true;
    return false;
}

/* task 1 + 本轮：所有设置持久化在 data\settings.json；env 可覆盖用于测试/部署。
 * 保留未知字段（读-改-写），避免一处设置覆盖掉另一处。 */
static std::wstring SettingsPath() { return DataDir() + L"\\settings.json"; }

static int ClampInt(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static bool LoadFreezeMaskSetting() {
    std::string env = EnvStr("P0MGR_FREEZE_MASK", "");
    if (!env.empty()) return env != "0";
    std::string s;
    if (!ReadFileAll(SettingsPath(), s)) return false;
    Json j;
    if (!Json::parse(s, j)) return false;
    return j["freezeMask"].asBool(false);
}

/* 保存单个字段到 settings.json，读-改-写保留其它字段（含 freezeMask）。 */
static void StoreSettingField(const char* key, Json value) {
    EnsureDir(DataDir());
    Json j = Json::Obj();
    std::string s;
    if (ReadFileAll(SettingsPath(), s) && Json::parse(s, j) && !j.isObj()) j = Json::Obj();
    j.set(key, std::move(value));
    WriteFileAll(SettingsPath(), j.dump());
}

static void StoreFreezeMaskSetting(bool on) { StoreSettingField("freezeMask", Json::Bool(on)); }

static VmConfig LoadVmConfig() {
    VmConfig c;
    std::string s;
    Json j;
    if (ReadFileAll(SettingsPath(), s) && Json::parse(s, j) && j.isObj()) {
        c.memMb = j["memMb"].asInt(c.memMb);
        c.cpuCores = j["cpuCores"].asInt(c.cpuCores);
        c.idleTimeoutSec = j["idleTimeoutSec"].asInt(c.idleTimeoutSec);
        c.dataMaxGb = j["dataMaxGb"].asInt(c.dataMaxGb);
        std::string rm = j["runMode"].asStr("");
        c.runMode = (rm == "always") ? RunMode::Always : RunMode::OnDemand;
    }
    // env 覆盖（优先级高于 settings.json），供测试/部署：
    std::string e;
    if (!(e = EnvStr("P0MGR_QEMU_MEM_MB", "")).empty()) c.memMb = atoi(e.c_str());
    if (!(e = EnvStr("P0MGR_QEMU_CPU_CORES", "")).empty()) c.cpuCores = atoi(e.c_str());
    if (!(e = EnvStr("P0MGR_IDLE_TIMEOUT_SEC", "")).
            empty()) c.idleTimeoutSec = atoi(e.c_str());  // 0=禁用自动关
    if (!(e = EnvStr("P0MGR_DATA_MAX_GB", "")).empty()) c.dataMaxGb = atoi(e.c_str());
    if (!(e = EnvStr("P0MGR_RUN_MODE", "")).empty())
        c.runMode = (LowerAscii(e) == "always") ? RunMode::Always : RunMode::OnDemand;
    c.memMb = ClampInt(c.memMb, 512, 16384);
    c.cpuCores = ClampInt(c.cpuCores, 1, 64);
    c.idleTimeoutSec = ClampInt(c.idleTimeoutSec, 0, 86400);
    c.dataMaxGb = ClampInt(c.dataMaxGb, 8, 512);
    return c;
}

static void StoreVmConfig(const VmConfig& c) {
    StoreSettingField("memMb", Json::Num(c.memMb));
    StoreSettingField("cpuCores", Json::Num(c.cpuCores));
    StoreSettingField("idleTimeoutSec", Json::Num(c.idleTimeoutSec));
    StoreSettingField("dataMaxGb", Json::Num(c.dataMaxGb));
    StoreSettingField("runMode", Json::Str(c.runMode == RunMode::Always ? "always" : "ondemand"));
}

Engine::~Engine() { Stop(); }

bool Engine::Start(HWND ui) {
    ui_ = ui;
    EnsureDir(DataDir());
    EnsureDir(IconDir());
    EnsureDir(SnapDir());
    EnsureDir(LogDir());
    freezeMask_ = LoadFreezeMaskSetting();
    vmConfig_ = LoadVmConfig();
    ApplyVmConfigAtBoot();  // 内存/CPU 写入进程环境，SpawnLauncher 冷启时继承给启动脚本
    Logf("SETTINGS freezeMask=%d (env=%s)", freezeMask_ ? 1 : 0, EnvStr("P0MGR_FREEZE_MASK", "").c_str());
    Logf("SETTINGS vm memMb=%d cpuCores=%d runMode=%s idleTimeoutSec=%d", vmConfig_.memMb, vmConfig_.cpuCores,
         vmConfig_.runMode == RunMode::Always ? "always" : "ondemand", vmConfig_.idleTimeoutSec);
    Logf("ENV launchScript=%s serialPort=%d qmpPort=%d selfPipe=%s", WideToUtf8(ResolveLaunchScript()).c_str(),
         EnvInt("P0MGR_SERIAL_PORT", 7002), EnvInt("P0MGR_QMP_PORT", 14466),
         EnvStr("P0MGR_SELF_PIPE", "(default)").c_str());

    std::string host = EnvStr("P0MGR_AGENT_HOST", "127.0.0.1");  /* via run-script hostfwd 17003 (assembly fix: slirp does not forward host->guest without hostfwd) */
    int port = EnvInt("P0MGR_AGENT_PORT", 17003);
    agent_.SetEndpoint(host, port);

    // 先画缓存，LIST 成功后覆盖（接口要求：启动先画缓存）
    {
        std::vector<CatalogApp> cached;
        if (CatalogStore::Load(cached)) {
            std::lock_guard<std::mutex> g(mu_);
            apps_ = std::move(cached);
            for (const auto& a : apps_) state_.emplace(a.pkg, AppRuntime{});
        }
    }

    stop_ = false;
    worker_ = std::thread([this] { WorkerLoop(); });
    Enqueue(TaskKind::Startup);
    return true;
}

void Engine::Stop() {
    if (stop_.exchange(true)) return;
    /* Break any in-flight 90s Agent LIST/accept before joining the worker:
     * GUI close must exit promptly while leaving QEMU untouched. */
    agent_.RequestStop();
    Enqueue(TaskKind::Shutdown);
    qcv_.notify_all();
    if (worker_.joinable()) worker_.join();
    serial_.Close();
    ctl_.Close();
}

static bool SameCatalog(const std::vector<CatalogApp>& a, const std::vector<CatalogApp>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].pkg != b[i].pkg || a[i].label != b[i].label ||
            a[i].component != b[i].component || a[i].iconPng != b[i].iconPng)
            return false;
    }
    return true;
}

void Engine::Enqueue(TaskKind k, const std::string& arg) {
    {
        std::lock_guard<std::mutex> g(qmu_);
        /* Coalesce duplicate launches (§35): impatient extra clicks on a
         * frozen frame (or double-clicks in the grid) used to enqueue
         * whole extra start attempts behind the first, each able to burn
         * seconds on a failing swap-out -- the queue saturated and the
         * manager appeared frozen. One pending launch per pkg is enough;
         * once it lands, the next click takes the cheap show-only path. */
        if (k == TaskKind::Launch) {
            for (const auto& t : q_)
                if (t.kind == TaskKind::Launch && t.arg == arg) return;
        }
        /* Coalesce catalog refreshes: rapid clicks while one is in flight
         * leave at most one pending trailing refresh; a forced request
         * upgrades an already-queued normal refresh. */
        if (k == TaskKind::Refresh) {
            for (auto& t : q_) {
                if (t.kind == TaskKind::Refresh) {
                    if (arg == "1") t.arg = "1";
                    return;
                }
            }
        }
        q_.push_back(Task{k, arg});
    }
    qcv_.notify_all();
}

void Engine::PostLaunch(const std::string& pkg) {
    /* While the instance is not ready yet, every opened app gets its own
     * cold-boot loading window (the first via P0_LOADING_* env, all later
     * ones via p0ctl LOADING_APP from the worker). */
    if (!pkg.empty() && !ready_.load() && HasApp(pkg)) {
        std::lock_guard<std::mutex> g(pendingLoadingMu_);
        if (std::find(pendingLoading_.begin(), pendingLoading_.end(), pkg) == pendingLoading_.end())
            pendingLoading_.push_back(pkg);
    }
    Enqueue(TaskKind::Launch, pkg);
}
void Engine::PostClose(const std::string& pkg) { Enqueue(TaskKind::Close, pkg); }
void Engine::PostRefreshCatalog(bool force) { Enqueue(TaskKind::Refresh, force ? "1" : ""); }
void Engine::PostInstallApk(const std::wstring& apkPath) {
    {
        std::lock_guard<std::mutex> g(mu_);
        install_ = InstallSnapshot{};
        install_.state = InstallState::Running;
        install_.apkPath = WideToUtf8(apkPath);
        install_.progress = -1.0f;
        install_.statusLine = "正在准备安装…";
        install_.output = "正在准备安装…\nAPK：" + install_.apkPath + "\n";
    }
    if (ui_) PostMessageW(ui_, WM_P0_INSTALL, 0, 0);
    Enqueue(TaskKind::InstallApk, WideToUtf8(apkPath));
}
std::wstring Engine::ConsumeInfo() {
    std::lock_guard<std::mutex> g(mu_);
    std::wstring s = lastInfo_;
    lastInfo_.clear();
    return s;
}
void Engine::PostStartInstance() { Enqueue(TaskKind::StartInstance); }
void Engine::PostStopInstance() {
    stopping_ = true;
    Enqueue(TaskKind::StopInstance);
}
void Engine::PostRestartInstance() { Enqueue(TaskKind::RestartInstance); }
void Engine::PostSetFreezeMask(bool on) { Enqueue(TaskKind::SetFreezeMask, on ? "1" : "0"); }

void Engine::PostSetVmConfig(const VmConfig& c) {
    // 参数规范化（与 LoadVmConfig 一致），避免 UI 传入越界值进入启动脚本
    VmConfig n = c;
    n.memMb = ClampInt(n.memMb, 512, 16384);
    n.cpuCores = ClampInt(n.cpuCores, 1, 64);
    n.idleTimeoutSec = ClampInt(n.idleTimeoutSec, 0, 86400);
    n.dataMaxGb = ClampInt(n.dataMaxGb, 8, 512);
    // 用简单文本载荷传递：memMb,cpuCores,mode(0/1),idleSec,dataMaxGb
    char buf[128];
    snprintf(buf, sizeof(buf), "%d,%d,%d,%d,%d", n.memMb, n.cpuCores,
             n.runMode == RunMode::Always ? 1 : 0, n.idleTimeoutSec, n.dataMaxGb);
    Enqueue(TaskKind::SetVmConfig, buf);
}

VmConfig Engine::GetVmConfig() const {
    std::lock_guard<std::mutex> g(mu_);
    return vmConfig_;
}

void Engine::ApplyVmConfigAtBoot() {
    // 内存/CPU 由 QEMU 启动脚本读取环境注入；此处把当前配置写入进程环境，
    // SpawnLauncher 的 CreateProcess 会让子进程继承（随后恢复，避免影响其它子进程）。
    VmConfig c = GetVmConfig();
    char buf[32];
    // 用 P0_QEMU_* 前缀：launch-36-s3f.ps1 会清理 P0_SMP_CORES，但不会碰这两个，
    // 故能可靠地从管理器继承到 run-p0 脚本（run 脚本同时兼容旧的 P0_SMP_CORES）。
    snprintf(buf, sizeof(buf), "%d", c.memMb);
    SetEnvironmentVariableW(L"P0_QEMU_MEM_MB", Utf8ToWide(buf).c_str());
    snprintf(buf, sizeof(buf), "%d", c.cpuCores);
    SetEnvironmentVariableW(L"P0_QEMU_SMP_CORES", Utf8ToWide(buf).c_str());
    snprintf(buf, sizeof(buf), "%d", c.dataMaxGb);
    SetEnvironmentVariableW(L"P0_DATA_MAX_GB", Utf8ToWide(buf).c_str());
}

InstanceSnapshot Engine::GetInstanceSnapshot() {
    InstanceSnapshot s;
    {
        std::lock_guard<std::mutex> g(mu_);
        s.state = instState_;
        s.qemuPid = qemuPid_;
        s.sinceMs = instSinceMs_;
        s.stopping = stopping_;
        for (const auto& kv : owner_) {
            auto it = state_.find(kv.second);
            if (it == state_.end() || it->second.st != RunState::Live) continue;
            std::string label = kv.second;
            for (const auto& a : apps_)
                if (a.pkg == kv.second) { label = a.label.empty() ? kv.second : a.label; break; }
            s.screens[kv.first] = label;
        }
    }
    s.pidAlive = (s.qemuPid != 0) && IsPidAlive(s.qemuPid);
    // pid 已知且已退出时即时呈现为已停止（worker 随后会做正式收尾）
    if (s.qemuPid != 0 && !s.pidAlive && s.state != InstanceState::Starting) s.state = InstanceState::Stopped;
    if (ready_) s.state = InstanceState::Ready;
    return s;
}

void Engine::NoteQemuPid(DWORD pid) {
    if (pid == 0) return;
    if (qemuPid_ != pid) {
        qemuPid_ = pid;
        instSinceMs_ = NowMs();
    }
}

void Engine::CloseLinks() {
    CancelDropCache("close-links");
    serial_.Close();
    ctl_.Close();
    agent_.Close();
    helper_.Close();
    helperUsable_ = false;
    rotsCache_.clear();
    lastSentRot_.clear();
    rotsSource_ = false;
}

void Engine::ClearAppStates() {
    std::vector<std::string> pkgs;
    {
        std::lock_guard<std::mutex> g(mu_);
        for (const auto& kv : state_) pkgs.push_back(kv.first);
        for (const auto& kv : snaps_) DeleteFileIfExists(kv.second.bmpPath);
        snaps_.clear();
        owner_.clear();
        lru_.clear();
        for (auto& kv : state_) kv.second = AppRuntime{};
    }
    for (const auto& p : pkgs) Logf("STATE pkg=%s state=NotRunning disp=-1 (instance gone)", p.c_str());
    if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
}

void Engine::OnInstanceLost(const char* reason) {
    Logf("INSTANCE lost: %s pid=%lu", reason, (unsigned long)qemuPid_);
    CloseLinks();
    ready_ = false;
    instState_ = InstanceState::Stopped;
    qemuPid_ = 0;
    instSinceMs_ = 0;
    ClearAppStates();
    if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
}

std::vector<CatalogApp> Engine::Apps() {
    std::lock_guard<std::mutex> g(mu_);
    return apps_;
}
AppRuntime Engine::StateOf(const std::string& pkg) {
    std::lock_guard<std::mutex> g(mu_);
    auto it = state_.find(pkg);
    return it == state_.end() ? AppRuntime{} : it->second;
}
std::vector<SnapshotInfo> Engine::Snapshots() {
    std::lock_guard<std::mutex> g(mu_);
    std::vector<SnapshotInfo> v;
    for (auto& kv : snaps_) v.push_back(kv.second);
    return v;
}
bool Engine::HasApp(const std::string& pkg) {
    std::lock_guard<std::mutex> g(mu_);
    return state_.count(pkg) > 0;
}
std::string Engine::TitleOf(const std::string& pkg) {
    std::lock_guard<std::mutex> g(mu_);
    for (auto& a : apps_)
        if (a.pkg == pkg) return a.label;
    return pkg;
}
std::wstring Engine::IcoOf(const std::string& pkg) { return CatalogStore::IcoPath(pkg); }

std::wstring Engine::ConsumeError() {
    std::lock_guard<std::mutex> g(mu_);
    std::wstring e = lastError_;
    lastError_.clear();
    return e;
}

InstallSnapshot Engine::GetInstallSnapshot() {
    std::lock_guard<std::mutex> g(mu_);
    return install_;
}

void Engine::SetState(const std::string& pkg, RunState st, int disp) {
    {
        std::lock_guard<std::mutex> g(mu_);
        state_[pkg] = AppRuntime{st, disp};
        if (st == RunState::NotRunning) {
            for (auto it = owner_.begin(); it != owner_.end();) {
                if (it->second == pkg)
                    it = owner_.erase(it);
                else
                    ++it;
            }
        } else if (disp >= 0) {
            for (auto it = owner_.begin(); it != owner_.end();) {
                if (it->first != disp && it->second == pkg)
                    it = owner_.erase(it);
                else
                    ++it;
            }
            owner_[disp] = pkg;
            lru_[disp] = NowMs();
        }
        if (st == RunState::Snapshot) {
            SnapshotInfo si;
            si.pkg = pkg;
            si.disp = disp;
            si.label = pkg;
            for (auto& a : apps_)
                if (a.pkg == pkg) si.label = a.label;
            si.bmpPath = SnapDir() + L"\\" + Utf8ToWide(pkg) + L".bmp";
            si.icoPath = CatalogStore::IcoPath(pkg);
            snaps_[pkg] = si;
        } else {
            snaps_.erase(pkg);
        }
    }
    static const char* kName[] = {"NotRunning", "Live", "Snapshot"};
    Logf("STATE pkg=%s state=%s disp=%d", pkg.c_str(), kName[(int)st], disp);
    if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
}

void Engine::WorkerLoop() {
    LogLine("WORKER start");
    while (!stop_) {
        MaybeRunScheduledDropCache();
        MaybeResizeData();
        Task t{TaskKind::Reconcile, ""};
        bool got = false;
        {
            std::unique_lock<std::mutex> lk(qmu_);
            const bool fastRot = rotWatchUntilMs_ && NowMs() < rotWatchUntilMs_;
            if (q_.empty()) qcv_.wait_for(lk, std::chrono::milliseconds(fastRot ? 100 : 400));
            if (!q_.empty()) {
                t = q_.front();
                q_.pop_front();
                got = true;
            }
        }
        if (got) {
            if (t.kind == TaskKind::Shutdown) break;
            try {
                Handle(t);
            } catch (const std::exception& e) {
                Logf("WORKER exception: %s", e.what());
            }
        } else {
            if (ready_ && startupDone_ && rotWatchUntilMs_) PollRotationWatch();
            if (startupDone_ && instState_ == InstanceState::Stopped && qemuPid_ == 0 &&
                NowMs() - lastAttachTryMs_ >= 5000) {
                // 外部拉起的实例（手动跑启动脚本）出现时收养：发现 pid → Running → attach
                lastAttachTryMs_ = NowMs();
                auto pids = FindQemuPids();
                if (!pids.empty()) {
                    NoteQemuPid(pids[0]);
                    instState_ = InstanceState::Running;
                    Logf("INSTANCE external detected pid=%lu (adopting)", (unsigned long)qemuPid_);
                    if (AttachAll()) instState_ = InstanceState::Ready;
                    if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
                }
            } else if (startupDone_ && qemuPid_ != 0 && !IsPidAlive(qemuPid_)) {
                // QEMU 进程没了（外部关窗/崩溃）：收尾到 Stopped，不再对死串口空转
                OnInstanceLost("qemu process exited");
            } else if (startupDone_ && !ready_ && instState_ == InstanceState::Running &&
                       NowMs() - lastAttachTryMs_ >= 10000) {
                // 实例在跑但还没连上（如开机途中）：周期重试 attach
                lastAttachTryMs_ = NowMs();
                LogLine("INSTANCE retry attach (running but not ready)");
                if (AttachAll()) instState_ = InstanceState::Ready;
            } else if (ready_ && startupDone_ && NowMs() - lastReconMs_ >= 2000) {
                // 定时对账（2s，且不在用户命令期间）
                lastReconMs_ = NowMs();
                if (Reconcile()) lastReconMs_ = NowMs();
                // 按需模式空闲自动关实例：所有受管屏都没有 Live/Snapshot 应用视为“无窗口”。
                // Always 模式与 idleTimeoutSec=0 均禁用。冷启/启动命令在飞行中不计时。
                VmConfig vc = GetVmConfig();
                if (ready_ && !stopping_ && launching_.empty() && vc.runMode == RunMode::OnDemand &&
                    vc.idleTimeoutSec > 0) {
                    bool anyWindow = false;
                    {
                        std::lock_guard<std::mutex> g(mu_);
                        for (const auto& kv : state_) {
                            if (kv.second.st != RunState::NotRunning) { anyWindow = true; break; }
                        }
                    }
                    if (anyWindow) {
                        idleSinceMs_ = 0;
                    } else {
                        if (idleSinceMs_ == 0) {
                            idleSinceMs_ = NowMs();
                            Logf("IDLE start timeout=%ds (no app windows)", vc.idleTimeoutSec);
                        } else if (NowMs() - idleSinceMs_ >= (uint64_t)vc.idleTimeoutSec * 1000) {
                            Logf("IDLE timeout reached (%ds); auto-stopping instance", vc.idleTimeoutSec);
                            idleSinceMs_ = 0;
                            StopQemu("idle-timeout", 15000);
                        }
                    }
                } else {
                    idleSinceMs_ = 0;
                }
            }
        }
    }
    LogLine("WORKER exit");
}

void Engine::Handle(const Task& t) {
    switch (t.kind) {
        case TaskKind::Startup:
            if (!Startup()) {
                LogLine("STARTUP failed");
                if (ui_) PostMessageW(ui_, WM_P0_ERROR, 0, 0);
            }
            startupDone_ = true;
            break;
        case TaskKind::Launch:
            /* §37 in-flight guard: Enqueue dedup only sees queued tasks;
             * a second click while the first launch is executing used
             * to run a whole duplicate (show-only after, but it also
             * re-activated and churned). Drop duplicates here. */
            if (!launching_.insert(t.arg).second) {
                Logf("LAUNCH duplicate dropped pkg=%s（已在启动中）", t.arg.c_str());
                break;
            }
            DoLaunch(t.arg);
            launching_.erase(t.arg);
            break;
        case TaskKind::Close:
            DoClose(t.arg, "user");
            break;
        case TaskKind::StartInstance:
            if (ready_) {
                LogLine("INSTANCE start requested but already ready");
            } else if (!EnsureInstance()) {
                LogLine("INSTANCE start failed");
                if (ui_) PostMessageW(ui_, WM_P0_ERROR, 0, 0);
            }
            if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
            break;
        case TaskKind::StopInstance:
            StopQemu("user", 15000);
            {
                std::lock_guard<std::mutex> lk(exitMu_);
                exitStopDone_ = true;
            }
            exitCv_.notify_all();
            break;
        case TaskKind::RestartInstance:
            StopQemu("restart", 15000);
            if (!EnsureInstance()) {
                LogLine("INSTANCE restart: start step failed");
                if (ui_) PostMessageW(ui_, WM_P0_ERROR, 0, 0);
            }
            if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
            break;
        case TaskKind::SetFreezeMask: {
            bool on = (t.arg == "1");
            freezeMask_ = on;
            StoreFreezeMaskSetting(on);
            bool pushed = false;
            if (ready_) pushed = ctl_.SetFreezeMask(on);
            Logf("SETTINGS freezeMask=%d persisted=1 pushed=%d", on ? 1 : 0, pushed ? 1 : 0);
            if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
            break;
        }
        case TaskKind::SetVmConfig: {
            VmConfig n;
            int mode = 0;
            if (sscanf_s(t.arg.c_str(), "%d,%d,%d,%d,%d", &n.memMb, &n.cpuCores, &mode,
                         &n.idleTimeoutSec, &n.dataMaxGb) == 5) {
                n.runMode = mode == 1 ? RunMode::Always : RunMode::OnDemand;
            } else {
                n = GetVmConfig();
            }
            n.memMb = ClampInt(n.memMb, 512, 16384);
            n.cpuCores = ClampInt(n.cpuCores, 1, 64);
            n.idleTimeoutSec = ClampInt(n.idleTimeoutSec, 0, 86400);
            n.dataMaxGb = ClampInt(n.dataMaxGb, 8, 512);
            {
                std::lock_guard<std::mutex> g(mu_);
                vmConfig_ = n;
            }
            StoreVmConfig(n);
            ApplyVmConfigAtBoot();  // 下次冷启继承新的内存/CPU
            idleSinceMs_ = 0;
            Logf("SETTINGS vm persisted memMb=%d cpuCores=%d runMode=%s idleTimeoutSec=%d dataMaxGb=%d (下次冷启生效)",
                 n.memMb, n.cpuCores, n.runMode == RunMode::Always ? "always" : "ondemand",
                 n.idleTimeoutSec, n.dataMaxGb);
            /* 切到“始终运行”且实例未起：立即拉起；切到“按需”且当前空闲：重置计时即可。 */
            if (n.runMode == RunMode::Always && !ready_ && instState_ == InstanceState::Stopped) {
                LogLine("SETTINGS runMode=always: auto-starting instance");
                if (!EnsureInstance()) LogLine("SETTINGS runMode=always: auto-start failed");
            }
            if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
            break;
        }
        case TaskKind::IdleStop:
            if (ready_ && !stopping_) StopQemu("idle-timeout-explicit", 15000);
            break;
        case TaskKind::InstallApk:
            InstallApk(t.arg);
            break;
        case TaskKind::Refresh: {
            if (!ready_) {
                // 实例没起时没有可刷的目录源；用缓存即可，不必等 agent accept 超时
                LogLine("REFRESH skipped: instance not ready (using cache)");
                if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
                break;
            }
            const bool force = (t.arg == "1");
            std::vector<CatalogApp> apps;
            std::string err;
            if (agent_.List(apps, err, 90000, force)) {
                bool changed = false;
                {
                    std::lock_guard<std::mutex> g(mu_);
                    changed = !SameCatalog(apps_, apps);
                    for (auto& a : apps) state_.emplace(a.pkg, AppRuntime{});
                    if (changed) apps_ = apps;
                }
                if (changed) {
                    for (auto& a : apps) CatalogStore::WriteIcons(a.pkg, a.iconPng);
                    CatalogStore::Save(apps);
                }
                Logf("REFRESH ok apps=%zu changed=%d force=%d", apps.size(), changed ? 1 : 0,
                     force ? 1 : 0);
            } else {
                Logf("REFRESH failed err=%s", err.c_str());
            }
            if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
            break;
        }
        case TaskKind::Reconcile:
            Reconcile();
            break;
        default:
            break;
    }
}

// ---------------- 启动编排 ----------------
bool Engine::SpawnLauncher() {
    std::wstring script = ResolveLaunchScript();
    if (!FileExists(script)) {
        Logf("COLD launcher missing %s", WideToUtf8(script).c_str());
        std::lock_guard<std::mutex> g(mu_);
        lastError_ = L"找不到冷启脚本：" + script;
        return false;
    }
    std::wstring cmd = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + script + L"\"";
    /* 启动脚本输出重定向到 logs\launcher-out.txt：以前无重定向，冷启失败时
     * 脚本报错直接丢失（无从诊断）；文件每次拉起覆盖为最新一次的输出。 */
    EnsureDir(LogDir());
    std::wstring outPath = LogDir() + L"\\launcher-out.txt";
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE outH = CreateFileW(outPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    std::wstring errPath = LogDir() + L"\\launcher-err.txt";
    HANDLE errH = CreateFileW(errPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    Logf("COLD spawn %s (out=%s)", WideToUtf8(cmd).c_str(), WideToUtf8(outPath).c_str());
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW | (outH ? STARTF_USESTDHANDLES : 0u);
    si.wShowWindow = SW_HIDE;
    if (outH) {
        si.hStdOutput = outH;
        si.hStdError = errH ? errH : outH;
        si.hStdInput = INVALID_HANDLE_VALUE;
    }
    PROCESS_INFORMATION pi{};
    std::wstring mut;
    mut.resize(cmd.size() + 1);
    memcpy(mut.data(), cmd.c_str(), (cmd.size() + 1) * sizeof(wchar_t));
    /* 冷启期间提前显示目标应用窗口的数据（QEMU 读 P0_LOADING_* 建窗）：
     * 遮罩 + 图标 + “正在启动中...”滚动条，真实画面揭示时再切换。 */
    if (!coldLoadingPkg_.empty()) {
        SetEnvironmentVariableW(L"P0_LOADING_PKG", Utf8ToWide(coldLoadingPkg_).c_str());
        SetEnvironmentVariableW(L"P0_LOADING_TITLE", Utf8ToWide(TitleOf(coldLoadingPkg_)).c_str());
        SetEnvironmentVariableW(L"P0_LOADING_ICON", IcoOf(coldLoadingPkg_).c_str());
    } else {
        SetEnvironmentVariableW(L"P0_LOADING_PKG", nullptr);
        SetEnvironmentVariableW(L"P0_LOADING_TITLE", nullptr);
        SetEnvironmentVariableW(L"P0_LOADING_ICON", nullptr);
    }
    /* Tell the launcher/run scripts that p0mgr owns serial 7002: they must not
     * start wifi-prep.ps1 (p0mgr performs WiFi prep over its own serial link). */
    SetEnvironmentVariableW(L"P0_MANAGED_BY_P0MGR", L"1");
    BOOL ok = CreateProcessW(nullptr, mut.data(), nullptr, nullptr, outH ? TRUE : FALSE, CREATE_NO_WINDOW, nullptr,
                             nullptr, &si, &pi);
    if (outH) CloseHandle(outH);
    if (errH) CloseHandle(errH);
    SetEnvironmentVariableW(L"P0_MANAGED_BY_P0MGR", nullptr);
    if (!coldLoadingPkg_.empty()) {
        /* 只给本次 QEMU 继承，随后清掉避免影响其它子进程。 */
        SetEnvironmentVariableW(L"P0_LOADING_PKG", nullptr);
        SetEnvironmentVariableW(L"P0_LOADING_TITLE", nullptr);
        SetEnvironmentVariableW(L"P0_LOADING_ICON", nullptr);
    }
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        Logf("COLD spawn pid=%lu", (unsigned long)pi.dwProcessId);
        return true;
    }
    Logf("COLD spawn failed err=%lu", (unsigned long)GetLastError());
    std::lock_guard<std::mutex> g(mu_);
    lastError_ = L"冷启脚本拉起失败（CreateProcess 错误）。";
    return false;
}

bool Engine::ColdBoot() {
    if (!SpawnLauncher()) return false;
    int port = EnvInt("P0MGR_SERIAL_PORT", 7002);
    int bootTimeout = EnvInt("P0MGR_BOOT_TIMEOUT_SEC", 240);
    uint64_t t0 = NowMs();
    /* Connect p0ctl early (the named pipe is up as soon as QEMU creates its
     * windows, long before guest boot completes) so apps opened during boot
     * can get their own loading windows via LOADING_APP. */
    if (!ctl_.alive()) {
        std::wstring pipe = Utf8ToWide(EnvStr("P0MGR_CTL_PIPE", "\\\\.\\pipe\\p0ctl"));
        uint64_t ct0 = NowMs();
        while (!ctl_.alive() && NowMs() - ct0 < 20000 && !stop_ && !abortBoot_) {
            if (ctl_.Connect(pipe, 1500)) break;
            Sleep(300);
        }
        Logf("COLD ctl early connect=%d", ctl_.alive() ? 1 : 0);
    }
    DrainPendingLoading();
    if (!serial_.Connect(port, bootTimeout * 1000)) {
        std::lock_guard<std::mutex> g(mu_);
        lastError_ = L"串口 7002 连接失败：VM 未就绪。";
        return false;
    }
    /* Do not write to the serial port before the guest console shell is up:
     * GSI's gsi_console starts late (~18-27s guest time); early input breaks
     * the console input channel so every later getprop times out (observed
     * on ARM GSI: p0mgr sent at ~1.5s, guest booted fine but all serial
     * commands got no reply). Wait for the "console:/ $" prompt first. */
    {
        bool promptSeen = serial_.WaitForConsole(bootTimeout > 0 ? bootTimeout * 1000 : 60000);
        Logf("COLD serial console prompt seen=%d", promptSeen ? 1 : 0);
    }
    uint64_t nextBootCheck = 0;
    while (NowMs() - t0 < (uint64_t)bootTimeout * 1000) {
        if (qemuPid_ == 0) {
            auto pids = FindQemuPids();
            if (!pids.empty()) NoteQemuPid(pids[0]);
        }
        DrainPendingLoading();
        if (NowMs() >= nextBootCheck) {
            std::string bv = serial_.Run("getprop sys.boot_completed", 15000, true, 600,
                                         [this] { DrainPendingLoading(); });
            if (Trim(bv) == "1") {
                DrainPendingLoading();
                Logf("COLD boot_completed after %.1fs", (double)(NowMs() - t0) / 1000.0);
                return true;
            }
            nextBootCheck = NowMs() + 1500;
        }
        if (stop_ || abortBoot_) return false;
        Sleep(80);
    }
    Logf("COLD boot timeout %.1fs", (double)(NowMs() - t0) / 1000.0);
    std::lock_guard<std::mutex> g(mu_);
    lastError_ = L"等待 sys.boot_completed 超时（240s）。";
    return false;
}

bool Engine::Startup() {
    // 本体冷启不拉实例：QEMU 没在跑就闲置（缓存目录照常画），等快捷方式/GUI 打开应用
    // 或“启动实例”按钮触发 EnsureInstance。P0MGR_FORCE_COLD 已弃用（仅记录）。
    bool forceAttach = EnvFlag("P0MGR_FORCE_ATTACH");
    bool forceColdIgnored = EnvFlag("P0MGR_FORCE_COLD");
    auto pids = FindQemuPids();
    if (!pids.empty()) NoteQemuPid(pids[0]);
    Logf("STARTUP qemuPids=%zu forceAttach=%d forceColdIgnored=%d", pids.size(), forceAttach ? 1 : 0,
         forceColdIgnored ? 1 : 0);
    if (forceAttach || !pids.empty()) {
        instState_ = InstanceState::Running;
        lastAttachTryMs_ = NowMs();
        if (AttachAll()) {
            instState_ = InstanceState::Ready;
            return true;
        }
        if (forceAttach) return false;  // 测试/强制 attach 失败仍按旧语义报错
        // 实例在跑但没连上：不弹窗死等，worker 会周期重试 attach；GUI 保持可用
        LogLine("STARTUP attach failed (instance running); will retry in background");
        std::lock_guard<std::mutex> g(mu_);
        lastError_.clear();  // 不弹模态错误（attach 的具体原因已进日志）
        return true;
    }
    instState_ = InstanceState::Stopped;
    if (vmConfig_.runMode == RunMode::Always) {
        LogLine("STARTUP runMode=always: auto-starting instance");
        if (!EnsureInstance()) {
            LogLine("STARTUP runMode=always: auto-start failed (GUI stays usable)");
            {
                std::lock_guard<std::mutex> g(mu_);
                lastError_.clear();  // 不弹模态错误，详情进日志
            }
        }
        if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
        return true;  // 自启失败不视为启动任务失败（保留 GUI 可操作）
    }
    LogLine("STARTUP idle: no qemu instance (not spawning; launch an app or press Start)");
    if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
    return true;
}

bool Engine::EnsureInstance(const std::string& loadingPkg) {
    if (ready_) return true;
    auto pids = FindQemuPids();
    if (!pids.empty()) NoteQemuPid(pids[0]);
    if (qemuPid_ != 0 && IsPidAlive(qemuPid_)) {
        instState_ = InstanceState::Running;
        lastAttachTryMs_ = NowMs();
        Logf("INSTANCE attach existing pid=%lu", (unsigned long)qemuPid_);
        if (AttachAll()) {
            instState_ = InstanceState::Ready;
            return true;
        }
        {
            std::lock_guard<std::mutex> g(mu_);
            if (lastError_.empty()) lastError_ = L"实例已在运行但连接失败，详见日志。";
        }
        return false;
    }
    instState_ = InstanceState::Starting;
    qemuPid_ = 0;
    instSinceMs_ = 0;
    abortBoot_ = false;
    coldLoadingPkg_ = loadingPkg;
    if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
    LogLine("INSTANCE cold boot (launch requested)");
    bool coldOk = ColdBoot();
    coldLoadingPkg_.clear();
    if (!coldOk) {
        instState_ = (qemuPid_ != 0 && IsPidAlive(qemuPid_)) ? InstanceState::Running : InstanceState::Stopped;
        if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
        return false;
    }
    instState_ = InstanceState::Running;
    lastAttachTryMs_ = NowMs();
    if (!AttachAll()) {
        if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
        return false;
    }
    instState_ = InstanceState::Ready;
    return true;
}

void Engine::DrainPendingLoading() {
    if (!ctl_.alive()) return;
    for (;;) {
        std::string pkg;
        {
            std::lock_guard<std::mutex> g(pendingLoadingMu_);
            if (pendingLoading_.empty()) return;
            pkg = pendingLoading_.front();
        }
        std::string title = TitleOf(pkg);
        if (title.empty()) title = pkg;
        if (!ctl_.LoadingApp(pkg, title, WideToUtf8(IcoOf(pkg)))) {
            Logf("LOADING_APP failed pkg=%s（稍后重试）", pkg.c_str());
            return;
        }
        Logf("LOADING_APP sent pkg=%s", pkg.c_str());
        {
            std::lock_guard<std::mutex> g(pendingLoadingMu_);
            if (!pendingLoading_.empty()) pendingLoading_.erase(pendingLoading_.begin());
        }
    }
}

void Engine::InstallApk(const std::string& pathUtf8) {
    auto notify = [&]() {
        if (ui_) PostMessageW(ui_, WM_P0_INSTALL, 0, 0);
    };
    auto appendLog = [&](const std::string& line) {
        std::lock_guard<std::mutex> g(mu_);
        if (!install_.output.empty() && install_.output.back() != '\n') install_.output += '\n';
        install_.output += line + "\n";
    };
    auto setStatus = [&](const std::string& status) {
        {
            std::lock_guard<std::mutex> g(mu_);
            install_.statusLine = status;
        }
        notify();
    };
    auto failDetail = [&](const std::string& msg) {
        Logf("INSTALL failed: %s", msg.c_str());
        {
            std::lock_guard<std::mutex> g(mu_);
            if (!install_.output.empty() && install_.output.back() != '\n') install_.output += '\n';
            if (!msg.empty()) install_.output += "\n" + msg + "\n";
            install_.state = InstallState::Failed;
            install_.success = false;
            install_.progress = 1.0f;
            install_.statusLine = "安装失败";
        }
        notify();
    };
    auto fail = [&](const std::wstring& msg) { failDetail(WideToUtf8(msg)); };

    std::wstring wpath = Utf8ToWide(pathUtf8);
    Logf("INSTALL start path=%ls", wpath.c_str());
    {
        std::lock_guard<std::mutex> g(mu_);
        if (install_.state != InstallState::Running || install_.apkPath != pathUtf8) {
            install_ = InstallSnapshot{};
            install_.state = InstallState::Running;
            install_.apkPath = pathUtf8;
            install_.progress = -1.0f;
            install_.statusLine = "正在准备安装…";
            install_.output = "正在准备安装…\nAPK：" + pathUtf8 + "\n";
        }
    }
    notify();

    FILE* fp = nullptr;
    if (_wfopen_s(&fp, wpath.c_str(), L"rb") != 0 || !fp) {
        fail(L"无法打开 APK 文件：" + wpath);
        return;
    }
    _fseeki64(fp, 0, SEEK_END);
    long long fsize = _ftelli64(fp);
    _fseeki64(fp, 0, SEEK_SET);
    if (fsize <= 0) {
        fclose(fp);
        fail(L"APK 文件为空或不可读：" + wpath);
        return;
    }
    {
        std::lock_guard<std::mutex> g(mu_);
        install_.apkSize = fsize;
        install_.output += "文件大小：" + std::to_string(fsize) + " 字节\n";
    }
    notify();
    appendLog("正在检查实例状态…");
    setStatus("正在检查实例状态…");
    if (!EnsureInstance()) {
        fclose(fp);
        fail(L"实例未就绪，无法安装 APK。");
        return;
    }
    if (!ready_) {
        fclose(fp);
        fail(L"实例未连接，无法安装 APK。");
        return;
    }
    if (!serial_.alive()) {
        fclose(fp);
        fail(L"串口不可用，无法安装 APK。");
        return;
    }

    const int port = 18090;
    const std::string gpath = "/data/local/tmp/p0install.apk";
    NetInit();
    SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (srv == INVALID_SOCKET) {
        fclose(fp);
        fail(L"创建本地 TCP 监听失败（APK 传输）。");
        return;
    }
    BOOL reuse = TRUE;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((u_short)port);
    if (bind(srv, (sockaddr*)&addr, sizeof(addr)) != 0 || listen(srv, 1) != 0) {
        closesocket(srv);
        fclose(fp);
        fail(L"绑定本地 TCP 端口 18090 失败（APK 传输）。");
        return;
    }
    std::atomic<bool> transferDone{false};
    std::atomic<bool> transferOk{false};
    std::atomic<long long> sentBytes{0};
    std::thread xfer([&] {
        uint64_t deadline = NowMs() + 120000;
        SOCKET c = INVALID_SOCKET;
        while (!transferDone.load() && NowMs() < deadline) {
            fd_set rd;
            FD_ZERO(&rd);
            FD_SET(srv, &rd);
            timeval tv{0, 200000};
            int n = select(0, &rd, nullptr, nullptr, &tv);
            if (n > 0 && FD_ISSET(srv, &rd)) {
                c = accept(srv, nullptr, nullptr);
                break;
            }
        }
        if (c == INVALID_SOCKET) return;
        std::vector<char> buf(64 * 1024);
        long long total = 0;
        bool ok = true;
        for (;;) {
            size_t got = fread(buf.data(), 1, buf.size(), fp);
            if (got == 0) break;
            if (!SendAll(c, buf.data(), got)) {
                ok = false;
                break;
            }
            total += (long long)got;
            sentBytes.store(total);
        }
        shutdown(c, SD_SEND);
        char drain[1024];
        DWORD tvMs = 3000;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tvMs, sizeof(tvMs));
        while (recv(c, drain, sizeof(drain), 0) > 0) {
        }
        closesocket(c);
        transferOk.store(ok && total == fsize);
        Logf("INSTALL transfer sent=%lld/%lld ok=%d", total, fsize, transferOk.load() ? 1 : 0);
    });
    std::atomic<bool> monitorStop{false};
    std::thread mon([&] {
        while (!monitorStop.load()) {
            Sleep(100);
            long long s = sentBytes.load();
            float p = fsize > 0 ? (float)((double)s / (double)fsize) : 0.0f;
            if (p > 1.0f) p = 1.0f;
            int pct = (int)(p * 100.0f + 0.5f);
            {
                std::lock_guard<std::mutex> g(mu_);
                if (install_.state == InstallState::Running) {
                    install_.sentBytes = s;
                    install_.progress = p;
                    install_.statusLine = "正在推送 APK 到设备… " + std::to_string(pct) + "%";
                }
            }
            notify();
            if (transferDone.load()) break;
        }
    });
    {
        std::lock_guard<std::mutex> g(mu_);
        install_.progress = 0.0f;
        install_.statusLine = "正在推送 APK 到设备… 0%";
    }
    appendLog("正在推送 APK 到设备…");
    notify();

    std::string ncCmd = "rm -f " + gpath + "; nc 10.0.2.2 " + std::to_string(port) + " > " + gpath;
    std::string ncOut = serial_.Run(ncCmd, 180000, false, 0);
    transferDone.store(true);
    if (xfer.joinable()) xfer.join();
    monitorStop.store(true);
    if (mon.joinable()) mon.join();
    closesocket(srv);
    fclose(fp);
    if (!transferOk.load()) {
        Logf("INSTALL nc out=[%s]", ncOut.c_str());
        fail(L"APK 传输到设备失败（本地监听 18090 / guest nc）。");
        return;
    }
    appendLog("APK 已推送到设备（" + std::to_string(fsize) + " 字节）");
    std::string sizeOut = serial_.Run("wc -c < " + gpath, 30000, true, 0);
    long long guestSize = -1;
    {
        std::string digits;
        for (char ch : sizeOut) {
            if (ch >= '0' && ch <= '9') digits.push_back(ch);
            else if (!digits.empty()) break;
        }
        if (!digits.empty()) guestSize = _strtoi64(digits.c_str(), nullptr, 10);
    }
    if (guestSize != fsize) {
        fail(L"APK 推送后大小不一致（host " + std::to_wstring(fsize) + L" / guest " +
             std::to_wstring(guestSize) + L"）。");
        return;
    }
    Logf("INSTALL pushed %s bytes=%lld", gpath.c_str(), fsize);
    appendLog("正在执行 pm install…");
    setStatus("正在安装 APK…");
    {
        std::lock_guard<std::mutex> g(mu_);
        install_.progress = -1.0f;  // 滚动加载条
    }
    notify();
    std::string pmOut = serial_.Run(
        "pm install -r " + gpath + " </dev/null >/data/local/tmp/p0_pm.log 2>&1; cat /data/local/tmp/p0_pm.log",
        180000, false, 300);
    Logf("INSTALL pm out=[%s]", pmOut.c_str());
    if (!IsPmInstallSuccess(pmOut)) {
        std::string msg = FormatPmInstallFailure(pmOut);
        Logf("INSTALL error detail=[%s]", msg.c_str());
        serial_.Run("rm -f " + gpath + " /data/local/tmp/p0_pm.log", 15000, false, 0);
        failDetail(msg);
        return;
    }
    serial_.Run("rm -f " + gpath + " /data/local/tmp/p0_pm.log", 15000, false, 0);
    {
        std::string detail = ExtractPmInstallOutput(pmOut);
        if (detail.empty()) detail = "Success";
        std::lock_guard<std::mutex> g(mu_);
        if (!install_.output.empty() && install_.output.back() != '\n') install_.output += '\n';
        install_.output += "\n系统返回：\n" + detail + "\n";
        install_.state = InstallState::Success;
        install_.success = true;
        install_.progress = 1.0f;
        install_.statusLine = "安装成功";
    }
    Logf("INSTALL success");
    notify();
    PostRefreshCatalog(true);
}

// QMP 优雅关机（qemu 命令行 -qmp tcp:127.0.0.1:14466）；失败返回 false 供上层回退强杀
static bool QmpQuit(int port) {
    NetInit();
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    DWORD tv = 2000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port);
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    bool ok = false;
    auto readLine = [&s]() -> std::string {
        std::string out;
        char buf[1024];
        while (out.find('\n') == std::string::npos) {
            int r = recv(s, buf, (int)sizeof(buf), 0);
            if (r <= 0) break;
            out.append(buf, (size_t)r);
            if (out.size() > 65536) break;
        }
        return out;
    };
    if (connect(s, (sockaddr*)&addr, sizeof(addr)) == 0) {
        std::string greet = readLine();
        const char* caps = "{\"execute\":\"qmp_capabilities\"}\r\n";
        const char* quit = "{\"execute\":\"quit\"}\r\n";
        if (greet.find("QMP") != std::string::npos && SendAll(s, caps, (int)strlen(caps))) {
            (void)readLine();
            ok = SendAll(s, quit, (int)strlen(quit));
        }
    }
    closesocket(s);
    return ok;
}

void Engine::StopQemu(const char* reason, int graceMs) {
    CancelDropCache("instance-stop");
    dataResizePending_ = false;
    Logf("INSTANCE stop requested reason=%s pid=%lu grace=%dms", reason, (unsigned long)qemuPid_, graceMs);
    auto pids = FindQemuPids();
    if (qemuPid_ == 0 && !pids.empty()) NoteQemuPid(pids[0]);
    DWORD pid = qemuPid_;
    if (pid != 0 && IsPidAlive(pid)) {
        /* task 3: graceful first -- ask Android to power off cleanly via the
         * serial console (init stops services, syncs, unmounts, then QEMU
         * exits on guest poweroff). Only if that does not stop QEMU within
         * graceMs fall back to QMP quit, then to TerminateProcess. */
        bool cmdSent = false;
        if (serial_.alive()) {
            serial_.PowerOff();
            cmdSent = true;
            Logf("INSTANCE guest poweroff cmd sent (%s reboot -p) pid=%lu", SuPrefix().c_str(), (unsigned long)pid);
        } else {
            LogLine("INSTANCE serial not connected; skip guest poweroff cmd");
        }
        uint64_t t0 = NowMs();
        while (IsPidAlive(pid) && NowMs() - t0 < (uint64_t)(cmdSent ? graceMs : 0)) Sleep(200);
        if (IsPidAlive(pid)) {
            Logf("INSTANCE guest poweroff did not exit in %dms; fallback QMP quit", graceMs);
            int qmpPort = EnvInt("P0MGR_QMP_PORT", 14466);
            bool graceful = QmpQuit(qmpPort);
            Logf("INSTANCE QMP quit sent=%d port=%d", graceful ? 1 : 0, qmpPort);
            t0 = NowMs();
            while (IsPidAlive(pid) && NowMs() - t0 < 5000) Sleep(200);
        }
        if (IsPidAlive(pid)) {
            LogLine("INSTANCE QMP did not exit in 5s; terminating process");
            HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
            if (h) {
                TerminateProcess(h, 1);
                WaitForSingleObject(h, 5000);
                CloseHandle(h);
            }
        }
    }
    if (qemuPid_ != 0 && IsPidAlive(qemuPid_)) {
        // 仍没死（权限等）：留在 Running，下次可再停；不谎报已停
        Logf("INSTANCE stop FAILED pid=%lu still alive", (unsigned long)qemuPid_);
        stopping_ = false;
        {
            std::lock_guard<std::mutex> g(mu_);
            lastError_ = L"停止实例失败：QEMU 进程仍在运行。";
        }
        if (ui_) PostMessageW(ui_, WM_P0_ERROR, 0, 0);
        return;
    }
    LogLine("INSTANCE stopped");
    CloseLinks();
    ready_ = false;
    instState_ = InstanceState::Stopped;
    qemuPid_ = 0;
    instSinceMs_ = 0;
    stopping_ = false;
    ClearAppStates();
    if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
}

void Engine::KillQemuNow() {
    auto pids = FindQemuPids();
    for (DWORD pid : pids) {
        HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
        if (!h) continue;
        TerminateProcess(h, 1);
        WaitForSingleObject(h, 3000);
        CloseHandle(h);
        Logf("INSTANCE force terminated pid=%lu", (unsigned long)pid);
    }
}

void Engine::ShutdownForHostExit(int timeoutMs) {
    if (!worker_.joinable()) return;
    if (!ready_ && qemuPid_ == 0 && FindQemuPids().empty()) {
        LogLine("HOST_EXIT no running instance");
        return;
    }
    Logf("HOST_EXIT graceful stop begin timeout=%dms ready=%d state=%d", timeoutMs, ready_ ? 1 : 0,
         (int)instState_);
    abortBoot_ = true; /* unblock a cold-boot wait so the stop task can run */
    std::unique_lock<std::mutex> lk(exitMu_);
    exitStopDone_ = false;
    {
        std::lock_guard<std::mutex> g(qmu_);
        q_.push_front(Task{TaskKind::StopInstance, ""});
    }
    qcv_.notify_all();
    bool done = exitCv_.wait_for(lk, std::chrono::milliseconds(timeoutMs), [this] { return exitStopDone_; });
    lk.unlock();
    if (done) {
        LogLine("HOST_EXIT graceful stop finished");
        return;
    }
    Logf("HOST_EXIT graceful stop timeout after %dms; force terminating qemu", timeoutMs);
    KillQemuNow();
}

bool Engine::AttachAll() {
    int serialPort = EnvInt("P0MGR_SERIAL_PORT", 7002);
    if (IsM1ConsoleRunning(serialPort)) {
        LogLine("ATTACH abort: m1-console.py holds serial");
        std::lock_guard<std::mutex> g(mu_);
        lastError_ = L"检测到 m1-console.py 正在占用串口 " + std::to_wstring(serialPort) +
                     L"。\n管理器运行期必须是串口唯一客户端，请先停止该脚本再重试（管理器不会强杀它）。";
        return false;
    }
    std::wstring pipe = Utf8ToWide(EnvStr("P0MGR_CTL_PIPE", "\\\\.\\pipe\\p0ctl"));
    bool ctlOk = ctl_.alive();  /* ColdBoot may have connected early for loading windows */
    uint64_t t0 = NowMs();
    while (!ctlOk && NowMs() - t0 < 30000) {
        if (ctl_.Connect(pipe, 1500)) {
            ctlOk = true;
            break;
        }
        if (stop_) return false;
        Sleep(500);
    }
    if (!ctlOk) {
        Logf("ATTACH abort: p0ctl pipe unavailable %s", WideToUtf8(pipe).c_str());
        std::lock_guard<std::mutex> g(mu_);
        lastError_ = L"无法连接 p0ctl 管道：QEMU 侧管道服务未就绪（TK-C 未合入或实例未启动）。";
        return false;
    }
    /* task 1: push the freeze presentation mode before any window work so
     * QEMU and the manager agree from the first freeze on. Best-effort:
     * an old QEMU without SET_FREEZE_MASK just logs ok=0. */
    Logf("ATTACH freezeMask=%d push=%d", freezeMask_ ? 1 : 0, ctl_.SetFreezeMask(freezeMask_) ? 1 : 0);
    /* task 2: shield guest disp0 (status bar/taskbar screen) in QEMU too:
     * slot0 rejects SET_APP and stays hidden. */
    Logf("ATTACH mainShield push=%d", ctl_.SetMainShield(true) ? 1 : 0);
    ctl_.SetCloseReqHandler([this](int disp, const std::string& pkgIn) {
        std::string pkg = pkgIn;
        if (pkg.empty()) {
            std::lock_guard<std::mutex> g(mu_);
            auto it = owner_.find(disp);
            if (it != owner_.end()) pkg = it->second;
        }
        if (!pkg.empty()) {
            Logf("EVENT CLOSE_REQ disp=%d pkg=%s", disp, pkg.c_str());
            PostClose(pkg);
        } else {
            Logf("EVENT CLOSE_REQ disp=%d (no app)", disp);
        }
    });
    ctl_.SetSnapshotClickHandler([this](int disp, const std::string& pkgIn) {
        /* User clicked / foregrounded a frozen app window: thaw it via the
         * normal launch path (rebinds live in its own frame). */
        std::string pkg = pkgIn;
        if (pkg.empty()) {
            std::lock_guard<std::mutex> g(mu_);
            auto it = owner_.find(disp);
            if (it != owner_.end()) pkg = it->second;
        }
        if (!pkg.empty()) {
            Logf("EVENT SNAPSHOT_CLICK disp=%d pkg=%s", disp, pkg.c_str());
            PostLaunch(pkg);
        } else {
            Logf("EVENT SNAPSHOT_CLICK disp=%d (no app)", disp);
        }
    });

    std::vector<CtlWindow> wins;
    if (!ctl_.Enum(wins)) {
        std::lock_guard<std::mutex> g(mu_);
        lastError_ = L"ENUM 失败：无法枚举 QEMU 池窗。";
        return false;
    }
    {
        std::lock_guard<std::mutex> g(mu_);
        wins_ = wins;
    }
    Logf("ATTACH ENUM windows=%zu", wins.size());

    if (!serial_.Connect(serialPort, 30000)) {
        std::lock_guard<std::mutex> g(mu_);
        lastError_ = L"串口 7002 连接失败（实例未起或串口 socket 未开）。";
        return false;
    }
    if (!serial_.Probe()) {
        std::lock_guard<std::mutex> g(mu_);
        lastError_ =
            L"串口探针失败：命令语义不完整。\n常见原因：m1-console.py 或其它进程已占用 7002（管理器运行期须独占）。";
        return false;
    }
    /* §43: raise guest console baud 38400 -> 115200 (16550 max). Every
     * serial Run round-trips ~600 chars over this wire (typed command +
     * tty echo + output + marker); at 38400 that alone is ~150ms and
     * sits on the am-start/WaitTop critical path. The socket side is
     * baud-agnostic. Best-effort: probe already validated semantics. */
    serial_.Run("stty -F /dev/ttyS0 115200", 10000, false, 0);
    Logf("ATTACH serial baud -> 115200");
    /* WiFi prep (ported from api36/wifi-prep.ps1): p0mgr is the sole client
     * of serial 7002, so the standalone script is skipped when p0mgr manages
     * the instance. Stop the vendor dhcpclient (which takes a no-gateway
     * lease), let framework Wifi connect AndroidWifi, then add the fallback
     * default route. Best-effort; do not fail attach if WiFi is unavailable. */
    {
        const std::string su = SuPrefix();
        const std::string wifiCmd = su +
            " sh -c \"exec 0</dev/null 2>&1; echo 1 > /proc/sys/kernel/printk; "
            "setprop ctl.stop dhcpclient_wifi; "
            "cmd wifi connect-network AndroidWifi open 2>&1 | head -2\"";
        for (int i = 0; i < 2; ++i) {
            std::string r = serial_.Run(wifiCmd, 20000, false, 0);
            Logf("ATTACH wifi round%d out=[%s]", i, r.c_str());
            Sleep(500);
        }
        const std::string routeCmd = su +
            " sh -c \"exec 0</dev/null 2>&1; ip route add default via 10.0.2.2 dev wlan0 2>/dev/null; "
            "ip route | head -3\"";
        std::string rr = serial_.Run(routeCmd, 15000, false, 0);
        Logf("ATTACH wifi route out=[%s]", rr.c_str());
        Sleep(800);
    }
    /* §44 Scheme A: deploy/reuse the resident guest helper (app_process
     * in the zygote namespace) so am-start / top queries leave the serial
     * console. Best-effort: any failure keeps the serial paths below. */
    helperUsable_ = helper_.Deploy(serial_);
    Logf("ATTACH amhelper usable=%d", helperUsable_ ? 1 : 0);
    // HIDE 全池窗（隐藏启动基线）
    for (const auto& w : wins) ctl_.Hide(w.dispGuest);
    Logf("ATTACH hid %zu pool windows", wins.size());

    std::vector<CatalogApp> apps;
    std::string err;
    if (agent_.List(apps, err)) {
        bool changed = false;
        {
            std::lock_guard<std::mutex> g(mu_);
            changed = !SameCatalog(apps_, apps);
            for (auto& a : apps) state_.emplace(a.pkg, AppRuntime{});
            if (changed) apps_ = apps;
        }
        if (changed) {
            for (auto& a : apps) CatalogStore::WriteIcons(a.pkg, a.iconPng);
            CatalogStore::Save(apps);
        }
        Logf("ATTACH catalog apps=%zu changed=%d", apps.size(), changed ? 1 : 0);
    } else {
        Logf("ATTACH agent LIST failed err=%s（先用缓存）", err.c_str());
        std::lock_guard<std::mutex> g(mu_);
        lastError_ = L"目录服务 LIST 失败：" + Utf8ToWide(err) + L"\n已使用本地缓存目录。";
    }
    DrainPendingLoading();
    {
        std::lock_guard<std::mutex> g(pendingLoadingMu_);
        pendingLoading_.clear();
    }
    dataResizePending_ = true;
    dataResizeAttempts_ = 0;
    dataResizeNextMs_ = 0;
    ready_ = true;
    Logf("GUI_READY apps=%zu", Apps().size());
    if (ui_) PostMessageW(ui_, WM_P0_READY, 0, 0);
    return true;
}

// ---------------- 生命周期 ----------------
int Engine::PickFreeScreen() {
    std::lock_guard<std::mutex> g(mu_);
    for (int i = 0; i < 3; ++i) {
        int idx = (rr_ + i) % 3;
        int disp = kScreens[idx];
        auto it = owner_.find(disp);
        bool free = (it == owner_.end()) || (state_[it->second].st == RunState::NotRunning);
        if (free) {
            rr_ = (idx + 1) % 3;
            return disp;
        }
    }
    return -1;
}

std::string Engine::PickLruVictim(const std::string& exclude) {
    std::lock_guard<std::mutex> g(mu_);
    std::string best;
    uint64_t bestT = UINT64_MAX;
    for (const auto& kv : owner_) {
        const std::string& pkg = kv.second;
        if (pkg == exclude) continue;
        auto st = state_.find(pkg);
        if (st == state_.end() || st->second.st != RunState::Live) continue;
        auto lt = lru_.find(kv.first);
        uint64_t t = lt == lru_.end() ? 0 : lt->second;
        if (t < bestT) {
            bestT = t;
            best = pkg;
        }
    }
    return best;
}

void Engine::ActivateApp(const std::string& pkg) {
    /* Foreground the app's OWN frame (per-app windows, lifecycle v2).
     * Refresh ENUM first: a just-created frame is not in wins_ yet. */
    std::vector<CtlWindow> wins;
    std::vector<CtlApp> apps;
    if (!ctl_.Enum(wins, 15000, &apps)) return;
    {
        std::lock_guard<std::mutex> g(mu_);
        wins_ = wins;
    }
    for (const auto& a : apps) {
        if (a.pkg == pkg && a.hwnd) {
            HWND hwnd = (HWND)(uintptr_t)a.hwnd;
            if (IsWindow(hwnd)) {
                if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
                SetForegroundWindow(hwnd);
            }
            break;
        }
    }
}

/* Phase 1 D: after a user-initiated close's force-stop has completed, wait
 * 15s with debounce. Another user close inside the window resets the 15s;
 * once the last close has been quiet for 15s, run guest drop_caches once. */
void Engine::ScheduleDropCache(const std::string& pkg) {
    if (EnvStr("P0MGR_DROPCACHE", "1") == "0") {
        Logf("DROPCACHE disabled pkg=%s", pkg.c_str());
        return;
    }
    bool resetting = dropCacheDueMs_ != 0;
    int delayMs = EnvInt("P0MGR_DROPCACHE_DELAY_MS", 15000);
    if (delayMs < 0) delayMs = 0;
    dropCacheDueMs_ = NowMs() + (uint64_t)delayMs;
    Logf("DROPCACHE %s pkg=%s delay_ms=%d (force-stop done)",
         resetting ? "reset" : "arm", pkg.c_str(), delayMs);
}

void Engine::CancelDropCache(const char* reason) {
    if (dropCacheDueMs_) {
        dropCacheDueMs_ = 0;
        Logf("DROPCACHE cancel reason=%s", reason);
    }
}

void Engine::RunDropCache() {
    uint64_t t0 = NowMs();
    std::string cmd = SuPrefix() +
        " sh -c \"echo 1 > /proc/sys/vm/drop_caches && echo __P0_DROP_OK__\"";
    std::string out = serial_.Run(cmd, 15000, false, 0);
    bool ok = out.find("__P0_DROP_OK__") != std::string::npos;
    Logf("DROPCACHE run ok=%d elapsed_ms=%llu out=[%s]", ok ? 1 : 0,
         (unsigned long long)(NowMs() - t0), out.c_str());
}

void Engine::MaybeRunScheduledDropCache() {
    if (!dropCacheDueMs_ || NowMs() < dropCacheDueMs_) return;
    dropCacheDueMs_ = 0;
    if (!ready_ || stopping_ || !serial_.alive()) {
        Logf("DROPCACHE skip ready=%d stopping=%d serial=%d", ready_ ? 1 : 0,
             stopping_ ? 1 : 0, serial_.alive() ? 1 : 0);
        return;
    }
    RunDropCache();
}

/* Scheme 1 guest-side one-shot ext4 grow: after sys.boot_completed=1, resolve
 * the currently mounted /data block device dynamically (dm-default-key name is
 * not stable) and run online resize2fs. Idempotent: resize2fs is a fast no-op
 * when the filesystem already fills the device. */
void Engine::MaybeResizeData() {
    if (!dataResizePending_ || !ready_ || stopping_) return;
    if (NowMs() < dataResizeNextMs_) return;
    std::string bv = serial_.Run("getprop sys.boot_completed", 8000, false, 0);
    if (Trim(bv) != "1") {
        dataResizeNextMs_ = NowMs() + 3000;
        return;
    }
    dataResizePending_ = false;
    uint64_t t0 = NowMs();
    std::string cmd = SuPrefix() +
        " sh -c 'T=/data/local/tmp/p0e2fs; R=\"resize2fs\"; "
        "if [ -x $T/ld-linux-x86-64.so.2 ] && [ -x $T/resize2fs ]; then "
        "R=\"$T/ld-linux-x86-64.so.2 --library-path $T $T/resize2fs\"; "
        "elif [ -x $T/ld-linux-aarch64.so.1 ] && [ -x $T/resize2fs ]; then "
        "R=\"$T/ld-linux-aarch64.so.1 --library-path $T $T/resize2fs\"; fi; "
        "d=$(grep -m1 \" /data \" /proc/mounts | cut -d\" \" -f1); "
        "if [ -z \"$d\" ]; then echo DATA_RESIZE no_mount; exit 0; fi; "
        "b=$(blockdev --getsize64 \"$d\" 2>/dev/null); "
        "echo DATA_RESIZE dev=$d block=$b; $R \"$d\" 2>&1; df -h /data | tail -1' </dev/null";
    std::string out = serial_.Run(cmd, 120000, false, 0);
    bool ok = out.find("DATA_RESIZE dev=") != std::string::npos &&
              out.find("unsupported feature") == std::string::npos;
    Logf("DATA resize ok=%d elapsed_ms=%llu out=[%s]", ok ? 1 : 0,
         (unsigned long long)(NowMs() - t0), out.c_str());
    if (!ok) {
        // KernelSU's su hook may not be ready in the first seconds after boot;
        // retry a bounded number of times without blocking the UI.
        if (++dataResizeAttempts_ < 18) {
            dataResizePending_ = true;
            dataResizeNextMs_ = NowMs() + 10000;
            Logf("DATA resize retry scheduled attempt=%d", dataResizeAttempts_);
        }
    }
}

bool Engine::ForceStopPkg(const std::string& pkg) {
    /* §44: helper binder forceStopPackage first (~15ms), serial am
     * force-stop as fallback (also the path when helper is unusable). */
    if (helperUsable_) {
        if (helper_.ForceStop(pkg)) {
            Logf("AMHELPER force-stop pkg=%s", pkg.c_str());
            return true;
        }
        Logf("AMHELPER force-stop failed pkg=%s, fallback serial", pkg.c_str());
        helperUsable_ = false;
        helper_.Close();
    }
    serial_.Run("am force-stop " + pkg, 30000, true, 0); /* §40: shell can force-stop (verified) */
    return false;
}

/* System runtime-permission dialog (package varies by build:
 * com.android.permissioncontroller / com.google.android.permissioncontroller).
 * Its activity sits on top INSTEAD of the app's own activity, so top-based
 * checks must recognize it: not a failed launch, and not an app exit. */
static bool IsPermissionDialogPkg(const std::string& pkg) {
    return LowerAscii(pkg).find("permissioncontroller") != std::string::npos;
}

Engine::TopWait Engine::WaitStartTop(int disp, const std::string& pkg,
                                     const std::function<bool()>& issueStart, int timeoutMs,
                                     int& elsewhereDisp) {
    /* §45 supersedes the plain WaitTop poll. Incident (2026-12-15): a
     * Dialer thaw redelivered to its stopped task, the app crashed on
     * relaunch (its own fragment-restore bug), the old code polled the
     * full 6s ("frozen" window), timer-revealed wrong content at 4s,
     * then rollback force-stopped the app. Now: poll-immediately (§40),
     * but (a) if the app surfaces top on ANOTHER display, try one
     * helper moveTaskToDisplay and fail fast (~2.5s) if it sticks;
     * (b) if it shows nowhere for 1.2s, re-issue the start once -- a
     * crash-on-relaunch leaves no task, so the retry is a fresh start
     * that succeeds (verified in prototype for the fresh path). */
    elsewhereDisp = -1;
    uint64_t t0 = NowMs();
    uint64_t deadline = t0 + (uint64_t)timeoutMs;
    bool seenElsewhere = false;
    bool moveTried = false;
    bool retryTried = false;
    while (NowMs() < deadline) {
        std::map<int, std::string> tops;
        if (ScanTops(tops)) {
            auto it = tops.find(disp);
            if (it != tops.end() && it->second == pkg) return TopWait::Ok;
            if (it != tops.end() && IsPermissionDialogPkg(it->second)) {
                /* App started but the system permission dialog is on top:
                 * the launch itself succeeded -- do NOT roll back (the
                 * old code force-stopped the app here). */
                Logf("WAITTOP permission dialog disp=%d top=%s (app started behind it)", disp,
                     it->second.c_str());
                return TopWait::Ok;
            }
            for (const auto& kv : tops) {
                if (kv.second == pkg && kv.first != disp) {
                    seenElsewhere = true;
                    elsewhereDisp = kv.first;
                }
            }
        }
        uint64_t elapsed = NowMs() - t0;
        if (seenElsewhere) {
            if (!moveTried && helperUsable_) {
                moveTried = true;
                uint64_t mt0 = NowMs();
                bool ok = helper_.MoveTask(pkg, disp);
                Logf("WAITSTART movetask pkg=%s fromDisp=%d toDisp=%d ok=%d cost=%llums", pkg.c_str(),
                     elsewhereDisp, disp, ok ? 1 : 0, (unsigned long long)(NowMs() - mt0));
                if (!ok) {
                    helperUsable_ = false;
                    helper_.Close();
                }
            }
            if (elapsed > 2500) {
                Logf("WAITSTART elsewhere pkg=%s wantDisp=%d topDisp=%d elapsed=%llums", pkg.c_str(),
                     disp, elsewhereDisp, (unsigned long long)elapsed);
                return TopWait::Elsewhere;
            }
        } else if (!retryTried && elapsed > 1200) {
            retryTried = true;
            Logf("WAITSTART no-show pkg=%s disp=%d after %llums, retry start once", pkg.c_str(), disp,
                 (unsigned long long)elapsed);
            issueStart();
        }
        Sleep(50); /* §41: was 150ms; dumpsys itself dominates, keep quantization small */
    }
    Logf("WAITSTART timeout disp=%d pkg=%s seenElsewhere=%d", disp, pkg.c_str(), seenElsewhere ? 1 : 0);
    return seenElsewhere ? TopWait::Elsewhere : TopWait::Never;
}

bool Engine::ScanTops(std::map<int, std::string>& tops, bool force) {
    /* §40: reconcile may reuse a very recent scan (e.g. WaitTop's polls
     * during a launch) instead of paying another ~0.8s dumpsys and
     * blocking click handling behind it. WaitTop always forces fresh. */
    if (!force && !topsCache_.empty() && NowMs() - topsCacheAtMs_ < 600) {
        tops = topsCache_;
        return true;
    }
    tops.clear();
    rotsSource_ = false;
    /* §44: resident helper answers TOPS in-process (~30ms vs serial
     * dumpsys round-trip). First comm failure disables it for this
     * attach and falls through to the serial path below. */
    if (helperUsable_) {
        std::map<int, std::string> ht;
        std::map<int, int> hr;
        if (helper_.Tops(ht, &hr)) {
            tops = ht;
            topsCache_ = tops;
            topsCacheAtMs_ = NowMs();
            rotsCache_ = hr;
            rotsSource_ = true;
            return true;
        }
        Logf("AMHELPER TOPS failed, fallback serial dumpsys");
        helperUsable_ = false;
        helper_.Close();
    }
    uint64_t t0 = NowMs();
    /* §41: shell uid can dump activity directly (verified); dropping
     * "su 0" removes the su spawn from every poll. */
    std::string out = serial_.Run(
        "dumpsys activity activities | grep -E \"Display #|topResumedActivity\"", 30000, true, 0);
    if (NowMs() - t0 > 1200) Logf("ScanTops slow %llums（串口 dumpsys）", (unsigned long long)(NowMs() - t0));
    if (out.empty()) return false;
    int cur = -1;
    for (const auto& raw : SplitLines(out)) {
        std::string line = Trim(raw);
        size_t dp = line.find("Display #");
        if (dp != std::string::npos) {
            size_t p = dp + 9;
            std::string num;
            while (p < line.size() && isdigit((unsigned char)line[p])) num.push_back(line[p++]);
            if (!num.empty()) cur = atoi(num.c_str());
        }
        size_t tp = line.find("topResumedActivity=ActivityRecord{");
        size_t mlen = strlen("topResumedActivity=ActivityRecord{");
        /* Do NOT accept the trailing global summary "ResumedActivity:
         * ActivityRecord{" printed after the last Display section: it is not
         * display-scoped and would be attributed to Display #4, making the
         * manager think the same app is top on two displays simultaneously. */
        if (tp != std::string::npos && cur >= 0) {
            size_t b = tp + mlen;
            // ActivityRecord{<hash> u0 <pkg>/<cls> ...}
            std::string rest = line.substr(b);
            std::vector<std::string> toks;
            std::string t;
            for (char c : rest) {
                if (c == ' ' || c == '}') {
                    if (!t.empty()) toks.push_back(t);
                    t.clear();
                    if (c == '}') break;
                } else {
                    t.push_back(c);
                }
            }
            if (!t.empty()) toks.push_back(t);
            for (const auto& tk : toks) {
                size_t sl = tk.find('/');
                if (sl != std::string::npos && sl > 0) {
                    std::string pkg = tk.substr(0, sl);
                    if (pkg.find('.') != std::string::npos) {
                        tops[cur] = pkg;
                        break;
                    }
                }
            }
        }
    }
    topsCache_ = tops;
    topsCacheAtMs_ = NowMs();
    return true;
}

void Engine::SyncRotation(int disp) {
    /* guest only reports its display rotation; the host (QEMU) owns the
     * window/geometry/transform mapping. No helper v4 scan (mock or serial
     * fallback) means no ctl traffic, keeping existing tests unchanged. */
    if (!rotsSource_) return;
    int guestDeg = 0;
    auto it = rotsCache_.find(disp);
    if (it != rotsCache_.end()) guestDeg = it->second;
    auto sit = lastSentRot_.find(disp);
    if (sit != lastSentRot_.end() && sit->second == guestDeg) return;
    if (ctl_.SetRotation(disp, guestDeg)) {
        lastSentRot_[disp] = guestDeg;
        Logf("ROTATION disp=%d guest=%d", disp, guestDeg);
    } else {
        Logf("ROTATION disp=%d guest=%d send failed", disp, guestDeg);
    }
}

void Engine::PollRotationWatch() {
    /* A freshly installed app often starts on the screen's default landscape
     * orientation and only asks WindowManager to rotate to portrait after its
     * first activity/window is ready (observed: reveal at +0ms, guest 270 at
     * +2.5s). Normal 2s Reconcile polling then leaves the host mapping stale
     * for up to another 2s, showing the portrait composition stretched into
     * the landscape surface. Poll the resident helper at ~100ms for a few
     * seconds after launch and push the rotation immediately. */
    if (!rotWatchUntilMs_) return;
    if (NowMs() >= rotWatchUntilMs_) {
        rotWatchUntilMs_ = 0;
        return;
    }
    if (!helperUsable_) {
        rotWatchUntilMs_ = 0;
        return;
    }
    std::map<int, std::string> tops;
    if (!ScanTops(tops, true)) return;
    for (int s : kScreens) SyncRotation(s);
}

bool Engine::StartOnScreen(const std::string& pkg, int disp, bool preserveOnFail) {
    std::string label;
    std::string component;
    {
        std::lock_guard<std::mutex> g(mu_);
        for (auto& a : apps_)
            if (a.pkg == pkg) {
                label = a.label;
                component = a.component;
            }
    }
    if (component.empty()) component = pkg + "/" + pkg + ".MainActivity";
    std::string ico = WideToUtf8(CatalogStore::IcoPath(pkg));
    std::string title = label.empty() ? pkg : label;
    Logf("ACT start pkg=%s disp=%d component=%s", pkg.c_str(), disp, component.c_str());

    /* §36: hold the slot input gate from before the bind until the
     * guest top is confirmed and revealed -- clicks in between would
     * land in the previous app still showing on this display. */
    ctl_.InputGate(disp, true);
    if (!ctl_.SetApp(disp, title, ico, pkg, true)) {  /* binds the screen GL into the app's frame + shows it */
        /* §35: a failed bind must NOT proceed to am start -- the guest
         * top then confirms "Live" while no host window ever appears
         * (the "manager says running, no window" symptom). Abort this
         * attempt visibly; the caller restores any evicted victim. */
        Logf("SET_APP failed pkg=%s disp=%d（窗口未就绪，本次启动中止）", pkg.c_str(), disp);
        ctl_.ClearApp(pkg, disp);
        ctl_.InputGate(disp, false);
        return false;
    }
    /* §43: ActivateApp (ENUM round-trip) moved below the am start
     * issuance so it no longer delays the guest switch. */
    /* §39 tried "am start -W" here: it made WaitTop-confirm slower
     * (bind_age 620ms -> 1300-1800ms), because -W waits for full launch
     * completion while the poll below detects the top switch earlier.
     * Reverted; plain am start + WaitTop poll stands. */
    /* §40: shell uid can am start directly (verified live); dropping
     * "su 0" saves the su spawn on every launch.
     * §44: prefer the resident helper's in-process binder start
     * (prototype: warm 14-44ms vs serial segment ~250ms). Any helper
     * failure (comm or AMS rejection) falls back to serial am below;
     * WaitTop remains the success judge either way. */
    /* §45: issueStart factored out -- WaitStartTop may re-issue it once
     * on a total no-show (crash-on-relaunch recovery). */
    auto issueStart = [&]() -> bool {
        bool sent = false;
        int result = -999;
        if (helperUsable_) {
            uint64_t ht0 = NowMs();
            sent = helper_.Start(component, disp, &result);
            Logf("AMHELPER start pkg=%s disp=%d ok=%d result=%d cost=%llums", pkg.c_str(), disp,
                 sent ? 1 : 0, result, (unsigned long long)(NowMs() - ht0));
            if (!sent) {
                helperUsable_ = false;
                helper_.Close();
            }
        }
        if (!sent) {
            std::string r = serial_.Run("am start -n " + component + " --display " + std::to_string(disp), 30000, true, 0);
            Logf("SERIAL am start out=[%s]", r.c_str());
        }
        return true;
    };
    issueStart();
    ActivateApp(pkg); /* §43: foreground after issuance, before confirm */

    int elsewhereDisp = -1;
    TopWait w = WaitStartTop(disp, pkg, issueStart, 6000, elsewhereDisp);
    if (w == TopWait::Ok) {
        /* §36: guest top confirmed -- report its display rotation first
         * (host adapts window/transform), then reveal the GL child and
         * release input. */
        SyncRotation(disp);
        ctl_.RevealApp(pkg, disp);
        rotWatchUntilMs_ = NowMs() + 8000;
        ctl_.InputGate(disp, false);
        SetState(pkg, RunState::Live, disp);
        return true;
    }
    ctl_.InputGate(disp, false);
    if (w == TopWait::Elsewhere) {
        /* §45: the app is alive and top on another display -- never
         * force-stop it (the old rollback killed healthy apps here).
         * Unbind the wrong slot and adopt it where it actually is;
         * reconcile rebinds its frame on the next cycle. */
        Logf("WAITSTART elsewhere-adopt pkg=%s wantDisp=%d topDisp=%d (no force-stop)", pkg.c_str(),
             disp, elsewhereDisp);
        ctl_.ClearApp(pkg, disp);
        if (elsewhereDisp >= 0) SetState(pkg, RunState::Live, elsewhereDisp);
        else SetState(pkg, preserveOnFail ? RunState::Snapshot : RunState::NotRunning, preserveOnFail ? disp : -1);
        return false;
    }
    if (preserveOnFail) {
        /* §45 thaw failure (e.g. app crashed on relaunch and the retry
         * also missed): keep the frozen frame bound+held exactly as
         * before the click and restore Snapshot state -- no
         * force-stop, no vanishing window. The evicted victim's guest
         * surface is stolen back by reconcile's PromoteSnapshot. */
        Logf("WAITSTART never pkg=%s disp=%d (preserve snapshot, no force-stop)", pkg.c_str(), disp);
        ctl_.CancelReveal(pkg, disp); /* §47: stop QEMU pending reveal/timers; frozen BMP stays */
        SetState(pkg, RunState::Snapshot, disp);
        return false;
    }
    // Fresh-start rollback (unchanged): close frame + force-stop + state rollback
    ctl_.ClearApp(pkg, disp);
    ForceStopPkg(pkg);
    SetState(pkg, RunState::NotRunning, -1);
    Logf("ROLLBACK pkg=%s disp=%d", pkg.c_str(), disp);
    return false;
}

bool Engine::SwapOut(const std::string& victim, int disp) {
    EnsureDir(SnapDir());
    std::wstring bmp = SnapDir() + L"\\" + Utf8ToWide(victim) + L".bmp";
    DeleteFileIfExists(bmp);
    bool capOk = false;
    std::string err;
    Logf("ACT swap-out victim=%s disp=%d bmp=%s", victim.c_str(), disp, WideToUtf8(bmp).c_str());
    /* §36: gate the victim's slot input for the whole capture+freeze
     * phase -- clicks now would still drive the victim in the guest. */
    ctl_.InputGate(disp, true);
    if (freezeMask_) {
        /* task 1: mask-mode swap-out -- freeze into the fixed mask
         * (blank + app icon) without any capture/BMP command. */
        if (ctl_.MaskApp(victim, disp)) {
            Logf("SWAP_FREEZE_MASK victim=%s disp=%d（固定遮罩冻帧，不抓帧）", victim.c_str(), disp);
            SetState(victim, RunState::Snapshot, disp);
            return true;
        }
        Logf("SWAP_FREEZE_MASK failed victim=%s disp=%d", victim.c_str(), disp);
        ctl_.InputGate(disp, false);
        return false;
    }
    /* §42 fast path: capture+freeze inside QEMU (no BMP file round-trip).
     * Degraded placeholder freeze also returns ok here (QEMU-side);
     * only a missing frame/export falls through to the file path. */
    if (ctl_.FreezeApp(victim, disp)) {
        Logf("SWAP_FREEZE victim=%s disp=%d（进程内抓帧冻帧）", victim.c_str(), disp);
        SetState(victim, RunState::Snapshot, disp);
        return true;
    }
    Logf("SWAP_FREEZE_DIRECT failed victim=%s disp=%d，回退文件抓帧", victim.c_str(), disp);
    ctl_.Capture(disp, WideToUtf8(bmp), capOk, err);
    if (!capOk) {
        /* Assembly fix: a long-idle main screen may produce no post for
         * the deferred capture to hook (5s timeout in the DLL). Nudge it
         * with a 2px swipe to force frames, then retry once. */
        Logf("SWAP_CAPTURE retry after nudge victim=%s disp=%d err=%s", victim.c_str(), disp, err.c_str());
        serial_.Run("input -d " + std::to_string(disp) + " swipe 640 360 642 360 60", 30000, true, 0); /* §40: shell input works */
        Sleep(900);
        capOk = false;
        ctl_.Capture(disp, WideToUtf8(bmp), capOk, err);
    }
    if (!capOk) {
        /* §35 degraded swap-out: capture failed twice (e.g. the victim
         * was never bound host-side). Aborting here wedged the pool --
         * every retry picked the same LRU victim, failed identically,
         * and the launch queue spun behind it forever. Instead freeze
         * the victim degraded (QEMU placeholder image) and proceed. */
        Logf("SWAP_DEGRADED victim=%s disp=%d err=%s（抓帧失败，降级冻帧继续换入）", victim.c_str(), disp,
             err.c_str());
        if (ctl_.SnapshotApp(victim, disp, WideToUtf8(bmp))) {
            SetState(victim, RunState::Snapshot, disp);
            return true;
        }
        /* Last resort: no frame to freeze at all. Force-stop the victim
         * so its screen frees instead of wedging the pool forever. */
        Logf("SWAP_FORCESTOP victim=%s disp=%d（冻帧不可用，强停释放屏幕）", victim.c_str(), disp);
        ForceStopPkg(victim);
        ctl_.ClearApp(victim, disp);
        SetState(victim, RunState::NotRunning, -1);
        return true;
    }
    /* Freeze the victim in ITS OWN frame: QEMU detaches the GL surface
     * and paints the captured BMP under the same caption. No window is
     * hidden/recreated; the screen is freed internally for the new app. */
    if (!ctl_.SnapshotApp(victim, disp, WideToUtf8(bmp))) {
        Logf("SWAP_ABORT victim=%s disp=%d freeze failed", victim.c_str(), disp);
        ctl_.InputGate(disp, false); /* §36: never leave the slot gated */
        return false;
    }
    SetState(victim, RunState::Snapshot, disp);
    return true;
}

void Engine::PromoteSnapshot(const std::string& pkg) {
    int disp = -1;
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = snaps_.find(pkg);
        if (it != snaps_.end()) {
            disp = it->second.disp;
            DeleteFileIfExists(it->second.bmpPath);
        }
    }
    if (disp < 0) return;
    Logf("ACT snapshot->live pkg=%s disp=%d", pkg.c_str(), disp);
    /* Rebind the GL surface into this app's own frame (it became top in
     * the guest by itself, e.g. the occupant above it exited). */
    ctl_.InputGate(disp, true); /* §36: gate across the rebind */
    if (!ctl_.SetApp(disp, TitleOf(pkg), WideToUtf8(IcoOf(pkg)), pkg)) {
        Logf("PROMOTE SetApp failed pkg=%s disp=%d（保持快照，下轮对账重试）", pkg.c_str(), disp);
        ctl_.InputGate(disp, false);
        return;
    }
    ctl_.InputGate(disp, false);
    ActivateApp(pkg);
    SetState(pkg, RunState::Live, disp);
}

void Engine::DoLaunch(const std::string& pkg) {
    Logf("ACT launch pkg=%s", pkg.c_str());
    if (!ready_) {
        // 快捷方式/GUI 起 APP 是拉实例的触发点：先冷启或 attach，再继续打开
        if (!EnsureInstance(pkg)) {
            Logf("LAUNCH abort pkg=%s: instance not ready", pkg.c_str());
            if (ui_) PostMessageW(ui_, WM_P0_ERROR, 0, 0);
            if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
            return;
        }
    }
    AppRuntime cur = StateOf(pkg);
    if (!HasApp(pkg)) {
        Logf("LAUNCH unknown pkg=%s（不在目录内，忽略）", pkg.c_str());
        std::lock_guard<std::mutex> g(mu_);
        lastError_ = L"目录中没有应用：" + Utf8ToWide(pkg) + L"\n请点“刷新列表”后重试。";
        if (ui_) PostMessageW(ui_, WM_P0_ERROR, 0, 0);
        return;
    }
    if (cur.st == RunState::Live) {
        Logf("ACT show-only pkg=%s disp=%d（不重发 am start）", pkg.c_str(), cur.disp);
        if (!ctl_.ShowApp(pkg, cur.disp))
            Logf("SHOW failed pkg=%s disp=%d（框架不存在，下轮对账重绑）", pkg.c_str(), cur.disp);
        ActivateApp(pkg);
        {
            std::lock_guard<std::mutex> g(mu_);
            lru_[cur.disp] = NowMs();
        }
        return;
    }
    bool fromSnapshot = (cur.st == RunState::Snapshot);
    const int origDisp = fromSnapshot ? cur.disp : -1;
    int target = -1;
    if (origDisp >= 0) {
        /* Return a snapshot app to its ORIGINAL screen when free: the pool
         * window object for that screen never changed, only its content
         * was lent out -- the app goes back to "its" window. */
        std::lock_guard<std::mutex> g(mu_);
        auto oit = owner_.find(origDisp);
        if (oit == owner_.end() || state_[oit->second].st != RunState::Live) target = origDisp;
    }
    if (target < 0) target = PickFreeScreen();
    if (target < 0) {
        /* Evict strictly by history (least recently used live app).
         * Preferring the original screen's occupant made thawing
         * ping-pong between the same two apps forever. */
        std::string victim = PickLruVictim(pkg);
        if (victim.empty()) {
            LogLine("POOL full and no victim; abort");
            return;
        }
        int vdisp = StateOf(victim).disp;
        if (!SwapOut(victim, vdisp)) {
            Logf("POOL full: victim=%s CAPTURE 失败，中止换入（账面不动）", victim.c_str());
            return;
        }
        target = vdisp;
        if (!StartOnScreen(pkg, target, fromSnapshot)) {
            // 换入失败：尝试把 victim 起回原屏，恢复账面
            Logf("RESTORE victim=%s disp=%d", victim.c_str(), vdisp);
            SetState(victim, RunState::NotRunning, -1);
            StartOnScreen(victim, vdisp, true);
            return;
        }
        if (fromSnapshot) {
            std::lock_guard<std::mutex> g(mu_);
            auto it = snaps_.find(pkg);
            if (it != snaps_.end()) {
                DeleteFileIfExists(it->second.bmpPath);
                snaps_.erase(it);
            }
        }
        return;
    }
    if (!StartOnScreen(pkg, target, fromSnapshot)) return;
    if (fromSnapshot) {
        std::lock_guard<std::mutex> g(mu_);
        auto it = snaps_.find(pkg);
        if (it != snaps_.end()) {
            DeleteFileIfExists(it->second.bmpPath);
            snaps_.erase(it);
        }
        if (ui_) PostMessageW(ui_, WM_P0_REFRESH, 0, 0);
    }
}

void Engine::DoClose(const std::string& pkg, const char* reason) {
    int disp = StateOf(pkg).disp;
    Logf("ACT close pkg=%s disp=%d reason=%s", pkg.c_str(), disp, reason);
    ForceStopPkg(pkg);
    /* D is triggered only by a user-closed app window (TaskKind::Close
     * passes reason="user"), timed after force-stop has completed. */
    if (reason && strcmp(reason, "user") == 0) ScheduleDropCache(pkg);
    if (disp >= 0) ctl_.ClearApp(pkg, disp);
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = snaps_.find(pkg);
        if (it != snaps_.end()) {
            DeleteFileIfExists(it->second.bmpPath);
            snaps_.erase(it);
        }
    }
    SetState(pkg, RunState::NotRunning, -1);
}

bool Engine::Reconcile() {
    std::map<int, std::string> tops;
    if (!ScanTops(tops, false)) return false; /* §40: reuse <600ms-old scan if available */
    for (auto& kv : tops) Logf("RECON disp=%d top=%s", kv.first, kv.second.c_str());

    /* Phase 1: in-guest app switches on a display. If the top activity
     * changed to another app (opened from the current app, brought
     * front from recents, ...), the previous owner is PRESERVED as a
     * snapshot in its own frame -- never force-stopped -- and the new
     * top app takes its own frame live on that display. Home/launcher
     * tops are exits and fall through to phase 2. */
    for (auto& kv : tops) {
        const int disp = kv.first;
        const std::string& topPkg = kv.second;
        if (!IsManagedScreen(disp)) continue;  /* task 2: disp0 shielded (desktop/system bars stay there) */
        if (topPkg.empty() || IsPermissionDialogPkg(topPkg)) continue;
        if (topPkg.find("launcher") != std::string::npos) continue;
        std::string curOwner;
        {
            std::lock_guard<std::mutex> g(mu_);
            auto oit = owner_.find(disp);
            if (oit != owner_.end()) curOwner = oit->second;
        }
        if (curOwner == topPkg) continue;
        AppRuntime topSt = StateOf(topPkg);
        if (!curOwner.empty() && StateOf(curOwner).st == RunState::Live) {
            Logf("RECON switch disp=%d %s -> %s (preserve %s as snapshot)", disp, curOwner.c_str(),
                 topPkg.c_str(), curOwner.c_str());
            SetState(curOwner, RunState::Snapshot, disp);
        }
        if (topSt.st == RunState::Snapshot) {
            PromoteSnapshot(topPkg); /* rebinds GL into its own frame */
        } else if (topSt.st == RunState::Live) {
            /* Guest moved this live task across displays: rebind here;
             * SetState's owner cleanup drops its old display entry. */
            if (!ctl_.SetApp(disp, TitleOf(topPkg), WideToUtf8(IcoOf(topPkg)), topPkg)) {
                Logf("RECON rebind failed pkg=%s disp=%d（下轮对账重试）", topPkg.c_str(), disp);
                continue;
            }
            SetState(topPkg, RunState::Live, disp);
        } else {
            std::string label = TitleOf(topPkg);
            Logf("ADOPT pkg=%s disp=%d（guest 已在跑，接管）", topPkg.c_str(), disp);
            if (!ctl_.SetApp(disp, label.empty() ? topPkg : label, WideToUtf8(CatalogStore::IcoPath(topPkg)),
                             topPkg)) {
                Logf("ADOPT SetApp failed pkg=%s disp=%d（下轮对账重试）", topPkg.c_str(), disp);
                continue;
            }
            SetState(topPkg, RunState::Live, disp);
        }
    }

    /* Phase 2: exits (live owners recomputed after phase 1). */
    std::vector<std::pair<int, std::string>> live;
    {
        std::lock_guard<std::mutex> g(mu_);
        for (const auto& kv : owner_) {
            auto it = state_.find(kv.second);
            if (it != state_.end() && it->second.st == RunState::Live) live.emplace_back(kv.first, kv.second);
        }
    }
    for (auto& lv : live) {
        auto it = tops.find(lv.first);
        bool sameTop = (it != tops.end() && it->second == lv.second);
        if (sameTop) continue;
        /* Permission dialog over the app: still foreground-behind-dialog,
         * not an exit. Closing here force-stops apps like Contacts the
         * moment their first-run dialog appears. */
        if (it != tops.end() && IsPermissionDialogPkg(it->second)) continue;
        bool elsewhere = false;
        for (auto& t : tops)
            if (t.second == lv.second) elsewhere = true;
        if (!elsewhere) {
            Logf("RECON exit pkg=%s disp=%d（top 已变，走 close 收尾）", lv.second.c_str(), lv.first);
            DoClose(lv.second, "reconcile-exit");
        }
    }
    /* Assembly fix: adopt apps already running on a display that this
     * manager instance did not launch (e.g. after a manager restart
     * against a live guest). Without this the book says "free" while
     * the screen is occupied, and launches collide with the running
     * app (WAITTOP rollback over it, stray permission dialogs). */
    for (auto& kv : tops) {
        const int disp = kv.first;
        const std::string& pkg = kv.second;
        if (!IsManagedScreen(disp)) continue;  /* task 2: never adopt/bind on shielded main screen */
        if (pkg.empty() || !HasApp(pkg)) continue;
        AppRuntime cur = StateOf(pkg);
        if (cur.st != RunState::NotRunning) continue;  /* Live/Snapshot handled above */
        bool dispBusy = false;
        {
            std::lock_guard<std::mutex> g(mu_);
            auto oit = owner_.find(disp);
            if (oit != owner_.end() && oit->second != pkg) dispBusy = true;
        }
        if (dispBusy) continue;
        std::string label;
        {
            std::lock_guard<std::mutex> g(mu_);
            for (auto& a : apps_)
                if (a.pkg == pkg) label = a.label;
        }
        Logf("ADOPT pkg=%s disp=%d（guest 已在跑，接管）", pkg.c_str(), disp);
        if (!ctl_.SetApp(disp, label.empty() ? pkg : label, WideToUtf8(CatalogStore::IcoPath(pkg)), pkg)) {
            Logf("ADOPT SetApp failed pkg=%s disp=%d（下轮对账重试）", pkg.c_str(), disp);
            continue;
        }
        SetState(pkg, RunState::Live, disp);
    }
    /* Portrait adaptation: keep each managed display's reported rotation in
     * sync (covers in-app orientation changes and guest-driven switches). */
    if (rotsSource_) {
        for (int s : kScreens) SyncRotation(s);
    }
    return true;
}

}  // namespace p0
