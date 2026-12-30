// Reflex 2 Frame Warp (NGX Latewarp, feature 15), optional exports of the DLSS provider DLL
// (order1886_dlss.dll), in the NGX session it shares with Super Resolution, frame generation and
// neural rendering. A host resolves these three names and treats their absence as "no frame
// warp". The model DLL, nvngx_latewarp.dll, is read from the folder of ORDER1886_NR_DIR.
#pragma once
#include "order1886_upscale.h"

#ifdef __cplusplus
extern "C" {
#endif

// What the Vulkan capability map reports; -1 where NGX has no such key.
typedef struct OrderWarpCapability {
    int32_t available, needs_updated_driver, feature_init_result;
} OrderWarpCapability;

typedef struct OrderWarpFrame {
    VkCommandBuffer command_buffer; // recording, outside a render pass
    // hudless: the picture to warp, without the interface, and nothing around it: the whole image
    // is warped (the small-turn kernel ignores an output sub-rectangle). output: separate, same
    // size and format, STORAGE|TRANSFER_DST, GENERAL. depth: R32F, of the same picture. The
    // other layouts are GENERAL or SHADER_READ_ONLY_OPTIMAL and are restored.
    OrderUpscaleImage hudless, output, depth;
    uint32_t depth_inverted;
    // Row major for row vectors. `world_to_view` and `view_to_clip` are the camera to show;
    // the prev_ pair is the camera the picture was drawn with.
    float world_to_view[16], view_to_clip[16];
    float prev_world_to_view[16], prev_view_to_clip[16];
    uint32_t frame_id;
} OrderWarpFrame;

// Logs nothing. `capability` is filled even when the create fails for lack of it. `width` and
// `height` are the output's. The feature is created by the first dispatch, in its command buffer.
typedef OrderUpscaleStatus (*OrderWarpCreate)(const OrderUpscaleDevice*, uint32_t width,
                                              uint32_t height, OrderWarpCapability* capability,
                                              void** context, char* error, size_t error_size);
// After a failure the context records nothing more: finish the GPU work, destroy and recreate.
typedef OrderUpscaleStatus (*OrderWarpDispatch)(void* context, const OrderWarpFrame*, char* error,
                                                size_t error_size);
// The caller has finished every submission that used the context.
typedef void (*OrderWarpDestroy)(void* context);

#ifdef __cplusplus
}
#endif
