p='hw/misc/p0_qemud_service.cpp'
s=open(p,encoding='utf-8').read()

s=s.replace('''#include <ctype.h>''','''#include <atomic>
#include <chrono>
#include <ctype.h>
#include <mutex>
#include <thread>''')

s=s.replace('''extern "C" {
void p0_qemud_timer_init(void);
void p0_qemud_timer_start(int delay_ms);
void p0_qemud_timer_stop(void);
}

namespace {

/* Official sensors list mask''','''namespace {

/* ---------------------------------------------------------------------------
 * 传感器事件驱动的线程。
 * 官方的 _hwSensorClient_tick 跑在 emulator 的 looper 线程上；本树没有那套
 * looper，QEMU_CLOCK_VIRTUAL 的定时器在 WHPX+多线程下也不会被我们这层 arm 到，
 * 所以用同样语义的独立线程：按 set-delay 周期触发 tick。
 * ------------------------------------------------------------------------- */
std::atomic<bool> gTickStop{true};
std::atomic<int> gTickDelayMs{1000};
std::thread gTickThread;
QemudPipe* gSensorsPipe = nullptr;
std::mutex gTickMutex;

/* Official sensors list mask''')

s=s.replace('''class QemudPipe;

/* 当前打开的 sensors 数据通道（官方 _hwSensorClient 的等价物） */
QemudPipe* gSensorsPipe = nullptr;

class QemudPipe''','''class QemudPipe;

class QemudPipe''')

s=s.replace('''        if (this == gSensorsPipe) {
            p0_qemud_timer_stop();
            gSensorsPipe = nullptr;
        }''','''        if (this == gSensorsPipe) {
            gSensorsPipe = nullptr;
            gTickStop = true;
        }''')

s=s.replace('''            mDelayMs = atoi(msg.c_str() + 10);
            qlog("[qemud] sensors set-delay=%d", mDelayMs);
            p0_qemud_timer_start(mDelayMs);
            return;''','''            mDelayMs = atoi(msg.c_str() + 10);
            qlog("[qemud] sensors set-delay=%d", mDelayMs);
            gTickDelayMs = mDelayMs < 10 ? 10 : mDelayMs;
            startTickThread();
            return;''')

s=s.replace('''            if (mEnabledMask != 0) {
                p0_qemud_timer_start(mDelayMs);
            }
            return;''','''            if (mEnabledMask != 0) {
                gTickDelayMs = mDelayMs < 10 ? 10 : mDelayMs;
                startTickThread();
            }
            return;''')

s=s.replace('''        qlog("[qemud] sensors tick mask=%x queued=%zu", mEnabledMask,
             mOut.size());
        if (mEnabledMask != 0) {
            p0_qemud_timer_start(mDelayMs);
        }
    }''','''    }''')

s=s.replace('''private:
    void parseFrames()''','''private:
    static void startTickThread()
    {
        if (!gTickStop) {
            return;
        }
        gTickStop = false;
        if (gTickThread.joinable()) {
            gTickThread.join();
        }
        gTickThread = std::thread([] {
            while (!gTickStop) {
                std::this_thread::sleep_for(
                        std::chrono::milliseconds(gTickDelayMs.load()));
                if (gTickStop) {
                    break;
                }
                std::lock_guard<std::mutex> guard(gTickMutex);
                if (gSensorsPipe) {
                    const int64_t now_ns = (int64_t)
                            std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now()
                                            .time_since_epoch())
                                    .count();
                    gSensorsPipe->tick(now_ns);
                }
            }
        });
    }

    void parseFrames()''')

# tick(): re-arm handled by thread; log every call is too noisy -> drop log; keep
s=s.replace('''        char buf[64];
        snprintf(buf, sizeof(buf), "guest-sync:%lld", (long long)now_ns);''','''        qlog("[qemud] sensors tick mask=%x", mEnabledMask);
        char buf[64];
        snprintf(buf, sizeof(buf), "guest-sync:%lld", (long long)now_ns);''')

open(p,'w',encoding='utf-8',newline='').write(s)
print('ok')
