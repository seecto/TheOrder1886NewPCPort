// DLSS Frame Generation (NGX DLSS-G), optional exports of the DLSS provider DLL
// (order1886_dlss.dll): NGX is one session per process, shared with Super Resolution and neural
// rendering. ABI 1 is unchanged; a host resolves these three names and treats their absence as
// "no frame generation". The model DLL, nvngx_dlssg.dll, sits next to the plugin. The host paces
// and presents the frames.
#pragma once
#include "order1886_upscale.h"

#ifdef __cplusplus
extern "C" {
#endif

// What the Vulkan capability map reports; -1 where NGX has no such key.
typedef struct OrderFgCapability {
    int32_t available, needs_updated_driver, feature_init_result, multi_frame_max;
    // Nonzero when multi_frame_max is above 1 only because of a community unlocker: the host then
    // goes back to one generated frame at the first failure.
    int32_t raised;
} OrderFgCapability;

typedef struct OrderFgConfig {
    // The picture, which is what NGX is created for; the back buffer may be larger (bars).
    uint32_t width, height;
    uint32_t render_width, render_height; // depth and motion
    VkFormat format;                      // of the back buffer and the output
} OrderFgConfig;

// Matrices are row-major for row vectors, without jitter.
typedef struct OrderFgCamera {
    float view_to_clip[16], clip_to_view[16], clip_to_prev_clip[16], prev_clip_to_clip[16];
    float position[3], up[3], right[3], forward[3];
    float near_plane, far_plane, vertical_fov, aspect;
} OrderFgCamera;

typedef struct OrderFgFrame {
    VkCommandBuffer command_buffer; // recording, outside a render pass
    // color: the composed back buffer. output: separate, same size and format, STORAGE|
    // TRANSFER_DST, GENERAL. depth: R32F. motion: RG16F, pixels of the motion image, current to
    // previous. The other layouts are GENERAL or SHADER_READ_ONLY_OPTIMAL and are restored.
    OrderUpscaleImage color, output, depth, motion;
    uint32_t rect_x, rect_y; // where the picture (config width x height) starts in them
    uint32_t depth_inverted, reset_history;
    OrderFgCamera camera;
    // Multi-frame generation: how many frames lie between the two colours (0 reads as 1) and
    // which of them this dispatch writes, 1 the earliest. Every index of a pair is dispatched.
    uint32_t multi_count, multi_index;
    // Optional (image null when absent): color without the interface, same size and format, the
    // picture in the same rectangle. With it the interface is kept still in the generated frames.
    OrderUpscaleImage hudless;
} OrderFgFrame;

// Logs nothing. `capability` is filled even when the create fails for lack of it. The feature
// itself is created by the first dispatch, in that dispatch's command buffer.
typedef OrderUpscaleStatus (*OrderFgCreate)(const OrderUpscaleDevice*, const OrderFgConfig*,
                                            OrderFgCapability* capability, void** context,
                                            char* error, size_t error_size);
// Writes one of the frames between the previous dispatches' color and this one's (multi_index). With reset (and on the
// first dispatch) the output is not a new frame and the host should not present it. After a
// failure the context records nothing more: finish the GPU work, destroy and recreate.
typedef OrderUpscaleStatus (*OrderFgDispatch)(void* context, const OrderFgFrame*, char* error,
                                              size_t error_size);
// The caller has finished every submission that used the context.
typedef void (*OrderFgDestroy)(void* context);

#ifdef __cplusplus
}
#endif
