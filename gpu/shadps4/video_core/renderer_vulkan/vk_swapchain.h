// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <mutex>
#include <vector>
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Frontend {
class WindowSDL;
}

namespace Vulkan {

class Instance;
class Scheduler;

class Swapchain {
public:
    explicit Swapchain(const Instance& instance, const Frontend::WindowSDL& window);
    ~Swapchain();

    /// Creates (or recreates) the swapchain with a given size.
    void Create(u32 width, u32 height);

    /// Recreates the swapchain with a given size and current surface.
    void Recreate(u32 width, u32 height);

    /// Acquires the next image in the swapchain.
    bool AcquireNextImage();

    /// Presents the current image and move to the next one. `generated`: a frame made between
    /// two of the game's (frame generation).
    bool Present(bool generated = false);

    /// NVIDIA Reflex: sleeps until the driver wants the next frame started. Call on the
    /// presenting thread after a present; does nothing with Reflex off.
    void ReflexSleep();

    vk::SurfaceKHR GetSurface() const {
        return surface;
    }

    vk::Image Image() const {
        return images[image_index];
    }

    vk::ImageView ImageView() const {
        return images_view[image_index];
    }

    vk::SurfaceFormatKHR GetSurfaceFormat() const {
        return surface_format;
    }

    vk::SwapchainKHR GetHandle() const {
        return swapchain;
    }

    bool NeedsRecreation() const {
        return needs_recreation;
    }

    u32 GetWidth() const {
        return width;
    }

    u32 GetHeight() const {
        return height;
    }

    u32 GetImageCount() const {
        return image_count;
    }

    u32 GetFrameIndex() const {
        return frame_index;
    }

    vk::Extent2D GetExtent() const {
        return extent;
    }

    [[nodiscard]] vk::Semaphore GetImageAcquiredSemaphore() const {
        return image_acquired[frame_index];
    }

    [[nodiscard]] vk::Semaphore GetPresentReadySemaphore() const {
        return present_ready[image_index];
    }

    bool HasHDR() const {
        return supports_hdr;
    }

    void SetHDR(bool hdr);

    /// VSync and display mode from the in-game menu (Ps4Settings); recreates the swapchain when
    /// either changed. Present thread only.
    void UpdateVsync();

    bool GetHDR() const {
        return needs_hdr;
    }

    vk::PresentModeKHR GetPresentMode() const {
        return present_mode;
    }

private:
    /// Selects the best available swapchain image format
    void FindPresentFormat();

    /// Selects the best available present mode
    void FindPresentMode();

    /// Sets the surface properties according to device capabilities
    void SetSurfaceProperties();

    /// Destroys current swapchain resources
    void Destroy();

    /// Performs creation of image views and framebuffers from the swapchain images
    void SetupImages();

    /// Creates the image acquired and present ready semaphores
    void RefreshSemaphores();

    /// The requested Reflex mode: 0 off (or unsupported), 1 on, 2 on with boost.
    int ReflexMode() const;
    /// Hands a changed mode to the driver (swapchains created for Reflex only).
    void ApplyReflex();
    void Marker(vk::LatencyMarkerNV marker);
    /// The markers that open the frame the next present will carry.
    void BeginReflexFrame();
    void ReportLatency();

private:
    const Instance& instance;
    const Frontend::WindowSDL& window;
    vk::SwapchainKHR swapchain{};
    vk::SurfaceKHR surface{};
    vk::SurfaceFormatKHR surface_format;
    vk::Format view_format;
    vk::PresentModeKHR present_mode;
    bool vsync = true; ///< the setting present_mode was chosen for
    bool fullscreen = false; ///< Fullscreen display mode: the driver may go exclusive
    vk::Extent2D extent;
    vk::SurfaceTransformFlagBitsKHR transform;
    vk::CompositeAlphaFlagBitsKHR composite_alpha;
    std::vector<vk::Image> images;
    std::vector<vk::ImageView> images_view;
    std::vector<vk::Semaphore> image_acquired;
    std::vector<vk::Semaphore> present_ready;
    u32 width = 0;
    u32 height = 0;
    u32 image_count = 0;
    u32 surface_min_images = 0;
    u32 surface_max_images = 0;
    u64 trace_generation = 0;
    u32 image_index = 0;
    u32 frame_index = 0;
    bool needs_recreation = true;
    bool many_images = false; ///< created with room for two or three generated frames
    bool acquire_wait = false; ///< ORDER1886_ACQUIRE_WAIT=1: wait for the image on the CPU
    vk::UniqueFence acquire_fence;
    bool needs_hdr = false;    // The game requested HDR swapchain
    bool supports_hdr = false; // SC supports HDR output

    // NVIDIA Reflex. Nothing here is touched until it is first switched on.
    bool latency_swapchain = false; ///< the swapchain was created with latency mode
    int reflex_applied = -1;        ///< mode given to this swapchain, -1 none yet
    u64 present_id = 1;             ///< id of the next present
    u64 marked_id = 0;              ///< frame whose opening markers are set
    bool presented_since_sleep = false;
    u64 sleep_value = 0;
    vk::UniqueSemaphore sleep_semaphore;
    std::chrono::steady_clock::time_point next_report{};
};

} // namespace Vulkan
