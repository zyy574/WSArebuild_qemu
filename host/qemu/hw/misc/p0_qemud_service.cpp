// P0 local port of official platform/external/qemu qemud over AndroidPipe:
//   android/emu/hardware/src/android/emulation/android_qemud.cpp  (pipe service)
//   .../qemud/android_qemud_client.cpp                            (pipe framing)
//   .../android/boot-properties.c                                 (boot-properties svc)
//   .../android/hw-sensors.cpp                                    (_hwSensorClient_receive)
//
// Framing (official QemudClient, QEMUD_PROTOCOL_PIPE): every message on the
// pipe is  "<4 hex chars length><payload>", both directions.
//   guest -> host : "000c" + "list-sensors"
// The channel is implied by the pipe service name: "pipe:qemud:<channel>".

#include "qemu/osdep.h"

#include "host-common/AndroidPipe.h"
#include "host-common/android_pipe_base.h"
#include "host-common/android_pipe_common.h"

#include <atomic>
#include <chrono>
#include <ctype.h>
#include <mutex>
#include <thread>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

static const char* qemud_log_path = "log\\p0-qemud.txt";

static void qlog(const char* fmt, ...)
{
    static FILE* s_log = nullptr;
    static bool inited = false;
    if (!inited) {
        inited = true;
        if (getenv("P0_QEMUD_LOG")) {
            s_log = fopen(qemud_log_path, "a");
        }
    }
    if (!s_log) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(s_log, fmt, ap);
    va_end(ap);
    fputc('\n', s_log);
    fflush(s_log);
}

namespace {

/* ---------------------------------------------------------------------------
 * 传感器事件驱动的线程。
 * 官方的 _hwSensorClient_tick 跑在 emulator 的 looper 线程上；本树没有那套
 * looper，QEMU_CLOCK_VIRTUAL 的定时器在 WHPX+多线程下也不会被我们这层 arm 到，
 * 所以用同样语义的独立线程：按 set-delay 周期触发 tick。
 * ------------------------------------------------------------------------- */
class QemudPipe;

std::atomic<bool> gTickStop{true};
std::atomic<int> gTickDelayMs{1000};
std::thread gTickThread;
QemudPipe* gSensorsPipe = nullptr;
std::mutex gTickMutex;

/* Official sensors list mask for the AVD hardware config we boot with
 * (hw.accelerometer / gyroscope / magnetic_field(+uncalibrated) /
 *  gyroscope_uncalibrated / orientation / temperature / proximity / light /
 *  pressure / humidity / accelerometer_uncalibrated all true).
 * AndroidSensor order = hw-sensors.h SENSORS_LIST. */
constexpr int kSensorsMask = 133119; /* 0x207ff */

class QemudPipe : public android::AndroidPipe {
public:
    QemudPipe(void* hwPipe, Service* svc, const std::string& channel)
        : android::AndroidPipe(hwPipe, svc), mChannel(channel)
    {
        if (mChannel == "sensors") {
            gSensorsPipe = this;
        }
    }

    void onGuestClose(PipeCloseReason reason) override
    {
        qlog("[qemud] %s closed reason=%d", mChannel.c_str(), (int)reason);
        if (this == gSensorsPipe) {
            gSensorsPipe = nullptr;
            gTickStop = true;
        }
        delete this;
    }

    unsigned onGuestPoll() const override
    {
        /* boot-properties 的应答不能在 onGuestSend 里直接写 mOut + signalWake
         * （在 send 回调里重入 pipe 触发了宿主侧崩溃：libGLESv2 av）。
         * 改成在这里把待发队列搬进 mOut，只返回 POLL_IN 让 guest 自己读走。 */
        const_cast<QemudPipe*>(this)->drainPending();
        return mOut.empty() ? PIPE_POLL_OUT : (PIPE_POLL_IN | PIPE_POLL_OUT);
    }

    void onGuestWantWakeOn(int flags) override { (void)flags; }

    int onGuestRecv(AndroidPipeBuffer* buffers, int numBuffers) override
    {
        if (mOut.empty()) {
            return PIPE_ERROR_AGAIN;
        }
        qlog("[qemud] %s guest read %zu bytes left", mChannel.c_str(),
             mOut.size() - mOutPos);
        int done = 0;
        for (int i = 0; i < numBuffers; ++i) {
            size_t n = buffers[i].size;
            if (n > mOut.size() - mOutPos) {
                n = mOut.size() - mOutPos;
            }
            if (!n) {
                break;
            }
            memcpy(buffers[i].data, mOut.data() + mOutPos, n);
            mOutPos += n;
            done += (int)n;
        }
        if (mOutPos >= mOut.size()) {
            mOut.clear();
            mOutPos = 0;
        }
        return done ? done : PIPE_ERROR_AGAIN;
    }

    int onGuestSend(const AndroidPipeBuffer* buffers, int numBuffers,
                    void** newPipePtr) override
    {
        (void)newPipePtr;
        int total = 0;
        for (int i = 0; i < numBuffers; ++i) {
            mIn.append((const char*)buffers[i].data, buffers[i].size);
            total += (int)buffers[i].size;
        }
        parseFrames();
        return total;
    }

    /* 官方 _hwSensorClient_tick 的等价：按顺序发各传感器值，再发 guest-sync/sync */
    void tick(int64_t now_ns)
    {
        static const struct {
            int bit;
            const char* text;
        } kEvents[] = {
            {1 << 0, "acceleration:0:9.8:0"},
            {1 << 1, "gyroscope:0:0:0"},
            {1 << 2, "magnetic:45:-20:0"},
            {1 << 3, "orientation:0:0:0"},
            {1 << 4, "temperature:25"},
            {1 << 5, "proximity:1"},
            {1 << 6, "light:0"},
            {1 << 7, "pressure:1013.25"},
            {1 << 8, "humidity:55"},
            {1 << 9, "magnetic-uncalibrated:45:-20:0"},
            {1 << 10, "gyroscope-uncalibrated:0:0:0"},
            {1 << 17, "acceleration-uncalibrated:0:9.8:0"},
        };
        for (const auto& e : kEvents) {
            if (mEnabledMask & e.bit) {
                reply(e.text);
            }
        }
        qlog("[qemud] sensors tick mask=%x", mEnabledMask);
        char buf[64];
        snprintf(buf, sizeof(buf), "guest-sync:%lld", (long long)now_ns);
        reply(buf);
        snprintf(buf, sizeof(buf), "sync:%lld", (long long)(now_ns / 1000));
        reply(buf);
    }

private:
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

    void parseFrames()
    {
        while (mIn.size() >= 4) {
            char hdr[5] = {0};
            memcpy(hdr, mIn.data(), 4);
            bool ok = true;
            for (int i = 0; i < 4; ++i) {
                if (!isxdigit((unsigned char)hdr[i])) {
                    ok = false;
                }
            }
            if (!ok) {
                qlog("[qemud] %s bad frame header [%s], dropping",
                     mChannel.c_str(), hdr);
                mIn.clear();
                return;
            }
            const unsigned len = (unsigned)strtoul(hdr, nullptr, 16);
            if (mIn.size() < 4 + len) {
                return;
            }
            std::string msg = mIn.substr(4, len);
            mIn.erase(0, 4 + len);
            qlog("[qemud] %s recv len=%u '%s'", mChannel.c_str(), len,
                 msg.c_str());
            handleMessage(msg);
        }
    }

    void drainPending()
    {
        if (!mPending.empty() && mOut.empty()) {
            for (auto& s : mPending) {
                char hdr[8];
                snprintf(hdr, sizeof(hdr), "%04x", (unsigned)s.size());
                mOut.append(hdr, 4);
                mOut.append(s);
            }
            mOutPos = 0;
            mPending.clear();
        }
    }

    void reply(const std::string& msg)
    {
        char hdr[8];
        snprintf(hdr, sizeof(hdr), "%04x", (unsigned)msg.size());
        mOut.append(hdr, 4);
        mOut.append(msg);
        signalWake(PIPE_WAKE_READ);
    }

    void handleMessage(const std::string& msg)
    {
        if (mChannel == "sensors") {
            handleSensors(msg);
        } else if (mChannel == "boot-properties") {
            /* 官方 android/boot-properties.c：
             *   guest 发 "list"，host 逐条回 "<name>=<value>\0"，最后回一个
             *   只含 NUL 的空串结束。guest 侧 /vendor/bin/qemu-props 收到后
             *   逐条 setprop。
             *
             * P0 wifi：官方 emulator 就是用这条通道把 vendor.net.wifi_mac_prefix
             * 送进 guest（该属性不在任何镜像里，只出自 host），
             * 再由 init.ranchu-net.sh 拿它调 /vendor/bin/mac80211_create_radios。
             * 官方实测 wlan0 MAC = 02:15:b2:00:00:00 → 前缀 5554（=控台端口）。 */
            if (msg.compare(0, 4, "list") == 0) {
                static const char* kProps[] = {
                    "vendor.net.wifi_mac_prefix=5554",
                };
                for (const char* p : kProps) {
                    reply(std::string(p, strlen(p) + 1)); /* 含结尾 NUL */
                }
                reply(std::string("\0", 1));              /* 列表结束 */
                qlog("[qemud] boot-properties sent %zu props",
                     sizeof(kProps) / sizeof(kProps[0]));
            }
        } else if (mChannel == "camera") {
            /* camera-service: "list" -> list of camera ids terminated by NUL. */
            if (msg == "list") {
                reply(std::string("\0", 1));
            }
        } else {
            qlog("[qemud] %s unhandled '%s'", mChannel.c_str(), msg.c_str());
        }
    }

    void handleSensors(const std::string& msg)
    {
        if (msg == "list-sensors") {
            char buf[16];
            snprintf(buf, sizeof(buf), "%d", kSensorsMask);
            reply(buf);
            return;
        }
        if (msg == "wake") {
            reply("wake");
            return;
        }
        if (msg.compare(0, 10, "set-delay:") == 0) {
            mDelayMs = atoi(msg.c_str() + 10);
            qlog("[qemud] sensors set-delay=%d", mDelayMs);
            gTickDelayMs = mDelayMs < 10 ? 10 : mDelayMs;
            startTickThread();
            return;
        }
        if (msg.compare(0, 4, "set:") == 0) {
            const size_t colon = msg.find(':', 4);
            if (colon == std::string::npos) {
                return;
            }
            const std::string name = msg.substr(4, colon - 4);
            const bool enable = atoi(msg.c_str() + colon + 1) != 0;
            qlog("[qemud] sensors set:%s:%d", name.c_str(), (int)enable);
            if (enable) {
                mEnabledMask |= sensorBit(name);
            } else {
                mEnabledMask &= ~sensorBit(name);
            }
            if (mEnabledMask != 0) {
                gTickDelayMs = mDelayMs < 10 ? 10 : mDelayMs;
                startTickThread();
            }
            return;
        }
        qlog("[qemud] sensors unhandled '%s'", msg.c_str());
    }

    /* SENSORS_LIST order, see hw-sensors.h */
    static int sensorBit(const std::string& name)
    {
        static const char* kNames[] = {
            "acceleration", "gyroscope", "magnetic-field", "orientation",
            "temperature", "proximity", "light", "pressure", "humidity",
            "magnetic-field-uncalibrated", "gyroscope-uncalibrated",
            "hinge-angle0", "hinge-angle1", "hinge-angle2", "heart-rate",
            "rgbc-light", "wrist-tilt", "acceleration-uncalibrated",
        };
        for (int i = 0; i < (int)(sizeof(kNames) / sizeof(kNames[0])); ++i) {
            if (name == kNames[i]) {
                return 1 << i;
            }
        }
        return 0;
    }

    std::string mChannel;
    std::string mIn;
    std::vector<std::string> mPending;
    std::string mOut;
    size_t mOutPos = 0;
    int mDelayMs = 0;
    int mEnabledMask = 0;
};

class QemudService : public android::AndroidPipe::Service {
public:
    QemudService() : Service("qemud") {}

    android::AndroidPipe* create(void* hwPipe, const char* args,
                                 enum AndroidPipeFlags flags) override
    {
        (void)flags;
        const std::string channel = args ? args : "";
        qlog("[qemud] created channel='%s'", channel.c_str());
        return new QemudPipe(hwPipe, this, channel);
    }
};

}  // namespace

extern "C" void p0_qemud_sensors_tick(int64_t now_ns)
{
    if (gSensorsPipe) {
        gSensorsPipe->tick(now_ns);
    }
}

extern "C" void p0_qemud_service_register(void)
{
    static bool done = false;
    if (done) {
        return;
    }
    done = true;
    android::AndroidPipe::Service::add(
            std::unique_ptr<android::AndroidPipe::Service>(new QemudService()));
    qlog("[qemud] service registered");
}
