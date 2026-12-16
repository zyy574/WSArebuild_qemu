/*
 * virglrenderer -> gfxstream 转接层实现。
 *
 * 逐条对照官方设备侧接线（output\p0\src-pin\gfxstream 与
 * dl\emu-master-dev\hw_display_virtio-gpu-3d.c 的 CONFIG_STREAM_RENDERER 分支），
 * 只做参数搬运，不改语义。
 */

#include "qemu/osdep.h"

#include "gfxstream_api.h"
#include "virglrenderer.h"

/* 回调与 cookie 保存在本进程全局：gfxstream 只允许一个前端实例 */
static void *p0_cookie;
static struct virgl_renderer_callbacks p0_cb;

/* EX5: 诊断日志，默认关闭；P0_SHIM_LOG=路径 打开 */
static void p0_shim_log(const char *fmt, ...)
{
    static FILE *f;
    static int tried;
    va_list ap;

    if (!tried) {
        const char *path = getenv("P0_SHIM_LOG");
        tried = 1;
        if (path) {
            f = fopen(path, "w");
        }
    }
    if (!f) {
        return;
    }
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fflush(f);
}

static void p0_stream_fence(void *user_data, struct stream_renderer_fence *fence)
{
    (void)user_data;

    if (!fence) {
        return;
    }
    if (p0_cb.write_fence) {
        p0_cb.write_fence(p0_cookie, (uint32_t)fence->fence_id);
    }
}

static uint64_t p0_map_flags(int virgl_flags)
{
    uint64_t flags = 0;

    if (virgl_flags & VIRGL_RENDERER_THREAD_SYNC) {
        flags |= STREAM_RENDERER_FLAGS_THREAD_SYNC;
    }
    if (virgl_flags & VIRGL_RENDERER_USE_GLES) {
        flags |= STREAM_RENDERER_FLAGS_USE_GLES_BIT;
    }
    if (virgl_flags & VIRGL_RENDERER_USE_EXTERNAL_BLOB) {
        flags |= STREAM_RENDERER_FLAGS_USE_EXTERNAL_BLOB;
    }
    if (virgl_flags & VIRGL_RENDERER_VENUS) {
        flags |= STREAM_RENDERER_FLAGS_USE_VK_BIT;
    }
    return flags;
}

int virgl_renderer_init(void *cookie, int flags, struct virgl_renderer_callbacks *cb)
{
    struct stream_renderer_param params[3];

    p0_cookie = cookie;
    if (cb) {
        p0_cb = *cb;
    } else {
        memset(&p0_cb, 0, sizeof(p0_cb));
    }

    params[0].key = STREAM_RENDERER_PARAM_USER_DATA;
    params[0].value = (uint64_t)(uintptr_t)cookie;
    params[1].key = STREAM_RENDERER_PARAM_RENDERER_FLAGS;
    params[1].value = p0_map_flags(flags);
    params[2].key = STREAM_RENDERER_PARAM_FENCE_CALLBACK;
    params[2].value = (uint64_t)(uintptr_t)&p0_stream_fence;

    p0_shim_log("init flags=0x%x", flags);

    return stream_renderer_init(params, ARRAY_SIZE(params));
}

void virgl_renderer_poll(void)
{
    /* gfxstream 自己在 render thread 里 retire fence，不需要轮询 */
}

void virgl_renderer_cleanup(void *cookie)
{
    (void)cookie;
    stream_renderer_teardown();
    p0_cookie = NULL;
}

void virgl_renderer_reset(void)
{
    /* gfxstream 没有 reset；teardown 后由下次 init 重新建立 */
    stream_renderer_teardown();
}

void virgl_renderer_force_ctx_0(void)
{
}

int virgl_renderer_resource_create(struct virgl_renderer_resource_create_args *args,
                                   struct iovec *iov, uint32_t num_iovs)
{
    p0_shim_log("resource_create h=%u t=%u f=0x%x %ux%u iovs=%u", args->handle, args->target, args->format, args->width, args->height, num_iovs);
    return stream_renderer_resource_create((struct stream_renderer_resource_create_args *)args,
                                           iov, num_iovs);
}

void virgl_renderer_resource_unref(uint32_t res_handle)
{
    stream_renderer_resource_unref(res_handle);
}

int virgl_renderer_resource_attach_iov(int res_handle, struct iovec *iov, int num_iovs)
{
    p0_shim_log("attach_iov res=%d n=%d", res_handle, num_iovs);
    return stream_renderer_resource_attach_iov(res_handle, iov, num_iovs);
}

void virgl_renderer_resource_detach_iov(int res_handle, struct iovec **iov, int *num_iovs)
{
    stream_renderer_resource_detach_iov(res_handle, iov, num_iovs);
}

int virgl_renderer_resource_create_blob(
    const struct virgl_renderer_resource_create_blob_args *args)
{
    p0_shim_log("create_blob ctx=%u res=%u mem=%u flags=0x%x size=%llu iovs=%u", args->ctx_id, args->res_handle, args->blob_mem, args->blob_flags, (unsigned long long)args->size, args->num_iovs);
    struct stream_renderer_create_blob blob;

    if (!args) {
        return -EINVAL;
    }

    blob.blob_mem = args->blob_mem;
    blob.blob_flags = args->blob_flags;
    blob.blob_id = args->blob_id;
    blob.size = args->size;

    return stream_renderer_create_blob(args->ctx_id, args->res_handle, &blob,
                                       args->iovecs, args->num_iovs, NULL);
}

int virgl_renderer_resource_get_info(int res_handle, struct virgl_renderer_resource_info *info)
{
    struct stream_renderer_resource_info sinfo;
    int ret;

    if (!info) {
        return -EINVAL;
    }
    ret = stream_renderer_resource_get_info(res_handle, &sinfo);
    if (ret) {
        return ret;
    }
    info->handle = sinfo.handle;
    info->virgl_format = sinfo.virgl_format;
    info->width = sinfo.width;
    info->height = sinfo.height;
    info->depth = sinfo.depth;
    info->flags = sinfo.flags;
    info->tex_id = sinfo.tex_id;
    info->stride = sinfo.stride;
    info->drm_fourcc = sinfo.drm_fourcc;
    info->fd = -1;
    return 0;
}

int virgl_renderer_resource_get_info_ext(int res_handle,
                                         struct virgl_renderer_resource_info_ext *info)
{
    int ret;

    if (!info) {
        return -EINVAL;
    }
    memset(info, 0, sizeof(*info));
    info->version = 0;
    ret = virgl_renderer_resource_get_info(res_handle, &info->base);
    if (ret) {
        return ret;
    }
    info->has_dmabuf_export = false;
    info->planes = 1;
    return 0;
}

int virgl_renderer_resource_map(uint32_t res_handle, void **map, uint64_t *out_size)
{
    return stream_renderer_resource_map(res_handle, map, out_size);
}

int virgl_renderer_resource_unmap(uint32_t res_handle)
{
    return stream_renderer_resource_unmap(res_handle);
}

int virgl_renderer_resource_get_map_info(uint32_t res_handle, uint32_t *map_info)
{
    return stream_renderer_resource_map_info(res_handle, map_info);
}

int virgl_renderer_resource_map_fixed(uint32_t res_handle, void *addr)
{
    /* gfxstream 无 map_fixed；CONFIG_WIN32 下 QEMU 本就不走这条 */
    (void)res_handle;
    (void)addr;
    return -EOPNOTSUPP;
}

int virgl_renderer_context_create(uint32_t handle, uint32_t nlen, const char *name)
{
    p0_shim_log("context_create id=%u name=%s", handle, name ? name : "");
    return stream_renderer_context_create(handle, nlen, name, 0);
}

int virgl_renderer_context_create_with_flags(uint32_t ctx_id, uint32_t ctx_flags,
                                             uint32_t nlen, const char *name)
{
    /* ctx_flags 里只有 capset id；gfxstream 的 context_init 另由 guest 命令表达 */
    (void)ctx_flags;
    return stream_renderer_context_create(ctx_id, nlen, name, 0);
}

void virgl_renderer_context_destroy(uint32_t handle)
{
    stream_renderer_context_destroy(handle);
}

int virgl_renderer_submit_cmd(void *buffer, int ctx_id, int ndw)
{
    p0_shim_log("submit_cmd ctx=%d ndw=%d", ctx_id, ndw);
    struct stream_renderer_command cmd;

    memset(&cmd, 0, sizeof(cmd));
    cmd.ctx_id = (uint32_t)ctx_id;
    cmd.cmd_size = (uint32_t)ndw * sizeof(uint32_t);
    cmd.cmd = buffer;

    return stream_renderer_submit_cmd(&cmd);
}

int virgl_renderer_create_fence(int client_fence_id, uint32_t ctx_id)
{
    struct stream_renderer_fence fence;

    memset(&fence, 0, sizeof(fence));
    fence.flags = STREAM_RENDERER_FLAG_FENCE;
    fence.fence_id = (uint64_t)(uint32_t)client_fence_id;
    fence.ctx_id = ctx_id;

    return stream_renderer_create_fence(&fence);
}

int virgl_renderer_context_create_fence(uint32_t ctx_id, uint32_t flags,
                                        uint32_t ring_idx, uint64_t fence_id)
{
    struct stream_renderer_fence fence;

    memset(&fence, 0, sizeof(fence));
    fence.flags = STREAM_RENDERER_FLAG_FENCE | STREAM_RENDERER_FLAG_FENCE_RING_IDX;
    fence.fence_id = fence_id;
    fence.ctx_id = ctx_id;
    fence.ring_idx = (uint8_t)ring_idx;
    (void)flags;

    return stream_renderer_create_fence(&fence);
}

int virgl_renderer_transfer_read_iov(uint32_t handle, uint32_t ctx_id, uint32_t level,
                                     uint32_t stride, uint32_t layer_stride,
                                     struct virgl_box *box, uint64_t offset,
                                     struct iovec *iov, int iovec_cnt)
{
    return stream_renderer_transfer_read_iov(handle, ctx_id, level, stride, layer_stride,
                                             (struct stream_renderer_box *)box,
                                             offset, iov, iovec_cnt);
}

int virgl_renderer_transfer_write_iov(uint32_t handle, uint32_t ctx_id, int level,
                                      uint32_t stride, uint32_t layer_stride,
                                      struct virgl_box *box, uint64_t offset,
                                      struct iovec *iov, unsigned int iovec_cnt)
{
    return stream_renderer_transfer_write_iov(handle, ctx_id, level, stride, layer_stride,
                                              (struct stream_renderer_box *)box,
                                              offset, iov, iovec_cnt);
}

void virgl_renderer_get_cap_set(uint32_t set, uint32_t *max_ver, uint32_t *max_size)
{
    stream_renderer_get_cap_set(set, max_ver, max_size);
}

void virgl_renderer_fill_caps(uint32_t set, uint32_t version, void *caps)
{
    stream_renderer_fill_caps(set, version, caps);
}

void virgl_renderer_ctx_attach_resource(int ctx_id, int res_handle)
{
    stream_renderer_ctx_attach_resource(ctx_id, res_handle);
}

void virgl_renderer_ctx_detach_resource(int ctx_id, int res_handle)
{
    stream_renderer_ctx_detach_resource(ctx_id, res_handle);
}

void *virgl_renderer_get_cursor_data(uint32_t resource_id, uint32_t *width, uint32_t *height)
{
    /* gfxstream 无 cursor 接口；扫描光标在 gfxstream 路径下不生效 */
    (void)resource_id;
    if (width) {
        *width = 0;
    }
    if (height) {
        *height = 0;
    }
    return NULL;
}
