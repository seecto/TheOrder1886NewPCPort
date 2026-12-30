// SPDX-License-Identifier: GPL-2.0-or-later
// DLSS Frame Generation (shim/order1886_fg.h) for The Order: one to three generated frames
// between two presented ones. The GPU command thread keeps each presentation frame's depth, motion and camera
// (Capture); the presenting thread composes the back buffer, evaluates (Record) and paces (Pace).
// The presenter owns the swapchain work. It needs DLSS as the temporal upscaler, whose resolve
// gives the guides; frames without a new resolve (menus, videos, loading) take the normal path.
// Off (the default) it makes nothing and logs nothing.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include "common/types.h"
#include "order1886_fg.h"
#include "order_fg_limit.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image.h"

namespace Vulkan {

class Instance;
class Scheduler;
struct OrderHudlessFrame;
struct UpscaleProvider;

/// What a presentation frame needs to be generated towards; part of Vulkan::Frame.
struct FrameGenInputs {
    bool valid = false, reset = true, depth_inverted = false;
    u64 serial = 0;                        ///< of the resolve: a gap means frames were missed
    u32 width = 0, height = 0;             ///< of depth and motion
    u32 picture_width = 0, picture_height = 0; ///< the reconstructed scene, for its aspect
    vk::Image depth, motion;
    vk::ImageView depth_view, motion_view;
    OrderFgCamera camera{};
};

class OrderFrameGen {
public:
    static constexpr u32 MaxGenerated = OrderFgLimit::MaxGenerated; ///< 4x

    OrderFrameGen(const Instance& instance, u32 frames);

    /// GPU command thread, while the frame's commands are being recorded: fills
    /// `inputs` for the presentation frame `id`, or marks it invalid.
    void Capture(Scheduler& scheduler, u32 id, bool hdr, FrameGenInputs& inputs);

    struct Output {
        vk::Image back; ///< window size, General layout, as the generated ones
        std::array<vk::Image, MaxGenerated> generated;
        u32 count; ///< how many of them to show; 0 after a history reset
    };
    /// Presenting thread: composes `frame_image` (General layout, restored) letterboxed into the
    /// back buffer and records the generation. `hudless`, when valid, is that frame without the
    /// interface. Nothing when unavailable.
    std::optional<Output> Record(Scheduler& scheduler, const FrameGenInputs& inputs,
                                 vk::Image frame_image,
                                 u32 frame_width, u32 frame_height, vk::Extent2D window,
                                 const OrderHudlessFrame& hudless);
    /// Presenting thread, after generated frame `shown` - 1 of `count` was presented: waits for
    /// the next one's turn (the real one after the last), the real interval split evenly.
    void Pace(std::chrono::steady_clock::time_point first_at, u32 shown, u32 count);
    /// Presenting thread: counts what was shown and prints the rates.
    void Presented(bool generated);
    /// Presenting thread: generation failed for good; it stays off until the setting is toggled.
    [[nodiscard]] bool GaveUp() const {
        return gave_up;
    }
    /// Presenting thread: the setting is off; frees the NGX context.
    void Release(Scheduler& scheduler);

private:
    struct Picture {
        VideoCore::UniqueImage image{};
        vk::UniqueImageView view;
        vk::Format format{};
        u32 width = 0, height = 0;
        vk::ImageUsageFlags usage;
    };
    struct Slot {
        Picture depth, motion;
    };
    struct Camera {
        float world_to_view[3][3];
        float view_to_clip[16], clip_to_view[16];
    };

    void Create(Picture& picture, vk::Format format, u32 width, u32 height,
                vk::ImageUsageFlags usage);
    void CreateMotionPipeline();
    bool Prepare(Scheduler& scheduler, const FrameGenInputs& inputs, vk::Extent2D picture,
                 vk::Extent2D window);
    u32 Wanted() const; ///< generated frames per real one, within what the feature offers
    void GiveUp(const std::string& why);
    void Dump(Scheduler& scheduler, vk::CommandBuffer cmdbuf, const FrameGenInputs& inputs,
              bool generated);

    const Instance& instance;

    // GPU command thread.
    vk::UniqueDescriptorSetLayout motion_set_layout;
    vk::UniquePipelineLayout motion_layout;
    vk::UniquePipeline motion_pipeline;
    std::vector<Slot> slots;
    std::optional<Camera> previous_camera;
    u64 captured_serial = 0;
    bool gap = true;

    // Presenting thread.
    const UpscaleProvider* provider = nullptr;
    void* context = nullptr;
    OrderFgConfig config{};
    Picture back;
    Picture back_hudless; ///< the back buffer without the interface, when that is known
    bool hudless_said = false;
    bool dumped_hudless = false; ///< the last evaluation had it (ORDER1886_FG_DUMP)
    std::array<Picture, MaxGenerated> generated;
    OrderFgLimit limit;      ///< how many to ask for
    bool restart = false;    ///< make the context again, no failure counted
    u64 evaluated_serial = 0;
    bool gave_up = false, broken = false, announced = false;
    u32 failures = 0;
    vk::UniqueQueryPool queries;
    std::vector<bool> stamped;
    u32 stamp_slot = 0;
    double gpu_ms = 0;
    u32 gpu_samples = 0;
    std::chrono::steady_clock::time_point last_real{}, window_start{};
    std::array<double, 15> intervals{};
    u32 interval_count = 0;
    double delay_ms = 0, late_ms = 0;
    u32 multiplier = 0; ///< of the frames being generated, for the log
    u32 real_presents = 0, generated_presents = 0, resets = 0;
    u32 dump_stage = 0, dump_index = 0;
};

} // namespace Vulkan
