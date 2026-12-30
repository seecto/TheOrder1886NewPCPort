// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <deque>

#include <condition_variable>
#include <functional>

#include "core/libraries/videoout/buffer.h"
#include "video_core/renderer_vulkan/host_passes/fsr_pass.h"
#include "video_core/renderer_vulkan/host_passes/pp_pass.h"
#include "video_core/renderer_vulkan/vk_order_camera_lead.h"
#include "video_core/renderer_vulkan/vk_order_framegen.h"
#include "video_core/renderer_vulkan/vk_order_uisplit.h"
#include "video_core/renderer_vulkan/vk_order_warp.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Frontend {
class WindowSDL;
}

namespace AmdGpu {
struct Liverpool;
}

namespace Vulkan {

struct Frame {
    u32 width;
    u32 height;
    VmaAllocation allocation;
    vk::Image image;
    vk::ImageView image_view;
    vk::Fence present_done;
    vk::Semaphore ready_semaphore;
    u64 ready_tick;
    bool is_hdr{false};
    u8 id{};
    vk::Format format{}; ///< of `image` (screenshots)
    FrameGenInputs fg;   ///< set while frame generation is on (vk_order_framegen.h)
    FrameView view;      ///< the camera it was drawn with (vk_order_camera_lead.h)
    OrderHudlessFrame hudless; ///< this frame without the interface (vk_order_uisplit.h)
    FrameWarpInputs warp;      ///< set while frame warp is on (vk_order_warp.h)
    int dump_index = -1;       ///< of a frame dump of it, so its warped picture is dumped too
};

enum SchedulerType {
    Draw,
    Present,
    CpuFlip,
};

class Rasterizer;

class Presenter {
public:
    Presenter(Frontend::WindowSDL& window, AmdGpu::Liverpool* liverpool);
    ~Presenter();

    HostPasses::PostProcessingPass::Settings& GetPPSettingsRef() {
        return pp_settings;
    }

    HostPasses::FsrPass::Settings& GetFsrSettingsRef() {
        return fsr_settings;
    }

    Frontend::WindowSDL& GetWindow() const {
        return window;
    }

    Rasterizer& GetRasterizer() const {
        return *rasterizer.get();
    }

    bool IsHDRSupported() const {
        return swapchain.HasHDR();
    }

    void SetHDR(bool enable) {
        if (!IsHDRSupported()) {
            return;
        }
        swapchain.SetHDR(enable);
        pp_settings.hdr = enable ? 1 : 0;
    }

    VideoCore::Image& RegisterVideoOutSurface(
        const Libraries::VideoOut::BufferAttributeGroup& attribute, VAddr cpu_address) {
        vo_buffers_addr.emplace_back(cpu_address);
        auto desc = VideoCore::TextureCache::ImageDesc{attribute, cpu_address};
        const auto image_id = texture_cache.FindImage(desc);
        auto& image = texture_cache.GetImage(image_id);
        image.usage.vo_surface = 1u;
        return image;
    }

    bool IsVideoOutSurface(const AmdGpu::ColorBuffer& color_buffer) const;

    Frame* PrepareFrame(const Libraries::VideoOut::BufferAttributeGroup& attribute,
                        VAddr cpu_address);

    Frame* PrepareBlankFrame(bool present_thread);

    void Present(Frame* frame, bool is_reusing_frame = false, bool is_game_frame = true);
    /// a black frame with the loading screen (Ps4Overlay::SetLoading) only.
    void PresentLoadingFrame();

    /// NVIDIA Reflex is supported and switched on.
    bool ReflexActive() const;
    /// Presenting thread only, after Present.
    void ReflexSleep() {
        swapchain.ReflexSleep();
    }
    Frame* PrepareLastFrame();

    /// Presenting thread: what the next Present releases the game with. With two or three
    /// generated frames it runs right after the first one, so the game is not held while they
    /// are spaced out; otherwise the caller runs it after Present.
    void SetAfterFirstPresent(std::function<void()> work) {
        after_first_present = std::move(work);
    }
    void RunAfterFirstPresent() {
        if (const auto work = std::exchange(after_first_present, nullptr)) {
            work();
        }
    }

private:
    Frame* GetRenderFrame();

    void RecreateFrame(Frame* frame, u32 width, u32 height);

    /// Frame generation: presents the generated frame, waits, presents `frame`. False when it
    /// recorded nothing and the normal path must present the frame.
    bool PresentGenerated(Frame* frame);
    /// Frame warp: presents `frame` turned to the game's newer camera. False when there was
    /// nothing to warp and the normal path must present the frame.
    bool PresentWarped(Frame* frame);
    /// A screenshot of the game's picture, when one was asked for.
    void CaptureRequestedScreenshot(Frame* frame);
    /// One swapchain present of a window-sized image in General layout, with the overlay.
    bool BlitPresent(vk::Image source, vk::Extent2D size, bool generated);
    /// Frame generation's extra presents have no fence: waits until the acquire semaphore of the
    /// next present is free again. Nothing before frame generation was first used.
    void WaitForAcquireSemaphore();
    void NoteAcquireSemaphoreUse();

    void SetExpectedGameSize(s32 width, s32 height);

private:
    std::function<void()> after_first_present;
    float expected_ratio{1920.0 / 1080.0f};
    u32 expected_frame_width{1920};
    u32 expected_frame_height{1080};

    Frontend::WindowSDL& window;
    Instance instance;
    HostPasses::FsrPass fsr_pass;
    HostPasses::FsrPass::Settings fsr_settings{};
    HostPasses::PostProcessingPass::Settings pp_settings{};
    HostPasses::PostProcessingPass pp_pass;
    AmdGpu::Liverpool* liverpool;
    Scheduler draw_scheduler;
    std::deque<u64> recent_frame_ticks; ///< ORDER1886_FRAMES_AHEAD bound (PrepareFrame)
    Scheduler present_scheduler;
    Scheduler flip_scheduler;
    Swapchain swapchain;
    Runtime runtime;
    std::unique_ptr<Rasterizer> rasterizer;
    VideoCore::TextureCache& texture_cache;
    vk::UniqueCommandPool command_pool;
    std::vector<Frame> present_frames;
    std::queue<Frame*> free_queue;
    Frame* last_submit_frame;
    std::unique_ptr<OrderFrameGen> framegen;
    std::unique_ptr<OrderUiSplit> uisplit;
    std::unique_ptr<OrderFrameWarp> framewarp;
    std::vector<u64> acquire_ticks; ///< per acquire semaphore, of the submission that waited it
    std::mutex free_mutex;
    std::condition_variable free_cv;
    std::condition_variable_any frame_cv;
    std::vector<VAddr> vo_buffers_addr;
};

} // namespace Vulkan
