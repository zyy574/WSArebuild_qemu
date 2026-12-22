/*
 * P0 local: 把 aemu 的 AndroidPipe PipeWaker 接到 QEMU 定时器上。
 *
 * 上游 aemu 在 QEMU2 里用 looper 定时器 drain 唤醒队列
 * （AndroidPipe.cpp: initThreading -> PipeWaker::createTimer/startWithTimeout）。
 * 本仓库的 aemu36 构建没有 looper，原实现是空壳：
 *   queueDeviceOperation() 把命令压进 mPending 后调用
 *   startWithTimeoutFunc() -> 空函数，于是没人 drain，
 *   RenderThread 写完回复后的 signalWake 被静默丢弃
 *   （实测：EmuglPipe 唤醒 4 次，goldfish_pipe_signal_wake / vsock 侧 0 次）。
 *
 * 这里用 QEMU 的 realtime 定时器在 main loop（持 BQL）里执行 aemu 传进来的
 * |invoke|（就是 DeviceContextRunner::onTimerEvent）。
 */

#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qemu/main-loop.h"
/* iothread 锁在 QEMU 11 里没有对外声明的 C 头（主循环用），这里按
 * goldfish_pipe_shim.h 的做法直接声明，实现来自 libqemuutil。 */
void qemu_mutex_lock_iothread(void);
void qemu_mutex_unlock_iothread(void);

#include <stdint.h>
#ifdef _WIN32
#include <windows.h>
#endif

typedef void (*P0PipeWakerInvokeFn)(void*);

struct P0PipeWakerHooks {
    void (*install)(void* dcr, void* ctx, P0PipeWakerInvokeFn invoke);
    void (*uninstall)(void* dcr);
    void (*start)(void* dcr, uint64_t timeoutMs);
};

/* 定义在 aemu-host-common（AndroidPipe.cpp） */
void p0_set_pipe_waker_hooks(const struct P0PipeWakerHooks* hooks);

static QEMUTimer* s_waker_timer;
static QEMUTimer* s_loopTimer;
static QEMUBH* s_waker_bh;
static P0PipeWakerInvokeFn s_waker_invoke;
static void* s_waker_ctx;
/* 探针：渲染线程 signalWake → 主循环 BH 真正执行 的延迟 */
static uint64_t s_wakeStartNs;
static uint64_t s_wakeSumNs;
static int s_wakeCnt;
static QEMUTimer* s_zeroTimer;
static unsigned long long s_zeroStartNs;
static unsigned long long s_zeroSumNs;
static int s_zeroCnt;
static unsigned long long s_bqlWaitStartNs;
static unsigned long long s_bqlSumNs;
static int s_bqlCnt;
static uint64_t s_invokeSumNs;
static int s_invokeCnt;

static void p0_waker_invoke_now(void* opaque)
{
    static int wakePerf = -1;
    (void)opaque;
    if (wakePerf < 0) wakePerf = getenv("P0_WAKEPERF") != NULL;
    if (wakePerf && s_wakeStartNs) {
        uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        s_wakeSumNs += now - s_wakeStartNs;
        s_wakeStartNs = 0;
        if (++s_wakeCnt % 200 == 0) {
            fprintf(stderr, "[p0-wk-lat] n=%d avg_wake_to_bh=%lluus\n", s_wakeCnt,
                    (unsigned long long)(s_wakeSumNs / s_wakeCnt / 1000));
            fflush(stderr);
        }
    }
    if (s_waker_invoke) {
        uint64_t t0 = wakePerf ? qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : 0;
        s_waker_invoke(s_waker_ctx);
        if (t0 && ++s_invokeCnt % 200 == 0) {
            uint64_t d = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - t0;
            s_invokeSumNs += d;
            fprintf(stderr, "[p0-wk-lat] invoke n=%d avg=%lluus\n", s_invokeCnt,
                    (unsigned long long)(s_invokeSumNs / s_invokeCnt / 1000));
            fflush(stderr);
        }
    }
}

/* BH 版本：qemu_bh_schedule() 是线程安全的，内部用 eventfd 直接唤醒主循环，
 * 调用方（渲染线程）既不需要拿 BQL，也不用等定时器到期。
 * 之前用 timer_mod + qemu_mutex_lock_iothread()：渲染线程每次唤醒都要抢 BQL，
 * 而 4 个 vCPU 的 MMIO 退出也在抢 BQL，实测每次唤醒被排在后面 ~8ms，
 * 这正是 gfx 每命令往返剩下的那段延迟。 */
static void p0_waker_timer_cb(void* opaque)
{
    p0_waker_invoke_now(opaque);
}

static void p0_loop_gap_cb(void* opaque)
{
    static int64_t s_next;
    static uint64_t s_sum, s_max;
    static int s_n;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    if (s_next) {
        uint64_t g = (uint64_t)(now - s_next);
        s_sum += g;
        if (g > s_max) s_max = g;
        if (++s_n % 200 == 0) {
            fprintf(stderr, "[p0-loop-gap] n=%d avg=%lluus max=%lluus\n", s_n,
                    (unsigned long long)(s_sum / s_n / 1000),
                    (unsigned long long)(s_max / 1000));
            fflush(stderr);
        }
    }
    s_next = now + 2000000 /* 2ms */;
    timer_mod(s_loopTimer, s_next);
}

static void p0_zero_timer_cb(void* opaque)
{
    (void)opaque;
    if (getenv("P0_WAKEPERF") && s_zeroStartNs) {
        uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        s_zeroSumNs += now - s_zeroStartNs;
        s_zeroStartNs = 0;
        if (++s_zeroCnt % 200 == 0) {
            fprintf(stderr, "[p0-wk-lat] zerotimer n=%d avg=%lluus\n", s_zeroCnt,
                    (unsigned long long)(s_zeroSumNs / s_zeroCnt / 1000));
            fflush(stderr);
        }
    }
}

static void p0_waker_install(void* dcr, void* ctx, P0PipeWakerInvokeFn invoke)
{
    (void)dcr;
#ifdef _WIN32
    /* 官方 emulator 启动时把系统定时器精度提到 1ms（timeBeginPeriod(1)）。
     * Windows 默认调度/定时粒度 15.6ms，实测我们"渲染线程 signalWake → 主循环
     * BH 真正执行"要 3.1ms（invoke 本身 0µs），就是被这个粒度卡住的。
     * 用运行时 LoadLibrary 调用，避免改 meson 链接。 */
    static int s_timerResDone = 0;
    if (!s_timerResDone) {
        s_timerResDone = 1;
        HMODULE winmm = LoadLibraryA("winmm.dll");
        if (winmm) {
            typedef unsigned int (__stdcall *TimeBeginPeriodFn)(unsigned int);
            TimeBeginPeriodFn fn =
                (TimeBeginPeriodFn)(void*)GetProcAddress(winmm, "timeBeginPeriod");
            if (fn) fn(1);
        }
    }
#endif
    fprintf(stderr, "[p0-wk-timer] install dcr=%p ctx=%p invoke=%p\n", dcr, ctx,
            (void*)(uintptr_t)invoke);
    fflush(stderr);
    s_waker_ctx = ctx;
    s_waker_invoke = invoke;
    if (!s_waker_bh) {
        s_waker_bh = qemu_bh_new(p0_waker_invoke_now, NULL);
    }
    if (getenv("P0_LOOPPERF") && !s_loopTimer) {
        s_loopTimer = timer_new_ns(QEMU_CLOCK_REALTIME, p0_loop_gap_cb, NULL);
        timer_mod(s_loopTimer, qemu_clock_get_ns(QEMU_CLOCK_REALTIME) + 2000000);
    }
    if (getenv("P0_WAKEPERF") && !s_zeroTimer) {
        s_zeroTimer = timer_new_ns(QEMU_CLOCK_REALTIME, p0_zero_timer_cb, NULL);
    }
    if (!s_waker_timer) {
        s_waker_timer = timer_new_ms(QEMU_CLOCK_REALTIME, p0_waker_timer_cb, NULL);
    }
}

static void p0_waker_uninstall(void* dcr)
{
    (void)dcr;
    if (s_waker_timer) {
        timer_del(s_waker_timer);
        timer_free(s_waker_timer);
        s_waker_timer = NULL;
    }
    s_waker_invoke = NULL;
    s_waker_ctx = NULL;
}

static void p0_waker_start(void* dcr, uint64_t timeoutMs)
{
    static int wakePerf = -1;
    (void)dcr;
    if (wakePerf < 0) wakePerf = getenv("P0_WAKEPERF") != NULL;
    (void)timeoutMs; /* 官方 PipeWaker::startWithTimeout 忽略 timeout，
                       直接 mTimer->startAbsolute(0) 立即触发。 */
    /* 线程安全：BH 用 eventfd 唤醒主循环，不持 BQL，也不会排在 vCPU 后面。 */
    if (s_waker_bh) {
        if (wakePerf && !s_bqlWaitStartNs) {
            s_bqlWaitStartNs = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            qemu_mutex_lock_iothread();
            uint64_t got = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            qemu_mutex_unlock_iothread();
            s_bqlSumNs += got - s_bqlWaitStartNs;
            s_bqlWaitStartNs = 0;
            if (++s_bqlCnt % 200 == 0) {
                fprintf(stderr, "[p0-wk-lat] bqlwait n=%d avg=%lluus\n", s_bqlCnt,
                        (unsigned long long)(s_bqlSumNs / s_bqlCnt / 1000));
                fflush(stderr);
            }
        }
        if (wakePerf && !s_wakeStartNs) {
            s_wakeStartNs = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        }
        qemu_bh_schedule(s_waker_bh);
        if (wakePerf && s_zeroTimer && !s_zeroStartNs) {
            s_zeroStartNs = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            /* 0 延时定时器对照探针：必须在 BQL 下 timer_mod */
            qemu_mutex_lock_iothread();
            timer_mod(s_zeroTimer, qemu_clock_get_ns(QEMU_CLOCK_REALTIME));
            qemu_mutex_unlock_iothread();
        }
        return;
    }
    if (!s_waker_timer) {
        return;
    }
    qemu_mutex_lock_iothread();
    timer_mod(s_waker_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME));
    qemu_mutex_unlock_iothread();
}

void p0_pipe_waker_install_hooks(void)
{
    static const struct P0PipeWakerHooks hooks = {
        p0_waker_install,
        p0_waker_uninstall,
        p0_waker_start,
    };
    p0_set_pipe_waker_hooks(&hooks);
}
