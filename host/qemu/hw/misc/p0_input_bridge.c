/*
 * P0: 宿主窗口鼠标 -> guest 触摸设备（virtio-multitouch）。
 *
 * 两个坑，都已按 qemu 的规矩处理：
 * 1) QEMU 11 的 input 事件按 QemuConsole 路由，我们 -display none 没有图形
 *    console，qemu_input_queue_mtt(NULL,...) 会被静默丢掉；所以直接调
 *    virtio-input-hid.c 里记下的 multitouch 设备实例（p0_mt_touch）。
 * 2) WndProc 跑在窗口线程，而 virtio 队列必须在 QEMU 主循环（持 BQL）里动；
 *    直接在窗口线程 virtio_input_send 等于无锁改 virtqueue，事件全丢
 *    （实测宿主日志打出 touch 但 guest "Last Raw Touch" 一直是 0）。
 *    所以这里先用 aio_bh_schedule_oneshot 把事件丢到主循环再发。
 *
 * 单独放一个 C 文件的原因：include/qom/object.h 的 `const char *typename`
 * 参数名在 C++ 里是关键字，clang-cl 报 invalid parameter name。
 */
#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/aio.h"
#include "qemu/timer.h"
#include "ui/input.h"

bool p0_mt_try_send(int dev, int ax, int ay, int down);
bool p0_mt_dev_exists(int devIdx);

typedef struct P0TouchArg {
    int dev;
    int ax, ay, down;
    int press;          /* 1 = the initial DOWN of a swipe (up->down edge) */
    int timed;          /* 1 = synthesized wheel step, respect not_before_ns */
    int64_t not_before_ns;
    int64_t t_enq_ns;   /* host-clock enqueue time (timing diagnostics) */
    struct P0TouchArg *next;
} P0TouchArg;

/* 待发队列：窗口线程入队、主循环 BH 出队，GMutex 保护。
 * MOVE 洪流必须合并：每个触摸包占 8 个 virtio 事件元素，鼠标
 * 1000Hz 轮询下队列瞬间打爆 (queue_full)，松开事件被丢弃会让
 * guest 卡在按下状态（滑动误判长按/抽搐卡住）。down 事件只保留
 * 最新坐标，up 永远按序独立入队，保证松开必达。 */
static GMutex s_touch_lock;
static QEMUTimer *s_touch_retry_timer;
static bool s_touch_drain_active;
static int s_touch_backoff_ms;

static void p0_touch_lock_init_once(void)
{
    static gsize once;

    if (g_once_init_enter(&once)) {
        g_mutex_init(&s_touch_lock);
        g_once_init_leave(&once, 1);
    }
}

static P0TouchArg *s_touch_head;
static P0TouchArg *s_touch_tail;

/* 发送循环（BH 与退避定时器共用，主循环线程执行）：
 * 能发则连续发（guest 消费得快时零额外延迟、不降上限）；
 * guest 队列暂满时退避重试（1ms 起翻倍，上限 8ms），包留在桥接
 * 队列不丢。实际速率由 guest 空位决定，无固定采样率上限。
 * 注意：timer_mod 只在主循环线程调用（本函数）；窗口线程只入队
 * 并用线程安全的 aio_bh_schedule_oneshot 唤起本函数。 */
/* Per-swipe timing diagnostics (env P0_TOUCH_TIMING=1): enqueue->send
 * delay per entry, printed on each sent UP. Reveals BH drain latency
 * bursts that make guest see moves in bunches (stutter/overshoot). */
static int64_t s_tmg_sum_ns;
static int64_t s_tmg_max_ns;
static int s_tmg_count;
static int s_tmg_coalesced;

/* Wheel synthesis state per device: p0_input_wheel() accumulates signed
 * normalized distance; the drain emits paced steps from here so a
 * continuous roll stays ONE touch gesture (DOWN ... steps ... UP after
 * a 140ms stationary dwell) instead of grab/release cycling per notch.
 * Manual contact
 * (p0_input_touch_multi with down=1) cancels pending wheel distance. */
static void p0_touch_drain(void *opaque);
static bool s_down[4];

typedef struct P0WheelState {
    bool active;
    bool down_sent;
    bool pending_up;
    int axis;        /* 0 = Y, 1 = X (rotated host window scrolls on X) */
    int fixed;       /* normalized coordinate on the other axis */
    int cur;         /* normalized coordinate along the scrolling axis */
    int stepNorm;   /* cruise step, normalized */
    int incNorm;    /* accel: step change per tick, normalized */
    int velNorm;    /* current signed step per tick, normalized */
    int remain;
    int64_t step_ns; /* tick period = target display vsync period */
    int64_t next_ns;
    int64_t up_at_ns;
} P0WheelState;
static P0WheelState s_wheel[4];

/* Dwell between the last synthesized step and UP. Must exceed the
 * guest VelocityTracker window (100ms) so the release velocity it
 * computes washes out to ~0; with a short dwell the tail steps still
 * averaged ~800px/s at UP, the guest flung the content past the
 * target, and the next DOWN cut that fling off abruptly (visible
 * bounce at both gesture end and start). The finger is stationary
 * during the dwell, so longer dwell costs no visual latency and
 * merges slow rolls into one gesture better. */
#define P0_WHEEL_IDLE_NS (140 * 1000 * 1000)
/* Tick period per device = guest vsync period (all displays 120Hz
 * after the vendor HWC 160->120Hz constant patch) so each presented
 * frame advances by exactly one step instead of beating against
 * vsync (free-running 4/8ms ticks made some frames take two steps
 * and others none). Step sizes derive from velocities (px/s) times
 * the per-device tick period. */
static const int64_t s_wheel_step_ns[4] = { 8333333, 8333333, 8333333, 8333333 };
#define P0_WHEEL_VEL_MAX_PX_S 1750
#define P0_WHEEL_ACCEL_PX_S2 12000

/* Integer sqrt (floor) for the braking-distance curve. */
static int p0_wheel_isqrt(int64_t x)
{
    int64_t r = 0;
    int64_t bit = (int64_t)1 << 62;
    while (bit > x) {
        bit >>= 2;
    }
    while (bit) {
        if (x >= r + bit) {
            x -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return (int)r;
}

static bool p0_wheel_service(int64_t *out_wake_ns)
{
    bool any_active = false;
    int64_t earliest = INT64_MAX;
    const int64_t now_ns = qemu_clock_get_ns(QEMU_CLOCK_HOST);
    for (int dev = 0; dev < 4; dev++) {
        P0WheelState *w = &s_wheel[dev];
        bool active, pending_up, down_sent;
        int axis, fixed, cur, stepNorm, remain;
        int incNorm = 1, velNorm = 0;
        int64_t next_ns, up_at_ns, step_ns = 6250000;
        g_mutex_lock(&s_touch_lock);
        active = w->active;
        pending_up = w->pending_up;
        down_sent = w->down_sent;
        axis = w->axis;
        fixed = w->fixed;
        cur = w->cur;
        stepNorm = w->stepNorm;
        incNorm = w->incNorm;
        velNorm = w->velNorm;
        remain = w->remain;
        step_ns = w->step_ns;
        next_ns = w->next_ns;
        up_at_ns = w->up_at_ns;
        g_mutex_unlock(&s_touch_lock);
        if (!active) {
            continue;
        }
        any_active = true;
        if (remain != 0) {
            if (now_ns >= next_ns) {
                const int mag = remain > 0 ? remain : -remain;
                const int dir = remain > 0 ? 1 : -1;
                int magVel = velNorm >= 0 ? velNorm : -velNorm;
                int newVel;
                if ((velNorm > 0 && dir < 0) || (velNorm < 0 && dir > 0)) {
                    /* Reversal: brake the old velocity to zero first. */
                    magVel = magVel > incNorm ? magVel - incNorm : 0;
                    newVel = velNorm > 0 ? magVel : -magVel;
                } else {
                    /* Trapezoidal profile: accelerate at a constant
                     * rate toward cruise, or follow the constant-
                     * deceleration braking curve v = sqrt(2*a*s)
                     * into the target. The per-tick step change stays
                     * one constant increment, which removes the
                     * judder of the old ramp + exponential taper. */
                    const int allow = p0_wheel_isqrt(2 * (int64_t)incNorm * mag);
                    if (magVel < allow) {
                        magVel += incNorm;
                        if (magVel > stepNorm) {
                            magVel = stepNorm;
                        }
                    } else if (magVel > allow) {
                        magVel -= incNorm;
                        if (magVel < allow) {
                            magVel = allow;
                        }
                    }
                    newVel = dir * magVel;
                }
                int stepMag = magVel;
                if (((newVel > 0 && dir > 0) || (newVel < 0 && dir < 0)) &&
                    stepMag > mag) {
                    stepMag = mag;
                }
                const int step = newVel >= 0 ? stepMag : -stepMag;
                if (!down_sent) {
                    if (!p0_mt_try_send(dev, axis == 0 ? fixed : cur,
                                        axis == 0 ? cur : fixed, 1)) {
                        earliest = now_ns + step_ns;
                        continue;
                    }
                    g_mutex_lock(&s_touch_lock);
                    s_wheel[dev].down_sent = true;
                    s_down[dev] = true;
                    g_mutex_unlock(&s_touch_lock);
                    down_sent = true;
                }
                if (p0_mt_try_send(dev, axis == 0 ? fixed : cur + step,
                                   axis == 0 ? cur + step : fixed, 1)) {
                    g_mutex_lock(&s_touch_lock);
                    s_wheel[dev].cur += step;
                    s_wheel[dev].remain -= step;
                    s_wheel[dev].velNorm = newVel;
                    s_wheel[dev].next_ns = now_ns + step_ns;
                    if (s_wheel[dev].remain == 0) {
                        s_wheel[dev].pending_up = true;
                        s_wheel[dev].up_at_ns = now_ns + P0_WHEEL_IDLE_NS;
                        if (s_wheel[dev].up_at_ns < earliest) {
                            earliest = s_wheel[dev].up_at_ns;
                        }
                    } else if (s_wheel[dev].next_ns < earliest) {
                        earliest = s_wheel[dev].next_ns;
                    }
                    g_mutex_unlock(&s_touch_lock);
                } else {
                    earliest = now_ns + step_ns;
                }
            } else if (next_ns < earliest) {
                earliest = next_ns;
            }
        } else if (pending_up) {
            if (now_ns >= up_at_ns) {
                if (p0_mt_try_send(dev, axis == 0 ? fixed : cur,
                                   axis == 0 ? cur : fixed, 0)) {
                    g_mutex_lock(&s_touch_lock);
                    s_wheel[dev].active = false;
                    s_wheel[dev].down_sent = false;
                    s_wheel[dev].pending_up = false;
                    s_wheel[dev].velNorm = 0;
                    s_down[dev] = false;
                    g_mutex_unlock(&s_touch_lock);
                } else {
                    earliest = now_ns + step_ns;
                }
            } else if (up_at_ns < earliest) {
                earliest = up_at_ns;
            }
        }
    }
    if (any_active && earliest != INT64_MAX) {
        *out_wake_ns = earliest;
        return true;
    }
    return false;
}

/* ax/ay0 are already normalized to 0..0x7fff.  axis selects which
 * normalized coordinate advances (0 = Y, 1 = X); span is the pixel extent
 * along that axis (used to convert totalPx / velocity to normalized units). */
void p0_input_wheel(int dev, int ax, int ay0, int span, int axis, int totalPx)
{
    if (dev < 0 || dev >= 4 || span <= 1) {
        return;
    }
    if (!p0_mt_dev_exists(dev)) {
        return;
    }
    const int64_t scale = 32767;
    const int64_t step_ns = s_wheel_step_ns[dev];
    int totalNorm = (int)((int64_t)totalPx * scale / (span - 1));
    p0_touch_lock_init_once();
    g_mutex_lock(&s_touch_lock);
    P0WheelState *w = &s_wheel[dev];
    if (!w->active) {
        int v;
        w->axis = axis ? 1 : 0;
        w->fixed = axis ? ay0 : ax;
        w->cur = axis ? ax : ay0;
        w->step_ns = step_ns;
        v = (int)((int64_t)P0_WHEEL_VEL_MAX_PX_S * step_ns / 1000000000 * scale / (span - 1));
        w->stepNorm = v > 0 ? v : 1;
        {
            /* Accel per tick^2 in milli-px: A * dt^2, then to normalized. */
            const int64_t incMilli = (int64_t)P0_WHEEL_ACCEL_PX_S2 * step_ns *
                step_ns / 1000000000000000LL;
            v = (int)(incMilli * scale / ((span - 1) * 1000LL));
        }
        w->incNorm = v > 0 ? v : 1;
        w->velNorm = 0;
        w->remain = 0;
        w->down_sent = false;
        w->pending_up = false;
        w->active = true;
        w->next_ns = qemu_clock_get_ns(QEMU_CLOCK_HOST);
    }
    w->remain += totalNorm;
    w->pending_up = false;
    if (!s_touch_drain_active) {
        s_touch_drain_active = true;
        s_touch_backoff_ms = 0;
        aio_bh_schedule_oneshot(qemu_get_aio_context(), p0_touch_drain, NULL);
    }
    g_mutex_unlock(&s_touch_lock);
}

static void p0_touch_drain(void *opaque)
{
    (void)opaque;
    p0_touch_lock_init_once();
#ifdef _WIN32
    /* 本函数跑在主循环线程：BH 唤醒延迟直接变成触摸事件延迟。
     * 提一档优先级只改善唤醒时延（主循环多数时间睡在 poll 里）。 */
    static bool s_prio_done;
    if (!s_prio_done) {
        s_prio_done = true;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    }
#endif
    for (;;) {
        P0TouchArg *a;

        g_mutex_lock(&s_touch_lock);
        a = s_touch_head;
        g_mutex_unlock(&s_touch_lock);
        if (!a) {
            int64_t wake_ns = 0;
            if (p0_wheel_service(&wake_ns)) {
                if (!s_touch_retry_timer) {
                    s_touch_retry_timer = timer_new_ns(QEMU_CLOCK_HOST, p0_touch_drain, NULL);
                }
                timer_mod(s_touch_retry_timer, wake_ns);
                return;
            }
            s_touch_drain_active = false;
            return;
        }
        if (a->timed && a->not_before_ns > qemu_clock_get_ns(QEMU_CLOCK_HOST)) {
            if (!s_touch_retry_timer) {
                s_touch_retry_timer = timer_new_ns(QEMU_CLOCK_HOST, p0_touch_drain, NULL);
            }
            timer_mod(s_touch_retry_timer, a->not_before_ns);
            return;
        }
        if (!p0_mt_dev_exists(a->dev)) {
            /* No such touch device: drop permanently.  The retry path
             * below is only for a momentarily full guest queue; applying
             * it here would wed the queue head and block every later
             * touch on all displays. */
            g_mutex_lock(&s_touch_lock);
            s_touch_head = a->next;
            if (!s_touch_head) {
                s_touch_tail = NULL;
                s_touch_drain_active = false;
            }
            g_mutex_unlock(&s_touch_lock);
            g_free(a);
            continue;
        }
        if (!p0_mt_try_send(a->dev, a->ax, a->ay, a->down)) {
            if (!s_touch_retry_timer) {
                /* ns timer: timer_mod below takes qemu_clock_get_ns() values.
                 * timer_new_ms's scale (1e6) multiplied the epoch-ns expire
                 * into int64 overflow, so the timer was permanently expired
                 * and re-fired every main-loop pass (freeze + elem leak). */
                s_touch_retry_timer = timer_new_ns(QEMU_CLOCK_HOST, p0_touch_drain, NULL);
            }
            s_touch_backoff_ms = s_touch_backoff_ms > 0 ? s_touch_backoff_ms * 2 : 1;
            if (s_touch_backoff_ms > 8) {
                s_touch_backoff_ms = 8;
            }
            timer_mod(s_touch_retry_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_HOST) +
                      (int64_t)s_touch_backoff_ms * 1000 * 1000);
            return;
        }
        s_touch_backoff_ms = 0;
        {
            int64_t hold_ns = qemu_clock_get_ns(QEMU_CLOCK_HOST) - a->t_enq_ns;
            if (hold_ns > 0) {
                s_tmg_sum_ns += hold_ns;
                if (hold_ns > s_tmg_max_ns) {
                    s_tmg_max_ns = hold_ns;
                }
                s_tmg_count++;
            }
            if (!a->down) {
                if (getenv("P0_TOUCH_TIMING")) {
                    fprintf(stderr,
                            "[p0-touch-timing] events=%d coalesced=%d avghold=%lldus maxhold=%lldus\n",
                            s_tmg_count, s_tmg_coalesced,
                            (long long)(s_tmg_count ? s_tmg_sum_ns / s_tmg_count / 1000 : 0),
                            (long long)(s_tmg_max_ns / 1000));
                    fflush(stderr);
                }
                s_tmg_sum_ns = 0;
                s_tmg_max_ns = 0;
                s_tmg_count = 0;
                s_tmg_coalesced = 0;
            }
        }
        g_mutex_lock(&s_touch_lock);
        s_touch_head = a->next;
        if (!s_touch_head) {
            s_touch_tail = NULL;
            s_touch_drain_active = false;
        }
        g_mutex_unlock(&s_touch_lock);
        g_free(a);
    }
}

/* ax/ay 用 0..0x7fff 归一化（VIRTIO_INPUT_CFG_ABS_INFO 的 POSITION min/max） */
void p0_input_touch_multi(int dev, int ax, int ay, int down)
{
    P0TouchArg *a;

    if (dev < 0 || dev >= 4) {
        return;
    }
    if (!p0_mt_dev_exists(dev)) {
        return;  /* output-only pseudo-window etc.: never enqueue */
    }
    if (!down && !s_down[dev]) {
        return;
    }
    bool is_press = down && !s_down[dev];
    s_down[dev] = down ? true : false;

    p0_touch_lock_init_once();
    g_mutex_lock(&s_touch_lock);
    if (down) {
        /* Manual contact supersedes queued synthesized wheel steps for
         * this device: drop future timed entries (stale positions). */
        P0TouchArg **pp = &s_touch_head;
        const int64_t now_ns = qemu_clock_get_ns(QEMU_CLOCK_HOST);
        while (*pp) {
            P0TouchArg *e = *pp;
            if (e->dev == dev && e->timed && e->not_before_ns > now_ns) {
                *pp = e->next;
                g_free(e);
            } else {
                pp = &e->next;
            }
        }
        s_touch_tail = NULL;
        for (P0TouchArg *e = s_touch_head; e; e = e->next) {
            s_touch_tail = e;
        }
        /* Manual contact takes over the gesture: stop wheel steps. */
        s_wheel[dev].remain = 0;
        s_wheel[dev].pending_up = false;
        s_wheel[dev].active = false;
        s_wheel[dev].down_sent = false;
        s_wheel[dev].velNorm = 0;
    }
    if (down && s_touch_tail && s_touch_tail->dev == dev &&
        !s_touch_tail->timed && s_touch_tail->down && !s_touch_tail->press) {
        /* 只合并进待发的 MOVE 尾部。绝不合并进尚未发出的按下包：
         * 旧逻辑把整段滑动的移动都吸收进按下包坐标，排空滞后时
         * guest 收到 DOWN(终点)+UP，误判为落点点击。 */
        s_touch_tail->ax = ax;
        s_touch_tail->ay = ay;
        s_touch_tail->t_enq_ns = qemu_clock_get_ns(QEMU_CLOCK_HOST);
        s_tmg_coalesced++;
        g_mutex_unlock(&s_touch_lock);
        return;
    }
    a = g_new0(P0TouchArg, 1);
    a->dev = dev;
    a->ax = ax;
    a->ay = ay;
    a->down = down;
    a->press = is_press ? 1 : 0;
    a->t_enq_ns = qemu_clock_get_ns(QEMU_CLOCK_HOST);
    if (s_touch_tail) {
        s_touch_tail->next = a;
    } else {
        s_touch_head = a;
    }
    s_touch_tail = a;
    if (!s_touch_drain_active) {
        s_touch_drain_active = true;
        s_touch_backoff_ms = 0;
        aio_bh_schedule_oneshot(qemu_get_aio_context(), p0_touch_drain, NULL);
    }
    g_mutex_unlock(&s_touch_lock);
}

/* Keyboard lane (S3): host WM_KEYDOWN/UP (UI thread) -> BH on the main
 * loop -> qemu_input_event_send_key_linux(NULL, ...). NULL console routes
 * by handler mask to the virtio-keyboard device; the guest dispatcher
 * then routes by focused display. Caller translates VK -> evdev codes. */
typedef struct P0KeyArg {
    int code;
    int down;
    int64_t t_enq_ns;   /* host-clock enqueue time (timing diagnostics) */
    struct P0KeyArg *next;
} P0KeyArg;

/* Keyboard lane timing (env P0_KEY_TIMING=1): enqueue->BH-send delay,
 * aggregated and printed on each key-up. */
static int64_t s_keyt_sum_ns;
static int64_t s_keyt_max_ns;
static int s_keyt_count;

static P0KeyArg *s_key_head;
static P0KeyArg *s_key_tail;
static bool s_key_drain_active;

static void p0_key_drain(void *opaque)
{
    (void)opaque;
    for (;;) {
        P0KeyArg *a;
        g_mutex_lock(&s_touch_lock);
        a = s_key_head;
        if (a) {
            s_key_head = a->next;
            if (!s_key_head) {
                s_key_tail = NULL;
            }
        }
        g_mutex_unlock(&s_touch_lock);
        if (!a) {
            s_key_drain_active = false;
            return;
        }
        qemu_input_event_send_key_linux(NULL, (unsigned int)a->code, a->down != 0);
        qemu_input_event_sync();
        {
            static int s_key_timing = -1;
            if (s_key_timing < 0) {
                const char* e = getenv("P0_KEY_TIMING");
                s_key_timing = (e && atoi(e)) ? 1 : 0;
            }
            if (s_key_timing) {
                fprintf(stderr, "[p0-keysend] t=%lld code=%d down=%d\n",
                        (long long)(qemu_clock_get_ns(QEMU_CLOCK_HOST) / 1000000),
                        a->code, a->down);
                int64_t hold = qemu_clock_get_ns(QEMU_CLOCK_HOST) - a->t_enq_ns;
                s_keyt_sum_ns += hold;
                if (hold > s_keyt_max_ns) {
                    s_keyt_max_ns = hold;
                }
                s_keyt_count++;
                if (!a->down && s_keyt_count >= 4) {
                    fprintf(stderr,
                            "[p0-key] n=%d avg_us=%lld max_us=%lld\n",
                            s_keyt_count,
                            (long long)(s_keyt_sum_ns / s_keyt_count / 1000),
                            (long long)(s_keyt_max_ns / 1000));
                    fflush(stderr);
                    s_keyt_sum_ns = 0;
                    s_keyt_max_ns = 0;
                    s_keyt_count = 0;
                }
            }
        }
        g_free(a);
    }
}

void p0_input_key(int linuxCode, int down)
{
    P0KeyArg *a;
    if (linuxCode <= 0) {
        return;
    }
    /* S4 C3 (TK-S4-C): HOME / app-switch are dead by design in the final
     * window model -- the caption back button is the only navigation.
     * Drop here so every sender (physical keyboard VK_HOME path, caption
     * buttons, future callers) is covered in one place. BACK(158, caption)
     * and BACKSPACE(14) intentionally pass. */
    if (linuxCode == 102 /* KEY_HOME */ || linuxCode == 187 /* KEY_APP_SWITCH */) {
        return;
    }
    p0_touch_lock_init_once();
    a = g_new0(P0KeyArg, 1);
    a->code = linuxCode;
    a->down = down;
    a->t_enq_ns = qemu_clock_get_ns(QEMU_CLOCK_HOST);
    g_mutex_lock(&s_touch_lock);
    if (s_key_tail) {
        s_key_tail->next = a;
    } else {
        s_key_head = a;
    }
    s_key_tail = a;
    if (!s_key_drain_active) {
        s_key_drain_active = true;
        aio_bh_schedule_oneshot(qemu_get_aio_context(), p0_key_drain, NULL);
    }
    g_mutex_unlock(&s_touch_lock);
}

/* Timed entry (synthesized wheel step): the BH drain releases it at
 * not_before_ns instead of immediately. No coalescing. */
void p0_input_touch_timed(int dev, int ax, int ay, int down, int delayMs)
{
    P0TouchArg *a;

    if (dev < 0 || dev >= 4) {
        return;
    }
    if (!p0_mt_dev_exists(dev)) {
        return;
    }
    if (!down && !s_down[dev]) {
        return;
    }
    bool is_press = down && !s_down[dev];
    s_down[dev] = down ? true : false;

    p0_touch_lock_init_once();
    a = g_new0(P0TouchArg, 1);
    a->dev = dev;
    a->ax = ax;
    a->ay = ay;
    a->down = down;
    a->press = is_press ? 1 : 0;
    a->timed = 1;
    a->t_enq_ns = qemu_clock_get_ns(QEMU_CLOCK_HOST);
    a->not_before_ns = a->t_enq_ns + (int64_t)delayMs * 1000 * 1000;
    g_mutex_lock(&s_touch_lock);
    if (s_touch_tail) {
        s_touch_tail->next = a;
    } else {
        s_touch_head = a;
    }
    s_touch_tail = a;
    if (!s_touch_drain_active) {
        s_touch_drain_active = true;
        s_touch_backoff_ms = 0;
        aio_bh_schedule_oneshot(qemu_get_aio_context(), p0_touch_drain, NULL);
    }
    g_mutex_unlock(&s_touch_lock);
}

void p0_input_touch(int ax, int ay, int down)
{
    p0_input_touch_multi(0, ax, ay, down);
}

bool p0_input_dev_exists(void)
{
    return true;
}
