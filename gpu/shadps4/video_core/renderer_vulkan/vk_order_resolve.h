// SPDX-License-Identifier: GPL-2.0-or-later
// A temporal upscaler provider (vk_upscale_providers.h) in place of The Order's own temporal
// resolve (#7, docs/order1886-frame-map.md). The resolve already receives what a provider needs:
// the MSAA HDR scene, the velocity target and the exposure; depth is the target drawn with that
// scene color. The provider's result is copied into the resolve's output, which is also the
// game's history, so everything downstream (motion blur, DoF, bloom, tonemap) is unchanged. With
// ORDER1886_DLSS_OUTPUT, DLSS reconstructs to that larger size and the result is blitted back down.
// Design ported from IgorAugustoHH/The-Order-1886-PC-Port (vk_order_dlss.cpp).
#pragma once

#include <array>
#include <optional>
#include <span>
#include <string>
#include "common/types.h"
#include "video_core/amdgpu/regs_depth.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/types.h"

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class Rasterizer;
class Instance;
class Scheduler;

/// The depth (R32F) and motion (RG16F, pixels) the provider was given for the latest resolve.
struct OrderGuides {
    vk::Image depth, motion;
    vk::ImageView depth_view, motion_view;
    vk::ImageLayout layout;
    u32 width, height;               ///< theirs: the render size
    u32 output_width, output_height; ///< what the provider reconstructed to
    float velocity_scale;            ///< pixels per unit of the game's velocity, its longest
    bool depth_inverted, reset;
    u64 serial; ///< one per resolve: a gap means frames were missed
};

/// Loading only. Creates the selected DLSS context/feature on a private recording,
/// completes it before gameplay, and leaves temporal history untouched.
void PrepareOrderUpscaler(Rasterizer& rasterizer);

/// The game's temporal resolve: customresolve_cs_msaa4x_temporal and its 2x variant.
[[nodiscard]] constexpr bool IsOrderTemporalResolve(u64 cs_hash) noexcept {
    return cs_hash == 0x92311aca || cs_hash == 0xe57f0150;
}

/// Every draw: remembers the depth target an MSAA RGBA16F scene color is drawn with, and whether
/// that depth is reversed (from the draw's depth test).
void OnSceneTargets(VideoCore::TextureCache& texture_cache, VideoCore::ImageId color,
                    VideoCore::ImageId depth, const AmdGpu::DepthControl& depth_control);

/// Sub-pixel viewport offset for a draw into `depth`, in pixels: the current Halton phase while a
/// provider reconstructs the scene drawn with that depth, else zero. The game has no jitter of its
/// own (Pettineo, SIGGRAPH 2015); its velocity stays unjittered, as the providers expect.
/// ORDER1886_SCENE_JITTER=0 turns it off.
[[nodiscard]] std::array<float, 2> SceneJitter(VideoCore::ImageId depth);

/// Whether `depth` is the one drawn with the scene color a provider reconstructs.
[[nodiscard]] bool IsSceneDepth(VideoCore::ImageId depth);

/// After the game's resolve dispatch is recorded: when the launcher asked for an upscaler whose
/// provider loads, records the provider and copies its result over the resolve's output. When it
/// cannot (inputs not recognised, provider error), the game's own result stays.
void ReplaceTemporalResolve(Rasterizer& rasterizer, std::span<const VideoCore::ImageId> images,
                            std::span<const u32> flatbuf);

/// The guides of the latest resolve, once: none when no resolve ran since the last call.
[[nodiscard]] std::optional<OrderGuides> TakeOrderGuides();

/// The same, without taking them: the latest resolve ever, for frame generation, which tells a
/// new one by its serial. Call it on the GPU command thread.
[[nodiscard]] std::optional<OrderGuides> PeekOrderGuides();

/// Copies an image in transfer-source or general layout to `path`, written once the GPU is done.
void DumpOrderImage(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                    vk::Image image, vk::ImageLayout layout, u32 w, u32 h, u32 texel,
                    std::string path);

} // namespace Vulkan
