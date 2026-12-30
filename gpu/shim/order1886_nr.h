// DLSS 5 neural rendering (NGX feature 18), optional exports of the DLSS provider DLL
// (order1886_dlss.dll). It is the same DLL as Super Resolution because NGX is one session per
// process: a second DLL would lose it when Super Resolution shuts down. ABI 1 is unchanged; a
// host resolves these three names and treats their absence as "no neural rendering".
#pragma once
#include "order1886_upscale.h"

#ifdef __cplusplus
extern "C" {
#endif

// What the Vulkan capability map reports; -1 where NGX has no such key.
typedef struct OrderNrCapability {
    int32_t available, needs_updated_driver, feature_init_result, latewarp_available;
} OrderNrCapability;

typedef struct OrderNrTuning {
    uint32_t preset;       // 0 auto, 1 A, 2 B; read when the feature is created
    uint32_t style;        // 0 standard, 1 natural, 2 cinematic
    float local_structure; // 0..1
    float local_tone;      // 0..1
    float skin_structure;  // 0..1, or -1 for the model's own choice
    uint32_t auto_mask;
} OrderNrTuning;

typedef struct OrderNrFrame {
    VkCommandBuffer command_buffer; // recording, outside a render pass
    // color: display-encoded RGBA8 UNORM. output: the same size, separate, STORAGE|TRANSFER_DST,
    // GENERAL. depth: R32F. motion: RG16F. depth and motion are guide_width x guide_height.
    OrderUpscaleImage color, output, depth, motion;
    float motion_scale_x, motion_scale_y;
    uint32_t depth_inverted, reset_history;
    OrderNrTuning tuning;
} OrderNrFrame;

// Logs nothing. `capability` is filled even when the create fails for lack of it. The feature
// itself is created by the first dispatch, in that dispatch's command buffer.
typedef OrderUpscaleStatus (*OrderNrCreate)(const OrderUpscaleDevice*, uint32_t width,
                                            uint32_t height, OrderNrCapability* capability,
                                            void** context, char* error, size_t error_size);
// After a failure the context records nothing more: finish the GPU work, destroy and recreate.
typedef OrderUpscaleStatus (*OrderNrDispatch)(void* context, const OrderNrFrame*, char* error,
                                              size_t error_size);
// Up to three contexts may live at once, one per pass.
// The caller has finished every submission that used the context.
typedef void (*OrderNrDestroy)(void* context);
// Optional: the runtime the context runs, "native-nvidia" or "community-opennr".
typedef const char* (*OrderNrProvider)(void* context);

#ifdef __cplusplus
}
#endif
