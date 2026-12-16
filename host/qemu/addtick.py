p='hw/misc/p0_qemud_service.cpp'
s=open(p,encoding='utf-8').read()

# forward decls for C timer + global sensor pipe
s=s.replace('''namespace {

/* Official sensors list mask''','''extern "C" {
void p0_qemud_timer_start(int delay_ms);
void p0_qemud_timer_stop(void);
}

namespace {

/* Official sensors list mask''')

# globals + tick function declaration inside namespace
s=s.replace('''class QemudPipe : public android::AndroidPipe {
public:''','''class QemudPipe;

/* 当前打开的 sensors 数据通道（官方 _hwSensorClient 的等价物） */
QemudPipe* gSensorsPipe = nullptr;

class QemudPipe : public android::AndroidPipe {
public:''')

# on close: clear sensor pipe
s=s.replace('''        qlog("[qemud] %s closed reason=%d", mChannel.c_str(), (int)reason);
        delete this;''','''        qlog("[qemud] %s closed reason=%d", mChannel.c_str(), (int)reason);
        if (this == gSensorsPipe) {
            p0_qemud_timer_stop();
            gSensorsPipe = nullptr;
        }
        delete this;''')

# constructor: register sensor pipe
s=s.replace('''        : android::AndroidPipe(hwPipe, svc), mChannel(channel) {}''','''        : android::AndroidPipe(hwPipe, svc), mChannel(channel)
    {
        if (mChannel == "sensors") {
            gSensorsPipe = this;
        }
    }''')

# set-delay: start timer
s=s.replace('''            mDelayMs = atoi(msg.c_str() + 10);
            qlog("[qemud] sensors set-delay=%d", mDelayMs);
            return;''','''            mDelayMs = atoi(msg.c_str() + 10);
            qlog("[qemud] sensors set-delay=%d", mDelayMs);
            p0_qemud_timer_start(mDelayMs);
            return;''')

# set: restart tick immediately like official
s=s.replace('''            if (enable) {
                mEnabledMask |= sensorBit(name);
            } else {
                mEnabledMask &= ~sensorBit(name);
            }
            return;''','''            if (enable) {
                mEnabledMask |= sensorBit(name);
            } else {
                mEnabledMask &= ~sensorBit(name);
            }
            if (mEnabledMask != 0) {
                p0_qemud_timer_start(mDelayMs);
            }
            return;''')

# add public tick method before private:
s=s.replace('''private:
    void parseFrames()''','''    /* 官方 _hwSensorClient_tick 的等价：按顺序发各传感器值，再发 guest-sync/sync */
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
        char buf[64];
        snprintf(buf, sizeof(buf), "guest-sync:%lld", (long long)now_ns);
        reply(buf);
        snprintf(buf, sizeof(buf), "sync:%lld", (long long)(now_ns / 1000));
        reply(buf);
        if (mEnabledMask != 0) {
            p0_qemud_timer_start(mDelayMs);
        }
    }

private:
    void parseFrames()''')

# expose tick at end of anonymous namespace
s=s.replace('''}  // namespace

extern "C" void p0_qemud_service_register(void)''','''}  // namespace

extern "C" void p0_qemud_sensors_tick(int64_t now_ns)
{
    if (gSensorsPipe) {
        gSensorsPipe->tick(now_ns);
    }
}

extern "C" void p0_qemud_service_register(void)''')
open(p,'w',encoding='utf-8',newline='').write(s)
print('ok')
