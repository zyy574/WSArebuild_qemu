/* Copyright 2015 The Android Open Source Project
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
#ifdef _MSC_VER
#include "clangcl-prelude.h"  /* P0: winsock2.h before any windows.h */
#endif
#include "android_pipe_device.h"

#include "VmLock.h"
#include "DmaMap.h"

#include "aemu/base/Compiler.h"
#include "aemu/base/Log.h"
#include "host-common/AndroidPipe.h"
#include "host-common/android_pipe_common.h"
#include "host-common/android_pipe_device.h"
#include "host-common/GoldfishDma.h"
#include "host-common/VmLock.h"
#include "aemu/base/utils/stream.h"
#include "android-qemu2-glue/base/files/QemuFileStream.h"

#include <assert.h>
#include <cstdarg>
#include <cstdio>
#include <memory>

extern "C" {
#include "host-common/goldfish_pipe.h"
#include "goldfish_pipe_shim.h"
}  // extern "C"

// Technical note: This file contains the glue code used between the
// generic AndroidPipe service implementation, and the QEMU2-specific
// goldfish_pipe virtual device. More specifically:
//
// The host service pipe expects a device implementation that will
// implement the callbacks in AndroidHwPipeFuncs. These are injected
// into the service by vtbl in hwPipe.
//
// The virtual device expects a service implementation that will
// implement the callbacks in GoldfishPipeServiceOps. These are injected
// into the device through goldfish_pipe_set_service_ops().
//
// qemu_android_pipe_init() is used to inject all callbacks at setup time
// and initialize the threading mode of AndroidPipe (see below).
//

using android::qemu::QemuFileStream;

static ::Stream* asCStream(android::base::Stream* stream) {
    return reinterpret_cast<::Stream*>(stream);
}

// These callbacks are called from the virtual device into the pipe service.
static const GoldfishPipeServiceOps goldfish_pipe_service_ops = {
        // guest_open()
        [](GoldfishHwPipe* hwPipe) -> GoldfishHostPipe* {
            return static_cast<GoldfishHostPipe*>(
                    android_pipe_guest_open(hwPipe));
        },
        // guest_open_with_flags()
        [](GoldfishHwPipe* hwPipe, uint32_t flags) -> GoldfishHostPipe* {
            return static_cast<GoldfishHostPipe*>(
                    android_pipe_guest_open_with_flags(hwPipe, flags));
        },
        // guest_close()
        [](GoldfishHostPipe* hostPipe, GoldfishPipeCloseReason reason) {
            static_assert((int)GOLDFISH_PIPE_CLOSE_GRACEFUL ==
                                  (int)PIPE_CLOSE_GRACEFUL,
                          "Invalid PIPE_CLOSE_GRACEFUL value");
            static_assert(
                    (int)GOLDFISH_PIPE_CLOSE_REBOOT == (int)PIPE_CLOSE_REBOOT,
                    "Invalid PIPE_CLOSE_REBOOT value");
            static_assert((int)GOLDFISH_PIPE_CLOSE_LOAD_SNAPSHOT ==
                                  (int)PIPE_CLOSE_LOAD_SNAPSHOT,
                          "Invalid PIPE_CLOSE_LOAD_SNAPSHOT value");
            static_assert(
                    (int)GOLDFISH_PIPE_CLOSE_ERROR == (int)PIPE_CLOSE_ERROR,
                    "Invalid PIPE_CLOSE_ERROR value");

            android_pipe_guest_close(hostPipe,
                                     static_cast<PipeCloseReason>(reason));
        },
        // guest_pre_load()
        [](QEMUFile* file) {
            QemuFileStream stream(file);
            android_pipe_guest_pre_load(asCStream(&stream));
        },
        // guest_post_load()
        [](QEMUFile* file) {
            QemuFileStream stream(file);
            android_pipe_guest_post_load(asCStream(&stream));
        },
        // guest_pre_save()
        [](QEMUFile* file) {
            QemuFileStream stream(file);
            android_pipe_guest_pre_save(asCStream(&stream));
        },
        // guest_post_save()
        [](QEMUFile* file) {
            QemuFileStream stream(file);
            android_pipe_guest_post_save(asCStream(&stream));
        },
        // guest_load()
        [](QEMUFile* file,
           GoldfishHwPipe* hwPipe,
           char* force_close) -> GoldfishHostPipe* {
            QemuFileStream stream(file);
            return static_cast<GoldfishHostPipe*>(android_pipe_guest_load(
                    asCStream(&stream), hwPipe, force_close));
        },
        // guest_save()
        [](GoldfishHostPipe* hostPipe, QEMUFile* file) {
            QemuFileStream stream(file);
            android_pipe_guest_save(hostPipe, asCStream(&stream));
        },
        // guest_poll()
        [](GoldfishHostPipe* hostPipe) {
            static_assert((int)GOLDFISH_PIPE_POLL_IN == (int)PIPE_POLL_IN,
                          "invalid POLL_IN values");
            static_assert((int)GOLDFISH_PIPE_POLL_OUT == (int)PIPE_POLL_OUT,
                          "invalid POLL_OUT values");
            static_assert((int)GOLDFISH_PIPE_POLL_HUP == (int)PIPE_POLL_HUP,
                          "invalid POLL_HUP values");

            return static_cast<GoldfishPipePollFlags>(
                    android_pipe_guest_poll(hostPipe));
        },
        // guest_recv()
        [](GoldfishHostPipe* hostPipe,
           GoldfishPipeBuffer* buffers,
           int numBuffers) -> int {
            // NOTE: Assumes that AndroidPipeBuffer and GoldfishPipeBuffer
            //       have exactly the same layout.
            static_assert(
                    sizeof(AndroidPipeBuffer) == sizeof(GoldfishPipeBuffer),
                    "Invalid PipeBuffer sizes");
        // We can't use a static_assert with offsetof() because in msvc, it uses
        // reinterpret_cast.
        // TODO: Add runtime assertion instead?
        // https://developercommunity.visualstudio.com/content/problem/22196/static-assert-cannot-compile-constexprs-method-tha.html
#ifndef _MSC_VER
            static_assert(offsetof(AndroidPipeBuffer, data) ==
                                  offsetof(GoldfishPipeBuffer, data),
                          "Invalid PipeBuffer::data offsets");
            static_assert(offsetof(AndroidPipeBuffer, size) ==
                                  offsetof(GoldfishPipeBuffer, size),
                          "Invalid PipeBuffer::size offsets");
#endif
            return android_pipe_guest_recv(
                    hostPipe, reinterpret_cast<AndroidPipeBuffer*>(buffers),
                    numBuffers);
        },
        // wait_guest_recv()
        [](GoldfishHostPipe* hostPipe) {
            android_pipe_wait_guest_recv(hostPipe);
        },
        // guest_send()
        [](GoldfishHostPipe** hostPipe,
           const GoldfishPipeBuffer* buffers,
           int numBuffers) -> int {
            /* P0 诊断：guest 的 pipe 连接串是作为首个数据包写进来的
             * （aemu ConnectorPipe 语义），这里把形如 "pipe:xxx" 的首包按唯一串各打一次。 */
            static char seen[32][96];
            static int seenCount = 0;
            if (numBuffers > 0 && buffers[0].size >= 6 &&
                memcmp(buffers[0].data, "pipe:", 5) == 0) {
                char tmp[96];
                int n = (int)buffers[0].size < 95 ? (int)buffers[0].size : 95;
                memcpy(tmp, buffers[0].data, n);
                tmp[n] = '\0';
                int dup = 0;
                for (int i = 0; i < seenCount; ++i) {
                    if (strcmp(seen[i], tmp) == 0) { dup = 1; break; }
                }
                if (!dup && seenCount < 32) {
                    strncpy(seen[seenCount], tmp, 95);
                    seen[seenCount][95] = '\0';
                    seenCount++;
                    fprintf(stderr, "[p0-pipe-connect] %s\n", tmp);
                    fflush(stderr);
                }
            }
            return android_pipe_guest_send(
                    reinterpret_cast<void**>(hostPipe),
                    reinterpret_cast<const AndroidPipeBuffer*>(buffers),
                    numBuffers);
        },
        // wait_guest_send()
        [](GoldfishHostPipe* hostPipe) {
            android_pipe_wait_guest_send(hostPipe);
        },
        // guest_wake_on()
        [](GoldfishHostPipe* hostPipe, GoldfishPipeWakeFlags wakeFlags) {
            android_pipe_guest_wake_on(hostPipe, static_cast<int>(wakeFlags));
        },
        // dma_add_buffer()
        [](void* pipe, uint64_t paddr, uint64_t sz) {
            android_goldfish_dma_ops.add_buffer(pipe, paddr, sz);
        },
        // dma_remove_buffer()
        [](uint64_t paddr) { android_goldfish_dma_ops.remove_buffer(paddr); },
        // dma_invalidate_host_mappings()
        []() { android_goldfish_dma_ops.invalidate_host_mappings(); },
        // dma_reset_host_mappings()
        []() { android_goldfish_dma_ops.reset_host_mappings(); },
        // dma_save_mappings()
        [](QEMUFile* file) {
            QemuFileStream stream(file);
            android_goldfish_dma_ops.save_mappings(&stream);
        },
        // dma_load_mappings()
        [](QEMUFile* file) {
            QemuFileStream stream(file);
            android_goldfish_dma_ops.load_mappings(&stream);
        },
};

static void* goldfish_pipe_lookup_by_id_wrapper(int id) {
    return goldfish_pipe_lookup_by_id(id);
}

/* P0 阶段2：宿主 pipe 服务端探针。
 * 目的：确认 guest 侧 libEGL/libGLES 到底打开了哪个 pipe 服务、发了多少字节。
 * 不做任何渲染，只把 open/recv/send 记到文件。 */
namespace {
static FILE* p0_probe_log() {
    static FILE* f = NULL;
    if (!f) {
        const char* dir = getenv("WSAREBUILD_LOG_DIR");
        char path[1024];
        if (!dir || !*dir) dir = "log";
        snprintf(path, sizeof(path), "%s/p0-pipe-probe.txt", dir);
        f = fopen(path, "a");
    }
    return f;
}
static void p0_probe(const char* fmt, ...) {
    FILE* f = p0_probe_log();
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fflush(f);
}
class P0ProbePipe : public android::AndroidPipe {
public:
    P0ProbePipe(void* hwPipe, android::AndroidPipe::Service* svc, const char* args)
        : android::AndroidPipe(hwPipe, svc) {
        mArgs = args ? args : "";
        p0_probe("[pipe] %s created args='%s'", svc->name().c_str(), mArgs.c_str());
    }
    void onGuestClose(PipeCloseReason reason) override {
        p0_probe("[pipe] %s closed reason=%d", name(), (int)reason);
        delete this;
    }
    unsigned onGuestPoll() const override { return PIPE_POLL_IN | PIPE_POLL_OUT; }
    int onGuestRecv(AndroidPipeBuffer* buffers, int numBuffers) override {
        int total = 0;
        for (int i = 0; i < numBuffers; ++i) total += (int)buffers[i].size;
        p0_probe("[pipe] %s recv request %d buf total=%d", name(), numBuffers, total);
        return PIPE_ERROR_AGAIN;
    }
    int onGuestSend(const AndroidPipeBuffer* buffers, int numBuffers, void** newPipePtr) override {
        int total = 0;
        for (int i = 0; i < numBuffers; ++i) total += (int)buffers[i].size;
        p0_probe("[pipe] %s send %d buf total=%d first8=%02x%02x%02x%02x%02x%02x%02x%02x",
                 name(), numBuffers, total,
                 numBuffers > 0 && buffers[0].size > 0 ? (unsigned char)buffers[0].data[0] : 0,
                 numBuffers > 0 && buffers[0].size > 1 ? (unsigned char)buffers[0].data[1] : 0,
                 numBuffers > 0 && buffers[0].size > 2 ? (unsigned char)buffers[0].data[2] : 0,
                 numBuffers > 0 && buffers[0].size > 3 ? (unsigned char)buffers[0].data[3] : 0,
                 numBuffers > 0 && buffers[0].size > 4 ? (unsigned char)buffers[0].data[4] : 0,
                 numBuffers > 0 && buffers[0].size > 5 ? (unsigned char)buffers[0].data[5] : 0,
                 numBuffers > 0 && buffers[0].size > 6 ? (unsigned char)buffers[0].data[6] : 0,
                 numBuffers > 0 && buffers[0].size > 7 ? (unsigned char)buffers[0].data[7] : 0);
        return total;
    }
    void onGuestWantWakeOn(int flags) override { (void)flags; }
};
class P0ProbeService : public android::AndroidPipe::Service {
public:
    explicit P0ProbeService(const char* n) : Service(n) {}
    android::AndroidPipe* create(void* hwPipe, const char* args,
                                 enum AndroidPipeFlags flags) override {
        (void)flags;
        return new P0ProbePipe(hwPipe, this, args);
    }
};
static const char* kP0ProbeNames[] = {
    "gfxstream", "GLESv2", "opengles", "qemu:gfxstream", "qemud:gles",
    "GLESv2_emulation", "EGL_emulation", "goldfish-address-space",
};
static void p0_register_probe_services() {
    static bool done = false;
    if (done) return;
    done = true;
    for (auto n : kP0ProbeNames) {
        android::AndroidPipe::Service::add(
            std::unique_ptr<android::AndroidPipe::Service>(new P0ProbeService(n)));
    }
    p0_probe("[pipe] probe services registered (%d names)",
             (int)(sizeof(kP0ProbeNames) / sizeof(kP0ProbeNames[0])));
}
}  // namespace

bool qemu_android_pipe_init(android::VmLock* vmLock) {
    goldfish_pipe_set_service_ops(&goldfish_pipe_service_ops);
    /* 探针服务只在 P0_PIPE_PROBE=1 时注册：它会把真正的 opengles 服务顶掉，
     * 导致 guest 的 SurfaceFlinger 永远读不到回包（已实测 1.1GB busy-poll 日志）。 */
    if (getenv("P0_PIPE_PROBE")) {
        p0_register_probe_services();
    }
    android_pipe_append_lookup_by_id_callback(
        &goldfish_pipe_lookup_by_id_wrapper,
        "goldfish_pipe");
    android::AndroidPipe::initThreading(vmLock);
    return true;
}

/* P0 local: C wrapper so pc_q35.c (C) can install the goldfish_pipe host service.
 * Mirrors emufork qemu-setup.cpp: create VmLock + DmaMap, then init pipe service. */
extern "C" bool goldfish_pipe_init(void) {
    auto* vmLock = new qemu2::VmLock();
    android::VmLock::set(vmLock);
    auto* dmaMap = new qemu2::DmaMap();
    android::DmaMap::set(dmaMap);
    return qemu_android_pipe_init(vmLock);
}
