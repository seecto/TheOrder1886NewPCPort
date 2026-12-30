// SPDX-License-Identifier: GPL-2.0-or-later
// Reflex 2 Frame Warp (NGX Latewarp, shim/order1886_warp.h) for The Order: right before a frame is
// presented, its picture is turned to the game's newer camera (vk_order_camera_lead.h). The
// picture without the HUD (vk_order_uisplit.h) is what is warped; where the HUD drew, the finished
// frame stays. Off by default; not while frames are generated. Off it makes and logs nothing.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "common/types.h"
#include "order1886_warp.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_order_camera_lead.h"
#include "video_core/renderer_vulkan/vk_order_uisplit.h"
#include "video_core/texture_cache/image.h"

namespace Vulkan {

class Instance;
class Scheduler;
struct UpscaleProvider;

/// What a presentation frame needs to be warped; part of Vulkan::Frame.
struct FrameWarpInputs {
    bool valid = false, depth_inverted = false;
    vk::Image depth;
    vk::ImageView depth_view;
    u32 width = 0, height = 0; ///< of the depth
};

class OrderFrameWarp {
public:
    OrderFrameWarp(const Instance& instance, u32 frames);
    ~OrderFrameWarp();

    /// GPU command thread, at the flip: keeps the frame's depth.
    void Capture(Scheduler& scheduler, u32 id, FrameWarpInputs& inputs);

    /// Presenting thread: records the warp of a finished frame (`frame`, General) and returns the
    /// picture to present instead of it (window size, General). Nothing: present the frame.
    std::optional<vk::Image> Record(Scheduler& scheduler, const FrameWarpInputs& inputs,
                                    const OrderHudlessFrame& hudless, vk::ImageView frame,
                                    const FrameView& view);
    /// Presenting thread: the setting is off; frees the NGX context.
    void Release(Scheduler& scheduler);

private:
    struct Picture {
        VideoCore::UniqueImage image{};
        vk::UniqueImageView view;
        u32 width = 0, height = 0;
    };

    void Create(Picture& picture, vk::Format format, u32 width, u32 height,
                vk::ImageUsageFlags usage);
    /// The context and images for a `width` x `height` window with a `picture` in it.
    bool Prepare(u32 width, u32 height, vk::Extent2D picture);
    void GiveUp(const std::string& why);
    void Report();

    const Instance& instance;

    // GPU command thread.
    std::vector<Picture> depths;
    u64 captured_serial = 0;

    // Presenting thread.
    const UpscaleProvider* provider = nullptr;
    void* context = nullptr;
    // The warp takes the game's picture alone, without the bars: `cropped` of the hudless frame,
    // warped into `turned`, placed back into `warped`; `result` is that with the interface.
    Picture cropped, turned, warped, result;
    OrderUiCompose compose;
    bool gave_up = false, broken = false, announced = false;
    u32 failures = 0, frame_id = 0;
    u32 warps = 0, no_camera = 0, still = 0;
    float largest_turn = 0.0f;
};

} // namespace Vulkan
