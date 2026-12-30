// SPDX-License-Identifier: GPL-2.0-or-later
// See vk_order_framegen.h.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include "ps4_settings.h"
#include "video_core/host_shaders/order_fg_motion_comp.h"
#include "video_core/order_memory_policy.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_order_ao.h"
#include "video_core/renderer_vulkan/vk_order_framegen.h"
#include "video_core/renderer_vulkan/vk_order_resolve.h"
#include "video_core/renderer_vulkan/vk_order_uisplit.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/vk_upscale_providers.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace Vulkan {

namespace {

constexpr u32 MaxFailures = 3;
constexpr u32 QuerySlots = 8;
static_assert(OrderFrameGen::MaxGenerated == 3);
constexpr vk::ImageSubresourceRange ColorRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};

vk::ImageMemoryBarrier2 Barrier(vk::Image image, vk::ImageLayout from, vk::ImageLayout to) {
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

template <size_t N>
void Barriers(vk::CommandBuffer cmdbuf, const std::array<vk::ImageMemoryBarrier2, N>& barriers) {
    cmdbuf.pipelineBarrier2(
        {.imageMemoryBarrierCount = u32(N), .pImageMemoryBarriers = barriers.data()});
}

using Matrix = std::array<float, 16>; // row-major, for row vectors

struct MotionPush { // order_fg_motion.comp
    float to_previous[12];
    float ndc_to_view[2];
    u32 size[2];
    float limit;
};

Matrix Multiply(const float* a, const float* b) {
    Matrix out{};
    for (int row = 0; row < 4; ++row) {
        for (int column = 0; column < 4; ++column) {
            for (int k = 0; k < 4; ++k) {
                out[row * 4 + column] += a[row * 4 + k] * b[k * 4 + column];
            }
        }
    }
    return out;
}

/// The largest rectangle of the given aspect centred in `outer`, with even sides and offsets.
vk::Rect2D Fit(u32 width, u32 height, const vk::Rect2D& outer) {
    u32 w = outer.extent.width, h = outer.extent.height;
    if (u64(width) * h > u64(height) * w) {
        h = u32(u64(w) * height / width);
    } else {
        w = u32(u64(h) * width / height);
    }
    w &= ~1u;
    h &= ~1u;
    return vk::Rect2D{{outer.offset.x + s32((outer.extent.width - w) / 2),
                       outer.offset.y + s32((outer.extent.height - h) / 2)},
                      {w, h}};
}

/// Sleeps to `deadline`: a high-resolution timer, then a short spin.
void SleepUntil(std::chrono::steady_clock::time_point deadline) {
    using namespace std::chrono;
    constexpr auto spin = microseconds(300);
#ifdef _WIN32
    static const HANDLE timer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const auto left = duration_cast<nanoseconds>(deadline - steady_clock::now() - spin);
    if (timer && left.count() > 0) {
        LARGE_INTEGER due;
        due.QuadPart = -(left.count() / 100);
        if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(timer, 100);
        }
    }
#endif
    while (steady_clock::now() < deadline) {
    }
}

const char* DumpDirectory() {
    static const char* directory = std::getenv("ORDER1886_FG_DUMP");
    return directory && directory[0] ? directory : nullptr;
}

} // namespace

OrderFrameGen::OrderFrameGen(const Instance& instance_, u32 frames)
    : instance{instance_}, slots(frames), stamped(QuerySlots) {}

void OrderFrameGen::Create(Picture& picture, vk::Format format, u32 width, u32 height,
                           vk::ImageUsageFlags usage) {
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
    picture.format = format;
    picture.width = width;
    picture.height = height;
    picture.usage = usage;
}

void OrderFrameGen::CreateMotionPipeline() {
    const vk::Device device = instance.GetDevice();
    const std::array bindings{
        vk::DescriptorSetLayoutBinding{0, vk::DescriptorType::eSampledImage, 1,
                                       vk::ShaderStageFlagBits::eCompute},
        vk::DescriptorSetLayoutBinding{1, vk::DescriptorType::eStorageImage, 1,
                                       vk::ShaderStageFlagBits::eCompute},
    };
    motion_set_layout = Check(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = u32(bindings.size()),
        .pBindings = bindings.data(),
    }));
    const vk::PushConstantRange range{vk::ShaderStageFlagBits::eCompute, 0, sizeof(MotionPush)};
    motion_layout = Check(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*motion_set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    }));
    const auto module = CompileSPV(ORDER_FG_MOTION_COMP, device);
    motion_pipeline = Check(device.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = module,
                          .pName = "main"},
                .layout = *motion_layout,
            }));
    device.destroyShaderModule(module);
}

void OrderFrameGen::Capture(Scheduler& scheduler, u32 id, bool hdr, FrameGenInputs& inputs) {
    inputs.valid = false;
    const auto skip = [&] { gap = true; };
    if (!Ps4Settings::Get().frame_generation.load()) {
        // Only this frame's: the others may still be read by a queued presentation.
        if (id < slots.size() && slots[id].depth.image) {
            scheduler.DeferOperation([old = std::move(slots[id])] {});
            slots[id] = Slot{};
        }
        previous_camera.reset();
        return skip();
    }
    if (hdr) {
        static bool said = false;
        if (!said) {
            said = true;
            std::printf("Frame generation: not with HDR output\n");
        }
        return skip();
    }
    const auto guides = PeekOrderGuides();
    if (!guides || guides->serial == captured_serial || id >= slots.size()) {
        return skip(); // no new scene: menus, videos, loading, or no DLSS resolve
    }
    captured_serial = guides->serial;

    Slot& slot = slots[id];
    if (slot.depth.width != guides->width || slot.depth.height != guides->height) {
        if (slot.depth.image) {
            scheduler.DeferOperation([old = std::move(slot)] {});
            slot = Slot{};
        }
        // TransferSrc: the dump reads them.
        const auto usage =
            vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc;
        Create(slot.depth, vk::Format::eR32Sfloat, guides->width, guides->height,
               usage | vk::ImageUsageFlagBits::eTransferDst);
        Create(slot.motion, vk::Format::eR16G16Sfloat, guides->width, guides->height,
               usage | vk::ImageUsageFlagBits::eStorage);
    }
    using Layout = vk::ImageLayout;
    const vk::Image depth = slot.depth.image, motion = slot.motion.image;

    // The camera: the game's projection, and the turn since the previous frame. The camera's
    // position is not captured, so the previous clip space follows the rotation only; the motion
    // vectors carry all camera movement.
    OrderFgCamera camera{};
    bool cut = false;
    const auto& game = LatestOrderCamera();
    Camera now{};
    const float sx = game ? game->ndc_to_view_x : 1.0f, sy = game ? game->ndc_to_view_y : -0.42f;
    const float near_plane = game ? game->near_plane : 0.1f;
    const float far_plane = game ? game->far_plane : 1000.0f;
    // view z = b / (depth - a), so depth = a + b / z.
    const float a = game ? game->depth_a : far_plane / (far_plane - near_plane);
    const float b = game ? game->depth_b : -near_plane * a;
    const float sign = b / (0.5f - a) < 0.0f ? -1.0f : 1.0f; // which way view z points
    now.view_to_clip[0] = sign / sx;
    now.view_to_clip[5] = sign / sy;
    now.view_to_clip[10] = sign * a;
    now.view_to_clip[11] = sign;
    now.view_to_clip[14] = sign * b;
    now.clip_to_view[0] = sign * sx;
    now.clip_to_view[5] = sign * sy;
    now.clip_to_view[11] = sign / b;
    now.clip_to_view[14] = sign;
    now.clip_to_view[15] = -sign * a / b;
    for (int i = 0; i < 3; ++i) {
        for (int k = 0; k < 3; ++k) {
            // [row][column] of the world to view matrix (the game keeps columns).
            now.world_to_view[i][k] = game ? game->world_to_view[k][i] : float(i == k);
        }
    }
    const Camera& before = previous_camera ? *previous_camera : now;
    Matrix turn{}, back_turn{};
    for (int i = 0; i < 4; ++i) {
        turn[i * 5] = back_turn[i * 5] = 1.0f;
    }
    float trace = 0.0f;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            float value = 0.0f;
            for (int k = 0; k < 3; ++k) {
                value += now.world_to_view[i][k] * before.world_to_view[j][k];
            }
            turn[i * 4 + j] = back_turn[j * 4 + i] = value;
            if (i == j) {
                trace += value;
            }
        }
    }
    cut = trace < 1.0f + 2.0f * std::cos(0.44f); // turned more than 25 degrees in one frame
    const Matrix to_previous = Multiply(now.clip_to_view, turn.data());
    const Matrix clip_to_prev = Multiply(to_previous.data(), before.view_to_clip);
    const Matrix to_current = Multiply(before.clip_to_view, back_turn.data());
    const Matrix prev_to_clip = Multiply(to_current.data(), now.view_to_clip);
    std::memcpy(camera.view_to_clip, now.view_to_clip, sizeof(camera.view_to_clip));
    std::memcpy(camera.clip_to_view, now.clip_to_view, sizeof(camera.clip_to_view));
    std::memcpy(camera.clip_to_prev_clip, clip_to_prev.data(), sizeof(camera.clip_to_prev_clip));
    std::memcpy(camera.prev_clip_to_clip, prev_to_clip.data(), sizeof(camera.prev_clip_to_clip));
    // Screen right, up and forward in the world.
    const float right = sign * sx < 0.0f ? -1.0f : 1.0f;
    const float up = sign * sy < 0.0f ? 1.0f : -1.0f;
    for (int k = 0; k < 3; ++k) {
        camera.right[k] = right * now.world_to_view[0][k];
        camera.up[k] = up * now.world_to_view[1][k];
        camera.forward[k] = sign * now.world_to_view[2][k];
    }
    camera.near_plane = near_plane;
    camera.far_plane = far_plane;
    camera.vertical_fov = 2.0f * std::atan(std::abs(sy));
    camera.aspect = std::abs(sx / sy);
    const bool reset = guides->reset || gap || cut || !previous_camera;
    previous_camera = now;

    if (!motion_pipeline) {
        CreateMotionPipeline();
    }
    MotionPush push{
        .ndc_to_view = {sx, sy},
        .size = {guides->width, guides->height},
        // The stored velocity is 10-bit: a clipped one reads a little under the limit.
        .limit = game && !reset ? std::abs(guides->velocity_scale) * 0.98f : 0.0f,
    };
    // back_turn's rows take this view's direction to the previous view.
    std::memcpy(push.to_previous, back_turn.data(), sizeof(push.to_previous));
    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();
    Barriers(cmdbuf, std::array{
                         Barrier(guides->depth, guides->layout, Layout::eTransferSrcOptimal),
                         Barrier(guides->motion, guides->layout, guides->layout),
                         Barrier(depth, Layout::eUndefined, Layout::eTransferDstOptimal),
                         Barrier(motion, Layout::eUndefined, Layout::eGeneral),
                     });
    const vk::ImageSubresourceLayers layer{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    cmdbuf.copyImage(guides->depth, Layout::eTransferSrcOptimal, depth, Layout::eTransferDstOptimal,
                     vk::ImageCopy{.srcSubresource = layer,
                                   .dstSubresource = layer,
                                   .extent = {guides->width, guides->height, 1}});
    const std::array<vk::DescriptorImageInfo, 2> infos{{
        {{}, guides->motion_view, guides->layout},
        {{}, *slot.motion.view, Layout::eGeneral},
    }};
    const std::array writes{
        vk::WriteDescriptorSet{.dstBinding = 0,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eSampledImage,
                               .pImageInfo = &infos[0]},
        vk::WriteDescriptorSet{.dstBinding = 1,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eStorageImage,
                               .pImageInfo = &infos[1]},
    };
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *motion_pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *motion_layout, 0, writes);
    cmdbuf.pushConstants(*motion_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
    cmdbuf.dispatch((guides->width + 7) / 8, (guides->height + 7) / 8, 1);
    Barriers(cmdbuf, std::array{
                         Barrier(guides->depth, Layout::eTransferSrcOptimal, guides->layout),
                         Barrier(depth, Layout::eTransferDstOptimal, Layout::eGeneral),
                         Barrier(motion, Layout::eGeneral, Layout::eGeneral),
                     });

    inputs = FrameGenInputs{
        .valid = true,
        .reset = reset,
        .depth_inverted = guides->depth_inverted,
        .serial = guides->serial,
        .width = guides->width,
        .height = guides->height,
        .picture_width = guides->output_width,
        .picture_height = guides->output_height,
        .depth = depth,
        .motion = motion,
        .depth_view = *slot.depth.view,
        .motion_view = *slot.motion.view,
        .camera = camera,
    };
    gap = false;
}

void OrderFrameGen::GiveUp(const std::string& why) {
    gave_up = true;
    std::printf("Frame generation: unavailable, %s\n", why.c_str());
    std::fflush(stdout);
}

void OrderFrameGen::Release(Scheduler& scheduler) {
    gave_up = false;
    failures = 0;
    evaluated_serial = 0;
    last_real = {};
    interval_count = 0;
    if (!context && !back.image) {
        return;
    }
    scheduler.Finish();
    if (context) {
        provider->fg_destroy(context);
        context = nullptr;
    }
    back = {};
    back_hudless = {};
    hudless_said = false;
    generated = {};
    announced = false;
    limit = {};
    restart = false;
    std::printf("Frame generation: off\n");
    std::fflush(stdout);
}

u32 OrderFrameGen::Wanted() const {
    const int chosen = Ps4Settings::Get().frame_generation.load();
    return limit.Wanted(chosen);
}

bool OrderFrameGen::Prepare(Scheduler& scheduler, const FrameGenInputs& inputs,
                            vk::Extent2D picture, vk::Extent2D window) {
    if (!provider) {
        // DLSS-G needs the DLSS upscaler; FSR 3 interpolation takes its guides from DLSS or FSR 3.
        const bool fsr = Ps4Settings::Get().fg_provider.load() == 1;
        const std::string_view key = fsr ? "fsr3" : "dlss";
        if (Ps4Settings::Get().requested_upscaler == Ps4Settings::UpscalerDlss ||
            (fsr && Ps4Settings::Get().requested_upscaler == Ps4Settings::UpscalerFsr3)) {
            for (const auto& candidate : DetectUpscaleProviders(instance)) {
                if (candidate.available && std::string_view{candidate.key} == key &&
                    candidate.fg_create && candidate.fg_dispatch && candidate.fg_destroy) {
                    provider = &candidate;
                }
            }
        }
        if (!provider) {
            GiveUp(fsr ? "AMD FSR 3 Frame Generation needs the DLSS or FSR 3 upscaler and a plugin "
                         "that offers it"
                       : "it needs the DLSS upscaler and a plugin that offers it");
            return false;
        }
        if (fsr) {
            std::printf("Frame generation: AMD FSR 3 Frame Generation\n");
            std::fflush(stdout);
        }
    }
    const OrderFgConfig wanted{picture.width, picture.height, inputs.width, inputs.height,
                               VK_FORMAT_R8G8B8A8_UNORM};
    const bool changed = std::memcmp(&wanted, &config, sizeof(config)) != 0 ||
                         back.width != window.width || back.height != window.height;
    // The pictures to generate into; more are made when the setting asks for more.
    const auto ready = [&] {
        for (u32 i = 0; i < Wanted(); ++i) {
            Picture& picture = generated[i];
            if (picture.image && picture.width == window.width &&
                picture.height == window.height) {
                continue;
            }
            scheduler.Finish(); // the old picture may still be read
            picture = {};
            Create(picture, vk::Format::eR8G8B8A8Unorm, window.width, window.height,
                   vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                       vk::ImageUsageFlagBits::eTransferSrc |
                       vk::ImageUsageFlagBits::eTransferDst);
        }
        if (multiplier != Wanted() + 1) {
            multiplier = Wanted() + 1;
            std::printf("Frame generation: %ux (%u generated for each real frame)\n", multiplier,
                        multiplier - 1);
            std::fflush(stdout);
        }
    };
    if (context && (changed || broken || restart)) {
        scheduler.Finish();
        provider->fg_destroy(context);
        context = nullptr;
    }
    restart = false;
    if (broken) {
        broken = false;
        if (++failures >= MaxFailures) {
            GiveUp("it failed " + std::to_string(MaxFailures) + " times");
            return false;
        }
    }
    if (context) {
        ready();
        return true;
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
    const u64 used = instance.CanReportMemoryUsage() ? instance.GetDeviceMemoryUsage() : 0;
    // On a smaller card, refuse DLSS Frame Generation rather than push the game out of memory.
    if (std::string_view{provider->key} == "dlss" && instance.CanReportMemoryUsage() &&
        VideoCore::MemoryPolicy::LowVram(instance.IsIntegrated(),
                                         instance.GetDeviceLocalMemorySize())) {
        const u64 budget = instance.GetDeviceMemoryBudgetNow();
        const u64 needed = VideoCore::MemoryPolicy::FrameGenNeeded(Wanted() + 1);
        const u64 free = budget > used ? budget - used : 0;
        if (budget && free < needed) {
            GiveUp("not enough GPU memory: " + std::to_string(free >> 20) + " MiB free, needs " +
                   std::to_string(needed >> 20));
            return false;
        }
    }
    OrderFgCapability capability{};
    char error[256]{};
    const auto status =
        provider->fg_create(&device, &wanted, &capability, &context, error, sizeof(error));
    std::printf("Frame generation: capability available=%d needs_updated_driver=%d "
                "feature_init_result=%#x multi_frame_max=%d\n",
                capability.available, capability.needs_updated_driver,
                static_cast<unsigned>(capability.feature_init_result), capability.multi_frame_max);
    if (status != ORDER_UPSCALE_OK) {
        context = nullptr;
        GiveUp(error);
        return false;
    }
    limit.Offered(capability.multi_frame_max, capability.raised != 0);
    multiplier = 0;
    config = wanted;
    if (!back.image || back.width != window.width || back.height != window.height) {
        scheduler.Finish(); // the old pictures may still be read
        const auto transfer =
            vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst;
        back = {};
        generated = {};
        Create(back, vk::Format::eR8G8B8A8Unorm, window.width, window.height,
               vk::ImageUsageFlagBits::eSampled | transfer);
    }
    if (!queries) {
        queries = Check(instance.GetDevice().createQueryPoolUnique(
            {.queryType = vk::QueryType::eTimestamp, .queryCount = QuerySlots * 2}));
    }
    evaluated_serial = 0;
    announced = false;
    std::printf("Frame generation: %ux%u picture in %ux%u, depth and motion %ux%u, GPU memory "
                "in use before %llu MiB\n",
                picture.width, picture.height, window.width, window.height, inputs.width,
                inputs.height, static_cast<unsigned long long>(used >> 20));
    std::fflush(stdout);
    ready();
    return true;
}

std::optional<OrderFrameGen::Output> OrderFrameGen::Record(
    Scheduler& scheduler, const FrameGenInputs& inputs, vk::Image frame_image, u32 frame_width,
    u32 frame_height, vk::Extent2D window, const OrderHudlessFrame& hudless) {
    if (gave_up || !inputs.valid) {
        return std::nullopt;
    }
    const vk::Rect2D shown = Fit(frame_width, frame_height, {{0, 0}, window});
    const vk::Rect2D picture = Fit(inputs.picture_width, inputs.picture_height, shown);
    if (picture.extent.width < 64 || picture.extent.height < 64 ||
        !Prepare(scheduler, inputs, picture.extent, window)) {
        return std::nullopt;
    }

    const auto arrived = std::chrono::steady_clock::now();
    if (last_real.time_since_epoch().count()) {
        const double ms = std::chrono::duration<double, std::milli>(arrived - last_real).count();
        if (ms < 200.0) {
            intervals[interval_count++ % intervals.size()] = ms;
        }
    }
    last_real = arrived;

    const vk::Device device = instance.GetDevice();
    const u32 query = stamp_slot % QuerySlots;
    if (stamped[query]) {
        std::array<u64, 2> ticks{};
        if (device.getQueryPoolResults(*queries, query * 2, 2, sizeof(ticks), ticks.data(),
                                       sizeof(u64), vk::QueryResultFlagBits::e64) ==
            vk::Result::eSuccess) {
            static const float period =
                instance.GetPhysicalDevice().getProperties().limits.timestampPeriod;
            gpu_ms += double(ticks[1] - ticks[0]) * period / 1e6;
            ++gpu_samples;
        }
    }
    ++stamp_slot;

    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();
    using Layout = vk::ImageLayout;
    const vk::Image back_image = back.image;
    const u32 count = Wanted();
    Output output{.back = back_image, .count = 0};
    for (u32 i = 0; i < count; ++i) {
        output.generated[i] = generated[i].image;
        Barriers(cmdbuf, std::array{Barrier(output.generated[i], Layout::eUndefined,
                                            Layout::eGeneral)});
    }
    Barriers(cmdbuf, std::array{
                         Barrier(back_image, Layout::eUndefined, Layout::eTransferDstOptimal),
                         Barrier(frame_image, Layout::eGeneral, Layout::eTransferSrcOptimal),
                     });
    cmdbuf.clearColorImage(back_image, Layout::eTransferDstOptimal,
                           vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}},
                           ColorRange);
    Barriers(cmdbuf, std::array{Barrier(back_image, Layout::eTransferDstOptimal,
                                        Layout::eTransferDstOptimal)});
    const vk::ImageSubresourceLayers layer{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    const vk::ImageBlit fit{
        .srcSubresource = layer,
        .srcOffsets = std::array{vk::Offset3D{},
                                 vk::Offset3D{s32(frame_width), s32(frame_height), 1}},
        .dstSubresource = layer,
        .dstOffsets =
            std::array{vk::Offset3D{shown.offset.x, shown.offset.y, 0},
                       vk::Offset3D{shown.offset.x + s32(shown.extent.width),
                                    shown.offset.y + s32(shown.extent.height), 1}},
    };
    cmdbuf.blitImage(frame_image, Layout::eTransferSrcOptimal, back_image,
                     Layout::eTransferDstOptimal, fit, vk::Filter::eLinear);
    Barriers(cmdbuf, std::array{
                         Barrier(back_image, Layout::eTransferDstOptimal, Layout::eGeneral),
                         Barrier(frame_image, Layout::eTransferSrcOptimal, Layout::eGeneral),
                     });
    // The same back buffer without the interface, composed the same way.
    const bool with_hudless =
        hudless.valid && hudless.width == frame_width && hudless.height == frame_height;
    if (with_hudless) {
        if (!back_hudless.image || back_hudless.width != window.width ||
            back_hudless.height != window.height) {
            if (back_hudless.image) {
                scheduler.DeferOperation([old = std::move(back_hudless)] {});
                back_hudless = {};
            }
            Create(back_hudless, vk::Format::eR8G8B8A8Unorm, window.width, window.height,
                   vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc |
                       vk::ImageUsageFlagBits::eTransferDst);
        }
        const vk::Image clean = back_hudless.image;
        Barriers(cmdbuf, std::array{
                             Barrier(clean, Layout::eUndefined, Layout::eTransferDstOptimal),
                             Barrier(hudless.image, Layout::eGeneral, Layout::eTransferSrcOptimal),
                         });
        cmdbuf.clearColorImage(clean, Layout::eTransferDstOptimal,
                               vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}},
                               ColorRange);
        Barriers(cmdbuf, std::array{Barrier(clean, Layout::eTransferDstOptimal,
                                            Layout::eTransferDstOptimal)});
        cmdbuf.blitImage(hudless.image, Layout::eTransferSrcOptimal, clean,
                         Layout::eTransferDstOptimal, fit, vk::Filter::eLinear);
        Barriers(cmdbuf, std::array{
                             Barrier(clean, Layout::eTransferDstOptimal, Layout::eGeneral),
                             Barrier(hudless.image, Layout::eTransferSrcOptimal, Layout::eGeneral),
                         });
        if (!hudless_said) {
            hudless_said = true;
            std::printf("Frame generation: with the picture without the interface\n");
            std::fflush(stdout);
        }
    }

    const auto described = [](const Picture& picture, vk::Image image) {
        return OrderUpscaleImage{static_cast<VkImage>(image),
                                 static_cast<VkImageView>(*picture.view),
                                 static_cast<VkFormat>(picture.format),
                                 picture.width,
                                 picture.height,
                                 static_cast<VkImageUsageFlags>(picture.usage),
                                 VK_IMAGE_LAYOUT_GENERAL};
    };
    const auto guide = [&](vk::Image image, vk::ImageView view, vk::Format format) {
        return OrderUpscaleImage{static_cast<VkImage>(image),
                                 static_cast<VkImageView>(view),
                                 static_cast<VkFormat>(format),
                                 inputs.width,
                                 inputs.height,
                                 VK_IMAGE_USAGE_SAMPLED_BIT,
                                 VK_IMAGE_LAYOUT_GENERAL};
    };
    const bool reset = inputs.reset || inputs.serial != evaluated_serial + 1;
    evaluated_serial = inputs.serial;
    OrderFgFrame frame{
        .command_buffer = static_cast<VkCommandBuffer>(cmdbuf),
        .color = described(back, back_image),
        .output = described(generated[0], output.generated[0]),
        .depth = guide(inputs.depth, inputs.depth_view, vk::Format::eR32Sfloat),
        .motion = guide(inputs.motion, inputs.motion_view, vk::Format::eR16G16Sfloat),
        .rect_x = u32(picture.offset.x),
        .rect_y = u32(picture.offset.y),
        .depth_inverted = inputs.depth_inverted ? 1u : 0u,
        .reset_history = reset ? 1u : 0u,
        .camera = inputs.camera,
        .multi_count = count,
    };
    if (with_hudless) {
        frame.hudless = described(back_hudless, back_hudless.image);
    }
    char error[256]{};
    cmdbuf.resetQueryPool(*queries, query * 2, 2);
    cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, *queries, query * 2);
    auto status = ORDER_UPSCALE_OK;
    for (u32 i = 0; i < count && status == ORDER_UPSCALE_OK; ++i) {
        frame.output = described(generated[i], output.generated[i]);
        frame.multi_index = i + 1;
        status = provider->fg_dispatch(context, &frame, error, sizeof(error));
        Scheduler::RecordFullBarrier(cmdbuf);
    }
    cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, *queries, query * 2 + 1);
    stamped[query] = true;
    Scheduler::RecordFullBarrier(cmdbuf);
    if (status != ORDER_UPSCALE_OK) {
        std::printf("Frame generation: %s\n", error);
        if (limit.StepDown(count)) {
            std::printf("Frame generation: %ux failed, 2x from here\n", count + 1);
            restart = true;
        } else {
            broken = true;
        }
        std::fflush(stdout);
        return output;
    }
    limit.Dispatched();
    output.count = reset ? 0 : count;
    dumped_hudless = with_hudless;
    if (reset) {
        ++resets;
    } else if (!announced) {
        announced = true;
        std::printf("Frame generation: first generated frame (depth inverted %u, near %g, far %g, "
                    "vertical fov %g, aspect %g)\n",
                    frame.depth_inverted, inputs.camera.near_plane, inputs.camera.far_plane,
                    inputs.camera.vertical_fov * 57.29578f, inputs.camera.aspect);
        std::fflush(stdout);
    }
    Dump(scheduler, cmdbuf, inputs, !reset);
    return output;
}

// ORDER1886_FG_DUMP=<dir>: the file <dir>/trigger writes, as raw RGBA8, one back buffer, the
// next one and the frames generated between them, with the second one's motion (RG16F, pixels) and
// depth (R32F).
void OrderFrameGen::Dump(Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                         const FrameGenInputs& inputs, bool has_generated) {
    const char* directory = DumpDirectory();
    if (!directory) {
        return;
    }
    if (!dump_stage) {
        const std::string trigger = std::string{directory} + "/trigger";
        if (std::remove(trigger.c_str()) != 0) {
            return;
        }
        dump_stage = 1;
        ++dump_index;
    } else {
        dump_stage = has_generated ? 2 : 1;
    }
    const auto write = [&](vk::Image image, const char* name, u32 width, u32 height) {
        char path[512];
        std::snprintf(path, sizeof(path), "%s/%03u_%s_%ux%u.raw", directory, dump_index, name,
                      width, height);
        DumpOrderImage(instance, scheduler, cmdbuf, image, vk::ImageLayout::eGeneral, width,
                       height, 4, path);
    };
    if (dump_stage == 1) {
        write(back.image, "previous", back.width, back.height);
    } else {
        for (u32 i = 0; i + 1 < multiplier; ++i) {
            char name[16];
            std::snprintf(name, sizeof(name), i ? "generated%u" : "generated", i + 1);
            write(generated[i].image, name, back.width, back.height);
        }
        write(back.image, "current", back.width, back.height);
        if (dumped_hudless) {
            write(back_hudless.image, "hudless", back_hudless.width, back_hudless.height);
        }
        write(inputs.motion, "motion", inputs.width, inputs.height);
        write(inputs.depth, "depth", inputs.width, inputs.height);
        dump_stage = 0;
    }
}

void OrderFrameGen::Pace(std::chrono::steady_clock::time_point first_at, u32 shown, u32 count) {
    const u32 known = std::min<u32>(interval_count, u32(intervals.size()));
    delay_ms = 0.0;
    if (known) {
        auto sorted = intervals;
        std::sort(sorted.begin(), sorted.begin() + known);
        delay_ms = std::min(sorted[known / 2], 50.0) / (count + 1);
    }
    // From the first one's present, so that the waits do not drift.
    const auto deadline =
        first_at + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                       std::chrono::duration<double, std::milli>(delay_ms * shown));
    SleepUntil(deadline);
    late_ms = std::max(late_ms, std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - deadline)
                                    .count());
}

void OrderFrameGen::Presented(bool was_generated) {
    (was_generated ? generated_presents : real_presents) += 1;
    const auto now = std::chrono::steady_clock::now();
    if (!window_start.time_since_epoch().count()) {
        window_start = now;
    }
    const double seconds = std::chrono::duration<double>(now - window_start).count();
    if (seconds < 5.0) {
        return;
    }
    const double used = instance.CanReportMemoryUsage()
                            ? double(instance.GetDeviceMemoryUsage() >> 20)
                            : 0.0;
    std::printf("Frame generation: real %.1f fps, presented %.1f fps (%u real, %u generated, %u "
                "resets), GPU %.2f ms, delay %.1f ms (late up to %.2f ms), GPU memory %.0f MiB\n",
                real_presents / seconds, (real_presents + generated_presents) / seconds,
                real_presents, generated_presents, resets,
                gpu_samples ? gpu_ms / gpu_samples : 0.0, delay_ms, late_ms, used);
    std::fflush(stdout);
    window_start = now;
    real_presents = generated_presents = resets = gpu_samples = 0;
    gpu_ms = late_ms = 0.0;
}

} // namespace Vulkan
