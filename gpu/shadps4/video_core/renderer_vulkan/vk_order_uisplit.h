// SPDX-License-Identifier: GPL-2.0-or-later
// The Order's finished frame without its interface, for DLSS Frame Generation.
//
// The game draws the HUD onto the output of its edge filter (ps 0x2b1826e7) and then copies that
// image into the letterboxed display buffer. A copy is taken right after the filter, before any
// HUD draw. At the flip the image as it then is (HUD included) is compared with the copy: that is
// where the HUD drew. The frame without it is the finished frame, except in those places, where the
// copy, put through the presenter's own sharpening/upscaling and post process passes, stands in.
#pragma once

#include <array>
#include <span>
#include <vector>
#include "common/types.h"
#include "video_core/renderer_vulkan/host_passes/fsr_pass.h"
#include "video_core/renderer_vulkan/host_passes/pp_pass.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/types.h"

namespace Vulkan {

class Instance;
class Rasterizer;
class Scheduler;

/// The game's edge filter, the last full-screen pass before the HUD.
[[nodiscard]] constexpr bool IsOrderEdgeFilter(u64 ps_hash) noexcept {
    return ps_hash == 0x2b1826e7;
}

/// Whether anything wants the split (GPU command thread).
[[nodiscard]] bool OrderUiSplitWanted();

/// After the edge filter's draw into `target`: copies the picture before the interface.
void CaptureOrderScene(Rasterizer& rasterizer, VideoCore::ImageId target);

/// A window-size picture without the interface, in the layout of a presentation frame.
struct OrderHudlessFrame {
    bool valid = false;
    vk::Image image; ///< General, R8G8B8A8Unorm, sampled, storage and transfer source
    vk::ImageView view;
    u32 width = 0, height = 0;
    vk::ImageView mask;           ///< where the HUD drew: R32F over the game's picture, General
    std::array<float, 4> picture{}; ///< the game's picture in the frame: origin and size, in uv
};

/// A compute pipeline with push descriptors and push constants.
struct OrderComputePass {
    vk::UniqueDescriptorSetLayout set_layout;
    vk::UniquePipelineLayout layout;
    vk::UniquePipeline pipeline;
    /// `bindings` in binding order.
    void Create(vk::Device device, std::span<const vk::DescriptorType> bindings, u32 push_size,
                std::span<const u32> code);
    /// Binds and dispatches `width` x `height` threads of 8x8 groups.
    void Dispatch(vk::CommandBuffer cmdbuf, std::span<const vk::DescriptorImageInfo> images,
                  const void* push, u32 push_size, u32 width, u32 height) const;

private:
    std::vector<vk::DescriptorType> types;
};

/// order_uicompose.comp: `top` where the mask says the HUD drew, else `bottom`. With `under`, the
/// picture `top`'s HUD was drawn over, that HUD is put over `bottom` instead: what it darkened of
/// `under` it darkens of `bottom`.
struct OrderUiCompose {
    OrderComputePass pass;
    vk::UniqueSampler nearest;
    void Create(vk::Device device);
    void Record(vk::CommandBuffer cmdbuf, vk::ImageView bottom, vk::ImageView top,
                vk::ImageView mask, vk::ImageView result, const std::array<float, 4>& picture,
                vk::Extent2D size, vk::ImageView under = {}) const;
};

class OrderUiSplit {
public:
    OrderUiSplit(const Instance& instance, u32 frames, vk::Format surface_format);
    ~OrderUiSplit();

    /// What a flip was made of, for Compose.
    struct Flip {
        vk::Format display_format; ///< of the display buffer
        vk::Format view_format;    ///< it is read as
        vk::Extent2D display_size;
        vk::ImageView frame;       ///< the presentation frame, finished, General
        vk::Extent2D window;       ///< its size
        vk::Format frame_format;
        HostPasses::FsrPass::Settings fsr;
        HostPasses::PostProcessingPass::Settings post;
        bool hdr;
    };
    /// GPU command thread, at the flip, after the frame's own passes.
    OrderHudlessFrame Compose(Rasterizer& rasterizer, Scheduler& scheduler, u32 id,
                              const Flip& flip);

    /// Frees the images (when nothing wants the split any more).
    void Release(Scheduler& scheduler);

private:
    struct Picture {
        VideoCore::UniqueImage image{};
        vk::UniqueImageView view;
        vk::Format format{};
        u32 width = 0, height = 0;
    };
    /// What outlives the flip: read when the frame is presented.
    struct Slot {
        Picture mask;   ///< where the HUD drew, in the game's picture
        Picture result; ///< what Compose returns
    };

    void Create(Picture& picture, vk::Format format, vk::Format view_format, u32 width, u32 height,
                vk::ImageUsageFlags usage);
    void CreatePasses();

    const Instance& instance;
    // Used only while Compose's commands run, one flip after another: one of each.
    Picture display;  ///< like the display buffer
    Picture replayed; ///< like a presentation frame: the copy through the presenter's passes
    std::vector<Slot> slots;
    u32 frames;
    vk::Format surface_format;
    HostPasses::FsrPass fsr_pass;
    HostPasses::PostProcessingPass pp_pass;
    OrderComputePass mask_pass;
    OrderUiCompose compose;
    bool created = false;
};

} // namespace Vulkan
