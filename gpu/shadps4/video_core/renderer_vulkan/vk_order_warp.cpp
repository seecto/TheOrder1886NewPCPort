// SPDX-License-Identifier: GPL-2.0-or-later
// See vk_order_warp.h.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string_view>

#include "ps4_settings.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_order_resolve.h"
#include "video_core/renderer_vulkan/vk_order_warp.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_upscale_providers.h"

namespace Vulkan {

namespace {

constexpr u32 MaxFailures = 3;
constexpr float Degree = 0.01745329252f;
constexpr vk::ImageSubresourceRange ColorRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};

vk::ImageMemoryBarrier2 Move(vk::Image image, vk::ImageLayout from, vk::ImageLayout to) {
    return vk::ImageMemoryBarrier2{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        .oldLayout = from,
        .newLayout = to,
        .image = image,
        .subresourceRange = ColorRange,
    };
}

void Barrier(vk::CommandBuffer cmdbuf, const vk::ImageMemoryBarrier2& barrier) {
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
}

/// `to`, or `from` turned `most` radians towards it when it is further.
ViewRotation Toward(const ViewRotation& from, const ViewRotation& to, float most) {
    const float angle = RotationAngle(from, to);
    if (angle <= most) {
        return to;
    }
    // to = turn * from: turn = to * from^T.
    float turn[3][3]{};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            for (int k = 0; k < 3; ++k) {
                turn[i][j] += to[i * 3 + k] * from[j * 3 + k];
            }
        }
    }
    const float twice_sine = 2.0f * std::sin(angle);
    const float axis[3] = {(turn[2][1] - turn[1][2]) / twice_sine,
                           (turn[0][2] - turn[2][0]) / twice_sine,
                           (turn[1][0] - turn[0][1]) / twice_sine};
    const float c = std::cos(most), s = std::sin(most);
    const float cross[3][3] = {{0.0f, -axis[2], axis[1]},
                               {axis[2], 0.0f, -axis[0]},
                               {-axis[1], axis[0], 0.0f}};
    ViewRotation out{};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            for (int k = 0; k < 3; ++k) {
                const float part = (i == k ? c : 0.0f) + s * cross[i][k] +
                                   (1.0f - c) * axis[i] * axis[k];
                out[i * 3 + j] += part * from[k * 3 + j];
            }
        }
    }
    return out;
}

/// Row major, for row vectors. The game's constants give the rotation only.
void WorldToView(const ViewRotation& rotation, float (&out)[16]) {
    std::fill(std::begin(out), std::end(out), 0.0f);
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            out[i * 4 + j] = rotation[j * 3 + i];
        }
    }
    out[15] = 1.0f;
}

void ViewToClip(const FrameView& view, float (&out)[16]) {
    std::fill(std::begin(out), std::end(out), 0.0f);
    // view z = b / (depth - a); the sign is that of view z in front of the camera. The game's
    // ndc has +1 at the image's top, as Latewarp expects (order_warp_probe: else pitch reverses).
    const float a = view.depth_a, b = view.depth_b;
    const float sign = b / (0.5f - a) < 0.0f ? -1.0f : 1.0f;
    out[0] = sign / view.ndc_to_view_x;
    out[5] = sign / view.ndc_to_view_y;
    out[10] = sign * a;
    out[11] = sign;
    out[14] = sign * b;
}

} // namespace

OrderFrameWarp::OrderFrameWarp(const Instance& instance_, u32 frames)
    : instance{instance_}, depths(frames) {}

OrderFrameWarp::~OrderFrameWarp() = default;

void OrderFrameWarp::Create(Picture& picture, vk::Format format, u32 width, u32 height,
                            vk::ImageUsageFlags usage) {
    picture = {};
    picture.image = VideoCore::UniqueImage(instance.GetDevice(), instance.GetAllocator());
    picture.image.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = usage,
    });
    picture.view = Check(instance.GetDevice().createImageViewUnique({
        .image = vk::Image(picture.image),
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange = ColorRange,
    }));
    picture.width = width;
    picture.height = height;
}

void OrderFrameWarp::Capture(Scheduler& scheduler, u32 id, FrameWarpInputs& inputs) {
    inputs.valid = false;
    if (id >= depths.size()) {
        return;
    }
    Picture& depth = depths[id];
    const auto& settings = Ps4Settings::Get();
    if (!settings.frame_warp.load() || settings.frame_generation.load() != 0) {
        if (depth.view) {
            scheduler.DeferOperation([old = std::move(depth)] {});
            depth = {};
        }
        return;
    }
    const auto guides = PeekOrderGuides();
    if (!guides || guides->serial == captured_serial) {
        return; // no new scene: menus, videos, loading, or no DLSS resolve
    }
    captured_serial = guides->serial;
    if (depth.width != guides->width || depth.height != guides->height) {
        if (depth.view) {
            scheduler.DeferOperation([old = std::move(depth)] {});
            depth = {};
        }
        Create(depth, vk::Format::eR32Sfloat, guides->width, guides->height,
               vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);
    }
    using Layout = vk::ImageLayout;
    const vk::Image copy = depth.image;
    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();
    Barrier(cmdbuf, Move(guides->depth, guides->layout, Layout::eTransferSrcOptimal));
    Barrier(cmdbuf, Move(copy, Layout::eUndefined, Layout::eTransferDstOptimal));
    const vk::ImageSubresourceLayers layer{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    cmdbuf.copyImage(guides->depth, Layout::eTransferSrcOptimal, copy, Layout::eTransferDstOptimal,
                     vk::ImageCopy{.srcSubresource = layer,
                                   .dstSubresource = layer,
                                   .extent = {guides->width, guides->height, 1}});
    Barrier(cmdbuf, Move(guides->depth, Layout::eTransferSrcOptimal, guides->layout));
    Barrier(cmdbuf, Move(copy, Layout::eTransferDstOptimal, Layout::eGeneral));
    inputs = FrameWarpInputs{
        .valid = true,
        .depth_inverted = guides->depth_inverted,
        .depth = copy,
        .depth_view = *depth.view,
        .width = guides->width,
        .height = guides->height,
    };
}

void OrderFrameWarp::GiveUp(const std::string& why) {
    gave_up = true;
    std::printf("Frame warp: unavailable, %s\n", why.c_str());
    std::fflush(stdout);
}

void OrderFrameWarp::Release(Scheduler& scheduler) {
    gave_up = false;
    failures = 0;
    if (!context && !result.view) {
        return;
    }
    scheduler.Finish();
    if (context) {
        provider->warp_destroy(context);
        context = nullptr;
    }
    cropped = {};
    turned = {};
    warped = {};
    result = {};
    announced = false;
    std::printf("Frame warp: off\n");
    std::fflush(stdout);
}

bool OrderFrameWarp::Prepare(u32 width, u32 height, vk::Extent2D picture) {
    if (!provider) {
        if (Ps4Settings::Get().requested_upscaler == Ps4Settings::UpscalerDlss) {
            for (const auto& candidate : DetectUpscaleProviders(instance)) {
                if (candidate.available && std::string_view{candidate.key} == "dlss" &&
                    candidate.warp_create && candidate.warp_dispatch && candidate.warp_destroy) {
                    provider = &candidate;
                }
            }
        }
        if (!provider) {
            GiveUp("it needs the DLSS upscaler and a plugin that offers it");
            return false;
        }
    }
    const auto& dispatch = VULKAN_HPP_DEFAULT_DISPATCHER;
    const OrderUpscaleDevice device{
        .instance = static_cast<VkInstance>(instance.GetInstance()),
        .physical_device = static_cast<VkPhysicalDevice>(instance.GetPhysicalDevice()),
        .device = static_cast<VkDevice>(instance.GetDevice()),
        .get_instance_proc_addr = dispatch.vkGetInstanceProcAddr,
        .get_device_proc_addr = dispatch.vkGetDeviceProcAddr,
        .graphics_queue = static_cast<VkQueue>(instance.GetGraphicsQueue()),
        .graphics_queue_family = instance.GetGraphicsQueueFamilyIndex(),
        .shader_storage_image_write_without_format_enabled =
            instance.IsStorageImageWriteWithoutFormatEnabled(),
    };
    OrderWarpCapability capability{};
    char error[256]{};
    const auto status = provider->warp_create(&device, picture.width, picture.height, &capability,
                                              &context, error, sizeof(error));
    std::printf("Frame warp: capability available=%d needs_updated_driver=%d "
                "feature_init_result=%#x\n",
                capability.available, capability.needs_updated_driver,
                static_cast<unsigned>(capability.feature_init_result));
    std::fflush(stdout);
    if (status != ORDER_UPSCALE_OK) {
        context = nullptr;
        GiveUp(error);
        return false;
    }
    if (!compose.pass.pipeline) {
        compose.Create(instance.GetDevice());
    }
    using Usage = vk::ImageUsageFlagBits;
    const auto usage =
        Usage::eStorage | Usage::eSampled | Usage::eTransferSrc | Usage::eTransferDst;
    constexpr auto format = vk::Format::eR8G8B8A8Unorm;
    Create(cropped, format, picture.width, picture.height, usage);
    Create(turned, format, picture.width, picture.height, usage);
    Create(warped, format, width, height, usage);
    Create(result, format, width, height, usage);
    announced = false;
    return true;
}

std::optional<vk::Image> OrderFrameWarp::Record(Scheduler& scheduler,
                                                const FrameWarpInputs& inputs,
                                                const OrderHudlessFrame& hudless,
                                                vk::ImageView frame, const FrameView& view) {
    if (!view.valid) {
        return std::nullopt;
    }
    // Read every presented frame: it is how the copies of the camera are judged.
    const auto lead = OrderCameraLead::Get().AtPresent(view);
    if (gave_up || !inputs.valid || !hudless.valid) {
        return std::nullopt;
    }
    if (!lead) {
        ++no_camera;
        Report();
        return std::nullopt;
    }
    const float turn = RotationAngle(view.rotation, *lead);
    // Nothing to turn, or a cut.
    if (turn < 0.02f * Degree || turn > 25.0f * Degree) {
        ++still;
        Report();
        return std::nullopt;
    }
    // Where the game's picture is in the frame.
    const auto edge = [](float at, u32 size) { return u32(at * size + 0.5f); };
    const u32 left = edge(hudless.picture[0], hudless.width);
    const u32 top = edge(hudless.picture[1], hudless.height);
    const u32 right = std::min(edge(hudless.picture[0] + hudless.picture[2], hudless.width),
                               hudless.width);
    const u32 bottom = std::min(edge(hudless.picture[1] + hudless.picture[3], hudless.height),
                                hudless.height);
    if (right < left + 64 || bottom < top + 64) {
        return std::nullopt;
    }
    const vk::Extent2D picture{right - left, bottom - top};
    if (context && (broken || warped.width != hudless.width || warped.height != hudless.height ||
                    turned.width != picture.width || turned.height != picture.height)) {
        scheduler.Finish();
        provider->warp_destroy(context);
        context = nullptr;
    }
    if (broken) {
        broken = false;
        if (++failures >= MaxFailures) {
            GiveUp("it failed " + std::to_string(MaxFailures) + " times");
            return std::nullopt;
        }
    }
    if (!context && !Prepare(hudless.width, hudless.height, picture)) {
        return std::nullopt;
    }
    const float reach = float(Ps4Settings::Get().frame_warp_reach.load()) / 10.0f * Degree;
    const ViewRotation target = Toward(view.rotation, *lead, reach);

    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();
    using Layout = vk::ImageLayout;
    const vk::Image source = cropped.image;
    const vk::Image out = turned.image;
    const vk::Image placed = warped.image;
    const vk::Image composed = result.image;
    const vk::ImageSubresourceLayers layer{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    const vk::Offset3D at{s32(left), s32(top), 0};
    Scheduler::RecordFullBarrier(cmdbuf);
    Barrier(cmdbuf, Move(source, Layout::eUndefined, Layout::eGeneral));
    cmdbuf.copyImage(hudless.image, Layout::eGeneral, source, Layout::eGeneral,
                     vk::ImageCopy{.srcSubresource = layer,
                                   .srcOffset = at,
                                   .dstSubresource = layer,
                                   .extent = {picture.width, picture.height, 1}});
    Barrier(cmdbuf, Move(out, Layout::eUndefined, Layout::eGeneral));
    Scheduler::RecordFullBarrier(cmdbuf);

    using Usage = vk::ImageUsageFlagBits;
    const auto storage = static_cast<VkImageUsageFlags>(Usage::eStorage | Usage::eSampled |
                                                        Usage::eTransferSrc);
    const auto image = [](vk::Image image, vk::ImageView view, vk::Format format, u32 width,
                          u32 height, VkImageUsageFlags usage) {
        return OrderUpscaleImage{static_cast<VkImage>(image),
                                 static_cast<VkImageView>(view),
                                 static_cast<VkFormat>(format),
                                 width,
                                 height,
                                 usage,
                                 VK_IMAGE_LAYOUT_GENERAL};
    };
    constexpr auto format = vk::Format::eR8G8B8A8Unorm;
    OrderWarpFrame warp{
        .command_buffer = static_cast<VkCommandBuffer>(cmdbuf),
        .hudless = image(source, *cropped.view, format, picture.width, picture.height, storage),
        .output = image(out, *turned.view, format, picture.width, picture.height, storage),
        .depth = image(inputs.depth, inputs.depth_view, vk::Format::eR32Sfloat, inputs.width,
                       inputs.height, VK_IMAGE_USAGE_SAMPLED_BIT),
        .depth_inverted = inputs.depth_inverted ? 1u : 0u,
        .frame_id = ++frame_id,
    };
    WorldToView(target, warp.world_to_view);
    ViewToClip(view, warp.view_to_clip);
    WorldToView(view.rotation, warp.prev_world_to_view);
    ViewToClip(view, warp.prev_view_to_clip);
    char error[256]{};
    const auto status = provider->warp_dispatch(context, &warp, error, sizeof(error));
    Scheduler::RecordFullBarrier(cmdbuf);
    if (status != ORDER_UPSCALE_OK) {
        std::printf("Frame warp: %s\n", error);
        std::fflush(stdout);
        broken = true;
        // The commands recorded so far are harmless; the frame is presented as it is.
        return std::nullopt;
    }
    // Back into the frame's place; the bars around the picture stay black.
    Barrier(cmdbuf, Move(placed, Layout::eUndefined, Layout::eTransferDstOptimal));
    cmdbuf.clearColorImage(placed, Layout::eTransferDstOptimal,
                           vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}},
                           ColorRange);
    Barrier(cmdbuf, Move(placed, Layout::eTransferDstOptimal, Layout::eGeneral));
    cmdbuf.copyImage(out, Layout::eGeneral, placed, Layout::eGeneral,
                     vk::ImageCopy{.srcSubresource = layer,
                                   .dstSubresource = layer,
                                   .dstOffset = at,
                                   .extent = {picture.width, picture.height, 1}});
    Barrier(cmdbuf, Move(composed, Layout::eUndefined, Layout::eGeneral));
    Scheduler::RecordFullBarrier(cmdbuf);
    compose.Record(cmdbuf, *warped.view, frame, hudless.mask, *result.view, hudless.picture,
                   {hudless.width, hudless.height}, hudless.view);
    Scheduler::RecordFullBarrier(cmdbuf);
    if (!announced) {
        announced = true;
        std::printf("Frame warp: first warped frame (turn %.3f deg, reach %.1f deg, %ux%u)\n",
                    turn / Degree, reach / Degree, picture.width, picture.height);
        std::fflush(stdout);
    }
    ++warps;
    largest_turn = std::max(largest_turn, turn / Degree);
    Report();
    return composed;
}

void OrderFrameWarp::Report() {
    if (warps + no_camera + still < 1800) {
        return;
    }
    std::printf("Frame warp: warped %u frames, no newer camera %u, nothing to turn %u, largest "
                "turn %.2f deg\n",
                warps, no_camera, still, largest_turn);
    std::fflush(stdout);
    warps = no_camera = still = 0;
    largest_turn = 0.0f;
}

} // namespace Vulkan
