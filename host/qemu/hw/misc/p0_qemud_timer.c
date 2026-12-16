/* P0 local: 传感器事件定时器（官方 _hwSensorClient_tick 的 QEMU 等价物）。
 * 定时器在主线程（machine init）创建，之后由 pipe 服务按 set-delay 周期 arm。
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"

void p0_qemud_sensors_tick(int64_t now_ns);

static QEMUTimer *s_timer;

static void p0_qemud_tick(void *opaque)
{
    p0_qemud_sensors_tick(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
}

void p0_qemud_timer_init(void)
{
    if (!s_timer) {
        s_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, p0_qemud_tick, NULL);
    }
}

void p0_qemud_timer_start(int delay_ms)
{
    if (!s_timer) {
        return;
    }
    if (delay_ms < 10) {
        delay_ms = 10;
    }
    timer_mod(s_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                           (int64_t)delay_ms * 1000000);
}

void p0_qemud_timer_stop(void)
{
    if (s_timer) {
        timer_del(s_timer);
    }
}
