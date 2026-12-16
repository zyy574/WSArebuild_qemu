// P0 M1 layer sink: optional host-side hook that receives the per-layer
// composition request before it is blended into the single display frame.
//
// Contract:
//   - The callback runs on gfxstream's render thread.  It must not block,
//     touch HWNDs, or call back into the renderer.
//   - layers[] points to temporary storage; the callee must copy what it needs
//     before returning.
//   - When no sink is registered there is exactly one relaxed atomic load per
//     compose(); the existing P0_LAYER_LOG text trace is independent of this.
//
// The host (qemu) binds stream_renderer_set_p0_layer_sink with GetProcAddress,
// so this symbol is optional: an older DLL simply does not export it.
#ifndef GFXSTREAM_HOST_P0_LAYER_SINK_H
#define GFXSTREAM_HOST_P0_LAYER_SINK_H

#include <stdint.h>

#if defined(P0_LAYER_SINK_IMPL)
#if defined(_WIN32)
#define P0_LAYER_SINK_API __declspec(dllexport)
#else
#define P0_LAYER_SINK_API __attribute__((visibility("default")))
#endif
#else
#define P0_LAYER_SINK_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct P0LayerInfo {
    uint32_t cb;            /* color buffer handle */
    int32_t composeMode;    /* HWC2_COMPOSITION_* */
    int32_t l, t, r, b;     /* displayFrame, display pixel coordinates */
    float cropL, cropT, cropR, cropB;
    float alpha;
    int32_t blendMode;
    int32_t transform;
} P0LayerInfo;

typedef struct P0LayerFrame {
    uint32_t displayId;
    uint32_t width, height; /* target color buffer size */
    uint32_t layerCount;
    const P0LayerInfo* layers;
} P0LayerFrame;

typedef void (*p0_layer_sink_fn)(const P0LayerFrame* frame);

P0_LAYER_SINK_API void stream_renderer_set_p0_layer_sink(p0_layer_sink_fn sink);

/* P0 M1.3: rectangles (display pixel coords, 4 ints each: l,t,r,b) that belong
 * to per-app windows.  A layer whose displayFrame lies entirely inside one of
 * them is *not* drawn into the composed frame, so the desktop window shows only
 * wallpaper / launcher / status bar while each app window draws its own task.
 *
 * Skipping the layer (instead of painting a hole) is deliberate: when a window
 * and its task are not pixel-aligned, the desktop simply shows what is under
 * the task instead of revealing a bordered hole, so no strict alignment is
 * needed between host windows and guest task bounds.
 *
 * count == 0 clears the list and restores stock behaviour. */
P0_LAYER_SINK_API void stream_renderer_p0_skip_set(const int32_t* rects, int32_t count);

/* P0 M1.3: app layers recorded during the last compose, with their GPU texture.
 *
 * A per-app window must NOT be a crop of the composed frame: the desktop frame
 * deliberately omits app layers, so cropping it would hand the window a picture
 * of the wallpaper.  Instead each window replays its own layes into its own
 * surface, which also makes window content independent of the desktop and of
 * other windows.
 *
 * The list is rebuilt on every compose; textures live in the same share group
 * as the window surfaces, so they are valid for the post that follows.
 */
typedef struct P0AppLayerInfo {
    uint32_t tex;          /* GL texture name (valid in the shared context) */
    int32_t l, t, r, b;    /* displayFrame in composed-frame pixels */
    float cropL, cropT, cropR, cropB;
    int32_t srcW, srcH;    /* source color buffer size, for crop normalization */
    float alpha;
    int32_t blendMode;
    int32_t transform;
    int32_t composeMode;
} P0AppLayerInfo;

/* Returns the number of app layers; fills up to cap of them when out != null. */
P0_LAYER_SINK_API int32_t stream_renderer_p0_app_layers(P0AppLayerInfo* out, int32_t cap);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // GFXSTREAM_HOST_P0_LAYER_SINK_H
