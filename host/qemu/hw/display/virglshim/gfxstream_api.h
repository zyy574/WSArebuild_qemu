/*
 * gfxstream backend C API - import declarations.
 *
 * 结构与函数签名逐字取自官方 gfxstream 头：
 *   output\p0\src-pin\gfxstream\virtio-gpu-gfxstream-renderer.h
 *   output\p0\src-pin\gfxstream\virtio-gpu-gfxstream-renderer-unstable.h
 * 只把导出宏 VG_EXPORT 换成 __declspec(dllimport)，因为我们是从官方
 * libgfxstream_backend.dll 的 import lib 里取符号（与官方 emulator 同一个后端）。
 */
#ifndef P0_GFXSTREAM_API_H
#define P0_GFXSTREAM_API_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define P0_GS_IMPORT __declspec(dllimport)

struct iovec; /* 由 QEMU osdep 提供 */

struct stream_renderer_box {
    uint32_t x, y, z;
    uint32_t w, h, d;
};

struct stream_renderer_resource_create_args {
    uint32_t handle;
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    uint32_t nr_samples;
    uint32_t flags;
};

struct stream_renderer_fence {
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint8_t ring_idx;
};

#define STREAM_RENDERER_FLAG_FENCE (1 << 0)
#define STREAM_RENDERER_FLAG_FENCE_RING_IDX (1 << 1)

struct stream_renderer_command {
    uint32_t ctx_id;
    uint32_t cmd_size;
    uint8_t *cmd;
    uint32_t num_in_fences;
    struct stream_renderer_handle *fences;
};

struct stream_renderer_create_blob {
    uint32_t blob_mem;
    uint32_t blob_flags;
    uint64_t blob_id;
    uint64_t size;
};

struct stream_renderer_handle {
    int64_t os_handle;
    uint32_t handle_type;
};

struct stream_renderer_resource_info {
    uint32_t handle;
    uint32_t virgl_format;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t flags;
    uint32_t tex_id;
    uint32_t stride;
    int drm_fourcc;
};

typedef void (*stream_renderer_fence_callback)(void *user_data,
                                               struct stream_renderer_fence *fence_data);

struct stream_renderer_param {
    uint64_t key;
    uint64_t value;
};

#define STREAM_RENDERER_PARAM_NULL 0
#define STREAM_RENDERER_PARAM_USER_DATA 1
#define STREAM_RENDERER_PARAM_RENDERER_FLAGS 2
#define STREAM_RENDERER_PARAM_FENCE_CALLBACK 3
#define STREAM_RENDERER_PARAM_WIN0_WIDTH 4
#define STREAM_RENDERER_PARAM_WIN0_HEIGHT 5
#define STREAM_RENDERER_PARAM_RENDERER_FEATURES 11

/* 官方 fork 的 opengles 路径用这个参数跳过 aemu 的 GLES 初始化 */
#define STREAM_RENDERER_SKIP_OPENGLES_INIT 10

#define STREAM_RENDERER_FLAGS_USE_EGL_BIT (1 << 0)
#define STREAM_RENDERER_FLAGS_THREAD_SYNC (1 << 1)
#define STREAM_RENDERER_FLAGS_USE_GLES_BIT (1 << 4)
#define STREAM_RENDERER_FLAGS_USE_VK_BIT (1 << 5)
#define STREAM_RENDERER_FLAGS_USE_EXTERNAL_BLOB (1 << 6)
#define STREAM_RENDERER_FLAGS_USE_SYSTEM_BLOB (1 << 7)

#define STREAM_BLOB_MEM_GUEST 1
#define STREAM_BLOB_MEM_HOST3D 2
#define STREAM_BLOB_MEM_HOST3D_GUEST 3
#define STREAM_BLOB_FLAG_USE_MAPPABLE 1
#define STREAM_BLOB_FLAG_USE_SHAREABLE 2
#define STREAM_BLOB_FLAG_USE_CROSS_DEVICE 4
#define STREAM_BLOB_FLAG_CREATE_GUEST_HANDLE 8

P0_GS_IMPORT int stream_renderer_init(struct stream_renderer_param *params, uint64_t num_params);
P0_GS_IMPORT void stream_renderer_teardown(void);
P0_GS_IMPORT int stream_renderer_resource_create(struct stream_renderer_resource_create_args *args,
                                                 struct iovec *iov, uint32_t num_iovs);
P0_GS_IMPORT void stream_renderer_resource_unref(uint32_t res_handle);
P0_GS_IMPORT void stream_renderer_context_destroy(uint32_t handle);
P0_GS_IMPORT int stream_renderer_submit_cmd(struct stream_renderer_command *cmd);
P0_GS_IMPORT int stream_renderer_transfer_read_iov(uint32_t handle, uint32_t ctx_id, uint32_t level,
                                                   uint32_t stride, uint32_t layer_stride,
                                                   struct stream_renderer_box *box, uint64_t offset,
                                                   struct iovec *iov, int iovec_cnt);
P0_GS_IMPORT int stream_renderer_transfer_write_iov(uint32_t handle, uint32_t ctx_id, int level,
                                                    uint32_t stride, uint32_t layer_stride,
                                                    struct stream_renderer_box *box, uint64_t offset,
                                                    struct iovec *iov, unsigned int iovec_cnt);
P0_GS_IMPORT void stream_renderer_get_cap_set(uint32_t set, uint32_t *max_ver, uint32_t *max_size);
P0_GS_IMPORT void stream_renderer_fill_caps(uint32_t set, uint32_t version, void *caps);
P0_GS_IMPORT int stream_renderer_resource_attach_iov(int res_handle, struct iovec *iov, int num_iovs);
P0_GS_IMPORT void stream_renderer_resource_detach_iov(int res_handle, struct iovec **iov,
                                                      int *num_iovs);
P0_GS_IMPORT void stream_renderer_ctx_attach_resource(int ctx_id, int res_handle);
P0_GS_IMPORT void stream_renderer_ctx_detach_resource(int ctx_id, int res_handle);
P0_GS_IMPORT int stream_renderer_create_blob(uint32_t ctx_id, uint32_t res_handle,
                                             const struct stream_renderer_create_blob *create_blob,
                                             const struct iovec *iovecs, uint32_t num_iovs,
                                             const struct stream_renderer_handle *handle);
P0_GS_IMPORT int stream_renderer_export_blob(uint32_t res_handle,
                                             struct stream_renderer_handle *handle);
P0_GS_IMPORT int stream_renderer_resource_map(uint32_t res_handle, void **hvaOut, uint64_t *sizeOut);
P0_GS_IMPORT int stream_renderer_resource_unmap(uint32_t res_handle);
P0_GS_IMPORT int stream_renderer_resource_map_info(uint32_t res_handle, uint32_t *map_info);
P0_GS_IMPORT int stream_renderer_context_create(uint32_t ctx_id, uint32_t nlen, const char *name,
                                                uint32_t context_init);
P0_GS_IMPORT int stream_renderer_create_fence(const struct stream_renderer_fence *fence);
P0_GS_IMPORT int stream_renderer_resource_get_info(int res_handle,
                                                   struct stream_renderer_resource_info *info);
P0_GS_IMPORT void stream_renderer_flush(uint32_t res_handle);

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* P0_GFXSTREAM_API_H */
