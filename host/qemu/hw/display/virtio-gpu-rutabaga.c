/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/iov.h"
#include "trace.h"
#include "hw/virtio/virtio.h"
#include "hw/virtio/virtio-gpu.h"
#include "hw/virtio/virtio-gpu-pixman.h"
#include "hw/virtio/virtio-iommu.h"
#include "migration/blocker.h"
#include "qemu/timer.h"
#include "ui/console.h"

#include <glib/gmem.h>
#include <rutabaga_gfx/rutabaga_gfx_ffi.h>

#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>

static LONG WINAPI ex5_crash_filter(EXCEPTION_POINTERS *ep)
{
    DWORD64 addr = (DWORD64)(uintptr_t)ep->ExceptionRecord->ExceptionAddress;
    MEMORY_BASIC_INFORMATION mbi;
    char mod[MAX_PATH] = "?";
    DWORD64 base = 0;

    if (VirtualQuery((void *)(uintptr_t)addr, &mbi, sizeof(mbi))) {
        base = (DWORD64)(uintptr_t)mbi.AllocationBase;
        GetModuleFileNameA((HMODULE)(uintptr_t)base, mod, sizeof(mod));
    }
    fprintf(stderr, "[ex5crash] code=0x%08lx flags=0x%lx addr=%p module=%s off=0x%llx\n",
            (unsigned long)ep->ExceptionRecord->ExceptionCode,
            (unsigned long)ep->ExceptionRecord->ExceptionFlags,
            (void *)(uintptr_t)addr, mod,
            (unsigned long long)(addr - base));
    fflush(stderr);

    {
        HANDLE h = GetCurrentProcess();
        SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME |
                      SYMOPT_DEFERRED_LOADS | SYMOPT_NO_UNQUALIFIED_LOADS);
        if (SymInitialize(h, NULL, TRUE)) {
            char sbuf[sizeof(SYMBOL_INFO) + 1024];
            SYMBOL_INFO *si = (SYMBOL_INFO *)sbuf;
            DWORD64 disp = 0;

            memset(si, 0, sizeof(sbuf));
            si->SizeOfStruct = sizeof(SYMBOL_INFO);
            si->MaxNameLen = 1024;
            if (SymFromAddr(h, addr, &disp, si)) {
                IMAGEHLP_LINE64 line;
                DWORD ld = 0;

                memset(&line, 0, sizeof(line));
                line.SizeOfStruct = sizeof(line);
                if (SymGetLineFromAddr64(h, addr, &ld, &line)) {
                    fprintf(stderr,
                            "[ex5crash] sym=%s+0x%llx at %s:%lu\n",
                            si->Name, (unsigned long long)disp, line.FileName,
                            (unsigned long)line.LineNumber);
                } else {
                    fprintf(stderr, "[ex5crash] sym=%s+0x%llx\n",
                            si->Name, (unsigned long long)disp);
                }
            } else {
                fprintf(stderr, "[ex5crash] nosym err=%lu\n",
                        (unsigned long)GetLastError());
            }
        }
    }
    fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}
static DWORD64 WINAPI ex5_mod_base(HANDLE h, DWORD64 a)
{
    MEMORY_BASIC_INFORMATION mbi;

    if (a && VirtualQuery((void *)(uintptr_t)a, &mbi, sizeof(mbi))) {
        return (DWORD64)(uintptr_t)mbi.AllocationBase;
    }
    return 0;
}

static void ex5_print_sym(HANDLE h, DWORD64 addr, const char *tag)
{
    char sbuf[sizeof(SYMBOL_INFO) + 512];
    SYMBOL_INFO *si = (SYMBOL_INFO *)sbuf;
    DWORD64 disp = 0;
    IMAGEHLP_LINE64 line;
    DWORD ld = 0;
    MEMORY_BASIC_INFORMATION mbi;
    char mod[MAX_PATH] = "?";
    DWORD64 base = 0;

    if (VirtualQuery((void *)(uintptr_t)addr, &mbi, sizeof(mbi))) {
        base = (DWORD64)(uintptr_t)mbi.AllocationBase;
        GetModuleFileNameA((HMODULE)(uintptr_t)base, mod, sizeof(mod));
    }
    memset(si, 0, sizeof(sbuf));
    si->SizeOfStruct = sizeof(SYMBOL_INFO);
    si->MaxNameLen = 512;
    memset(&line, 0, sizeof(line));
    line.SizeOfStruct = sizeof(line);
    fprintf(stderr, "[ex5crash] %s %p %s+0x%llx", tag, (void *)(uintptr_t)addr,
            mod, (unsigned long long)(addr - base));
    if (SymFromAddr(h, addr, &disp, si)) {
        fprintf(stderr, " sym=%s+0x%llx", si->Name, (unsigned long long)disp);
        if (SymGetLineFromAddr64(h, addr, &ld, &line)) {
            fprintf(stderr, " at %s:%lu", line.FileName,
                    (unsigned long)line.LineNumber);
        }
    }
    fprintf(stderr, "\n");
    fflush(stderr);
}

static LONG CALLBACK ex5_veh(EXCEPTION_POINTERS *ep)
{
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    HANDLE h = GetCurrentProcess();

    if (er->ExceptionCode != 0xC0000005 && er->ExceptionCode != 0xC000001D &&
        er->ExceptionCode != 0xC00000FD && er->ExceptionCode != 0xC0000409 &&
        er->ExceptionCode != 0xC0000374) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    fprintf(stderr, "[ex5crash] VEH code=0x%08lx tid=%lu\n",
            (unsigned long)er->ExceptionCode, (unsigned long)GetCurrentThreadId());
    fflush(stderr);

    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    if (!SymInitialize(h, NULL, TRUE)) {
        fprintf(stderr, "[ex5crash] SymInitialize failed %lu\n",
                (unsigned long)GetLastError());
        fflush(stderr);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    ex5_print_sym(h, (DWORD64)(uintptr_t)er->ExceptionAddress, "rip");

    {
        CONTEXT ctx = *ep->ContextRecord;
        STACKFRAME64 sf;
        int i;

        memset(&sf, 0, sizeof(sf));
        sf.AddrPC.Offset = ctx.Rip;
        sf.AddrPC.Mode = AddrModeFlat;
        sf.AddrFrame.Offset = ctx.Rsp;
        sf.AddrFrame.Mode = AddrModeFlat;
        sf.AddrStack.Offset = ctx.Rsp;
        sf.AddrStack.Mode = AddrModeFlat;
        for (i = 0; i < 24; i++) {
            if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, h, GetCurrentThread(), &sf,
                             &ctx, NULL, SymFunctionTableAccess64,
                             ex5_mod_base, NULL)) {
                break;
            }
            if (!sf.AddrPC.Offset) {
                break;
            }
            ex5_print_sym(h, sf.AddrPC.Offset, "stk");
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

#define CHECK(condition, cmd)                                                 \
    do {                                                                      \
        if (!(condition)) {                                                   \
            error_report("CHECK failed in %s() %s:" "%d", __func__,           \
                         __FILE__, __LINE__);                                 \
            (cmd)->error = VIRTIO_GPU_RESP_ERR_UNSPEC;                        \
            return;                                                           \
       }                                                                      \
    } while (0)

struct rutabaga_aio_data {
    struct VirtIOGPURutabaga *vr;
    struct rutabaga_fence fence;
};

static void
virtio_gpu_rutabaga_update_cursor(VirtIOGPU *g, struct virtio_gpu_scanout *s,
                                  uint32_t resource_id)
{
    struct virtio_gpu_simple_resource *res;
    struct rutabaga_transfer transfer = { 0 };
    struct iovec transfer_iovec;

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    res = virtio_gpu_find_resource(g, resource_id);
    if (!res) {
        return;
    }

    if (res->width != s->current_cursor->width ||
        res->height != s->current_cursor->height) {
        return;
    }

    transfer.x = 0;
    transfer.y = 0;
    transfer.z = 0;
    transfer.w = res->width;
    transfer.h = res->height;
    transfer.d = 1;

    transfer_iovec.iov_base = s->current_cursor->data;
    transfer_iovec.iov_len = res->width * res->height * 4;

    rutabaga_resource_transfer_read(vr->rutabaga, 0,
                                    resource_id, &transfer,
                                    &transfer_iovec);
}

static void
virtio_gpu_rutabaga_gl_flushed(VirtIOGPUBase *b)
{
    VirtIOGPU *g = VIRTIO_GPU(b);
    virtio_gpu_process_cmdq(g);
}

static void
rutabaga_cmd_create_resource_2d(VirtIOGPU *g,
                                struct virtio_gpu_ctrl_command *cmd)
{
    int32_t result;
    struct rutabaga_create_3d rc_3d = { 0 };
    struct virtio_gpu_simple_resource *res;
    struct virtio_gpu_resource_create_2d c2d;

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(c2d);
    trace_virtio_gpu_cmd_res_create_2d(c2d.resource_id, c2d.format,
                                       c2d.width, c2d.height);
    error_report("ex5: create_2d res=%u %ux%u fmt=%u", c2d.resource_id,
                 c2d.width, c2d.height, c2d.format);

    rc_3d.target = 2;
    rc_3d.format = c2d.format;
    rc_3d.bind = (1 << 1);
    rc_3d.width = c2d.width;
    rc_3d.height = c2d.height;
    rc_3d.depth = 1;
    rc_3d.array_size = 1;
    rc_3d.last_level = 0;
    rc_3d.nr_samples = 0;
    rc_3d.flags = VIRTIO_GPU_RESOURCE_FLAG_Y_0_TOP;

    result = rutabaga_resource_create_3d(vr->rutabaga, c2d.resource_id, &rc_3d);
    CHECK(!result, cmd);

    res = virtio_gpu_simple_resource_new(c2d.resource_id, c2d.width,
                                         c2d.height, c2d.format);
    QTAILQ_INSERT_HEAD(&g->reslist, res, next);
}

static void
rutabaga_cmd_create_resource_3d(VirtIOGPU *g,
                                struct virtio_gpu_ctrl_command *cmd)
{
    int32_t result;
    struct rutabaga_create_3d rc_3d = { 0 };
    struct virtio_gpu_simple_resource *res;
    struct virtio_gpu_resource_create_3d c3d;

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(c3d);

    trace_virtio_gpu_cmd_res_create_3d(c3d.resource_id, c3d.format,
                                       c3d.width, c3d.height, c3d.depth);

    rc_3d.target = c3d.target;
    rc_3d.format = c3d.format;
    rc_3d.bind = c3d.bind;
    rc_3d.width = c3d.width;
    rc_3d.height = c3d.height;
    rc_3d.depth = c3d.depth;
    rc_3d.array_size = c3d.array_size;
    rc_3d.last_level = c3d.last_level;
    rc_3d.nr_samples = c3d.nr_samples;
    rc_3d.flags = c3d.flags;

    result = rutabaga_resource_create_3d(vr->rutabaga, c3d.resource_id, &rc_3d);
    CHECK(!result, cmd);

    res = virtio_gpu_simple_resource_new(c3d.resource_id, c3d.width,
                                         c3d.height, c3d.format);
    QTAILQ_INSERT_HEAD(&g->reslist, res, next);
}

static void
virtio_gpu_rutabaga_resource_unref(VirtIOGPU *g,
                                   struct virtio_gpu_simple_resource *res,
                                   Error **errp)
{
    int32_t result;
    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    virtio_gpu_disable_scanout_for_resource(g, res->resource_id);

    result = rutabaga_resource_unref(vr->rutabaga, res->resource_id);
    if (result) {
        error_setg_errno(errp,
                        (int)result,
                        "%s: rutabaga_resource_unref returned %"PRIi32
                        " for resource_id = %"PRIu32, __func__, result,
                        res->resource_id);
    }

    if (res->image) {
        pixman_image_unref(res->image);
    }

    QTAILQ_REMOVE(&g->reslist, res, next);

    virtio_gpu_cleanup_mapping(g, res);
    g_free(res);
}

static void
rutabaga_cmd_resource_unref(VirtIOGPU *g,
                            struct virtio_gpu_ctrl_command *cmd)
{
    int32_t result = 0;
    struct virtio_gpu_simple_resource *res;
    struct virtio_gpu_resource_unref unref;
    Error *local_err = NULL;

    VIRTIO_GPU_FILL_CMD(unref);

    trace_virtio_gpu_cmd_res_unref(unref.resource_id);

    res = virtio_gpu_find_resource(g, unref.resource_id);
    CHECK(res, cmd);

    virtio_gpu_rutabaga_resource_unref(g, res, &local_err);
    if (local_err) {
        error_report_err(local_err);
        /* local_err was freed, do not reuse it. */
        local_err = NULL;
        result = 1;
    }
    CHECK(!result, cmd);
}

static void
rutabaga_cmd_context_create(VirtIOGPU *g,
                            struct virtio_gpu_ctrl_command *cmd)
{
    int32_t result;
    struct virtio_gpu_ctx_create cc;

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(cc);
    trace_virtio_gpu_cmd_ctx_create(cc.hdr.ctx_id,
                                    cc.debug_name);

    result = rutabaga_context_create(vr->rutabaga, cc.hdr.ctx_id,
                                     cc.context_init, cc.debug_name, cc.nlen);
    CHECK(!result, cmd);
}

static void
rutabaga_cmd_context_destroy(VirtIOGPU *g,
                             struct virtio_gpu_ctrl_command *cmd)
{
    int32_t result;
    struct virtio_gpu_ctx_destroy cd;

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(cd);
    trace_virtio_gpu_cmd_ctx_destroy(cd.hdr.ctx_id);

    result = rutabaga_context_destroy(vr->rutabaga, cd.hdr.ctx_id);
    CHECK(!result, cmd);
}

static void
rutabaga_cmd_resource_flush(VirtIOGPU *g, struct virtio_gpu_ctrl_command *cmd)
{
    int32_t result, i;
    struct virtio_gpu_scanout *scanout = NULL;
    struct virtio_gpu_simple_resource *res;
    struct rutabaga_transfer transfer = { 0 };
    struct iovec transfer_iovec;
    struct virtio_gpu_resource_flush rf;
    bool found = false;

    VirtIOGPUBase *vb = VIRTIO_GPU_BASE(g);
    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);
    if (vr->headless) {
        return;
    }

    VIRTIO_GPU_FILL_CMD(rf);
    trace_virtio_gpu_cmd_res_flush(rf.resource_id,
                                   rf.r.width, rf.r.height, rf.r.x, rf.r.y);

    res = virtio_gpu_find_resource(g, rf.resource_id);
    CHECK(res, cmd);

    for (i = 0; i < vb->conf.max_outputs; i++) {
        scanout = &vb->scanout[i];
        if (scanout->resource_id == res->resource_id) {
            found = true;
            break;
        }
    }

    if (!found) {
        return;
    }

    int64_t ex5_t_start = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    transfer.x = 0;
    transfer.y = 0;
    transfer.z = 0;
    transfer.w = res->width;
    transfer.h = res->height;
    transfer.d = 1;

    transfer_iovec.iov_base = pixman_image_get_data(res->image);
    transfer_iovec.iov_len = res->width * res->height * 4;

    /* EX5: a blob the guest mapped through hostmem (MAP_DUMB/VIRTGPU_MAP ->
     * rutabaga_resource_map) lives in QEMU's own RAM, not in the guest iov.
     * Read it straight from the MemoryRegion that map_blob registered. */
    uint8_t *host_ptr = NULL;
    size_t host_size = 0;
    for (i = 0; i < MAX_SLOTS; i++) {
        if (vr->memory_regions[i].used &&
            vr->memory_regions[i].resource_id == res->resource_id) {
            host_ptr = memory_region_get_ram_ptr(&vr->memory_regions[i].mr);
            host_size = memory_region_size(&vr->memory_regions[i].mr);
            break;
        }
    }

    /* EX5 pipeline check: paint a gradient straight into the console surface,
     * proving the pixman -> SDL path on its own. */
    if (g_getenv("EX5_PAINT")) {
        uint32_t *px = (uint32_t *)transfer_iovec.iov_base;
        for (uint32_t y = 0; y < res->height; y++) {
            for (uint32_t x = 0; x < res->width; x++) {
                px[(size_t)y * res->width + x] =
                    0xff000000u | ((x * 255 / res->width) << 16) |
                    ((y * 255 / res->height) << 8) | 0x60u;
            }
        }
        result = 0;
    } else if (host_ptr) {
        size_t need = (size_t)transfer_iovec.iov_len;
        if (need > host_size) {
            need = host_size;
        }
        memset(transfer_iovec.iov_base, 0, transfer_iovec.iov_len);
        memcpy(transfer_iovec.iov_base, host_ptr, need);
        result = 0;
    } else if (res->iov) {
        size_t have = iov_size(res->iov, res->iov_cnt);
        size_t need = (size_t)transfer_iovec.iov_len;
        if (need > have) {
            need = have;
        }
        memset(transfer_iovec.iov_base, 0, transfer_iovec.iov_len);
        iov_to_buf(res->iov, res->iov_cnt, 0, transfer_iovec.iov_base, need);
        result = 0;
    } else {
        result = rutabaga_resource_transfer_read(vr->rutabaga, 0,
                                                 rf.resource_id, &transfer,
                                                 &transfer_iovec);
    }
    {
        static int ex5_flush_logs;
        if (ex5_flush_logs < 40) {
            uint32_t *px = (uint32_t *)pixman_image_get_data(res->image);
            uint32_t n = res->width * res->height;
            error_report("ex5: flush res=%u %ux%u rc=%d iov=%p cnt=%u isz=%zu "
                         "px[0]=%08x px[q]=%08x px[m]=%08x px[last]=%08x",
                         rf.resource_id, res->width, res->height, result,
                         (void *)res->iov, res->iov_cnt,
                         res->iov ? iov_size(res->iov, res->iov_cnt) : 0,
                         n > 0 ? px[0] : 0,
                         n > 4 ? px[n / 4] : 0,
                         n > 2 ? px[n / 2] : 0,
                         n > 0 ? px[n - 1] : 0);
            ex5_flush_logs++;
        } else {
            static unsigned ex5_flush_n;
            static int64_t ex5_last_us;
            int64_t ex5_now_us = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
            int64_t dtus = ex5_last_us ? (ex5_now_us - ex5_last_us) : 0;
            double procms = (double)(ex5_now_us - ex5_t_start) / 1000.0;
            ex5_flush_n++;
            if (ex5_last_us != 0) {
                uint32_t *px = (uint32_t *)pixman_image_get_data(res->image);
                error_report("ex5: frm#%u res=%u host=%d dt=%.2fms proc=%.2fms "
                             "px0=%08x pxm=%08x",
                             ex5_flush_n, rf.resource_id, host_ptr ? 1 : 0,
                             dtus / 1000.0, procms,
                             px[0], px[res->width * res->height / 2]);
            }
            ex5_last_us = ex5_now_us;
        }
    }
    CHECK(!result, cmd);

    for (i = 0; i < vb->conf.max_outputs; i++) {
        scanout = &vb->scanout[i];
        if (scanout->resource_id == res->resource_id) {
            int64_t ex5_u0 = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
            qemu_console_update_full(scanout->con);
            {
                static unsigned ex5_updn;
                int64_t ex5_u1 = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
                ex5_updn++;
                if (ex5_updn > 60) {
                    error_report("ex5: upd#%u dur=%.3fms", ex5_updn,
                                 (double)(ex5_u1 - ex5_u0) / 1000.0);
                }
            }
        }
    }
}

static void
rutabaga_cmd_set_scanout(VirtIOGPU *g, struct virtio_gpu_ctrl_command *cmd)
{
    struct virtio_gpu_simple_resource *res;
    struct virtio_gpu_scanout *scanout = NULL;
    struct virtio_gpu_set_scanout ss;

    VirtIOGPUBase *vb = VIRTIO_GPU_BASE(g);
    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);
    if (vr->headless) {
        return;
    }

    VIRTIO_GPU_FILL_CMD(ss);
    trace_virtio_gpu_cmd_set_scanout(ss.scanout_id, ss.resource_id,
                                     ss.r.width, ss.r.height, ss.r.x, ss.r.y);

    CHECK(ss.scanout_id < vb->conf.max_outputs, cmd);
    scanout = &vb->scanout[ss.scanout_id];

    if (ss.resource_id == 0) {
        virtio_gpu_disable_scanout(g, ss.scanout_id);
        return;
    }

    res = virtio_gpu_find_resource(g, ss.resource_id);
    CHECK(res, cmd);

    /* EX5: blob resources carry no 2D geometry.  Derive it from the scanout
     * rect so a guest blob (hostmem/mappable) can still be presented. */
    if (res->width == 0 || res->height == 0) {
        res->width = ss.r.width;
        res->height = ss.r.height;
    }
    if (res->format == 0) {
        res->format = 2; /* VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM */
    }

    if (!virtio_gpu_check_scanout_bounds(ss.scanout_id, ss.resource_id,
                                         res->width, res->height, &ss.r,
                                         &cmd->error)) {
        return;
    }

    if (!res->image) {
        pixman_format_code_t pformat;
        pformat = virtio_gpu_get_pixman_format(res->format);
        if (!pformat) {
            pformat = PIXMAN_a8r8g8b8;
        }

        res->image = pixman_image_create_bits(pformat,
                                              res->width,
                                              res->height,
                                              NULL, 0);
        CHECK(res->image, cmd);
        pixman_image_ref(res->image);
    }

    vb->enable = 1;

    error_report("ex5: set_scanout id=%u res=%u %ux%u fmt=%u img=%p",
                 ss.scanout_id, ss.resource_id, res->width, res->height,
                 res->format, (void *)res->image);

    /* realloc the surface ptr */
    scanout->ds = qemu_create_displaysurface_pixman(res->image);
    qemu_console_set_surface(scanout->con, NULL);
    qemu_console_set_surface(scanout->con, scanout->ds);
    scanout->resource_id = ss.resource_id;
}

static void
rutabaga_cmd_submit_3d(VirtIOGPU *g,
                       struct virtio_gpu_ctrl_command *cmd)
{
    int32_t result;
    struct virtio_gpu_cmd_submit cs;
    struct rutabaga_command rutabaga_cmd = { 0 };
    g_autofree uint8_t *buf = NULL;
    size_t s;

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(cs);
    trace_virtio_gpu_cmd_ctx_submit(cs.hdr.ctx_id, cs.size);

    if (cs.size > VIRTIO_GPU_MAX_CMD_SUBMIT_SIZE) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: command buffer too large (%u)\n",
                      __func__, cs.size);
        cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }

    buf = g_try_new0(uint8_t, cs.size);
    if (!buf && cs.size) {
        cmd->error = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
        return;
    }
    s = iov_to_buf(cmd->elem.out_sg, cmd->elem.out_num,
                   sizeof(cs), buf, cs.size);
    if (s != cs.size) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "%s: size mismatch (%zu/%u)\n",
                      __func__, s, cs.size);
        cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }

    rutabaga_cmd.ctx_id = cs.hdr.ctx_id;
    rutabaga_cmd.cmd = buf;
    rutabaga_cmd.cmd_size = cs.size;

    result = rutabaga_submit_command(vr->rutabaga, &rutabaga_cmd);
    CHECK(!result, cmd);
}

static void
rutabaga_cmd_transfer_to_host_2d(VirtIOGPU *g,
                                 struct virtio_gpu_ctrl_command *cmd)
{
    int32_t result;
    struct rutabaga_transfer transfer = { 0 };
    struct virtio_gpu_transfer_to_host_2d t2d;

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(t2d);
    trace_virtio_gpu_cmd_res_xfer_toh_2d(t2d.resource_id);

    transfer.x = t2d.r.x;
    transfer.y = t2d.r.y;
    transfer.z = 0;
    transfer.w = t2d.r.width;
    transfer.h = t2d.r.height;
    transfer.d = 1;

    result = rutabaga_resource_transfer_write(vr->rutabaga, 0, t2d.resource_id,
                                              &transfer);
    CHECK(!result, cmd);
}

static void
rutabaga_cmd_transfer_to_host_3d(VirtIOGPU *g,
                                 struct virtio_gpu_ctrl_command *cmd)
{
    int32_t result;
    struct rutabaga_transfer transfer = { 0 };
    struct virtio_gpu_transfer_host_3d t3d;

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(t3d);
    trace_virtio_gpu_cmd_res_xfer_toh_3d(t3d.resource_id);

    transfer.x = t3d.box.x;
    transfer.y = t3d.box.y;
    transfer.z = t3d.box.z;
    transfer.w = t3d.box.w;
    transfer.h = t3d.box.h;
    transfer.d = t3d.box.d;
    transfer.level = t3d.level;
    transfer.stride = t3d.stride;
    transfer.layer_stride = t3d.layer_stride;
    transfer.offset = t3d.offset;

    result = rutabaga_resource_transfer_write(vr->rutabaga, t3d.hdr.ctx_id,
                                              t3d.resource_id, &transfer);
    CHECK(!result, cmd);
}

static void
rutabaga_cmd_transfer_from_host_3d(VirtIOGPU *g,
                                   struct virtio_gpu_ctrl_command *cmd)
{
    int32_t result;
    struct rutabaga_transfer transfer = { 0 };
    struct virtio_gpu_transfer_host_3d t3d;

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(t3d);
    trace_virtio_gpu_cmd_res_xfer_fromh_3d(t3d.resource_id);

    transfer.x = t3d.box.x;
    transfer.y = t3d.box.y;
    transfer.z = t3d.box.z;
    transfer.w = t3d.box.w;
    transfer.h = t3d.box.h;
    transfer.d = t3d.box.d;
    transfer.level = t3d.level;
    transfer.stride = t3d.stride;
    transfer.layer_stride = t3d.layer_stride;
    transfer.offset = t3d.offset;

    result = rutabaga_resource_transfer_read(vr->rutabaga, t3d.hdr.ctx_id,
                                             t3d.resource_id, &transfer, NULL);
    CHECK(!result, cmd);
}

static void
rutabaga_cmd_attach_backing(VirtIOGPU *g, struct virtio_gpu_ctrl_command *cmd)
{
    struct rutabaga_iovecs vecs = { 0 };
    struct virtio_gpu_simple_resource *res;
    struct virtio_gpu_resource_attach_backing att_rb;
    int ret;

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(att_rb);
    trace_virtio_gpu_cmd_res_back_attach(att_rb.resource_id);

    res = virtio_gpu_find_resource(g, att_rb.resource_id);
    CHECK(res, cmd);
    CHECK(!res->iov, cmd);

    ret = virtio_gpu_create_mapping_iov(g, att_rb.nr_entries, sizeof(att_rb),
                                        cmd, NULL, &res->iov, &res->iov_cnt);
    CHECK(!ret, cmd);

    vecs.iovecs = res->iov;
    vecs.num_iovecs = res->iov_cnt;

    ret = rutabaga_resource_attach_backing(vr->rutabaga, att_rb.resource_id,
                                           &vecs);
    if (ret != 0) {
        virtio_gpu_cleanup_mapping(g, res);
    }

    CHECK(!ret, cmd);
}

static void
rutabaga_cmd_detach_backing(VirtIOGPU *g, struct virtio_gpu_ctrl_command *cmd)
{
    struct virtio_gpu_simple_resource *res;
    struct virtio_gpu_resource_detach_backing detach_rb;

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(detach_rb);
    trace_virtio_gpu_cmd_res_back_detach(detach_rb.resource_id);

    res = virtio_gpu_find_resource(g, detach_rb.resource_id);
    CHECK(res, cmd);

    rutabaga_resource_detach_backing(vr->rutabaga,
                                     detach_rb.resource_id);

    virtio_gpu_cleanup_mapping(g, res);
}

static void
rutabaga_cmd_ctx_attach_resource(VirtIOGPU *g,
                                 struct virtio_gpu_ctrl_command *cmd)
{
    int32_t result;
    struct virtio_gpu_ctx_resource att_res;

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(att_res);
    trace_virtio_gpu_cmd_ctx_res_attach(att_res.hdr.ctx_id,
                                        att_res.resource_id);

    result = rutabaga_context_attach_resource(vr->rutabaga, att_res.hdr.ctx_id,
                                              att_res.resource_id);
    CHECK(!result, cmd);
}

static void
rutabaga_cmd_ctx_detach_resource(VirtIOGPU *g,
                                 struct virtio_gpu_ctrl_command *cmd)
{
    int32_t result;
    struct virtio_gpu_ctx_resource det_res;

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(det_res);
    trace_virtio_gpu_cmd_ctx_res_detach(det_res.hdr.ctx_id,
                                        det_res.resource_id);

    result = rutabaga_context_detach_resource(vr->rutabaga, det_res.hdr.ctx_id,
                                              det_res.resource_id);
    CHECK(!result, cmd);
}

static void
rutabaga_cmd_get_capset_info(VirtIOGPU *g, struct virtio_gpu_ctrl_command *cmd)
{
    int32_t result;
    struct virtio_gpu_get_capset_info info;
    struct virtio_gpu_resp_capset_info resp;

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(info);

    memset(&resp, 0, sizeof(resp));

    result = rutabaga_get_capset_info(vr->rutabaga, info.capset_index,
                                      &resp.capset_id, &resp.capset_max_version,
                                      &resp.capset_max_size);
    CHECK(!result, cmd);

    resp.hdr.type = VIRTIO_GPU_RESP_OK_CAPSET_INFO;
    virtio_gpu_ctrl_response(g, cmd, &resp.hdr, sizeof(resp));
}

static void
rutabaga_cmd_get_capset(VirtIOGPU *g, struct virtio_gpu_ctrl_command *cmd)
{
    int32_t result;
    struct virtio_gpu_get_capset gc;
    struct virtio_gpu_resp_capset *resp;
    uint32_t capset_size, capset_version;
    uint32_t current_id, i;

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(gc);
    for (i = 0; i < vr->num_capsets; i++) {
        result = rutabaga_get_capset_info(vr->rutabaga, i,
                                          &current_id, &capset_version,
                                          &capset_size);
        CHECK(!result, cmd);

        if (current_id == gc.capset_id) {
            break;
        }
    }

    CHECK(i < vr->num_capsets, cmd);

    resp = g_malloc0(sizeof(*resp) + capset_size);
    resp->hdr.type = VIRTIO_GPU_RESP_OK_CAPSET;
    rutabaga_get_capset(vr->rutabaga, gc.capset_id, gc.capset_version,
                        resp->capset_data, capset_size);

    virtio_gpu_ctrl_response(g, cmd, &resp->hdr, sizeof(*resp) + capset_size);
    g_free(resp);
}

static void
rutabaga_cmd_resource_create_blob(VirtIOGPU *g,
                                  struct virtio_gpu_ctrl_command *cmd)
{
    int result;
    struct rutabaga_iovecs vecs = { 0 };
    g_autofree struct virtio_gpu_simple_resource *res = NULL;
    struct virtio_gpu_resource_create_blob cblob;
    struct rutabaga_create_blob rc_blob = { 0 };

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(cblob);
    trace_virtio_gpu_cmd_res_create_blob(cblob.resource_id, cblob.size);
    error_report("ex5: create_blob res=%u size=%llu mem=%u flags=%u",
                 cblob.resource_id, (unsigned long long)cblob.size,
                 cblob.blob_mem, cblob.blob_flags);

    CHECK(cblob.resource_id != 0, cmd);

    res = virtio_gpu_simple_resource_new_blob(cblob.resource_id, cblob.size);

    if (cblob.blob_mem != VIRTIO_GPU_BLOB_MEM_HOST3D) {
        result = virtio_gpu_create_mapping_iov(g, cblob.nr_entries,
                                               sizeof(cblob), cmd, &res->addrs,
                                               &res->iov, &res->iov_cnt);
        CHECK(!result, cmd);
    }

    rc_blob.blob_id = cblob.blob_id;
    rc_blob.blob_mem = cblob.blob_mem;
    rc_blob.blob_flags = cblob.blob_flags;
    rc_blob.size = cblob.size;

    vecs.iovecs = res->iov;
    vecs.num_iovecs = res->iov_cnt;

    result = rutabaga_resource_create_blob(vr->rutabaga, cblob.hdr.ctx_id,
                                           cblob.resource_id, &rc_blob, &vecs,
                                           NULL);

    if (result && cblob.blob_mem != VIRTIO_GPU_BLOB_MEM_HOST3D) {
        virtio_gpu_cleanup_mapping(g, res);
    }

    CHECK(!result, cmd);

    QTAILQ_INSERT_HEAD(&g->reslist, res, next);
    res = NULL;
}

static void
rutabaga_cmd_resource_map_blob(VirtIOGPU *g,
                               struct virtio_gpu_ctrl_command *cmd)
{
    int32_t result;
    uint32_t map_info = 0;
    uint32_t slot = 0;
    struct virtio_gpu_simple_resource *res;
    struct rutabaga_mapping mapping = { 0 };
    struct virtio_gpu_resource_map_blob mblob;
    struct virtio_gpu_resp_map_info resp = { 0 };

    VirtIOGPUBase *vb = VIRTIO_GPU_BASE(g);
    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(mblob);

    CHECK(mblob.resource_id != 0, cmd);

    res = virtio_gpu_find_resource(g, mblob.resource_id);
    CHECK(res, cmd);

    result = rutabaga_resource_map_info(vr->rutabaga, mblob.resource_id,
                                        &map_info);
    CHECK(!result, cmd);

    /*
     * RUTABAGA_MAP_ACCESS_* flags are not part of the virtio-gpu spec, but do
     * exist to potentially allow the hypervisor to restrict write access to
     * memory. QEMU does not need to use this functionality at the moment.
     */
    resp.map_info = map_info & RUTABAGA_MAP_CACHE_MASK;

    result = rutabaga_resource_map(vr->rutabaga, mblob.resource_id, &mapping);
    CHECK(!result, cmd);

    /*
     * There is small risk of the MemoryRegion dereferencing the pointer after
     * rutabaga unmaps it. Please see discussion here:
     *
     * https://lists.gnu.org/archive/html/qemu-devel/2023-09/msg05141.html
     *
     * It is highly unlikely to happen in practice and doesn't affect known
     * use cases. However, it should be fixed and is noted here for posterity.
     */
    for (slot = 0; slot < MAX_SLOTS; slot++) {
        if (vr->memory_regions[slot].used) {
            continue;
        }

        MemoryRegion *mr = &(vr->memory_regions[slot].mr);
        memory_region_init_ram_ptr(mr, OBJECT(vr), "blob", mapping.size,
                                   mapping.ptr);
        memory_region_add_subregion(&vb->hostmem, mblob.offset, mr);
        vr->memory_regions[slot].resource_id = mblob.resource_id;
        vr->memory_regions[slot].used = 1;
        error_report("ex5: map_blob res=%u off=0x%llx size=%zu ptr=%p slot=%u",
                     mblob.resource_id, (unsigned long long)mblob.offset,
                     mapping.size, mapping.ptr, slot);
        break;
    }

    if (slot >= MAX_SLOTS) {
        result = rutabaga_resource_unmap(vr->rutabaga, mblob.resource_id);
        CHECK(!result, cmd);
    }

    CHECK(slot < MAX_SLOTS, cmd);

    resp.hdr.type = VIRTIO_GPU_RESP_OK_MAP_INFO;
    virtio_gpu_ctrl_response(g, cmd, &resp.hdr, sizeof(resp));
}

static void
rutabaga_cmd_resource_unmap_blob(VirtIOGPU *g,
                                 struct virtio_gpu_ctrl_command *cmd)
{
    int32_t result;
    uint32_t slot = 0;
    struct virtio_gpu_simple_resource *res;
    struct virtio_gpu_resource_unmap_blob ublob;

    VirtIOGPUBase *vb = VIRTIO_GPU_BASE(g);
    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(ublob);

    CHECK(ublob.resource_id != 0, cmd);

    res = virtio_gpu_find_resource(g, ublob.resource_id);
    CHECK(res, cmd);

    for (slot = 0; slot < MAX_SLOTS; slot++) {
        if (vr->memory_regions[slot].resource_id != ublob.resource_id) {
            continue;
        }

        MemoryRegion *mr = &(vr->memory_regions[slot].mr);
        memory_region_del_subregion(&vb->hostmem, mr);

        vr->memory_regions[slot].resource_id = 0;
        vr->memory_regions[slot].used = 0;
        break;
    }

    CHECK(slot < MAX_SLOTS, cmd);
    result = rutabaga_resource_unmap(vr->rutabaga, res->resource_id);
    CHECK(!result, cmd);
}

static void
virtio_gpu_rutabaga_process_cmd(VirtIOGPU *g,
                                struct virtio_gpu_ctrl_command *cmd)
{
    struct rutabaga_fence fence = { 0 };
    int32_t result;

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    VIRTIO_GPU_FILL_CMD(cmd->cmd_hdr);

    {
        static int ex5_cmd_logs;
        static int ex5_quiet;
        uint32_t t = cmd->cmd_hdr.type;
        if (ex5_cmd_logs < 300 && t != VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D &&
            t != VIRTIO_GPU_CMD_SUBMIT_3D) {
            error_report("ex5: cmd type=0x%x", t);
            ex5_cmd_logs++;
        } else if (t == VIRTIO_GPU_CMD_SET_SCANOUT && ex5_quiet < 20) {
            error_report("ex5: cmd SET_SCANOUT");
            ex5_quiet++;
        }
    }

    switch (cmd->cmd_hdr.type) {
    case VIRTIO_GPU_CMD_CTX_CREATE:
        rutabaga_cmd_context_create(g, cmd);
        break;
    case VIRTIO_GPU_CMD_CTX_DESTROY:
        rutabaga_cmd_context_destroy(g, cmd);
        break;
    case VIRTIO_GPU_CMD_RESOURCE_CREATE_2D:
        rutabaga_cmd_create_resource_2d(g, cmd);
        break;
    case VIRTIO_GPU_CMD_RESOURCE_CREATE_3D:
        rutabaga_cmd_create_resource_3d(g, cmd);
        break;
    case VIRTIO_GPU_CMD_SUBMIT_3D:
        rutabaga_cmd_submit_3d(g, cmd);
        break;
    case VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D:
        rutabaga_cmd_transfer_to_host_2d(g, cmd);
        break;
    case VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D:
        rutabaga_cmd_transfer_to_host_3d(g, cmd);
        break;
    case VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D:
        rutabaga_cmd_transfer_from_host_3d(g, cmd);
        break;
    case VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING:
        rutabaga_cmd_attach_backing(g, cmd);
        break;
    case VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING:
        rutabaga_cmd_detach_backing(g, cmd);
        break;
    case VIRTIO_GPU_CMD_SET_SCANOUT:
        rutabaga_cmd_set_scanout(g, cmd);
        break;
    case VIRTIO_GPU_CMD_RESOURCE_FLUSH:
        rutabaga_cmd_resource_flush(g, cmd);
        break;
    case VIRTIO_GPU_CMD_RESOURCE_UNREF:
        rutabaga_cmd_resource_unref(g, cmd);
        break;
    case VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE:
        rutabaga_cmd_ctx_attach_resource(g, cmd);
        break;
    case VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE:
        rutabaga_cmd_ctx_detach_resource(g, cmd);
        break;
    case VIRTIO_GPU_CMD_GET_CAPSET_INFO:
        rutabaga_cmd_get_capset_info(g, cmd);
        break;
    case VIRTIO_GPU_CMD_GET_CAPSET:
        rutabaga_cmd_get_capset(g, cmd);
        break;
    case VIRTIO_GPU_CMD_GET_DISPLAY_INFO:
        virtio_gpu_get_display_info(g, cmd);
        break;
    case VIRTIO_GPU_CMD_GET_EDID:
        virtio_gpu_get_edid(g, cmd);
        break;
    case VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB:
        rutabaga_cmd_resource_create_blob(g, cmd);
        break;
    case VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB:
        rutabaga_cmd_resource_map_blob(g, cmd);
        break;
    case VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB:
        rutabaga_cmd_resource_unmap_blob(g, cmd);
        break;
    default:
        cmd->error = VIRTIO_GPU_RESP_ERR_UNSPEC;
        break;
    }

    if (cmd->finished) {
        return;
    }
    if (cmd->error) {
        error_report("%s: ctrl 0x%x, error 0x%x", __func__,
                     cmd->cmd_hdr.type, cmd->error);
        virtio_gpu_ctrl_response_nodata(g, cmd, cmd->error);
        return;
    }
    if (!(cmd->cmd_hdr.flags & VIRTIO_GPU_FLAG_FENCE)) {
        virtio_gpu_ctrl_response_nodata(g, cmd, VIRTIO_GPU_RESP_OK_NODATA);
        return;
    }

    fence.flags = cmd->cmd_hdr.flags;
    fence.ctx_id = cmd->cmd_hdr.ctx_id;
    fence.fence_id = cmd->cmd_hdr.fence_id;
    fence.ring_idx = cmd->cmd_hdr.ring_idx;

    trace_virtio_gpu_fence_ctrl(cmd->cmd_hdr.fence_id, cmd->cmd_hdr.type);

    result = rutabaga_create_fence(vr->rutabaga, &fence);
    CHECK(!result, cmd);
}

static void
virtio_gpu_rutabaga_aio_cb(void *opaque)
{
    struct rutabaga_aio_data *data = opaque;
    VirtIOGPU *g = VIRTIO_GPU(data->vr);
    struct rutabaga_fence fence_data = data->fence;
    struct virtio_gpu_ctrl_command *cmd, *tmp;

    uint32_t signaled_ctx_specific = fence_data.flags &
                                     RUTABAGA_FLAG_INFO_RING_IDX;

    QTAILQ_FOREACH_SAFE(cmd, &g->fenceq, next, tmp) {
        /*
         * Due to context specific timelines.
         */
        uint32_t target_ctx_specific = cmd->cmd_hdr.flags &
                                       RUTABAGA_FLAG_INFO_RING_IDX;

        if (signaled_ctx_specific != target_ctx_specific) {
            continue;
        }

        if (signaled_ctx_specific &&
           ((cmd->cmd_hdr.ctx_id != fence_data.ctx_id) ||
           (cmd->cmd_hdr.ring_idx != fence_data.ring_idx))) {
            continue;
        }

        if (cmd->cmd_hdr.fence_id > fence_data.fence_id) {
            continue;
        }

        trace_virtio_gpu_fence_resp(cmd->cmd_hdr.fence_id);
        virtio_gpu_ctrl_response_nodata(g, cmd, VIRTIO_GPU_RESP_OK_NODATA);
        QTAILQ_REMOVE(&g->fenceq, cmd, next);
        g_free(cmd);
    }

    g_free(data);
}

static void
virtio_gpu_rutabaga_fence_cb(uint64_t user_data,
                             const struct rutabaga_fence *fence)
{
    struct rutabaga_aio_data *data;
    VirtIOGPU *g = (VirtIOGPU *)user_data;
    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    /*
     * gfxstream and both cross-domain (and even newer versions virglrenderer:
     * see VIRGL_RENDERER_ASYNC_FENCE_CB) like to signal fence completion on
     * threads ("callback threads") that are different from the thread that
     * processes the command queue ("main thread").
     *
     * crosvm and other virtio-gpu 1.1 implementations enable callback threads
     * via locking.  However, on QEMU a deadlock is observed if
     * virtio_gpu_ctrl_response_nodata(..) [used in the fence callback] is used
     * from a thread that is not the main thread.
     *
     * The reason is QEMU's internal locking is designed to work with QEMU
     * threads (see rcu_register_thread()) and not generic C/C++/Rust threads.
     * For now, we can workaround this by scheduling the return of the
     * fence descriptors on the main thread.
     */

    data = g_new0(struct rutabaga_aio_data, 1);
    data->vr = vr;
    data->fence = *fence;
    aio_bh_schedule_oneshot(qemu_get_aio_context(),
                            virtio_gpu_rutabaga_aio_cb,
                            data);
}

static void
virtio_gpu_rutabaga_debug_cb(uint64_t user_data,
                             const struct rutabaga_debug *debug)
{
    switch (debug->debug_type) {
    case RUTABAGA_DEBUG_ERROR:
        error_report("%s", debug->message);
        break;
    case RUTABAGA_DEBUG_WARN:
        warn_report("%s", debug->message);
        break;
    case RUTABAGA_DEBUG_INFO:
        info_report("%s", debug->message);
        break;
    default:
        error_report("unknown debug type: %u", debug->debug_type);
    }
}

static bool virtio_gpu_rutabaga_init(VirtIOGPU *g, Error **errp)
{
    int result;
    struct rutabaga_builder builder = { 0 };
    struct rutabaga_channel channel = { 0 };
    struct rutabaga_channels channels = { 0 };

    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);
    vr->rutabaga = NULL;

    builder.wsi = RUTABAGA_WSI_SURFACELESS;
    /* EX5: gfxstream renderer features are overridable from the environment.
     * Default keeps the blob features used by earlier experiments; setting
     * QEMU_GFXSTREAM_FEATURES (e.g. "VulkanNativeSwapchain:enabled") replaces
     * the whole list so new feature combinations can be tried without a
     * rebuild. */
    {
        const char *ex5_features = g_getenv("QEMU_GFXSTREAM_FEATURES");

        builder.renderer_features =
            ex5_features ? ex5_features
                         : "SystemBlob:enabled,ExternalBlob:enabled,Minigbm:enabled";
        error_report("ex5: gfxstream renderer_features=%s", builder.renderer_features);
    }
    /*
     * Currently, if WSI is specified, the only valid strings are "surfaceless"
     * or "headless".  Surfaceless doesn't create a native window surface, but
     * does copy from the render target to the Pixman buffer if a virtio-gpu
     * 2D hypercall is issued.  Surfacless is the default.
     *
     * Headless is like surfaceless, but doesn't copy to the Pixman buffer. The
     * use case is automated testing environments where there is no need to view
     * results.
     *
     * In the future, more performant virtio-gpu 2D UI integration may be added.
     */
    if (vr->wsi) {
        if (g_str_equal(vr->wsi, "surfaceless")) {
            vr->headless = false;
        } else if (g_str_equal(vr->wsi, "headless")) {
            vr->headless = true;
        } else {
            error_setg(errp, "invalid wsi option selected");
            return false;
        }
    }

    builder.fence_cb = virtio_gpu_rutabaga_fence_cb;
    builder.debug_cb = virtio_gpu_rutabaga_debug_cb;
    builder.capset_mask = vr->capset_mask;
    builder.user_data = (uint64_t)g;

    /*
     * If the user doesn't specify the wayland socket path, we try to infer
     * the socket via a process similar to the one used by libwayland.
     * libwayland does the following:
     *
     * 1) If $WAYLAND_DISPLAY is set, attempt to connect to
     *    $XDG_RUNTIME_DIR/$WAYLAND_DISPLAY
     * 2) Otherwise, attempt to connect to $XDG_RUNTIME_DIR/wayland-0
     * 3) Otherwise, don't pass a wayland socket to rutabaga. If a guest
     *    wayland proxy is launched, it will fail to work.
     */
    channel.channel_type = RUTABAGA_CHANNEL_TYPE_WAYLAND;
    g_autofree gchar *path = NULL;
    if (!vr->wayland_socket_path) {
        const gchar *runtime_dir = g_get_user_runtime_dir();
        const gchar *display = g_getenv("WAYLAND_DISPLAY");
        if (!display) {
            display = "wayland-0";
        }

        if (runtime_dir) {
            path = g_build_filename(runtime_dir, display, NULL);
            channel.channel_name = path;
        }
    } else {
        channel.channel_name = vr->wayland_socket_path;
    }

    if ((builder.capset_mask & (1 << RUTABAGA_CAPSET_CROSS_DOMAIN))) {
        if (channel.channel_name) {
            channels.channels = &channel;
            channels.num_channels = 1;
            builder.channels = &channels;
        }
    }

    result = rutabaga_init(&builder, &vr->rutabaga);
    if (result) {
        error_setg_errno(errp, -result, "Failed to init rutabaga");
        return false;
    }

    return true;
}

static bool
virtio_gpu_rutabaga_get_num_capsets(VirtIOGPU *g, uint32_t *num_capsets, Error **errp)
{
    int result;
    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);

    result = rutabaga_get_num_capsets(vr->rutabaga, num_capsets);
    if (result) {
        error_setg_errno(errp, -result, "Failed to get num_capsets");
        return false;
    }
    vr->num_capsets = *num_capsets;
    return true;
}

static void virtio_gpu_rutabaga_handle_ctrl(VirtIODevice *vdev, VirtQueue *vq)
{
    VirtIOGPU *g = VIRTIO_GPU(vdev);
    struct virtio_gpu_ctrl_command *cmd;

    if (!virtio_queue_ready(vq)) {
        return;
    }

    cmd = virtqueue_pop(vq, sizeof(struct virtio_gpu_ctrl_command));
    while (cmd) {
        cmd->vq = vq;
        cmd->error = 0;
        cmd->finished = false;
        QTAILQ_INSERT_TAIL(&g->cmdq, cmd, next);
        cmd = virtqueue_pop(vq, sizeof(struct virtio_gpu_ctrl_command));
    }

    virtio_gpu_process_cmdq(g);
}

static QEMUTimer *ex5_probe_timer;
static uint32_t ex5_scanout_res;
static DisplaySurface *ex5_probe_ds;

static void ex5_probe_frame(VirtIOGPU *g, uint32_t id)
{
    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);
    VirtIOGPUBase *vb = VIRTIO_GPU_BASE(g);
    struct rutabaga_transfer t = { 0 };
    struct iovec iov;
    int32_t rc;
    int w = 720, h = 1248;

    if (!ex5_probe_ds) {
        pixman_image_t *img;
        pixman_format_code_t pformat = PIXMAN_a8r8g8b8;

        img = pixman_image_create_bits(pformat, w, h, NULL, 0);
        if (!img) {
            return;
        }
        pixman_image_ref(img);
        ex5_probe_ds = qemu_create_displaysurface_pixman(img);
        if (vb->scanout[0].con) {
            qemu_console_set_surface(vb->scanout[0].con, NULL);
            qemu_console_set_surface(vb->scanout[0].con, ex5_probe_ds);
        }
    }

    t.w = w;
    t.h = h;
    t.d = 1;
    iov.iov_base = (void *)pixman_image_get_data(ex5_probe_ds->image);
    iov.iov_len = (size_t)w * h * 4;

    rc = rutabaga_resource_transfer_read(vr->rutabaga, 0, id, &t, &iov);
    if (rc == 0) {
        static int logged;
        if (!logged) {
            uint32_t *px = (uint32_t *)iov.iov_base;
            error_report("ex5: auto-scanout res=%u px0=%08x pxm=%08x",
                         id, px[0], px[(h / 2) * w + w / 2]);
            logged = 1;
        }
        if (vb->scanout[0].con) {
            qemu_console_update_full(vb->scanout[0].con);
        }
    }
}

static void ex5_probe_cb(void *opaque)
{
    VirtIOGPU *g = opaque;
    VirtIOGPURutabaga *vr = VIRTIO_GPU_RUTABAGA(g);
    static int round;

    if (ex5_scanout_res) {
        ex5_probe_frame(g, ex5_scanout_res);
        timer_mod(ex5_probe_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 1000);
        return;
    }

    if (round++ < 30) {
        uint32_t id;
        error_report("ex5: probe round=%d start", round);
        for (id = 1; id <= 80; id++) {
            struct rutabaga_transfer t = { 0 };
            uint32_t buf[64] = { 0 };
            struct iovec iov = { buf, sizeof(buf) };
            int rc;
            t.w = 8;
            t.h = 8;
            t.d = 1;
            rc = rutabaga_resource_transfer_read(vr->rutabaga, 0, id, &t, &iov);
            if (rc == 0) {
                uint32_t nz = 0, i;
                for (i = 0; i < 64; i++) {
                    if (buf[i]) {
                        nz++;
                    }
                }
                error_report("ex5: probe res=%u rc=0 nz=%u px0=%08x", id, nz,
                             buf[0]);
                if (nz > 0 && !ex5_scanout_res) {
                    ex5_scanout_res = id;
                    error_report("ex5: auto-scanout picking res=%u", id);
                }
            } else if (round <= 2) {
                error_report("ex5: probe res=%u rc=%d", id, rc);
            }
        }
    }
    timer_mod(ex5_probe_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 8000);
}

static void virtio_gpu_rutabaga_realize(DeviceState *qdev, Error **errp)
{
    ERRP_GUARD();
    uint32_t num_capsets;
    VirtIOGPUBase *bdev = VIRTIO_GPU_BASE(qdev);
    VirtIOGPU *gpudev = VIRTIO_GPU(qdev);

#ifdef _WIN32
    SetUnhandledExceptionFilter(ex5_crash_filter);
    AddVectoredExceptionHandler(1, ex5_veh);
    fprintf(stderr, "[ex5crash] handlers installed\n");
    fflush(stderr);
#endif

#if HOST_BIG_ENDIAN
    error_setg(errp, "rutabaga is not supported on bigendian platforms");
    return;
#endif

    error_setg(&bdev->migration_blocker, "rutabaga is not yet migratable");
    if (migrate_add_blocker(&bdev->migration_blocker, errp) < 0) {
        return;
    }

    if (!virtio_gpu_rutabaga_init(gpudev, errp)) {
        goto fail;
    }

    if (!virtio_gpu_rutabaga_get_num_capsets(gpudev, &num_capsets, errp)) {
        goto fail;
    }

    bdev->conf.flags |= (1 << VIRTIO_GPU_FLAG_RUTABAGA_ENABLED);
    bdev->conf.flags |= (1 << VIRTIO_GPU_FLAG_BLOB_ENABLED);
    bdev->conf.flags |= (1 << VIRTIO_GPU_FLAG_CONTEXT_INIT_ENABLED);

    bdev->virtio_config.num_capsets = num_capsets;
    virtio_gpu_device_realize(qdev, errp);
    if (!*errp) {
        if (g_getenv("EX5_PROBE_RES")) {
            ex5_probe_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, ex5_probe_cb,
                                           gpudev);
            timer_mod(ex5_probe_timer,
                      qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 30000);
        }
        return;
    }

fail:
    migrate_del_blocker(&bdev->migration_blocker);
}

static const Property virtio_gpu_rutabaga_properties[] = {
    DEFINE_PROP_BIT64("gfxstream-vulkan", VirtIOGPURutabaga, capset_mask,
                      RUTABAGA_CAPSET_GFXSTREAM_VULKAN, false),
    DEFINE_PROP_BIT64("cross-domain", VirtIOGPURutabaga, capset_mask,
                      RUTABAGA_CAPSET_CROSS_DOMAIN, false),
    DEFINE_PROP_BIT64("x-gfxstream-gles", VirtIOGPURutabaga, capset_mask,
                      RUTABAGA_CAPSET_GFXSTREAM_GLES, false),
    DEFINE_PROP_BIT64("x-gfxstream-composer", VirtIOGPURutabaga, capset_mask,
                      RUTABAGA_CAPSET_GFXSTREAM_COMPOSER, false),
    DEFINE_PROP_STRING("wayland-socket-path", VirtIOGPURutabaga,
                       wayland_socket_path),
    DEFINE_PROP_STRING("wsi", VirtIOGPURutabaga, wsi),
};

static void virtio_gpu_rutabaga_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VirtioDeviceClass *vdc = VIRTIO_DEVICE_CLASS(klass);
    VirtIOGPUBaseClass *vbc = VIRTIO_GPU_BASE_CLASS(klass);
    VirtIOGPUClass *vgc = VIRTIO_GPU_CLASS(klass);

    vbc->gl_flushed = virtio_gpu_rutabaga_gl_flushed;
    vgc->handle_ctrl = virtio_gpu_rutabaga_handle_ctrl;
    vgc->process_cmd = virtio_gpu_rutabaga_process_cmd;
    vgc->update_cursor_data = virtio_gpu_rutabaga_update_cursor;
    vgc->resource_destroy = virtio_gpu_rutabaga_resource_unref;
    vdc->realize = virtio_gpu_rutabaga_realize;
    device_class_set_props(dc, virtio_gpu_rutabaga_properties);
}

static const TypeInfo virtio_gpu_rutabaga_info[] = {
    {
        .name = TYPE_VIRTIO_GPU_RUTABAGA,
        .parent = TYPE_VIRTIO_GPU,
        .instance_size = sizeof(VirtIOGPURutabaga),
        .class_init = virtio_gpu_rutabaga_class_init,
    },
};

DEFINE_TYPES(virtio_gpu_rutabaga_info)

module_obj(TYPE_VIRTIO_GPU_RUTABAGA);
module_kconfig(VIRTIO_GPU);
module_dep("hw-display-virtio-gpu");
