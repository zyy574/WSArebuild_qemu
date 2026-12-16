/*
 * virglrenderer -> gfxstream 转接层：virglrenderer 兼容头。
 *
 * QEMU 11 的 virtio-gpu-virgl.c 通过 <virglrenderer.h> 调用 3D 后端。
 * 这里只提供被它实际使用的那一部分声明，实现见 virgl_shim.c，
 * 后端统一走官方 gfxstream 的 stream_renderer_*（libgfxstream_backend.dll）。
 *
 * 版本号对齐 QEMU 11 期望的现代 virglrenderer（1.3.0）：
 *  - VIRGL_VERSION_MAJOR >= 1 -> 启用 context init / blob / async fence BH 分支
 *  - VIRGL_HAS_MAP_FIXED 在 CONFIG_WIN32 下本就被关掉
 */
#ifndef P0_VIRGLRENDERER_SHIM_H
#define P0_VIRGLRENDERER_SHIM_H

#include <stdint.h>
#include <stdbool.h>

#define VIRGL_VERSION_MAJOR 1
#define VIRGL_VERSION_MINOR 3
#define VIRGL_VERSION_MICRO 0

#define VIRGL_CHECK_VERSION(major, minor, micro) \
    (VIRGL_VERSION_MAJOR > (major) || \
     (VIRGL_VERSION_MAJOR == (major) && VIRGL_VERSION_MINOR > (minor)) || \
     (VIRGL_VERSION_MAJOR == (major) && VIRGL_VERSION_MINOR == (minor) && \
      VIRGL_VERSION_MICRO >= (micro)))

typedef void *virgl_renderer_gl_context;

struct virgl_renderer_gl_ctx_param {
    int major_ver;
    int minor_ver;
};

/* 只有 v3 回调：gfxstream 自己管 GL 线程，不需要 QEMU 提供 GL 上下文 */
#define VIRGL_RENDERER_CALLBACKS_VERSION 3

struct virgl_renderer_callbacks {
    int version;
    void (*write_fence)(void *cookie, uint32_t fence);
    virgl_renderer_gl_context (*create_gl_context)(void *cookie, int scanout_idx,
                                                   struct virgl_renderer_gl_ctx_param *param);
    void (*destroy_gl_context)(void *cookie, virgl_renderer_gl_context ctx);
    int (*make_current)(void *cookie, int scanout_idx, virgl_renderer_gl_context ctx);
    void (*write_context_fence)(void *cookie, uint32_t ctx_id, uint32_t ring_idx, uint64_t fence);
};

#define VIRGL_RENDERER_THREAD_SYNC 2
#define VIRGL_RENDERER_USE_SURFACELESS (1 << 3)
#define VIRGL_RENDERER_USE_GLES (1 << 4)
#define VIRGL_RENDERER_USE_EXTERNAL_BLOB (1 << 5)
#define VIRGL_RENDERER_VENUS (1 << 6)
#define VIRGL_RENDERER_FENCE_FLAG_MERGEABLE 0x1
#define VIRGL_RENDERER_ASYNC_FENCE_CB (1 << 8)
#define VIRGL_RENDERER_RENDER_SERVER (1 << 9)
#define VIRGL_RENDERER_DRM (1 << 10)

struct virgl_box {
    uint32_t x, y, z;
    uint32_t w, h, d;
};

struct virgl_renderer_resource_create_args {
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

struct virgl_renderer_resource_info {
    uint32_t handle;
    uint32_t virgl_format;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t flags;
    uint32_t tex_id;
    uint32_t stride;
    int drm_fourcc;
    int fd;
};

struct virgl_renderer_resource_info_ext {
    int version;
    struct virgl_renderer_resource_info base;
    bool has_dmabuf_export;
    int planes;
    uint64_t modifiers;
    void *d3d_tex2d;
};

struct virgl_renderer_resource_create_blob_args {
    uint32_t res_handle;
    uint32_t ctx_id;
    uint32_t blob_mem;
    uint32_t blob_flags;
    uint64_t blob_id;
    uint64_t size;
    const struct iovec *iovecs;
    uint32_t num_iovs;
};

#define VIRGL_RENDERER_BLOB_MEM_GUEST 0x0001
#define VIRGL_RENDERER_BLOB_MEM_HOST3D 0x0002
#define VIRGL_RENDERER_BLOB_MEM_HOST3D_GUEST 0x0003
#define VIRGL_RENDERER_BLOB_MEM_GUEST_VRAM 0x0004

#define VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE 0x0001
#define VIRGL_RENDERER_BLOB_FLAG_USE_SHAREABLE 0x0002
#define VIRGL_RENDERER_BLOB_FLAG_USE_CROSS_DEVICE 0x0004

#define VIRGL_RENDERER_MAP_CACHE_MASK 0x0f
#define VIRGL_RENDERER_MAP_CACHE_NONE 0x00
#define VIRGL_RENDERER_MAP_CACHE_CACHED 0x01
#define VIRGL_RENDERER_MAP_CACHE_UNCACHED 0x02
#define VIRGL_RENDERER_MAP_CACHE_WC 0x03

#define VIRGL_RENDERER_CONTEXT_FLAG_CAPSET_ID_MASK 0xff

int virgl_renderer_init(void *cookie, int flags, struct virgl_renderer_callbacks *cb);
void virgl_renderer_poll(void);
void virgl_renderer_cleanup(void *cookie);
void virgl_renderer_reset(void);
void virgl_renderer_force_ctx_0(void);

int virgl_renderer_resource_create(struct virgl_renderer_resource_create_args *args,
                                   struct iovec *iov, uint32_t num_iovs);
void virgl_renderer_resource_unref(uint32_t res_handle);
int virgl_renderer_resource_attach_iov(int res_handle, struct iovec *iov, int num_iovs);
void virgl_renderer_resource_detach_iov(int res_handle, struct iovec **iov, int *num_iovs);
int virgl_renderer_resource_create_blob(
    const struct virgl_renderer_resource_create_blob_args *args);
int virgl_renderer_resource_get_info(int res_handle, struct virgl_renderer_resource_info *info);
int virgl_renderer_resource_get_info_ext(int res_handle,
                                         struct virgl_renderer_resource_info_ext *info);
int virgl_renderer_resource_map(uint32_t res_handle, void **map, uint64_t *out_size);
int virgl_renderer_resource_unmap(uint32_t res_handle);
int virgl_renderer_resource_get_map_info(uint32_t res_handle, uint32_t *map_info);
int virgl_renderer_resource_map_fixed(uint32_t res_handle, void *addr);

int virgl_renderer_context_create(uint32_t handle, uint32_t nlen, const char *name);
int virgl_renderer_context_create_with_flags(uint32_t ctx_id, uint32_t ctx_flags,
                                             uint32_t nlen, const char *name);
void virgl_renderer_context_destroy(uint32_t handle);
int virgl_renderer_submit_cmd(void *buffer, int ctx_id, int ndw);
int virgl_renderer_create_fence(int client_fence_id, uint32_t ctx_id);
int virgl_renderer_context_create_fence(uint32_t ctx_id, uint32_t flags,
                                        uint32_t ring_idx, uint64_t fence_id);

int virgl_renderer_transfer_read_iov(uint32_t handle, uint32_t ctx_id, uint32_t level,
                                     uint32_t stride, uint32_t layer_stride,
                                     struct virgl_box *box, uint64_t offset,
                                     struct iovec *iov, int iovec_cnt);
int virgl_renderer_transfer_write_iov(uint32_t handle, uint32_t ctx_id, int level,
                                      uint32_t stride, uint32_t layer_stride,
                                      struct virgl_box *box, uint64_t offset,
                                      struct iovec *iov, unsigned int iovec_cnt);
void virgl_renderer_get_cap_set(uint32_t set, uint32_t *max_ver, uint32_t *max_size);
void virgl_renderer_fill_caps(uint32_t set, uint32_t version, void *caps);
void virgl_renderer_ctx_attach_resource(int ctx_id, int res_handle);
void virgl_renderer_ctx_detach_resource(int ctx_id, int res_handle);
void *virgl_renderer_get_cursor_data(uint32_t resource_id, uint32_t *width, uint32_t *height);

#endif /* P0_VIRGLRENDERER_SHIM_H */
