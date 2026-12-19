/* Copyright 2016 The Android Open Source Project
**
** This software is licensed under the terms of the GNU General Public
** License version 2, as published by the Free Software Foundation, and
** may be copied, distributed, and modified under those terms.
**
** This program is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
*/
#include "android-qemu2-glue/emulation/goldfish_sync.h"

// Glue code between the virtual goldfish sync device, and the
// host-side sync service implementation.

#include "aemu/base/Log.h"
#include "host-common/crash-handler.h"
#include "host-common/GoldfishSyncCommandQueue.h"
#include "host-common/goldfish_sync.h"
#include "aemu/base/utils/stream.h"
#include "android-qemu2-glue/base/files/QemuFileStream.h"

using android::qemu::QemuFileStream;

extern "C" {
#include "hw/misc/goldfish_sync.h"
}  // extern "C"

#include <stdio.h>
#include <chrono>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <atomic>

/* P0：整套 fence 等待 + timeline_inc 都不能在 vCPU 线程（goldfish-sync MMIO 写）
 * 里同步执行。rcTriggerWait 内部会 SyncThread::triggerWait 去等 EGL fence，
 * 实测一次要 3~5s；如果这段跑在 MMIO 处理线程上，guest 每帧都要卡 3~5s
 * （表现为 4fps、Choreographer Skipped 数百帧、看起来像整机停住）。
 * 官方是在渲染线程里做这件事的，所以这里整体 offload 到一个 worker 线程。 */
struct P0SyncWait { uint64_t glsync; uint64_t thread; uint64_t timeline; };
static std::mutex g_qMu;static std::condition_variable g_qCv;
static std::deque<P0SyncWait> g_q;
static std::thread g_qThread;
static bool g_qStarted = false;
static trigger_wait_fn_t sTriggerWaitFn = nullptr;   /* forward decl 使用 */
static void p0_inc_direct(uint64_t tl);

static void p0_wait_worker(void) {
    for (;;) {
        P0SyncWait w{};
        {
            std::unique_lock<std::mutex> lk(g_qMu);
            g_qCv.wait(lk, [] { return !g_q.empty(); });
            w = g_q.front();
            g_q.pop_front();
        }
        /* P0_SYNC_NOWAIT=1（默认）：不再等宿主 EGL fence。
         * 实测这条后端上 eglClientWaitSyncKHR 每次等满 5s 超时（跨 context
         * 的 fence 在桌面 GL/NVIDIA 上收不到信号），整机被压到 0.2~4fps。
         * 直接 inc 让 guest 的 sw_sync 推进，等价于"宿主在提交完成点推进时间线"。 */
        if (sTriggerWaitFn) sTriggerWaitFn(w.glsync, w.thread, w.timeline);
        if (getenv("P0_SYNC_INC") || getenv("P0_SYNC_OFFICIAL")) p0_inc_direct(w.timeline);
    }
}

static void p0_wait_enqueue(uint64_t glsync, uint64_t thread, uint64_t timeline) {
    {
        std::lock_guard<std::mutex> lk(g_qMu);
        if (!g_qStarted) {
            g_qStarted = true;
            g_qThread = std::thread(p0_wait_worker);
            g_qThread.detach();
        }
        if (g_q.size() < 8192) g_q.push_back(P0SyncWait{glsync, thread, timeline});
    }
    g_qCv.notify_one();
}

static void p0_inc_direct(uint64_t tl) {
    goldfish_sync_timeline_inc(tl, 1);
}

/* P0_FPS 读数：trigger_host_wait 每完成一个 guest fence 调一次，而 composition fence
 * 基本是"每个上屏 buffer 一次"，所以它的**调用速率**≈ guest 侧呈现帧率。
 *
 * 重要（2026-12-18 修复）：这里默认不启动线程、不写任何 stderr。
 * 旧实现无条件每秒在持有 g_p0TlMutex 时 fprintf(stderr) 约 20 行（[p0-fps] + 16 条
 * [p0-tl]），而 p0_fps_tick 在每个 fence 上都要取同一把锁；stderr 重定向到文件时
 * 一次写阻塞约 40ms，会把 present 线程一起卡住，实测表现为每 ~1.04s 一次
 * 36–52ms 的 eglSwapBuffers 尖峰（前台/隐藏窗口都会出现）。
 * 现在：只有 P0_FPS_TITLE=1 才启动线程（仅更新窗口标题），只有 P0_FPS_STATS=1 才输出
 * [p0-fps]/[p0-tl]；并且统计快照在锁内拷贝后释放锁，fprintf 全部在锁外执行。 */
extern "C" void p0_update_title_fps(double fps);
static bool p0_fps_stats_enabled() {
    static const bool v = getenv("P0_FPS_STATS") != nullptr;
    return v;
}
static bool p0_fps_title_enabled() {
    static const bool v = getenv("P0_FPS_TITLE") != nullptr;
    return v;
}
static std::atomic<unsigned long long> g_p0FenceCount{0};
/* 宿主侧 fence 到达间隔统计：用来判定"宿主的帧节奏到底是 60 还是 120"。
 * 若是 120Hz 节奏，相邻 fence 平均间隔应≈8.3ms；若被钉在 60Hz 则≈16.7ms。 */
static std::atomic<long long> g_p0GapSumNs{0};
static std::atomic<unsigned long long> g_p0GapCount{0};
static std::atomic<long long> g_p0LastFenceNs{0};
/* 按 timeline 分组统计（关键）：一个 buffer 上屏会涉及 app fence 与 composition
 * fence 两条不同 timeline，混在一起算会把间隔压成一半，误判成"已经是 120Hz"。
 * 所以单独记录每个 timeline 的计数与间隔，才能回答"每个 buffer 到底几次 fence"、
 * "哪条 timeline 是 8.3ms"。表项固定 16 个，满了就不再新增（够用）。 */
struct P0TlStat {
    unsigned long long tl;
    unsigned long long n;
    long long gapSumNs;
    unsigned long long gapCnt;
    long long lastNs;
};
static const int kMaxTl = 16;
static P0TlStat g_p0Tl[kMaxTl] = {};
static int g_p0TlUsed = 0;
static std::mutex g_p0TlMutex;
static std::atomic<bool> g_p0FpsThreadStarted{false};
static void p0_fps_thread(void) {
    unsigned long long prev = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        unsigned long long cur = g_p0FenceCount.load();
        double fps = (double)(cur - prev);
        prev = cur;
        if (p0_fps_stats_enabled()) {
            long long gapSum = g_p0GapSumNs.exchange(0);
            unsigned long long gapCnt = g_p0GapCount.exchange(0);
            double gapMs = gapCnt ? (double)gapSum / (double)gapCnt / 1e6 : 0.0;
            fprintf(stderr, "[p0-fps] fences/s=%.1f gap_avg=%.2fms n=%llu total=%llu\n",
                    fps, gapMs, gapCnt, cur);
            /* 先持锁快照并清零，释放锁后再做文件 I/O，绝不把锁带进 fprintf。 */
            P0TlStat snap[kMaxTl];
            int used = 0;
            {
                std::lock_guard<std::mutex> lk(g_p0TlMutex);
                used = g_p0TlUsed;
                for (int i = 0; i < used; i++) {
                    snap[i] = g_p0Tl[i];
                    g_p0Tl[i].n = 0;
                    g_p0Tl[i].gapSumNs = 0;
                    g_p0Tl[i].gapCnt = 0;
                }
            }
            for (int i = 0; i < used; i++) {
                const P0TlStat& s = snap[i];
                double tlGap = s.gapCnt ? (double)s.gapSumNs / (double)s.gapCnt / 1e6 : 0.0;
                fprintf(stderr, "[p0-tl] tl=%llx n=%llu gap_avg=%.2fms\n",
                        s.tl, s.n, tlGap);
            }
        }
        if (p0_fps_title_enabled()) p0_update_title_fps(fps);
    }
}

static void p0_fps_tick(unsigned long long tl) {
    if (!p0_fps_stats_enabled() && !p0_fps_title_enabled()) return;
    g_p0FenceCount.fetch_add(1);
    if (p0_fps_stats_enabled()) {
        auto nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::steady_clock::now().time_since_epoch()).count();
        /* 记录相邻 fence 的间隔（只在相邻两次都有效时累加） */
        long long last = g_p0LastFenceNs.exchange(nowNs);
        if (last && nowNs > last && (nowNs - last) < 100 * 1000LL * 1000LL) {
            g_p0GapSumNs.fetch_add(nowNs - last);
            g_p0GapCount.fetch_add(1);
        }
        /* 同一 timeline 的间隔单独统计 */
        std::lock_guard<std::mutex> lk(g_p0TlMutex);
        int slot = -1;
        for (int i = 0; i < g_p0TlUsed; i++) {
            if (g_p0Tl[i].tl == tl) { slot = i; break; }
        }
        if (slot < 0 && g_p0TlUsed < kMaxTl) {
            slot = g_p0TlUsed++;
            g_p0Tl[slot].tl = tl;
        }
        if (slot >= 0) {
            P0TlStat& s = g_p0Tl[slot];
            s.n++;
            if (s.lastNs && nowNs > s.lastNs && (nowNs - s.lastNs) < 100 * 1000LL * 1000LL) {
                s.gapSumNs += nowNs - s.lastNs;
                s.gapCnt++;
            }
            s.lastNs = nowNs;
        }
    }
    if (!g_p0FpsThreadStarted.exchange(true)) {
        std::thread(p0_fps_thread).detach();
    }
}


// These callbacks are called from the host sync service to operate
// on the virtual device (.doHostCommand) or register a trigger-waiting
// callback that will be invoked later from the device
// (.registerTriggerWait).
static GoldfishSyncDeviceInterface kSyncDeviceInterface = {
    .doHostCommand = goldfish_sync_send_command,
    .registerTriggerWait = [](trigger_wait_fn_t fn) {
        sTriggerWaitFn = fn;
    },
};

// These callbacks are called from the virtual device to send
// data to the host sync service.
static const GoldfishSyncServiceOps kSyncServiceOps = {
    .receive_hostcmd_result = goldfish_sync_receive_hostcmd_result,
    .trigger_host_wait = [](uint64_t glsync_ptr,
                            uint64_t thread_ptr,
                            uint64_t timeline) {
        if (getenv("P0_SYNC_LOG")) {
            fprintf(stderr, "p0-sync: trigger_host_wait fn=%p glsync=0x%llx thread=0x%llx tl=0x%llx",
                         (void*)sTriggerWaitFn,
                         (unsigned long long)glsync_ptr,
                         (unsigned long long)thread_ptr,
                         (unsigned long long)timeline);
        }
        p0_fps_tick((unsigned long long)timeline);
        /* 默认：回到"在本线程里等 + 立即 inc"的同步行为（这是第一次出画面那轮的配置）。
         * 之前把等待/inc 全丢 worker 的改法会让 guest 侧 fence 推进与提交不同步，
         * 表现为 240s 后 timeline_inc 掉到 0.2/s、画面不动（黑屏）。
         * P0_SYNC_ASYNC=1 才走 worker，仅作为对照实验。 */
        /* P0_SYNC_ASYNC=1 才走 worker，仅作为对照实验。
         * P0_SYNC_OFFICIAL=1：照官方 SyncThread 语义 —— 等待放到 worker 线程里做完，
         * 完成后再 timeline_inc（不在调用线程同步等、也不在等待前提前 inc）。 */
        if (getenv("P0_SYNC_OFFICIAL")) {
            p0_wait_enqueue(glsync_ptr, thread_ptr, timeline);
        } else if (!getenv("P0_SYNC_ASYNC")) {
            /* P0_SYNC_T=1：量一下这条路径的真实耗时（等待 fence + inc），
             * 用来判断 60fps 的瓶颈到底在宿主等待还是在别处。 */
            auto p0now = [] { return std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch()).count(); };
            uint64_t t0 = getenv("P0_SYNC_T") ? p0now() : 0;
            if (sTriggerWaitFn) {
                sTriggerWaitFn(glsync_ptr, thread_ptr, timeline);
            } else {
                crashhandler_die("Error: no trigger wait registered!");
            }
            uint64_t t1 = getenv("P0_SYNC_T") ? p0now() : 0;
            /* P0 根因修复（2026-12-07）：照官方 SyncThread 语义 —— 等待宿主 EGL fence
             * 完成后必须推进 guest 的 timeline 一次，否则 guest 的
             * sw_sync-goldfish_sync:* fence 永不 signal（实测 fence 3000ms 超时 →
             * "Buffer processing hung up due to stuck fence" → SurfaceFlinger 合成
             * 永远不产出帧 → host 侧一帧都收不到（窗口全黑）+ SystemUI/System ANR
             * + system_server 重启循环）。之前用 P0_SYNC_INC 门控是错的：
             * 不设该变量时 timeline 只有 gfxstream 自己那寥寥几次 inc，整机卡死。
             * 现在无条件 inc，等价于官方行为。 */
            goldfish_sync_timeline_inc(timeline, 1);
            if (getenv("P0_SYNC_T")) {
                uint64_t t2 = p0now();
                fprintf(stderr, "p0-synct wait=%lluus inc=%lluus\n",
                        (unsigned long long)(t1 - t0), (unsigned long long)(t2 - t1));
            }
        } else {
            p0_wait_enqueue(glsync_ptr, thread_ptr, timeline);
        }
    },
    .save = [](QEMUFile* file) {
        QemuFileStream stream(file);
        android::GoldfishSyncCommandQueue::save(&stream);
    },
    .load = [](QEMUFile* file) {
        QemuFileStream stream(file);
        android::GoldfishSyncCommandQueue::load(&stream);
    },
};

bool qemu_android_sync_init(android::VmLock* vmLock) {
    goldfish_sync_set_service_ops(&kSyncServiceOps);
    goldfish_sync_set_hw_funcs(&kSyncDeviceInterface);
    android::GoldfishSyncCommandQueue::initThreading(vmLock);
    return true;
}

/* P0: C-callable entry for pc_q35.c (C file). vmLock is created by goldfish_pipe_init(). */
extern "C" void p0_sync_init(void) {
    qemu_android_sync_init(android::VmLock::get());
}
