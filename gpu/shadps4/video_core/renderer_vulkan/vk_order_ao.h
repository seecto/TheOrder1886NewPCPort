// SPDX-License-Identifier: GPL-2.0-or-later
// Ambient occlusion seam of The Order (docs/order1886-frame-map.md).
//
// The game has no scene ambient occlusion: cs f371a798 computes only the occlusion by characters'
// capsules, at half resolution (R diffuse, G specular), and cs c1a458ad upsamples it into the
// full-resolution image the lighting pass multiplies its ambient terms by. Everything else is in
// the baked lighting. After that upsample this module adds full-resolution occlusion from the
// prepass depth and normals (host_shaders/order_ao.comp) to the same image.
//
// ORDER1886_AO=1 turns it on. ORDER1886_AO_RADIUS (metres), ORDER1886_AO_POWER and
// ORDER1886_AO_SPECULAR tune it.
#pragma once

#include <optional>
#include <span>
#include "common/types.h"
#include "video_core/texture_cache/types.h"

namespace Vulkan {

class Rasterizer;
class Instance;

/// With the ray-tracing switch, builds the pipelines before the guest submits anything.
void PrepareOrderOcclusionPipelines(const Instance& instance);

void ReportOrderOcclusionCoverage();

/// The frame's main camera, from the constants of the game's occlusion pass.
struct OrderCamera {
    float near_plane, far_plane;
    float depth_a, depth_b;         ///< view z = depth_b / (depth - depth_a)
    float ndc_to_view_x, ndc_to_view_y;
    float world_to_view[3][3];      ///< columns
    u32 width, height;
};

/// The latest camera, once the occlusion pass has run with constants that make sense.
[[nodiscard]] const std::optional<OrderCamera>& LatestOrderCamera();
/// How many cameras have been read: unchanged means no scene was drawn since.
[[nodiscard]] u64 LatestOrderCameraSerial();

/// Every compute dispatch, after it is recorded and while its images are bound.
void OnOrderAmbientOcclusion(Rasterizer& rasterizer, u64 cs_hash,
                             std::span<const VideoCore::ImageId> images,
                             std::span<const u32> flatbuf);

} // namespace Vulkan
