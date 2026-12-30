// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/order_frame_stalls.h"
#include "video_core/renderer_vulkan/order_warmup_options.h"
#include <SDL3/SDL_events.h>
#include <iterator>
#include "video_core/cache_storage.h"
#include "video_core/order_level_identity.h"
#include "video_core/order_level_recipes.h"
#include "common/debug.h"
#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/singleton.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "sdl_window.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderdoc.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "ps4_overlay.h"
#include "ps4_settings.h"
#include "ps4_graphics.h"
#include "ps4_stage_trace.h"
#include "video_core/renderer_vulkan/vk_temporal_upscaler.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
#include "video_core/renderer_vulkan/vk_order_camera_lead.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "video_core/renderer_vulkan/vk_present_wait.h"
#include "video_core/renderer_vulkan/vk_process_exit.h"
#include "video_core/renderer_vulkan/vk_order_resolve.h"
#include "video_core/renderer_vulkan/vk_upscale_providers.h"
#include "video_core/renderer_vulkan/vk_warmup_inbox.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/texture_cache/image.h"

#include <miniz.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csetjmp>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <unordered_set>
#include <sstream>
#include <system_error>
#include <vector>
#include <vk_mem_alloc.h>
#ifdef MemoryBarrier
#undef MemoryBarrier // winnt.h macro (through fmt), clashes with vk::MemoryBarrier
#endif

namespace Vulkan {

bool CanBlitToSwapchain(const vk::PhysicalDevice physical_device, vk::Format format) {
    const vk::FormatProperties props{physical_device.getFormatProperties(format)};
    return static_cast<bool>(props.optimalTilingFeatures & vk::FormatFeatureFlagBits::eBlitDst);
}

[[nodiscard]] vk::ImageSubresourceLayers MakeImageSubresourceLayers() {
    return vk::ImageSubresourceLayers{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .mipLevel = 0,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
}

[[nodiscard]] vk::ImageBlit MakeImageBlit(s32 frame_width, s32 frame_height, s32 dst_width,
                                          s32 dst_height, s32 offset_x, s32 offset_y) {
    return vk::ImageBlit{
        .srcSubresource = MakeImageSubresourceLayers(),
        .srcOffsets =
            std::array{
                vk::Offset3D{
                    .x = 0,
                    .y = 0,
                    .z = 0,
                },
                vk::Offset3D{
                    .x = frame_width,
                    .y = frame_height,
                    .z = 1,
                },
            },
        .dstSubresource = MakeImageSubresourceLayers(),
        .dstOffsets =
            std::array{
                vk::Offset3D{
                    .x = offset_x,
                    .y = offset_y,
                    .z = 0,
                },
                vk::Offset3D{
                    .x = offset_x + dst_width,
                    .y = offset_y + dst_height,
                    .z = 1,
                },
            },
    };
}

[[nodiscard]] vk::ImageBlit MakeImageBlitStretch(s32 frame_width, s32 frame_height,
                                                 s32 swapchain_width, s32 swapchain_height) {
    return MakeImageBlit(frame_width, frame_height, swapchain_width, swapchain_height, 0, 0);
}

static vk::Rect2D FitImage(s32 frame_width, s32 frame_height, s32 swapchain_width,
                           s32 swapchain_height) {
    float frame_aspect = static_cast<float>(frame_width) / frame_height;
    float swapchain_aspect = static_cast<float>(swapchain_width) / swapchain_height;

    u32 dst_width = swapchain_width;
    u32 dst_height = swapchain_height;

    if (frame_aspect > swapchain_aspect) {
        dst_height = static_cast<s32>(swapchain_width / frame_aspect);
    } else {
        dst_width = static_cast<s32>(swapchain_height * frame_aspect);
    }

    const s32 offset_x = (swapchain_width - dst_width) / 2;
    const s32 offset_y = (swapchain_height - dst_height) / 2;

    return vk::Rect2D{{offset_x, offset_y}, {dst_width, dst_height}};
}

/// "Cinematic bars": the game draws a centred 2.4:1 picture with black bars inside its frame.
/// Zoom (1) fills the screen with its middle, Stretch (2) with all of it; 0 leaves the blit.
static void FillCinematic(vk::ImageBlit& blit, s32 width, s32 height, vk::Extent2D screen) {
    const int mode = Ps4Settings::Get().bar_fill;
    if (mode != 1 && mode != 2) {
        return;
    }
    s32 w = std::min(width, s32(height * 2.4f + .5f));
    s32 h = std::min(height, s32(width / 2.4f + .5f));
    if (mode == 1) {
        const float aspect = float(screen.width) / float(screen.height);
        if (float(w) / float(h) > aspect) {
            w = s32(h * aspect + .5f);
        } else {
            h = s32(w / aspect + .5f);
        }
    }
    const s32 x = (width - w) / 2, y = (height - h) / 2;
    blit.srcOffsets = std::array{vk::Offset3D{x, y, 0}, vk::Offset3D{x + w, y + h, 1}};
    blit.dstOffsets = std::array{vk::Offset3D{},
                                 vk::Offset3D{s32(screen.width), s32(screen.height), 1}};
}

[[nodiscard]] vk::ImageBlit MakeImageBlitFit(s32 frame_width, s32 frame_height, s32 swapchain_width,
                                             s32 swapchain_height) {
    const auto& dst_rect = FitImage(frame_width, frame_height, swapchain_width, swapchain_height);

    return MakeImageBlit(frame_width, frame_height, dst_rect.extent.width, dst_rect.extent.height,
                         dst_rect.offset.x, dst_rect.offset.y);
}

// F12 screenshots of the game's frame (without the overlay), saved as PNG to the user
// folder's screenshots/ once the GPU is done; the conversion follows upstream shadPS4.
namespace {

float PqToNits(float encoded) {
    constexpr float m1 = 2610.0f / 16384.0f;
    constexpr float m2 = 2523.0f / 32.0f;
    constexpr float c1 = 3424.0f / 4096.0f;
    constexpr float c2 = 2413.0f / 128.0f;
    constexpr float c3 = 2392.0f / 128.0f;
    const float vp = std::pow(std::clamp(encoded, 0.0f, 1.0f), 1.0f / m2);
    return 10000.0f * std::pow(std::max(vp - c1, 0.0f) / std::max(c2 - c3 * vp, 1e-6f), 1.0f / m1);
}

u8 HdrToSrgb8(float nits) {
    const float x = std::max(nits, 0.0f) / 100.0f; // 100-nit SDR white
    const float linear = std::clamp(2.0f * x / (1.0f + x), 0.0f, 1.0f);
    const float srgb = linear <= 0.0031308f ? 12.92f * linear : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
    return u8(std::clamp(srgb, 0.0f, 1.0f) * 255.0f + 0.5f);
}

bool ScreenshotToRgba8(const u8* src, u32 width, u32 height, vk::Format format, bool hdr,
                       std::vector<u8>& rgba) {
    const size_t pixels = size_t(width) * height;
    rgba.resize(pixels * 4);
    switch (format) {
    case vk::Format::eR8G8B8A8Unorm:
    case vk::Format::eR8G8B8A8Srgb:
        for (size_t i = 0; i < pixels; ++i) {
            std::memcpy(&rgba[i * 4], &src[i * 4], 3);
            rgba[i * 4 + 3] = 255;
        }
        return true;
    case vk::Format::eB8G8R8A8Unorm:
    case vk::Format::eB8G8R8A8Srgb:
        for (size_t i = 0; i < pixels; ++i) {
            rgba[i * 4 + 0] = src[i * 4 + 2];
            rgba[i * 4 + 1] = src[i * 4 + 1];
            rgba[i * 4 + 2] = src[i * 4 + 0];
            rgba[i * 4 + 3] = 255;
        }
        return true;
    case vk::Format::eA2B10G10R10UnormPack32: {
        static const auto nits = [] {
            std::array<float, 1024> lut{};
            for (size_t i = 0; i < lut.size(); ++i) {
                lut[i] = PqToNits(float(i) / 1023.0f);
            }
            return lut;
        }();
        for (size_t i = 0; i < pixels; ++i) {
            u32 packed;
            std::memcpy(&packed, &src[i * 4], 4);
            const u32 r = packed & 0x3FF, g = (packed >> 10) & 0x3FF, b = (packed >> 20) & 0x3FF;
            if (hdr) {
                // Rec.2020 PQ to SDR Rec.709.
                const float r2020 = nits[r], g2020 = nits[g], b2020 = nits[b];
                rgba[i * 4 + 0] = HdrToSrgb8(1.6605f * r2020 - 0.5876f * g2020 - 0.0728f * b2020);
                rgba[i * 4 + 1] = HdrToSrgb8(-0.1246f * r2020 + 1.1329f * g2020 - 0.0083f * b2020);
                rgba[i * 4 + 2] = HdrToSrgb8(-0.0182f * r2020 - 0.1006f * g2020 + 1.1187f * b2020);
            } else {
                rgba[i * 4 + 0] = u8((r * 255 + 511) / 1023);
                rgba[i * 4 + 1] = u8((g * 255 + 511) / 1023);
                rgba[i * 4 + 2] = u8((b * 255 + 511) / 1023);
            }
            rgba[i * 4 + 3] = 255;
        }
        return true;
    }
    default:
        return false;
    }
}

std::filesystem::path ScreenshotPath() {
    const auto& dir = Common::FS::GetUserPath(Common::FS::PathType::ScreenshotsDir);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::string serial{Common::ElfInfo::Instance().GameSerial()};
    if (serial.empty()) {
        serial = "ps4";
    }
    const auto now = std::chrono::system_clock::now();
    const std::time_t now_time = std::chrono::system_clock::to_time_t(now);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now_time);
#else
    localtime_r(&now_time, &local);
#endif
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    char name[96];
    std::snprintf(name, sizeof(name), "%s_%04d%02d%02d_%02d%02d%02d_%03d.png", serial.c_str(),
                  local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min,
                  local.tm_sec, int(ms));
    return dir / name;
}

/// Records the copy of `image` (layout TransferSrcOptimal) and saves it once the GPU is done.
void CaptureScreenshot(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                       const Frame& frame) {
    const VkBufferCreateInfo buffer_ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size = VkDeviceSize(frame.width) * frame.height * 4,
                                       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    const VmaAllocationCreateInfo alloc_ci{
        .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(instance.GetAllocator(), &buffer_ci, &alloc_ci, &buffer, &allocation, &info) !=
        VK_SUCCESS) {
        LOG_ERROR(Render_Vulkan, "Screenshot: no memory for the readback");
        return;
    }
    cmdbuf.copyImageToBuffer(frame.image, vk::ImageLayout::eTransferSrcOptimal, buffer,
                             vk::BufferImageCopy{.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                                 .imageExtent = {frame.width, frame.height, 1}});
    const vk::MemoryBarrier to_host{
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eHostRead,
    };
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost,
                           vk::DependencyFlags{}, to_host, {}, {});
    scheduler.DeferPriorityOperation([allocator = instance.GetAllocator(), buffer, allocation, info,
                                      width = frame.width, height = frame.height, format = frame.format,
                                      hdr = frame.is_hdr, path = ScreenshotPath()] {
        vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
        std::vector<u8> rgba;
        const bool converted =
            ScreenshotToRgba8(static_cast<const u8*>(info.pMappedData), width, height, format, hdr, rgba);
        vmaDestroyBuffer(allocator, buffer, allocation);
        if (!converted) {
            LOG_ERROR(Render_Vulkan, "Screenshot: unsupported format {}", vk::to_string(format));
            Ps4Overlay::ShowNotice("Screenshot failed: unsupported image format");
            return;
        }
        size_t png_size = 0;
        void* png = tdefl_write_image_to_png_file_in_memory_ex(rgba.data(), int(width), int(height), 4,
                                                               &png_size, 6, MZ_FALSE);
        bool saved = false;
        if (png) {
#ifdef _WIN32
            FILE* f = _wfopen(path.wstring().c_str(), L"wb"); // the user folder may not be ASCII
#else
            FILE* f = std::fopen(path.c_str(), "wb");
#endif
            if (f) {
                saved = std::fwrite(png, 1, png_size, f) == png_size;
                saved = std::fclose(f) == 0 && saved;
            }
            mz_free(png);
        }
        if (saved) {
            std::printf("Screenshot: %s (%ux%u)\n", Common::FS::PathToUTF8String(path).c_str(), width, height);
            Ps4Overlay::ShowNotice("Screenshot saved: " + Common::FS::PathToUTF8String(path.filename()));
        } else {
            LOG_ERROR(Render_Vulkan, "Screenshot: cannot write {}", Common::FS::PathToUTF8String(path));
            Ps4Overlay::ShowNotice("Screenshot failed: cannot write the file");
        }
    });
}

} // namespace

Presenter::Presenter(Frontend::WindowSDL& window_, AmdGpu::Liverpool* liverpool_)
    : window{window_}, liverpool{liverpool_},
      instance{window, EmulatorSettings.GetGpuId(), EmulatorSettings.IsVkValidationEnabled(),
               EmulatorSettings.IsVkCrashDiagnosticEnabled()},
      draw_scheduler{instance}, present_scheduler{instance}, flip_scheduler{instance},
      swapchain{instance, window}, runtime{instance, draw_scheduler},
      rasterizer{std::make_unique<Rasterizer>(instance, draw_scheduler, runtime, liverpool)},
      texture_cache{rasterizer->GetTextureCache()} {
    if (ProcessExitDrainRequested())
        RegisterProcessExitDevice(instance);
    const u32 num_images = swapchain.GetImageCount();
    const vk::Device device = instance.GetDevice();

    framegen = std::make_unique<OrderFrameGen>(instance, num_images);
    uisplit = std::make_unique<OrderUiSplit>(instance, num_images,
                                             swapchain.GetSurfaceFormat().format);
    framewarp = std::make_unique<OrderFrameWarp>(instance, num_images);

    // Create presentation frames.
    present_frames.resize(num_images);
    for (u32 i = 0; i < num_images; i++) {
        Frame& frame = present_frames[i];
        frame.id = i;
        auto fence = Check<"create present done fence">(
            device.createFence({.flags = vk::FenceCreateFlagBits::eSignaled}));
        frame.present_done = fence;
        free_queue.push(&frame);
    }

    fsr_pass.Create(device, instance.GetAllocator(), num_images);
    ReportUpscalerFallback(Ps4Settings::Get().requested_upscaler, DetectUpscaleProviders(instance));
    pp_pass.Create(device, swapchain.GetSurfaceFormat().format);
    Ps4Overlay::Init(instance, swapchain.GetSurfaceFormat().format, num_images);

    // The title has not begun simulation; expensive DLSS creation belongs behind
    // the same loading screen as known pipeline preparation.
    if (Ps4Settings::Get().requested_upscaler == Ps4Settings::UpscalerDlss) {
        Ps4Overlay::SetLoading(true, 0, 0);
        PresentLoadingFrame();
        PrepareOrderUpscaler(*rasterizer);
        Ps4Overlay::SetLoading(false, 0, 0);
    }

    const bool binary_cache = EmulatorSettingsImpl::Flag("ORDER1886_PIPELINE_BINARIES", true) &&
                              EmulatorSettings.IsPipelineCacheEnabled();
    const bool capture_only = EmulatorSettingsImpl::Flag("ORDER1886_PIPELINE_BINARY_ISOLATED", false) &&
                              EmulatorSettingsImpl::Flag("ORDER1886_PIPELINE_CAPTURE_ONLY", false);
    // ORDER1886_PREPARE_SHADERS=1: after the usual warm-up, build every level's recorded
    // pipelines behind the same loading screen, so the driver has them, then close the game.
    const bool prepare = EmulatorSettingsImpl::Flag("ORDER1886_PREPARE_SHADERS", false);

    // scripts/order1886_build_shaders.py: translate behind the loading screen, then close.
    if (const char* work = std::getenv("ORDER1886_REBUILD_DIR")) {
        rasterizer->GetPipelineCache().RebuildShaders(
            work, std::getenv("ORDER1886_REBUILD_EXPORT"), [this](u32 done, u32 total) {
                Ps4Overlay::SetPreparing(done, total);
                PresentLoadingFrame();
            });
        SDL_Event quit{};
        quit.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&quit);
        return;
    }
    if (!prepare && !WarmupOptions::Blocking() && UseOnDemandPipelines(binary_cache, instance.GetPipelineBinaryGlobalKey().keySize != 0,
                            capture_only)) {
        rasterizer->GetPipelineCache().StartOnDemand();
        return;
    }

    // Legacy preparation-off mode may warm in the background. Prepared playback
    // instead joins all known recipes behind this loading screen before gameplay.
    const char* background_warmup = std::getenv("ORDER1886_BACKGROUND_WARMUP");
    if (!prepare && !WarmupOptions::Blocking() && (!background_warmup || *background_warmup != '0') &&
        rasterizer->GetPipelineCache().StartBackgroundWarmUp()) {
        return;
    }
    Ps4Overlay::SetLoading(true, 0, 0);
    PresentLoadingFrame();
    auto last = std::chrono::steady_clock::now();
    rasterizer->GetPipelineCache().WarmUp([&](u32 done, u32 total) {
        const auto now = std::chrono::steady_clock::now();
        if (now - last < std::chrono::milliseconds(250)) {
            return;
        }
        last = now;
        Ps4Overlay::SetLoading(true, done, total);
        PresentLoadingFrame();
    });
    Ps4Overlay::SetLoading(false, 0, 0);
    if (prepare) {
        constexpr u32 total = u32(std::size(OrderLevelIdentity::Levels));
        u32 done = 0, refused = 0;
        // The screen counts shaders: what the levels' lists name, each counted once, in the
        // level that first names it.
        std::array<u32, total> added{};
        u32 shaders = 0;
        {
            Storage::LevelRecipes store;
            const auto directory = Storage::DataBase::Instance().OpenRecipeStore(store);
            std::unordered_set<std::string> seen;
            for (u32 i = 0; i < total && !directory.empty(); ++i) {
                std::ifstream list{directory /
                                   (std::string{OrderLevelIdentity::Levels[i].name} + ".recipe")};
                std::string line;
                std::getline(list, line); // header
                while (std::getline(list, line)) {
                    added[i] += !line.empty() && seen.insert(line).second;
                }
            }
            shaders = std::max(u32(seen.size()), 1U);
        }
        u32 counted = 0, selected = 0, listed = 0;
        for (const auto& level : OrderLevelIdentity::Levels) {
            Ps4Overlay::SetPreparing(counted, shaders);
            PresentLoadingFrame();
            try {
                rasterizer->GetPipelineCache().WarmUpLevel(level.name, [&](u32 built, u32 of) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now - last >= std::chrono::milliseconds(250)) {
                        last = now;
                        const u64 part = u64(added[done]) * std::min(built, of) / std::max(of, 1U);
                        Ps4Overlay::SetPreparing(counted + u32(part), shaders);
                        PresentLoadingFrame();
                    }
                });
            } catch (const std::exception& error) {
                ++refused;
                std::printf("Shader preparation: %.*s refused: %s\n", int(level.name.size()),
                            level.name.data(), error.what());
            }
            auto& database = Storage::DataBase::Instance();
            if (database.IsOpened() && database.HasLevelRecipes() &&
                database.LevelRecipeLevel() == level.name) {
                ++selected;
                // A new store (another card or driver) opens, but has nothing to build from.
                listed += database.LevelRecipeSize() != 0;
            }
            counted += added[done];
            std::printf("Shader preparation: %u/%u levels\n", ++done, total);
            std::fflush(stdout);
        }
        Ps4Overlay::SetPreparing(shaders, shaders);
        PresentLoadingFrame();
        std::printf("Shader preparation: %u shaders\n", shaders);
        // Without an open store and a level list with entries nothing was prepared: say so, so
        // that the launcher does not record success.
        if (listed) {
            std::printf("Shader preparation: finished, %u levels, %u refused\n", done, refused);
        } else if (selected) {
            // order1886.py reads this line and builds the store.
            std::printf("Shader preparation: failed, no level list in the shader store has an "
                        "entry\n");
        } else {
            std::printf("Shader preparation: failed, the pipeline store is closed or no level list "
                        "could be opened\n");
        }
        std::fflush(stdout);
        SDL_Event quit{};
        quit.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&quit);
    }

}

Presenter::~Presenter() {
    if (ProcessExitDrainRequested())
        UnregisterProcessExitDevice(instance);
    draw_scheduler.Finish();
    present_scheduler.Finish();
    flip_scheduler.Finish();
    framegen->Release(present_scheduler);
    framewarp->Release(present_scheduler);
    Check(draw_scheduler.CommandBuffer().reset());
    Check(present_scheduler.CommandBuffer().reset());
    Check(flip_scheduler.CommandBuffer().reset());

    const vk::Device device = instance.GetDevice();
    for (auto& frame : present_frames) {
        vmaDestroyImage(instance.GetAllocator(), frame.image, frame.allocation);
        device.destroyImageView(frame.image_view);
        device.destroyFence(frame.present_done);
    }
}

bool Presenter::IsVideoOutSurface(const AmdGpu::ColorBuffer& color_buffer) const {
    return std::ranges::find(vo_buffers_addr, color_buffer.Address()) != vo_buffers_addr.cend();
}

void Presenter::RecreateFrame(Frame* frame, u32 width, u32 height) {
    const vk::Device device = instance.GetDevice();
    if (frame->image_view) {
        device.destroyImageView(frame->image_view);
    }
    if (frame->image) {
        vmaDestroyImage(instance.GetAllocator(), frame->image, frame->allocation);
    }

    const vk::Format format = swapchain.GetSurfaceFormat().format;
    const vk::ImageCreateInfo image_info = {
        .flags = vk::ImageCreateFlagBits::eMutableFormat,
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferDst |
                 vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eSampled,
    };

    const VmaAllocationCreateInfo alloc_info = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .requiredFlags = 0,
        .preferredFlags = 0,
        .pool = VK_NULL_HANDLE,
        .pUserData = nullptr,
    };

    VkImage unsafe_image{};
    VkImageCreateInfo unsafe_image_info = static_cast<VkImageCreateInfo>(image_info);

    VkResult result = vmaCreateImage(instance.GetAllocator(), &unsafe_image_info, &alloc_info,
                                     &unsafe_image, &frame->allocation, nullptr);
    if (result != VK_SUCCESS) [[unlikely]] {
        LOG_CRITICAL(Render_Vulkan, "Failed allocating texture with error {}",
                     vk::to_string(vk::Result{result}));
        UNREACHABLE();
    }
    frame->image = vk::Image{unsafe_image};
    SetObjectName(device, frame->image, "Frame image #{}", frame->id);

    const vk::ImageViewCreateInfo view_info = {
        .image = frame->image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
    auto view = Check<"create frame image view">(device.createImageView(view_info));
    frame->image_view = view;
    frame->width = width;
    frame->height = height;

    frame->is_hdr = swapchain.GetHDR();
    frame->format = format;
}

Frame* Presenter::PrepareLastFrame() {
    if (last_submit_frame == nullptr) {
        return nullptr;
    }

    Frame* frame = last_submit_frame;

    {
        OrderStalls::Scope stall_timer{OrderStalls::Fence};
        WaitWatchdog::WaitFence(instance.GetDevice(), frame->present_done,
                                instance.GetGraphicsQueue(), "reuse present frame");
    }

    auto& scheduler = flip_scheduler;
    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();

    const auto frame_subresources = vk::ImageSubresourceRange{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };

    const auto pre_barrier =
        vk::ImageMemoryBarrier2{.srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
                                .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                                .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                                .newLayout = vk::ImageLayout::eGeneral,
                                .image = frame->image,
                                .subresourceRange{frame_subresources}};

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    // Flush frame creation commands.
    frame->ready_semaphore = scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return frame;
}

static vk::Format GetFrameViewFormat(const Libraries::VideoOut::PixelFormat format) {
    switch (format) {
    case Libraries::VideoOut::PixelFormat::A8B8G8R8Srgb:
        return vk::Format::eR8G8B8A8Srgb;
    case Libraries::VideoOut::PixelFormat::A8R8G8B8Srgb:
        return vk::Format::eB8G8R8A8Srgb;
    case Libraries::VideoOut::PixelFormat::A2R10G10B10:
    case Libraries::VideoOut::PixelFormat::A2R10G10B10Srgb:
    case Libraries::VideoOut::PixelFormat::A2R10G10B10Bt2020Pq:
        return vk::Format::eA2R10G10B10UnormPack32;
    default:
        break;
    }
    UNREACHABLE_MSG("Unknown format={}", static_cast<u32>(format));
    return {};
}

// raw copy of an image for ORDER1886_FRAME_DUMP_TRIGGER, written once the GPU is done.
static void DumpRaw(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                    vk::Image image, vk::ImageLayout layout, u32 w, u32 h, const char* name,
                    int index) {
    const VkBufferCreateInfo buffer_ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size = VkDeviceSize(w) * h * 4,
                                       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    const VmaAllocationCreateInfo alloc_ci{
        .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(instance.GetAllocator(), &buffer_ci, &alloc_ci, &buffer, &allocation,
                        &info) != VK_SUCCESS) {
        return;
    }
    cmdbuf.copyImageToBuffer(image, layout, buffer,
                             vk::BufferImageCopy{.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                                 .imageExtent = {w, h, 1}});
    const char* dir = std::getenv("ORDER1886_DUMP_DIR");
    char path[512];
    std::snprintf(path, sizeof(path), "%s/%s_%03d_%ux%u.raw", dir && *dir ? dir : "out/dump", name,
                  index, w, h);
    scheduler.DeferPriorityOperation([allocator = instance.GetAllocator(), buffer, allocation, info,
                                      size = buffer_ci.size, file = std::string{path}] {
        vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
        if (FILE* f = std::fopen(file.c_str(), "wb")) {
            std::fwrite(info.pMappedData, 1, size, f);
            std::fclose(f);
        }
        vmaDestroyBuffer(allocator, buffer, allocation);
    });
}

Frame* Presenter::PrepareFrame(const Libraries::VideoOut::BufferAttributeGroup& attribute,
                               VAddr cpu_address) {
    // CPU-submitted (non-EOP) flips run between GPU commands (Liverpool::SendCommand), possibly
    // while the draw recording thread still records into the same command buffer; recording
    // the frame directly then races it inside the driver (TOport 5534ce9). Let that thread
    // finish first (no-op elsewhere).
    rasterizer->DrainDrawPipe();
    // ORDER1886_FRAME_DUMP_TRIGGER=<file>: when the file exists it is removed and this frame's
    // guest display buffer and presented image are written to ORDER1886_DUMP_DIR (default out/dump)
    // as raw 32-bit pixels (menus and movies included; the upscaler dumps scene frames only).
    static const char* frame_dump_trigger = std::getenv("ORDER1886_FRAME_DUMP_TRIGGER");
    static int frame_dump_index = 0;
    const bool frame_dump = frame_dump_trigger && std::remove(frame_dump_trigger) == 0;
    // scaled upscaler presets: the output-size display buffer drawn by the port.
    TemporalUpscaler::Display display{};
    const bool upscaled = rasterizer->GetUpscaler().DisplayOverride(cpu_address, display);
    VideoCore::ImageId image_id{};
    if (!upscaled) {
        auto desc = VideoCore::TextureCache::ImageDesc{attribute, cpu_address};
        image_id = texture_cache.FindImage(desc);
        texture_cache.UpdateImage(image_id);
    }

    Frame* frame = GetRenderFrame();

    const auto frame_subresources = vk::ImageSubresourceRange{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };

    const auto pre_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .image = frame->image,
        .subresourceRange{frame_subresources},
    };

    draw_scheduler.EndRendering();
    const auto cmdbuf = draw_scheduler.CommandBuffer();
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    VideoCore::ImageViewInfo view_info{};
    view_info.format = GetFrameViewFormat(attribute.attrib.pixel_format);
    // Exclude alpha from output frame to avoid blending with UI.
    view_info.mapping.a = vk::ComponentSwizzle::eOne;

    vk::ImageView image_view{};
    vk::Extent2D image_size{};
    vk::Format display_format{};
    if (upscaled) {
        display_format = display.format;
        const auto device = instance.GetDevice();
        image_view = Check(device.createImageView({
            .image = display.image,
            .viewType = vk::ImageViewType::e2D,
            .format = view_info.format,
            .components = {vk::ComponentSwizzle::eIdentity, vk::ComponentSwizzle::eIdentity,
                           vk::ComponentSwizzle::eIdentity, vk::ComponentSwizzle::eOne},
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
        draw_scheduler.DeferOperation([device, image_view] { device.destroyImageView(image_view); });
        image_size = vk::Extent2D{display.width, display.height};
        vk::ImageLayout layout = display.layout;
        if (frame_dump) {
            // The output-size display buffer stands in for the guest's.
            const vk::ImageMemoryBarrier2 to_copy{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                .oldLayout = layout,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .image = display.image,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
            cmdbuf.pipelineBarrier2(
                {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_copy});
            layout = vk::ImageLayout::eTransferSrcOptimal;
            DumpRaw(instance, draw_scheduler, cmdbuf, display.image, layout, display.width,
                    display.height, "display", frame_dump_index);
        }
        const vk::ImageMemoryBarrier2 to_read{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
            .oldLayout = layout,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .image = display.image,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_read});
    } else {
        auto& image = texture_cache.GetImage(image_id);
        if (frame_dump) {
            runtime.Transit(&image, vk::ImageLayout::eTransferSrcOptimal,
                            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
            runtime.FlushBarriers();
            DumpRaw(instance, draw_scheduler, cmdbuf, image.GetImage(),
                    vk::ImageLayout::eTransferSrcOptimal, image.info.size.width,
                    image.info.size.height, "display", frame_dump_index);
        }
        image_view = *image.FindView(view_info).image_view;
        image_size = vk::Extent2D{image.info.size.width, image.info.size.height};
        display_format = image.info.pixel_format;
        runtime.Transit(&image, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eFragmentShader,
                        vk::AccessFlagBits2::eShaderRead);
        runtime.FlushBarriers();
    }
    expected_ratio = static_cast<float>(image_size.width) / static_cast<float>(image_size.height);

    // FSR 1, RCAS and its strength come from the in-game menu or the launcher, every frame.
    Ps4Settings::PollLive();
    const auto& graphics = Ps4Settings::Get();
    fsr_settings.enable = graphics.fsr1;
    fsr_settings.use_rcas = graphics.rcas;
    fsr_settings.rcas_attenuation = Ps4Graphics::RcasAttenuation(graphics.rcas_strength);
    fsr_settings.use_nis = graphics.sharpener == 1;
    fsr_settings.nis_sharpness =
        float(Ps4Graphics::ParseRcasStrength(graphics.rcas_strength)) / 100.0f;
    // Linear exactly when the post process pass below still has to gamma encode it.
    fsr_settings.nis_linear_input =
        !frame->is_hdr &&
        attribute.attrib.pixel_format != Libraries::VideoOut::PixelFormat::A2R10G10B10Srgb;
    fsr_settings.use_cas = graphics.sharpener == 2;
    fsr_settings.cas_sharpness = fsr_settings.nis_sharpness;
    fsr_settings.cas_srgb_input = !frame->is_hdr && !fsr_settings.nis_linear_input;
    Ps4Settings::Get().image_width = int(image_size.width);
    Ps4Settings::Get().image_height = int(image_size.height);
    Ps4Settings::Get().window_width = int(frame->width);
    Ps4Settings::Get().window_height = int(frame->height);
    Ps4Settings::Get().rcas_applied =
        fsr_settings.use_rcas &&
        Ps4Graphics::FsrPassRuns(fsr_settings.enable, true, int(image_size.width), int(image_size.height),
                                  int(frame->width), int(frame->height));
    image_view = fsr_pass.Render(cmdbuf, image_view, image_size, {frame->width, frame->height},
                                 fsr_settings, frame->is_hdr);

    // Vulkan has no sRGB variant of the 10-bit format, so an A2R10G10B10Srgb buffer reaches
    // the post process pass still sRGB encoded and has to be decoded there instead.
    pp_settings.srgb_input =
        attribute.attrib.pixel_format == Libraries::VideoOut::PixelFormat::A2R10G10B10Srgb;
    pp_pass.Render(cmdbuf, image_view, image_size, *frame, pp_settings);
    // The same picture without the game's interface, when something wants it.
    frame->hudless = uisplit->Compose(*rasterizer, draw_scheduler, frame->id,
                                      {.display_format = display_format,
                                       .view_format = view_info.format,
                                       .display_size = image_size,
                                       .frame = frame->image_view,
                                       .window = {frame->width, frame->height},
                                       .frame_format = frame->format,
                                       .fsr = fsr_settings,
                                       .post = pp_settings,
                                       .hdr = frame->is_hdr});
    if (frame_dump) {
        // The presented image as the swapchain blit reads it (General after the pass).
        const vk::MemoryBarrier2 done{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                      .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                      .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                                      .dstAccessMask = vk::AccessFlagBits2::eTransferRead};
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &done});
        DumpRaw(instance, draw_scheduler, cmdbuf, frame->image, vk::ImageLayout::eGeneral,
                frame->width, frame->height, "output", frame_dump_index);
        if (frame->hudless.valid) {
            const vk::MemoryBarrier2 composed{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead};
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &composed});
            DumpRaw(instance, draw_scheduler, cmdbuf, frame->hudless.image,
                    vk::ImageLayout::eGeneral, frame->width, frame->height, "hudless",
                    frame_dump_index);
        }
        frame->dump_index = frame_dump_index++;
    }
    if (FrameCapture::Audit()) {
        FrameCapture::AuditThumb(instance, draw_scheduler, cmdbuf, frame->image,
                                 vk::ImageLayout::eGeneral, frame->width, frame->height,
                                 frame->format, "present");
        FrameCapture::AuditFrame();
    }

    // Frame generation keeps this frame's depth, motion and camera (nothing when it is off).
    framegen->Capture(draw_scheduler, frame->id, frame->is_hdr, frame->fg);
    // Frame warp keeps this frame's depth and the camera it was drawn with (nothing when off).
    framewarp->Capture(draw_scheduler, frame->id, frame->warp);
    if (Ps4Settings::Get().frame_warp.load() && !Ps4Settings::Get().frame_generation.load()) {
        frame->view = OrderCameraLead::Get().Capture();
    }

    // Flush frame creation commands.
    frame->ready_semaphore = draw_scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = draw_scheduler.CurrentTick();
    SubmitInfo info{};
    draw_scheduler.Flush(info);

    // the GPU command thread runs at most ORDER1886_FRAMES_AHEAD (default 1) guest frames
    // ahead of the GPU: it waits here for the frame that many flips back. When the GPU is the
    // bottleneck it finishes frames at an even rate; without this bound the command thread ran
    // ahead and then blocked wherever a resource ran out, so flips (and the guest's frame
    // timing) came in bursts: 12.5/25 ms alternation at 80 FPS. 0 turns it off.
    // The in-game menu changes it live (Ps4Settings::frames_queued; ORDER1886_FRAMES_AHEAD at start).
    const u32 frames_ahead = u32(std::max(0, Ps4Settings::Get().frames_queued.load()));
    if (!frames_ahead) {
        recent_frame_ticks.clear();
    } else {
        recent_frame_ticks.push_back(frame->ready_tick);
        while (recent_frame_ticks.size() > frames_ahead) {
            const u64 tick = recent_frame_ticks.front();
            recent_frame_ticks.pop_front();
            if (recent_frame_ticks.size() == frames_ahead) {
                draw_scheduler.Wait(tick);
            }
        }
    }
    return frame;
}

Frame* Presenter::PrepareBlankFrame(bool present_thread) {
    // Request a free presentation frame.
    Frame* frame = GetRenderFrame();

    auto& scheduler = present_thread ? present_scheduler : draw_scheduler;
    scheduler.EndRendering();

    const auto cmdbuf = scheduler.CommandBuffer();

    constexpr vk::ImageSubresourceRange simple_subresource = {
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .levelCount = 1,
        .layerCount = 1,
    };
    const auto pre_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .image = frame->image,
        .subresourceRange = simple_subresource,
    };

    const auto post_barrier = vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
        .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = frame->image,
        .subresourceRange = simple_subresource,
    };

    const vk::RenderingAttachmentInfo attachment = {
        .imageView = frame->image_view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eClear,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    const vk::RenderingInfo rendering_info = {
        .renderArea =
            {
                .extent = {frame->width, frame->height},
            },
        .layerCount = 1,
        .colorAttachmentCount = 1u,
        .pColorAttachments = &attachment,
    };

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &pre_barrier,
    });

    cmdbuf.beginRendering(rendering_info);
    cmdbuf.endRendering();

    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &post_barrier,
    });

    // Flush frame creation commands.
    frame->ready_semaphore = scheduler.GetWorkSemaphore()->Handle();
    frame->ready_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return frame;
}

bool Presenter::ReflexActive() const {
    return instance.IsReflexSupported() && Ps4Settings::Get().ReflexMode() != 0;
}

void Presenter::PresentLoadingFrame() {
    if (window.GetWidth() == 0 || window.GetHeight() == 0) {
        return;
    }
    swapchain.UpdateVsync();
    if (swapchain.NeedsRecreation() || window.GetWidth() != swapchain.GetWidth() ||
        window.GetHeight() != swapchain.GetHeight()) {
        std::scoped_lock submit_lock{Scheduler::submit_mutex};
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
    }
    if (!swapchain.AcquireNextImage()) {
        return;
    }
    const vk::Image image = swapchain.Image();
    const vk::Extent2D extent = swapchain.GetExtent();
    const auto cmdbuf = present_scheduler.CommandBuffer();
    const vk::ImageSubresourceRange range{
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .levelCount = 1,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };
    const auto barrier = [&](vk::ImageLayout from, vk::ImageLayout to, vk::AccessFlags src,
                             vk::AccessFlags dst) {
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                               vk::PipelineStageFlagBits::eAllCommands, {}, {}, {},
                               vk::ImageMemoryBarrier{
                                   .srcAccessMask = src,
                                   .dstAccessMask = dst,
                                   .oldLayout = from,
                                   .newLayout = to,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .image = image,
                                   .subresourceRange = range,
                               });
    };
    barrier(vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal, {},
            vk::AccessFlagBits::eTransferWrite);
    cmdbuf.clearColorImage(image, vk::ImageLayout::eTransferDstOptimal,
                           vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}},
                           range);
    // The loading overlay uses LOAD to keep the cleared background, just as the
    // in-game overlay retains the blit. Make that read visible before rendering.
    barrier(vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eColorAttachmentOptimal,
            vk::AccessFlagBits::eTransferWrite,
            vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite);
    Ps4Overlay::Render(cmdbuf, swapchain.ImageView(), extent);
    barrier(vk::ImageLayout::eColorAttachmentOptimal, vk::ImageLayout::ePresentSrcKHR,
            vk::AccessFlagBits::eColorAttachmentWrite, {});
    SubmitInfo info{};
    info.AddWait(swapchain.GetImageAcquiredSemaphore());
    info.AddSignal(swapchain.GetPresentReadySemaphore());
    present_scheduler.Flush(info);
    bool presented = false;
    {
        std::scoped_lock submit_lock{Scheduler::submit_mutex};
        presented = swapchain.Present();
    }
    if (presented) Ps4Overlay::OnPresented(true);
    // A few frames a second during start-up: waiting keeps semaphores and the swapchain simple.
    present_scheduler.Finish();
}

void Presenter::Present(Frame* frame, bool is_reusing_frame, bool is_game_frame) {
    // Free the frame for reuse
    const auto free_frame = [&] {
        if (!is_reusing_frame) {
            last_submit_frame = frame;
            std::scoped_lock fl{free_mutex};
            free_queue.push(frame);
            free_cv.notify_one();
        }
    };

    // a minimized window has no pixels on Windows (0x0); keep the swapchain and skip
    // presenting until the window is restored.
    if (window.GetWidth() == 0 || window.GetHeight() == 0) {
        free_frame();
        return;
    }

    // Recreate the swapchain if the window was resized.
    swapchain.UpdateVsync();
    if (swapchain.NeedsRecreation() || window.GetWidth() != swapchain.GetWidth() ||
        window.GetHeight() != swapchain.GetHeight()) {
        std::scoped_lock submit_lock{Scheduler::submit_mutex};
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
    }

    if (swapchain.NeedsRecreation()) {
        free_frame();
        return;
    }
    const bool warp = Ps4Settings::Get().frame_warp.load() &&
                      !Ps4Settings::Get().frame_generation.load();
    if (!warp) {
        framewarp->Release(present_scheduler);
    } else if (!is_reusing_frame && is_game_frame && !swapchain.GetHDR() && PresentWarped(frame)) {
        Ps4Settings::UpdateAutoBlur(0, false); // warp excludes frame generation
        free_frame();
        DebugState.IncFlipFrameNum();
        return;
    }
    if (!Ps4Settings::Get().frame_generation.load()) {
        framegen->Release(present_scheduler);
    } else if (!is_reusing_frame && is_game_frame && !swapchain.GetHDR() &&
               PresentGenerated(frame)) {
        free_frame();
        DebugState.IncFlipFrameNum();
        return;
    }
    if (!is_reusing_frame) {
        Ps4Settings::UpdateAutoBlur(0, Ps4Settings::Get().frame_generation.load() &&
                                           !framegen->GaveUp() && !swapchain.GetHDR());
    }
    WaitForAcquireSemaphore();
    Ps4StageTrace::Record(Ps4StageTrace::AcquireBegin, Ps4StageTrace::current_seq);
    const bool acquired = swapchain.AcquireNextImage();
    Ps4StageTrace::Record(Ps4StageTrace::AcquireEnd, Ps4StageTrace::current_seq, acquired ? 1 : 0);
    if (!acquired) {
        {
            std::scoped_lock submit_lock{Scheduler::submit_mutex};
            swapchain.Recreate(window.GetWidth(), window.GetHeight());
        }
        Ps4StageTrace::Record(Ps4StageTrace::AcquireBegin, Ps4StageTrace::current_seq, 2);
        const bool reacquired = swapchain.AcquireNextImage();
        Ps4StageTrace::Record(Ps4StageTrace::AcquireEnd, Ps4StageTrace::current_seq,
                              reacquired ? 1 : 0, 2);
        if (!reacquired) {
            Ps4StageTrace::Record(Ps4StageTrace::FrameSkipped, Ps4StageTrace::current_seq, 2);
            // User resizes the window too fast and GPU can't keep up. Skip this frame.
            LOG_WARNING(Render_Vulkan, "Skipping frame!");
            free_frame();
            return;
        }
    }

    // Reset fence for queue submission. Do it here instead of GetRenderFrame() because we may
    // skip frame because of slow swapchain recreation. If a frame skip occurs, we skip signal
    // the frame's present fence and future GetRenderFrame() call will hang waiting for this frame.
    const auto reset_result = instance.GetDevice().resetFences(frame->present_done);
    ASSERT_MSG(reset_result == vk::Result::eSuccess,
               "Unexpected error resetting present done fence: {}", vk::to_string(reset_result));

    // the game frame is blitted (letterboxed) straight into the swapchain image.
    const vk::Image swapchain_image = swapchain.Image();
    auto& scheduler = present_scheduler;
    const auto cmdbuf = scheduler.CommandBuffer();

    if (EmulatorSettings.IsVkHostMarkersEnabled()) {
        cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
            .pLabelName = "Present",
        });
    }

    {
        const vk::Extent2D extent = swapchain.GetExtent();
        SetExpectedGameSize(s32(extent.width), s32(extent.height));
        const vk::ImageSubresourceRange color_range{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        };
        const std::array pre_barriers{
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eNone,
                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange = color_range,
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = frame->image,
                .subresourceRange = color_range,
            },
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                               vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlagBits::eByRegion,
                               {}, {}, pre_barriers);
        const vk::ClearColorValue black{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}};
        cmdbuf.clearColorImage(swapchain_image, vk::ImageLayout::eTransferDstOptimal, black, color_range);
        const vk::MemoryBarrier clear_done{
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
                               vk::DependencyFlagBits::eByRegion, clear_done, {}, {});
        auto game_blit = MakeImageBlitFit(frame->width, frame->height, extent.width, extent.height);
        FillCinematic(game_blit, frame->width, frame->height, extent);
        cmdbuf.blitImage(frame->image, vk::ImageLayout::eTransferSrcOptimal, swapchain_image,
                         vk::ImageLayout::eTransferDstOptimal, game_blit, vk::Filter::eLinear);
        if (VideoCore::ConsumeGameOnlyScreenshotRequests() != 0) {
            CaptureScreenshot(instance, scheduler, cmdbuf, *frame);
        }
        // the settings menu / FPS counter over the frame, at display resolution.
        const bool overlay = Ps4Overlay::Visible();
        const std::array post_barriers{
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = overlay ? vk::AccessFlagBits::eColorAttachmentRead |
                                               vk::AccessFlagBits::eColorAttachmentWrite
                                         : vk::AccessFlagBits::eNone,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = overlay ? vk::ImageLayout::eColorAttachmentOptimal
                                     : vk::ImageLayout::ePresentSrcKHR,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange = color_range,
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferRead,
                .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = frame->image,
                .subresourceRange = color_range,
            },
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                               vk::PipelineStageFlagBits::eAllCommands,
                               vk::DependencyFlagBits::eByRegion, {}, {}, post_barriers);
        if (overlay) {
            Ps4Overlay::Render(cmdbuf, swapchain.ImageView(), extent);
            const vk::ImageMemoryBarrier to_present{
                .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .dstAccessMask = vk::AccessFlagBits::eNone,
                .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .newLayout = vk::ImageLayout::ePresentSrcKHR,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = swapchain_image,
                .subresourceRange = color_range,
            };
            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
                                   vk::PipelineStageFlagBits::eBottomOfPipe,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, to_present);
        }
    }
    if (EmulatorSettings.IsVkHostMarkersEnabled()) {
        cmdbuf.endDebugUtilsLabelEXT();
    }

    // Flush vulkan commands.

    SubmitInfo info{};
    info.AddWait(swapchain.GetImageAcquiredSemaphore());
    info.AddWait(frame->ready_semaphore, frame->ready_tick);
    info.AddSignal(swapchain.GetPresentReadySemaphore());
    info.AddSignal(frame->present_done);
    NoteAcquireSemaphoreUse();
    scheduler.Flush(info);
    Ps4StageTrace::Record(Ps4StageTrace::SubmitEnd, Ps4StageTrace::current_seq);

    // Present to swapchain.
    bool presented = false;
    {
        std::scoped_lock submit_lock{Scheduler::submit_mutex};
        Ps4StageTrace::Record(Ps4StageTrace::QueuePresentBegin, Ps4StageTrace::current_seq);
        presented = swapchain.Present();
        Ps4StageTrace::Record(Ps4StageTrace::QueuePresentEnd, Ps4StageTrace::current_seq,
                              presented ? 1 : 0, u64(swapchain.GetPresentMode()));
        if (!presented && window.GetWidth() != 0 && window.GetHeight() != 0) {
            swapchain.Recreate(window.GetWidth(), window.GetHeight());
        }
    }
    if (presented) {
        Ps4Overlay::OnPresented(false);
        // Frames that took this path while frame generation is on (menus, videos) count as real
        // presents; ORDER1886_FG_STATS=1 prints the same rates with it off, to compare.
        static const bool fg_stats = std::getenv("ORDER1886_FG_STATS") != nullptr;
        if (fg_stats || Ps4Settings::Get().frame_generation.load()) {
            framegen->Presented(false);
        }
    }

    free_frame();
    if (!is_reusing_frame && is_game_frame) {
        DebugState.IncFlipFrameNum();
    }
}

void Presenter::WaitForAcquireSemaphore() {
    const u32 index = swapchain.GetFrameIndex();
    if (index < acquire_ticks.size() && acquire_ticks[index]) {
        present_scheduler.Wait(acquire_ticks[index]);
    }
}

void Presenter::NoteAcquireSemaphoreUse() {
    if (!acquire_ticks.empty()) {
        acquire_ticks[swapchain.GetFrameIndex() % acquire_ticks.size()] =
            present_scheduler.CurrentTick();
    }
}

bool Presenter::PresentWarped(Frame* frame) {
    if (window.GetWidth() == 0 || window.GetHeight() == 0) {
        return false;
    }
    if (acquire_ticks.size() < swapchain.GetImageCount()) {
        // The presents before the first warped frame each signalled a frame fence.
        present_scheduler.Finish();
        acquire_ticks.assign(swapchain.GetImageCount(), 0);
    }
    const auto output = framewarp->Record(present_scheduler, frame->warp, frame->hudless,
                                          frame->image_view, frame->view);
    if (!output) {
        return false;
    }
    if (frame->dump_index >= 0) {
        DumpRaw(instance, present_scheduler, present_scheduler.CommandBuffer(), *output,
                vk::ImageLayout::eGeneral, frame->width, frame->height, "warped",
                frame->dump_index);
        frame->dump_index = -1;
    }
    const vk::Extent2D extent = swapchain.GetExtent();
    SetExpectedGameSize(s32(extent.width), s32(extent.height));
    CaptureRequestedScreenshot(frame);
    // The composition; the game's frame is free once this is done.
    const auto reset_result = instance.GetDevice().resetFences(frame->present_done);
    ASSERT_MSG(reset_result == vk::Result::eSuccess,
               "Unexpected error resetting present done fence: {}", vk::to_string(reset_result));
    SubmitInfo info{};
    info.AddWait(frame->ready_semaphore, frame->ready_tick);
    info.AddSignal(frame->present_done);
    present_scheduler.Flush(info);
    if (BlitPresent(*output, {frame->width, frame->height}, false)) {
        Ps4Overlay::OnPresented(false);
    }
    return true;
}

void Presenter::CaptureRequestedScreenshot(Frame* frame) {
    if (VideoCore::ConsumeGameOnlyScreenshotRequests() == 0) {
        return;
    }
    const auto cmdbuf = present_scheduler.CommandBuffer();
    const auto move = [&](vk::ImageLayout from, vk::ImageLayout to) {
        const vk::ImageMemoryBarrier barrier{
            .srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
            .dstAccessMask = vk::AccessFlagBits::eMemoryRead,
            .oldLayout = from,
            .newLayout = to,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = frame->image,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                               vk::PipelineStageFlagBits::eAllCommands, {}, {}, {}, barrier);
    };
    move(vk::ImageLayout::eGeneral, vk::ImageLayout::eTransferSrcOptimal);
    CaptureScreenshot(instance, present_scheduler, cmdbuf, *frame);
    move(vk::ImageLayout::eTransferSrcOptimal, vk::ImageLayout::eGeneral);
}

bool Presenter::PresentGenerated(Frame* frame) {
    const vk::Extent2D extent = swapchain.GetExtent();
    // Before Record: nothing may be recorded when this submits.
    if (acquire_ticks.size() < swapchain.GetImageCount()) {
        // The presents before the first generated frame each signalled a frame fence.
        present_scheduler.Finish();
        acquire_ticks.assign(swapchain.GetImageCount(), 0);
    }
    const auto output = framegen->Record(present_scheduler, frame->fg, frame->image, frame->width,
                                         frame->height, extent, frame->hudless);
    if (!output) {
        return false;
    }
    SetExpectedGameSize(s32(extent.width), s32(extent.height));

    CaptureRequestedScreenshot(frame);

    // The composition and generation; the game's frame is free once this is done.
    const auto reset_result = instance.GetDevice().resetFences(frame->present_done);
    ASSERT_MSG(reset_result == vk::Result::eSuccess,
               "Unexpected error resetting present done fence: {}", vk::to_string(reset_result));
    SubmitInfo info{};
    info.AddWait(frame->ready_semaphore, frame->ready_tick);
    info.AddSignal(frame->present_done);
    present_scheduler.Flush(info);

    std::chrono::steady_clock::time_point first_at{};
    bool generated = false;
    for (u32 i = 0; i < output->count; ++i) {
        if (BlitPresent(output->generated[i], extent, true)) {
            if (!generated) {
                // Publish before RunAfterFirstPresent releases the next game frame.
                Ps4Settings::UpdateAutoBlur(output->count, true);
                generated = true;
            }
            framegen->Presented(true);
        }
        if (i == 0) {
            first_at = std::chrono::steady_clock::now();
            if (output->count > 1) {
                // Holding the game until the last of several is out would slow it, and the
                // longer real interval would in turn lengthen the waits.
                RunAfterFirstPresent();
            }
        }
        framegen->Pace(first_at, i + 1, output->count);
    }
    if (!generated) {
        Ps4Settings::UpdateAutoBlur(0, true); // a reset or failed batch: held for a few frames
    }
    if (BlitPresent(output->back, extent, false)) {
        Ps4Overlay::OnPresented(false);
        framegen->Presented(false);
    }
    return true;
}

bool Presenter::BlitPresent(vk::Image source, vk::Extent2D size, bool generated) {
    const auto recreate = [&] {
        std::scoped_lock submit_lock{Scheduler::submit_mutex};
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
    };
    if (window.GetWidth() == 0 || window.GetHeight() == 0) {
        return false;
    }
    WaitForAcquireSemaphore();
    if (!swapchain.AcquireNextImage()) {
        recreate();
        WaitForAcquireSemaphore();
        if (!swapchain.AcquireNextImage()) {
            return false;
        }
    }
    const vk::Image image = swapchain.Image();
    const vk::Extent2D extent = swapchain.GetExtent();
    const auto cmdbuf = present_scheduler.CommandBuffer();
    const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
    const auto barrier = [&](vk::ImageLayout from, vk::ImageLayout to, vk::AccessFlags src,
                             vk::AccessFlags dst) {
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                               vk::PipelineStageFlagBits::eAllCommands, {}, {}, {},
                               vk::ImageMemoryBarrier{
                                   .srcAccessMask = src,
                                   .dstAccessMask = dst,
                                   .oldLayout = from,
                                   .newLayout = to,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .image = image,
                                   .subresourceRange = range,
                               });
    };
    // The source was written by an earlier submission on this queue.
    const vk::MemoryBarrier written{.srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
                                    .dstAccessMask = vk::AccessFlagBits::eTransferRead};
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                           vk::PipelineStageFlagBits::eTransfer, {}, written, {}, {});
    barrier(vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal, {},
            vk::AccessFlagBits::eTransferWrite);
    const vk::ImageSubresourceLayers layer{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    vk::ImageBlit present_blit{
            .srcSubresource = layer,
            .srcOffsets = std::array{vk::Offset3D{},
                                     vk::Offset3D{s32(size.width), s32(size.height), 1}},
            .dstSubresource = layer,
            .dstOffsets = std::array{vk::Offset3D{},
                                     vk::Offset3D{s32(extent.width), s32(extent.height), 1}},
        };
    FillCinematic(present_blit, s32(size.width), s32(size.height), extent);
    cmdbuf.blitImage(source, vk::ImageLayout::eGeneral, image,
                     vk::ImageLayout::eTransferDstOptimal, present_blit,
                     size == extent && !Ps4Settings::Get().bar_fill ? vk::Filter::eNearest : vk::Filter::eLinear);
    if (Ps4Overlay::Visible()) {
        barrier(vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eColorAttachmentOptimal,
                vk::AccessFlagBits::eTransferWrite,
                vk::AccessFlagBits::eColorAttachmentRead |
                    vk::AccessFlagBits::eColorAttachmentWrite);
        Ps4Overlay::Render(cmdbuf, swapchain.ImageView(), extent);
        barrier(vk::ImageLayout::eColorAttachmentOptimal, vk::ImageLayout::ePresentSrcKHR,
                vk::AccessFlagBits::eColorAttachmentWrite, {});
    } else {
        barrier(vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::ePresentSrcKHR,
                vk::AccessFlagBits::eTransferWrite, {});
    }
    SubmitInfo info{};
    info.AddWait(swapchain.GetImageAcquiredSemaphore());
    info.AddSignal(swapchain.GetPresentReadySemaphore());
    NoteAcquireSemaphoreUse();
    present_scheduler.Flush(info);
    std::scoped_lock submit_lock{Scheduler::submit_mutex};
    const bool presented = swapchain.Present(generated);
    if (!presented && window.GetWidth() != 0 && window.GetHeight() != 0) {
        swapchain.Recreate(window.GetWidth(), window.GetHeight());
    }
    return presented;
}

Frame* Presenter::GetRenderFrame() {
    // Wait for free presentation frames
    Frame* frame;
    Ps4StageTrace::Record(Ps4StageTrace::FrameWaitBegin, Ps4StageTrace::current_seq);
    {
        std::unique_lock lock{free_mutex};
        free_cv.wait(lock, [this] { return !free_queue.empty(); });
        Ps4StageTrace::Record(Ps4StageTrace::FrameWaitEnd, Ps4StageTrace::current_seq, 1,
                              free_queue.size());
        LOG_DEBUG(Render_Vulkan, "Got render frame, remaining {}", free_queue.size() - 1);

        // Take the frame from the queue
        frame = free_queue.front();
        free_queue.pop();
    }

    Ps4StageTrace::Record(Ps4StageTrace::PresentFenceBegin, Ps4StageTrace::current_seq);
    {
        OrderStalls::Scope stall_timer{OrderStalls::Fence};
        WaitWatchdog::WaitFence(instance.GetDevice(), frame->present_done,
                                instance.GetGraphicsQueue(), "new present frame");
    }
    Ps4StageTrace::Record(Ps4StageTrace::PresentFenceEnd, Ps4StageTrace::current_seq);

    if (frame->width != expected_frame_width || frame->height != expected_frame_height ||
        frame->is_hdr != swapchain.GetHDR()) {
        RecreateFrame(frame, expected_frame_width, expected_frame_height);
    }
    frame->fg.valid = false;
    frame->view = {};
    frame->warp = {};
    frame->hudless = {};
    frame->dump_index = -1;

    return frame;
}

void Presenter::SetExpectedGameSize(s32 width, s32 height) {
    if (width <= 0 || height <= 0) {
        return; // no surface (minimized window): keep the last frame size
    }
    // A selected output resolution replaces the window size: FSR 1 / RCAS render at that
    // size and the swapchain blit fits the result to the window.
    if (const int out = Ps4Settings::Get().startup_output_res; out != Ps4Settings::OutputAutomatic) {
        width = Ps4Settings::OutputWidths[out];
        height = Ps4Settings::OutputHeights[out];
    }
    const float ratio = (float)width / (float)height;

    expected_frame_height = height;
    expected_frame_width = width;
    if (ratio > expected_ratio) {
        expected_frame_width = static_cast<s32>(height * expected_ratio);
    } else {
        expected_frame_height = static_cast<s32>(width / expected_ratio);
    }
}

} // namespace Vulkan
