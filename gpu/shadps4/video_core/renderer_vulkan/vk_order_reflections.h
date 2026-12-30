// SPDX-License-Identifier: GPL-2.0-or-later
// Screen-space reflections of The Order (docs/order1886-frame-map.md).
//
// The game reflects only baked probes. Its lighting shaders fetch one occlusion image per pixel
// and sample the probes once; with ORDER1886_REFLECTIONS=1 those shaders are translated to blend
// in a reflection of the frame itself (shader_recompiler/ir/passes/order_reflection_pass.cpp).
// This module traces it after the occlusion seam, from the prepass depth and the previous
// resolved frame, and binds an image with both in place of the game's occlusion image.
// ORDER1886_REFLECTION_STRENGTH scales the confidence until the live tuning file says otherwise.
#pragma once


#include <array>
#include <optional>
#include <span>
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/types.h"

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class Rasterizer;
struct OrderCamera;

[[nodiscard]] bool OrderReflectionsEnabled();

struct OrderMotionInput {
    VideoCore::ImageId velocity; ///< Single-sample A2B10G10R10 prepass target.
    std::array<float, 2> jitter;  ///< SceneJitter viewport displacement in pixels.
    float velocity_scale;        ///< Native resolve pixels per packed velocity unit.
};

/// Read-only lookup on the recording thread. The preceding resolve must have bound
/// the same velocity image generation. Consume it before advancing the scene frame.
/// Decode as order_resolve_prep.comp: |x| and |y| in R/G, sign bits in round(A*3).
/// The result after scaling is previous minus current position, in pixels.
[[nodiscard]] std::optional<OrderMotionInput> FindOrderMotionInput(
    Rasterizer& rasterizer, const OrderCamera& camera, VideoCore::ImageId depth,
    VideoCore::ImageId normals);

/// Every draw: notes the prepass and lighting targets.
void NoteOrderTargets(VideoCore::TextureCache& texture_cache, VideoCore::ImageId color0,
                      VideoCore::ImageId color1);

/// Carries an observed prepass target's identity through the game's explicit MSAA resolve.
void NoteOrderResolve(VideoCore::TextureCache& texture_cache, VideoCore::ImageId source,
                      VideoCore::ImageId destination);

/// After the occlusion seam. `linear_depth` is view z at full resolution in the General layout,
/// `normals` the prepass normals, ready for compute reads. `eye` is the camera in world space, or
/// null when unknown: it places history where the game's motion vectors have saturated.
void TraceOrderReflections(Rasterizer& rasterizer, const OrderCamera& camera,
                           vk::ImageView linear_depth, VideoCore::ImageId normals,
                           VideoCore::ImageId occlusion, const std::array<float, 3>* eye,
                           float strength);

/// After the temporal resolve: keeps its output and the shading normals for the next frame.
void KeepOrderFrame(Rasterizer& rasterizer, std::span<const VideoCore::ImageId> images,
                    std::span<const u32> flatbuf);

/// The view fragment shaders sample instead of this image (General layout), or null.
[[nodiscard]] vk::ImageView OrderOcclusionOverride(VideoCore::ImageId image);

struct OrderReflectionImage {
    vk::ImageView view{};
    vk::ImageLayout layout=vk::ImageLayout::eGeneral;
    VideoCore::ImageId source{}; // native source binding, when one must be tracked
};
/// Additional consumers have no native AO binding. Only a freshly published
/// matching opaque colour/normal pass may read this existing carrier.
void NewOrderReflectionFrame();
void PublishOrderReflectionSource(Rasterizer&,VideoCore::ImageId depth,VideoCore::ImageId source);
[[nodiscard]] OrderReflectionImage ExtraOrderReflectionImage(
    Rasterizer&,u64 depth_address,u32 width,u32 height,bool opaque_normal_pass,bool& barrier);

} // namespace Vulkan
