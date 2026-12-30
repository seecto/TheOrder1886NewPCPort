// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string_view>
#include "common/assert.h"
#include "common/logging/log.h"
#include "core/emulator_settings.h"
#include "ps4_graphics.h"
#include "ps4_settings.h"
#include "ps4_present_diagnostics.h"
#include "ps4_stage_trace.h"
#include "imgui/renderer/imgui_core.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"
#include "video_core/renderer_vulkan/vk_present_wait.h"

namespace Vulkan {

static constexpr vk::SurfaceFormatKHR SURFACE_FORMAT_HDR = {
    .format = vk::Format::eA2B10G10R10UnormPack32,
    .colorSpace = vk::ColorSpaceKHR::eHdr10St2084EXT,
};

Swapchain::Swapchain(const Instance& instance_, const Frontend::WindowSDL& window_)
    : instance{instance_}, window{window_}, surface{CreateSurface(instance.GetInstance(), window)} {
    FindPresentFormat();
    FindPresentMode();
    // ORDER1886_ACQUIRE_WAIT=0 restores the wait inside the graphics queue, for comparisons.
    const char* wait = std::getenv("ORDER1886_ACQUIRE_WAIT");
    acquire_wait = wait && wait[0] == '1';
    if (acquire_wait) {
        acquire_fence = Check(instance.GetDevice().createFenceUnique({}));
    }
    std::printf("Swapchain: image acquire waits on the %s\n",
                acquire_wait ? "presentation thread" : "graphics queue");

    Create(window.GetWidth(), window.GetHeight());
    ImGui::Core::Initialize(instance, window, image_count, surface_format.format);
}

Swapchain::~Swapchain() {
    Destroy();
    instance.GetInstance().destroySurfaceKHR(surface);
}

void Swapchain::Create(u32 width_, u32 height_) {
    width = width_;
    height = height_;
    // SDL may still report the last visible size after WSI has gone to zero.
    // Keep the old generation intact until the surface can accept a new one.
    // At startup the presenter still needs the requested image count for its pool.
    const bool was_deferred = image_count && (!extent.width || !extent.height);
    SetSurfaceProperties();
    if (!extent.width || !extent.height) {
        if (!was_deferred) {
            std::puts("Swapchain: zero surface extent, deferring presentation");
        }
        needs_recreation = true;
        return;
    }
    if (was_deferred) std::puts("Swapchain: surface restored, resuming presentation");
    Destroy();
    needs_recreation = false;

    const std::array queue_family_indices = {
        instance.GetGraphicsQueueFamilyIndex(),
        instance.GetPresentQueueFamilyIndex(),
    };

    const bool exclusive = queue_family_indices[0] == queue_family_indices[1];
    const u32 queue_family_indices_count = exclusive ? 1u : 2u;
    const vk::SharingMode sharing_mode =
        exclusive ? vk::SharingMode::eExclusive : vk::SharingMode::eConcurrent;
    const auto format = needs_hdr ? SURFACE_FORMAT_HDR : surface_format;
    vk::SwapchainCreateInfoKHR swapchain_info = {
        .surface = surface,
        .minImageCount = image_count,
        .imageFormat = format.format,
        .imageColorSpace = format.colorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = vk::ImageUsageFlagBits::eColorAttachment |
                      vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst,
        .imageSharingMode = sharing_mode,
        .queueFamilyIndexCount = queue_family_indices_count,
        .pQueueFamilyIndices = queue_family_indices.data(),
        .preTransform = transform,
        .compositeAlpha = composite_alpha,
        .presentMode = present_mode,
        .clipped = true,
        .oldSwapchain = nullptr,
    };
    // Once Reflex has been asked for, every later swapchain is created for it, so it can be
    // switched live. A launch that never asks creates the same swapchain as before.
    const bool low_latency = latency_swapchain || ReflexMode() != 0;
    const vk::SwapchainLatencyCreateInfoNV latency_info{.latencyModeEnable = true};
    if (low_latency) {
        swapchain_info.pNext = &latency_info;
    }

    // Windowed and Borderless forbid exclusive full-screen; Fullscreen leaves it to the driver.
    fullscreen = Ps4Settings::Get().display_mode == Ps4Graphics::Fullscreen;
    auto [swapchain_result, chain] = CreateSwapchain(
        instance.GetDevice(), swapchain_info, instance.IsFullScreenExclusiveSupported() && !fullscreen);
    ASSERT_MSG(swapchain_result == vk::Result::eSuccess, "Failed to create swapchain: {}",
               vk::to_string(swapchain_result));
    swapchain = chain;
    latency_swapchain = low_latency;
    reflex_applied = -1;
    presented_since_sleep = false;
    ApplyReflex();

    const u32 requested_images = image_count;
    SetupImages();
    std::printf("Swapchain: images requested=%u actual=%u surface_min=%u surface_max=%u\n",
                requested_images, image_count, surface_min_images, surface_max_images);
    Ps4StageTrace::Record(Ps4StageTrace::SwapchainGeneration, Ps4StageTrace::current_seq,
                          ++trace_generation, image_count);
    // The new swapchain may have fewer images than the old one.
    frame_index = 0;
    RefreshSemaphores();
}

void Swapchain::Recreate(u32 width_, u32 height_) {
    LOG_DEBUG(Render_Vulkan, "Recreate the swapchain: width={} height={} HDR={}", width_, height_,
              needs_hdr);
    Create(width_, height_);
}

void Swapchain::SetHDR(bool hdr) {
    if (needs_hdr == hdr) {
        return;
    }

    auto result = instance.GetDevice().waitIdle();
    if (result != vk::Result::eSuccess) {
        LOG_WARNING(ImGui, "Failed to wait for Vulkan device idle on mode change: {}",
                    vk::to_string(result));
    }

    needs_hdr = hdr;
    Recreate(width, height);
    ImGui::Core::OnSurfaceFormatChange(needs_hdr ? SURFACE_FORMAT_HDR.format
                                                 : surface_format.format);
}

bool Swapchain::AcquireNextImage() {
    // Also covers loading frames and an out-of-date retry during minimisation.
    if (needs_recreation) return false;
    vk::Device device = instance.GetDevice();
    vk::Result result{};
    do {
        const auto start = std::chrono::steady_clock::now();
        result = WaitWatchdog::Observe(
            {.operation = "swapchain acquire", .queue = instance.GetPresentQueue(),
             .object = WaitWatchdog::HandleValue(image_acquired[frame_index])},
            [&] {
                return device.acquireNextImageKHR(swapchain, WaitWatchdog::SliceNs,
                                                   image_acquired[frame_index],
                                                   acquire_wait ? *acquire_fence : vk::Fence{},
                                                   &image_index);
            });
        if (result == vk::Result::eErrorDeviceLost) {
            WaitWatchdog::Fail({.operation = "swapchain acquire", .result = result,
                                .object = WaitWatchdog::HandleValue(image_acquired[frame_index]),
                                .caller = std::source_location::current()},
                               [&] { instance.ReportDeviceFault(result, "swapchain acquire"); });
        }
        if (result == vk::Result::eTimeout ||
            std::chrono::steady_clock::now() - start >= std::chrono::nanoseconds(WaitWatchdog::SliceNs)) {
            WaitWatchdog::Report({.operation = "swapchain acquire", .result = result,
                                  .object = WaitWatchdog::HandleValue(image_acquired[frame_index]),
                                  .caller = std::source_location::current()});
        }
    } while (result == vk::Result::eTimeout);
    // The present blit waits for image_acquired in the same queue that renders the game, and
    // a queue runs its submissions in order: while the display still owns the image, every
    // draw submitted after the blit waits too. With FIFO that held the GPU for up to three
    // refresh intervals at a time.
    // Wait for the image here instead, on the presentation thread, so the semaphore is
    // already signalled when the blit reaches the queue.
    if (acquire_wait && (result == vk::Result::eSuccess || result == vk::Result::eSuboptimalKHR)) {
        WaitWatchdog::WaitFence(device, *acquire_fence, {}, "swapchain image fence");
        const auto reset = device.resetFences(*acquire_fence);
        ASSERT_MSG(reset == vk::Result::eSuccess, "Resetting the acquire fence failed: {}",
                   vk::to_string(reset));
    }

    switch (result) {
    case vk::Result::eSuccess:
        break;
    case vk::Result::eSuboptimalKHR:
    case vk::Result::eErrorSurfaceLostKHR:
    case vk::Result::eErrorOutOfDateKHR:
    case vk::Result::eErrorUnknown:
        needs_recreation = true;
        break;
    default:
        LOG_CRITICAL(Render_Vulkan, "Swapchain acquire returned unknown result {}",
                     vk::to_string(result));
        UNREACHABLE();
        break;
    }

    return !needs_recreation;
}

bool Swapchain::Present(bool generated) {
    vk::PresentInfoKHR present_info = {
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &present_ready[image_index],
        .swapchainCount = 1,
        .pSwapchains = &swapchain,
        .pImageIndices = &image_index,
    };
    // A generated frame is not one of the game's: no Reflex id or markers.
    const bool reflex = !generated && latency_swapchain && ReflexMode() != 0;
    const u64 id = present_id;
    const vk::PresentIdKHR id_info{.swapchainCount = 1, .pPresentIds = &id};
    if (reflex) {
        present_info.pNext = &id_info;
        if (marked_id != id) {
            BeginReflexFrame(); // no sleep preceded this present (loading or redrawn frame)
        }
        Marker(vk::LatencyMarkerNV::eRendersubmitEnd);
        Marker(vk::LatencyMarkerNV::ePresentStart);
    }

    WaitWatchdog::Event present{.operation = "swapchain present",
        .queue = instance.GetPresentQueue(),
        .object = WaitWatchdog::HandleValue(present_ready[image_index]), .target = 1};
    auto result = WaitWatchdog::Observe(present, [&] { return present.queue.presentKHR(present_info); });
    if (reflex) {
        Marker(vk::LatencyMarkerNV::ePresentEnd);
        ++present_id;
        presented_since_sleep = true;
    }
    if (result == vk::Result::eErrorDeviceLost) {
        present.result = result;
        WaitWatchdog::Fail(present, [&] { instance.ReportDeviceFault(result, "swapchain present"); });
    }
    if (result == vk::Result::eErrorOutOfDateKHR || result == vk::Result::eSuboptimalKHR) {
        needs_recreation = true;
    } else {
        ASSERT_MSG(result == vk::Result::eSuccess, "Swapchain presentation failed: {}",
                   vk::to_string(result));
    }

    frame_index = (frame_index + 1) % image_count;

    return !needs_recreation;
}

int Swapchain::ReflexMode() const {
    return instance.IsReflexSupported() ? Ps4Settings::Get().ReflexMode() : 0;
}

void Swapchain::ApplyReflex() {
    if (!latency_swapchain || !swapchain) {
        return;
    }
    const int mode = ReflexMode();
    if (mode == reflex_applied) {
        return;
    }
    const vk::LatencySleepModeInfoNV info{
        .lowLatencyMode = mode != 0,
        .lowLatencyBoost = mode == 2,
        .minimumIntervalUs = 0, // the frame cap stays with VideoOut
    };
    const auto result = instance.GetDevice().setLatencySleepModeNV(swapchain, &info);
    reflex_applied = mode;
    static int logged = -1;
    if (result != vk::Result::eSuccess) {
        std::printf("Reflex: setting the sleep mode failed: %s\n", vk::to_string(result).c_str());
    } else if (mode != logged) {
        logged = mode;
        std::printf("Reflex: %s\n", mode == 2 ? "on with boost" : mode == 1 ? "on" : "off");
    }
}

void Swapchain::Marker(vk::LatencyMarkerNV marker) {
    const vk::SetLatencyMarkerInfoNV info{.presentID = present_id, .marker = marker};
    instance.GetDevice().setLatencyMarkerNV(swapchain, &info);
}

// The guest's simulation and our translation of its commands overlap and are not separable
// here: the frame starts when the guest is released, and render submission spans up to the
// present, which lets the driver attribute the frame's GPU work to it.
void Swapchain::BeginReflexFrame() {
    marked_id = present_id;
    Marker(vk::LatencyMarkerNV::eSimulationStart);
    Marker(vk::LatencyMarkerNV::eInputSample);
    Marker(vk::LatencyMarkerNV::eSimulationEnd);
    Marker(vk::LatencyMarkerNV::eRendersubmitStart);
}

void Swapchain::ReflexSleep() {
    if (!latency_swapchain || needs_recreation || !swapchain || ReflexMode() == 0 ||
        !presented_since_sleep) {
        return;
    }
    presented_since_sleep = false;
    const vk::Device device = instance.GetDevice();
    if (!sleep_semaphore) {
        const vk::SemaphoreTypeCreateInfo type{.semaphoreType = vk::SemaphoreType::eTimeline,
                                               .initialValue = 0};
        auto [result, semaphore] = device.createSemaphoreUnique({.pNext = &type});
        if (result != vk::Result::eSuccess) {
            return;
        }
        sleep_semaphore = std::move(semaphore);
    }
    const u64 value = ++sleep_value;
    const vk::LatencySleepInfoNV info{.signalSemaphore = *sleep_semaphore, .value = value};
    auto result = device.latencySleepNV(swapchain, &info);
    if (result == vk::Result::eSuccess) {
        const vk::SemaphoreWaitInfo wait{
            .semaphoreCount = 1, .pSemaphores = &*sleep_semaphore, .pValues = &value};
        // Bounded: a driver that never signals costs one long frame, not a hang.
        result = device.waitSemaphores(&wait, 100'000'000);
    }
    static bool failed = false;
    if (result != vk::Result::eSuccess && !failed) {
        failed = true;
        std::printf("Reflex: sleep failed or timed out: %s\n", vk::to_string(result).c_str());
    }
    BeginReflexFrame();
    ReportLatency();
}

void Swapchain::ReportLatency() {
    const auto now = std::chrono::steady_clock::now();
    if (now < next_report) {
        return;
    }
    next_report = now + std::chrono::seconds(5);
    const vk::Device device = instance.GetDevice();
    vk::GetLatencyMarkerInfoNV info{};
    device.getLatencyTimingsNV(swapchain, &info);
    std::vector<vk::LatencyTimingsFrameReportNV> frames(std::min<u32>(info.timingCount, 64));
    if (frames.empty()) {
        return;
    }
    info.timingCount = static_cast<u32>(frames.size());
    info.pTimings = frames.data();
    device.getLatencyTimingsNV(swapchain, &info);
    double to_gpu_end = 0, gpu = 0, to_present = 0;
    u32 count = 0;
    for (u32 i = 0; i < std::min<u32>(info.timingCount, u32(frames.size())); ++i) {
        const auto& f = frames[i];
        if (!f.simStartTimeUs || f.gpuRenderEndTimeUs < f.simStartTimeUs ||
            f.gpuRenderEndTimeUs < f.gpuRenderStartTimeUs ||
            f.presentEndTimeUs < f.simStartTimeUs) {
            continue;
        }
        to_gpu_end += double(f.gpuRenderEndTimeUs - f.simStartTimeUs);
        gpu += double(f.gpuRenderEndTimeUs - f.gpuRenderStartTimeUs);
        to_present += double(f.presentEndTimeUs - f.simStartTimeUs);
        ++count;
    }
    if (count) {
        std::printf("Reflex: %u frames, frame start to GPU done %.1f ms, to present %.1f ms, "
                    "GPU %.1f ms\n",
                    count, to_gpu_end / count / 1000, to_present / count / 1000, gpu / count / 1000);
    }
}

void Swapchain::FindPresentFormat() {
    const auto [formats_result, formats] =
        instance.GetPhysicalDevice().getSurfaceFormatsKHR(surface);
    ASSERT_MSG(formats_result == vk::Result::eSuccess, "Failed to query surface formats: {}",
               vk::to_string(formats_result));

    // Check if the device supports HDR formats. Here we care of Rec.2020 PQ only as it is expected
    // game output. Other variants as e.g. linear Rec.2020 will require additional color space
    // rotation
    supports_hdr =
        std::find_if(formats.begin(), formats.end(), [](const vk::SurfaceFormatKHR& format) {
            return format == SURFACE_FORMAT_HDR;
        }) != formats.end();
    // Also make sure that user allowed us to use HDR
    supports_hdr &= EmulatorSettings.IsHdrAllowed();

    // If there is a single undefined surface format, the device doesn't care, so we'll just use
    // RGBA sRGB.
    if (formats[0].format == vk::Format::eUndefined) {
        surface_format.format = vk::Format::eR8G8B8A8Unorm;
        surface_format.colorSpace = vk::ColorSpaceKHR::eSrgbNonlinear;
        return;
    }

    // Try to find a suitable format.
    for (const vk::SurfaceFormatKHR& sformat : formats) {
        vk::Format format = sformat.format;
        if (format != vk::Format::eR8G8B8A8Unorm && format != vk::Format::eB8G8R8A8Unorm) {
            continue;
        }

        surface_format.format = format;
        surface_format.colorSpace = sformat.colorSpace;
        return;
    }

    UNREACHABLE_MSG("Unable to find required swapchain format!");
}

void Swapchain::FindPresentMode() {
    const auto [modes_result, modes] =
        instance.GetPhysicalDevice().getSurfacePresentModesKHR(surface);
    if (modes_result != vk::Result::eSuccess) {
        LOG_ERROR(Render, "Failed to query available present modes, falling back to Fifo as "
                          "guaranteed supported option.");
        present_mode = vk::PresentModeKHR::eFifo;
        return;
    }

    // VSync on is Fifo (no tearing, waits for the display); off is Mailbox when the
    // driver has it, else Immediate (tearing allowed), else Fifo.
    vsync = Ps4Settings::Get().vsync;
    const auto has = [&](vk::PresentModeKHR mode) { return std::ranges::find(modes, mode) != modes.cend(); };
    present_mode = vsync ? vk::PresentModeKHR::eFifo
                   : has(vk::PresentModeKHR::eMailbox) ? vk::PresentModeKHR::eMailbox
                   : has(vk::PresentModeKHR::eImmediate) ? vk::PresentModeKHR::eImmediate
                                                         : vk::PresentModeKHR::eFifo;
    // T0 pacing experiments: ORDER1886_PRESENT_MODE overrides the menu's choice with one
    // named mode, if the surface offers it. Unset keeps the shipped behaviour.
    if (const char* name = std::getenv("ORDER1886_PRESENT_MODE"); name && *name) {
        const std::string_view want{name};
        vk::PresentModeKHR mode = present_mode;
        bool known = true;
        if (want == "fifo") {
            mode = vk::PresentModeKHR::eFifo;
        } else if (want == "fifo_relaxed") {
            mode = vk::PresentModeKHR::eFifoRelaxed;
        } else if (want == "mailbox") {
            mode = vk::PresentModeKHR::eMailbox;
        } else if (want == "immediate") {
            mode = vk::PresentModeKHR::eImmediate;
        } else if (want == "fifo_latest_ready") {
            mode = vk::PresentModeKHR::eFifoLatestReady;
            known = instance.IsFifoLatestReadySupported();
        } else {
            known = false;
        }
        if (known && has(mode)) {
            present_mode = mode;
        } else {
            std::printf("Swapchain: ORDER1886_PRESENT_MODE=%s unavailable, keeping %s\n", name,
                        vk::to_string(present_mode).c_str());
        }
    }
    std::printf("Swapchain: VSync %s (%s)\n", vsync ? "on" : "off", vk::to_string(present_mode).c_str());
}

void Swapchain::UpdateVsync() {
    ApplyReflex();
    if (Ps4Settings::Get().vsync == vsync &&
        (Ps4Settings::Get().display_mode == Ps4Graphics::Fullscreen) == fullscreen &&
        (latency_swapchain || ReflexMode() == 0) &&
        (Ps4Settings::Get().frame_generation.load() >= 2) == many_images) {
        return;
    }
    // vkDeviceWaitIdle (here and in Destroy) needs every queue externally synchronized, and the
    // command thread submits under this lock. Presenter::Present recreates under it too.
    std::scoped_lock submit_lock{Scheduler::submit_mutex};
    if (const auto result = instance.GetDevice().waitIdle(); result != vk::Result::eSuccess) {
        LOG_WARNING(Render_Vulkan, "Failed to wait for the device before a present change: {}",
                    vk::to_string(result));
    }
    FindPresentMode();
    Recreate(width, height);
}

void Swapchain::SetSurfaceProperties() {
    const auto [capabilities_result, capabilities] =
        instance.GetPhysicalDevice().getSurfaceCapabilitiesKHR(surface);
    ASSERT_MSG(capabilities_result == vk::Result::eSuccess,
               "Failed to query surface capabilities: {}", vk::to_string(capabilities_result));

    extent = capabilities.currentExtent;
    if (capabilities.currentExtent.width == std::numeric_limits<u32>::max()) {
        extent.width = std::max(capabilities.minImageExtent.width,
                                std::min(capabilities.maxImageExtent.width, width));
        extent.height = std::max(capabilities.minImageExtent.height,
                                 std::min(capabilities.maxImageExtent.height, height));
    }

    surface_min_images = capabilities.minImageCount;
    surface_max_images = capabilities.maxImageCount;
    // Select number of images in swap chain, we prefer one buffer in the background to work on
    image_count = capabilities.minImageCount + 1;
    // With two or three generated frames the presents follow each other faster than the display
    // returns images; with three images the presenter waits for a refresh and they bunch up.
    many_images = Ps4Settings::Get().frame_generation.load() >= 2;
    if (many_images) {
        image_count = std::max(image_count, 6u);
    }
    // T0 override is strictly bounded even when the surface advertises no maximum.
    if (const char* images = std::getenv("ORDER1886_SWAP_IMAGES"); images && *images) {
        u32 requested = image_count;
        if (Ps4PresentDiagnostics::ImageCount(images, capabilities.minImageCount,
                                             capabilities.maxImageCount, requested)) {
            image_count = requested;
        } else {
            std::fprintf(stderr, "Swapchain: invalid image-count experiment; keeping default\n");
        }
    }
    if (capabilities.maxImageCount > 0) {
        image_count = std::min(image_count, capabilities.maxImageCount);
    }

    // Prefer identity transform if possible
    transform = vk::SurfaceTransformFlagBitsKHR::eIdentity;
    if (!(capabilities.supportedTransforms & transform)) {
        transform = capabilities.currentTransform;
    }

    // Opaque is not supported everywhere.
    composite_alpha = vk::CompositeAlphaFlagBitsKHR::eOpaque;
    if (!(capabilities.supportedCompositeAlpha & vk::CompositeAlphaFlagBitsKHR::eOpaque)) {
        composite_alpha = vk::CompositeAlphaFlagBitsKHR::eInherit;
    }
}

void Swapchain::Destroy() {
    vk::Device device = instance.GetDevice();
    const auto wait_result = device.waitIdle();
    if (wait_result != vk::Result::eSuccess) {
        LOG_WARNING(Render_Vulkan, "Failed to wait for device to become idle: {}",
                    vk::to_string(wait_result));
    }

    for (auto& image_view : images_view) {
        device.destroyImageView(image_view);
    }
    images_view.clear();

    if (swapchain) {
        device.destroySwapchainKHR(swapchain);
    }

    for (const auto& sem : image_acquired) {
        device.destroySemaphore(sem);
    }
    for (const auto& sem : present_ready) {
        device.destroySemaphore(sem);
    }

    image_acquired.clear();
    present_ready.clear();
}

void Swapchain::RefreshSemaphores() {
    const vk::Device device = instance.GetDevice();
    image_acquired.resize(image_count);
    present_ready.resize(image_count);

    for (vk::Semaphore& semaphore : image_acquired) {
        auto [semaphore_result, sem] = device.createSemaphore({});
        ASSERT_MSG(semaphore_result == vk::Result::eSuccess,
                   "Failed to create image acquired semaphore: {}",
                   vk::to_string(semaphore_result));
        semaphore = sem;
    }
    for (vk::Semaphore& semaphore : present_ready) {
        auto [semaphore_result, sem] = device.createSemaphore({});
        ASSERT_MSG(semaphore_result == vk::Result::eSuccess,
                   "Failed to create present ready semaphore: {}", vk::to_string(semaphore_result));
        semaphore = sem;
    }

    for (u32 i = 0; i < image_count; ++i) {
        SetObjectName(device, image_acquired[i], "Swapchain Semaphore: image_acquired {}", i);
        SetObjectName(device, present_ready[i], "Swapchain Semaphore: present_ready {}", i);
    }
}

void Swapchain::SetupImages() {
    vk::Device device = instance.GetDevice();
    auto [images_result, imgs] = device.getSwapchainImagesKHR(swapchain);
    ASSERT_MSG(images_result == vk::Result::eSuccess, "Failed to create swapchain images: {}",
               vk::to_string(images_result));
    images = std::move(imgs);
    image_count = static_cast<u32>(images.size());
    images_view.resize(image_count);
    for (u32 i = 0; i < image_count; ++i) {
        if (images_view[i]) {
            device.destroyImageView(images_view[i]);
        }
        auto [im_view_result, im_view] = device.createImageView(vk::ImageViewCreateInfo{
            .image = images[i],
            .viewType = vk::ImageViewType::e2D,
            .format = needs_hdr ? SURFACE_FORMAT_HDR.format : surface_format.format,
            .subresourceRange =
                {
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .levelCount = 1,
                    .layerCount = 1,
                },
        });
        ASSERT_MSG(im_view_result == vk::Result::eSuccess, "Failed to create image view: {}",
                   vk::to_string(im_view_result));
        images_view[i] = im_view;
    }

    for (u32 i = 0; i < image_count; ++i) {
        SetObjectName(device, images[i], "Swapchain Image {}", i);
        SetObjectName(device, images_view[i], "Swapchain ImageView {}", i);
    }
}

} // namespace Vulkan
