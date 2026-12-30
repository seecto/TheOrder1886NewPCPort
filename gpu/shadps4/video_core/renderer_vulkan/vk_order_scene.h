// SPDX-License-Identifier: GPL-2.0-or-later
// The ray-tracing scene of The Order.
//
// The engine culls on the CPU and draws everything directly, with its matrices in the shaders'
// constants and its meshes, instance matrices and bones in plain memory. order_vertex_model.h
// reads from each vertex shader where; this module turns the depth draws of a frame (the camera's
// and the shadow maps') into acceleration structures of its own, so nothing here depends on the
// lifetime of the game's buffers.
//
//   rigid, instanced: one bottom-level structure per mesh, built once from a copy of its vertices
//   characters:       posed by a compute pass, refitted every frame
//   static objects stay in the scene after the camera turns away, until their memory changes
//
// ORDER1886_RT=1 builds the scene and traces the ambient occlusion against it.
// ORDER1886_SCENE_CENSUS=<dir> writes the draws of one frame to <dir>/frame-<n>.csv when a file
// <dir>/go exists, and a comparison of the scene with the depth buffer when <dir>/check exists.
#pragma once

#include <array>
#include <optional>
#include <span>
#include "common/types.h"

namespace AmdGpu {
union Regs;
}

namespace VideoCore {
class BufferCache;
}

namespace Vulkan {

class GraphicsPipeline;
class Rasterizer;

[[nodiscard]] bool OrderRayTracingRequested();
/// Whether draws have to be shown to the scene.
[[nodiscard]] bool OrderSceneEnabled();

/// Every shader module made, from the compiler or the cache; any thread.
void LearnOrderShader(u64 pgm_hash, std::span<const u32> spirv, u64 variant_hash);
/// Structural vertex classification; available with RT/census disabled too.
/// Unseen/unknown programs do not qualify. No shader hash allowlist.
[[nodiscard]] bool IsOrderSkinnedVertexShader(u64 variant_hash);

struct OrderSceneDraw {
    const GraphicsPipeline& pipeline;
    const AmdGpu::Regs& regs;
    VideoCore::BufferCache& buffers;
    VAddr indices;       ///< 0: not indexed
    VAddr indirect;      ///< arguments, 0: a direct draw
    u32 first_vertex, first_instance;
    u32 max_draws;
};
/// Every graphics draw, on the recording thread while its user data is current.
void OnOrderSceneDraw(const OrderSceneDraw& draw);
void OnOrderSceneFrame();

struct OrderSceneView {
    u64 structure;            ///< device address of the top-level structure
    u64 cutouts;              ///< and of the CutOuts of order_rt.comp
    std::array<float, 3> eye; ///< the camera in world space
    u32 frame;
};
/// Brings the scene up to date with the draws so far and records its builds; the result is ready
/// for compute shaders. Empty while there is nothing to trace.
std::optional<OrderSceneView> BuildOrderScene(Rasterizer& rasterizer);

/// The address of a buffer for the check stage of order_rt.comp when one was asked for, else 0.
/// It is written to a file once the GPU is done.
u64 OrderSceneReport(u32 width, u32 height);

} // namespace Vulkan
