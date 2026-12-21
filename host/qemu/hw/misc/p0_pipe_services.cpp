/*
 * P0 P3.5：照官方补 guest 需要、但本树缺的 AndroidPipe 服务。
 *
 * 官方（output/emufork/qemu android/*）在 qemu-setup 阶段注册的服务名至少有：
 *   opengles（已由 p0_gfx_host.cpp 提供）、refcount、GLProcessPipe、logcat、
 *   clipboard、qemud:adb / qemud:adb-debug（adb 需要）。
 * 本树此前只注册了 opengles，guest 侧 HWC3/SurfaceFlinger/gralloc-refcount 打开
 * 其它服务时会拿到 "service not found"，进程直接 abort(signal 6)，而 kernel 日志
 * 里只留一行 "received signal 6"，看不到原因（guest logcat 通道也还没通）。
 *
 * 这里先按官方语义把 refcount / GLProcessPipe / logcat 注册上：
 *   - refcount：guest 只写不读（发 "release ref" 通知），host 侧只记日志不做事；
 *   - GLProcessPipe：同理，只收 guest 的清理通知；
 *   - logcat：官方就是"只收 guest 写、写到输出流"，见 LogcatPipe.cpp。
 * 全部受 P0_PIPE_SVC_LOG 控制地记日志，默认静默。
 */
#include "qemu/osdep.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "host-common/AndroidPipe.h"

/* 官方 GLProcessPipe.cpp:97 -> android_onGuestGraphicsProcessCreate(m_uniqueId)，
 * 宿主在此建立该 guest 进程的图形资源表（gfxstream 的 ProcessResources）。 */
extern "C" void p0_gfx_process_create(unsigned long long id);
extern "C" void p0_gfx_process_cleanup(unsigned long long id);
extern "C" void p0_gfx_on_last_color_buffer_ref(unsigned int handle);

namespace {

static FILE *s_log;
static bool s_logEnabled;

static void svc_log(const char *fmt, ...)
{
    if (!s_logEnabled) {
        return;
    }
    if (!s_log) {
        const char *dir = getenv("WSAREBUILD_LOG_DIR");
        char path[1024];
        if (!dir || !*dir) dir = "log";
        snprintf(path, sizeof(path), "%s/p0-pipe-svc.txt", dir);
        s_log = fopen(path, "a");
        if (!s_log) {
            return;
        }
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(s_log, fmt, ap);
    va_end(ap);
    fputc('\n', s_log);
    fflush(s_log);
}

/* 官方 refcount / GLProcessPipe：guest 写、host 收；不向 guest 回数据。 */
class SinkPipe : public android::AndroidPipe {
public:
    SinkPipe(void *hwPipe, Service *svc) : android::AndroidPipe(hwPipe, svc) {}
    void onGuestClose(PipeCloseReason reason) override
    {
        svc_log("[pipe-svc] %s close reason=%d", name(), (int)reason);
        delete this;
    }
    unsigned onGuestPoll() const override { return PIPE_POLL_OUT; }
    void onGuestWantWakeOn(int flags) override { (void)flags; }
    int onGuestRecv(AndroidPipeBuffer *buffers, int numBuffers) override
    {
        (void)buffers;
        (void)numBuffers;
        return PIPE_ERROR_IO;
    }
    int onGuestSend(const AndroidPipeBuffer *buffers, int numBuffers,
                    void **newPipePtr) override
    {
        (void)newPipePtr;
        int total = 0;
        char hex[3 * 32 + 8];
        int hn = 0;
        for (int i = 0; i < numBuffers; ++i) {
            total += (int)buffers[i].size;
            for (size_t j = 0; j < buffers[i].size && hn < (int)sizeof(hex) - 4; ++j) {
                hn += snprintf(hex + hn, sizeof(hex) - hn, "%02x ",
                               (unsigned char)buffers[i].data[j]);
            }
        }
        hex[hn] = '\0';
        svc_log("[pipe-svc] %s send %d buf total=%d first=[%s]", name(), numBuffers,
                total, hex);
        return total;
    }
};

class SinkService : public android::AndroidPipe::Service {
public:
    explicit SinkService(const char *n) : Service(n) {}
    android::AndroidPipe *create(void *hwPipe, const char *args,
                                 enum AndroidPipeFlags flags) override
    {
        (void)args;
        (void)flags;
        svc_log("[pipe-svc] %s created", name().c_str());
        return new SinkPipe(hwPipe, this);
    }
};

/* 照官方 android/opengl/GLProcessPipe.cpp：
 * guest 先写确认码 100，宿主回一个 64 位进程唯一 ID（guest 读到它才算成功）。
 * 我们原来的 SinkPipe 只收不回，guest 的 read 拿不到 ID → 日志 "Process pipe failed"，
 * procUID 变 0，宿主侧也就没有 per-process 的图形资源归属。 */
class ProcessPipe : public android::AndroidPipe {
public:
    ProcessPipe(void *hwPipe, Service *svc) : android::AndroidPipe(hwPipe, svc)
    {
        p0_gfx_process_create(m_uniqueId);
    }

    void onGuestClose(PipeCloseReason reason) override
    {
        svc_log("[pipe-svc] GLProcessPipe close reason=%d id=%llu", (int)reason,
                (unsigned long long)m_uniqueId);
        p0_gfx_process_cleanup(m_uniqueId);
        delete this;
    }
    unsigned onGuestPoll() const override { return PIPE_POLL_IN | PIPE_POLL_OUT; }
    void onGuestWantWakeOn(int flags) override { (void)flags; }
    int onGuestRecv(AndroidPipeBuffer *buffers, int numBuffers) override
    {
        if (numBuffers < 1 || buffers[0].size < sizeof(m_uniqueId)) {
            return PIPE_ERROR_INVAL;
        }
        if (!m_hasData) {
            return PIPE_ERROR_AGAIN;
        }
        m_hasData = false;
        memcpy(buffers[0].data, &m_uniqueId, sizeof(m_uniqueId));
        return (int)sizeof(m_uniqueId);
    }
    int onGuestSend(const AndroidPipeBuffer *buffers, int numBuffers,
                    void **newPipePtr) override
    {
        (void)newPipePtr;
        if (numBuffers < 1 || buffers[0].size < 4) {
            return PIPE_ERROR_INVAL;
        }
        int32_t confirmInt = *((const int32_t *)buffers[0].data);
        svc_log("[pipe-svc] GLProcessPipe confirm=%d id=%llu", confirmInt,
                (unsigned long long)m_uniqueId);
        m_hasData = true;
        signalWake(PIPE_WAKE_READ);
        return (int)buffers[0].size;
    }

private:
    uint64_t m_uniqueId = ++s_headId;
    bool m_hasData = false;
    static inline uint64_t s_headId = 0;
};

class ProcessPipeService : public android::AndroidPipe::Service {
public:
    ProcessPipeService() : Service("GLProcessPipe") {}
    android::AndroidPipe *create(void *hwPipe, const char *args,
                                 enum AndroidPipeFlags flags) override
    {
        (void)args;
        (void)flags;
        svc_log("[pipe-svc] GLProcessPipe created");
        return new ProcessPipe(hwPipe, this);
    }
};

/* 照 aemu RefcountPipe：guest gralloc 每块 host ColorBuffer 打开一个 refcount
 * pipe 并写入 4 字节 hostHandle，GraphicBuffer 释放时关闭 fd。宿主在管道
 * 析构时必须通知 gfxstream 做 onLastColorBufferRef，否则旧 ColorBuffer 永不释放。 */
class RefcountPipe : public android::AndroidPipe {
public:
    RefcountPipe(void *hwPipe, Service *svc) : android::AndroidPipe(hwPipe, svc) {}

    ~RefcountPipe() override
    {
        if (mHandle) {
            svc_log("[pipe-svc] refcount close handle=0x%x", mHandle);
            p0_gfx_on_last_color_buffer_ref(mHandle);
        }
    }
    void onGuestClose(PipeCloseReason reason) override
    {
        svc_log("[pipe-svc] refcount close reason=%d handle=0x%x", (int)reason, mHandle);
        delete this;
    }
    unsigned onGuestPoll() const override { return PIPE_POLL_OUT; }
    void onGuestWantWakeOn(int flags) override { (void)flags; }
    int onGuestRecv(AndroidPipeBuffer *buffers, int numBuffers) override
    {
        (void)buffers;
        (void)numBuffers;
        return PIPE_ERROR_IO;
    }
    int onGuestSend(const AndroidPipeBuffer *buffers, int numBuffers,
                    void **newPipePtr) override
    {
        (void)newPipePtr;
        int result = 0;
        char forRecv[4] = {};
        while (numBuffers > 0 && (int)sizeof(forRecv) - result >= (int)buffers->size) {
            memcpy(forRecv + result, buffers->data, buffers->size);
            result += (int)buffers->size;
            buffers++;
            numBuffers--;
        }
        if (result == (int)sizeof(forRecv)) {
            memcpy(&mHandle, forRecv, sizeof(forRecv));
            svc_log("[pipe-svc] refcount set handle=0x%x", mHandle);
        }
        return result;
    }

private:
    uint32_t mHandle = 0;
};

class RefcountPipeService : public android::AndroidPipe::Service {
public:
    RefcountPipeService() : Service("refcount") {}
    android::AndroidPipe *create(void *hwPipe, const char *args,
                                 enum AndroidPipeFlags flags) override
    {
        (void)args;
        (void)flags;
        return new RefcountPipe(hwPipe, this);
    }
};

}  // namespace

extern "C" void p0_pipe_services_register(void)
{
    static bool done = false;
    if (done) {
        return;
    }
    done = true;
    if (getenv("P0_PIPE_SVC_LOG")) {
        s_logEnabled = true;
    }

    /* 官方 AndroidPipe::Service 名字（见 RefcountPipe.cpp / GLProcessPipe.cpp / LogcatPipe.cpp） */
    android::AndroidPipe::Service::add(
        std::unique_ptr<android::AndroidPipe::Service>(new RefcountPipeService()));
    android::AndroidPipe::Service::add(
        std::unique_ptr<android::AndroidPipe::Service>(new ProcessPipeService()));
    android::AndroidPipe::Service::add(
        std::unique_ptr<android::AndroidPipe::Service>(new SinkService("logcat")));
    /* qemud：照官方 android_qemud.cpp 的 QemudPipeService，实现见
     * p0_qemud_service.cpp（sensors / boot-properties / camera 应答）。 */
    extern void p0_qemud_service_register(void);
    p0_qemud_service_register();
    svc_log("[pipe-svc] registered refcount/GLProcessPipe/logcat/qemud");
}

