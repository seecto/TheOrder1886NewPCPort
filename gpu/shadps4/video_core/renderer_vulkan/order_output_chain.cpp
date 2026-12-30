// SPDX-License-Identifier: GPL-2.0-or-later
// See order_output_chain.h.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "ps4_settings.h"
#include "video_core/renderer_vulkan/order_output_chain.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_order_resolve.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

namespace {

// Shader hashes of the retail title (docs/order1886-frame-map.md).
constexpr u64 UiVs = 0x94720a3237573b18ull;
constexpr u64 MotionBlurOffPs = 0x6b8cac42;
constexpr u64 DofOffPs = 0x5afa3235; // also copies bloom targets
// Depth of field "off" in play: the fog blur composite, which fetches the scene and its depth at
// FragCoord.
constexpr u64 FogCompositePs = 0x4bb962d1;
// Captured paired passes. Keep the
// original half-size gather at render resolution. The final composite, like fog,
// fetches the sharp scene and depth by pixel and samples the blurred layers by UV.
constexpr u64 FocusGatherPs = 0x34169052;
constexpr u64 FocusCompositePs = 0x7f67f529;

bool ExperimentalFocus() {
    static const bool enabled = [] {
        const char* value = std::getenv("ORDER1886_SR_DOF");
        return value && value[0] == '1' && !value[1];
    }();
    return enabled;
}
constexpr u64 TonemapPs = 0x1a6ae939;
constexpr u64 TonemapAltPs = 0x4403da37;
constexpr u64 FxaaPs = 0x2b1826e7;
constexpr u64 DisplayPs = 0xa41511a2;

/// Passes that measure the picture and keep reading the render-size images: luminance, bloom and
/// the depth of field downsample.
bool ReadsRenderSize(u64 hash) {
    return hash == 0xaf9a3732 || hash == 0xc02c15fc || hash == 0x0d7b3891 ||
           hash == 0x15ce7c20 || (hash == FocusGatherPs && ExperimentalFocus());
}

constexpr vk::ImageSubresourceRange ColorRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};

} // namespace

TemporalUpscaler::TemporalUpscaler(const Instance& instance_, Scheduler& scheduler_,
                                   VideoCore::TextureCache& texture_cache_, Runtime& runtime_,
                                   CameraMotion&, SceneTargets&)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_},
      runtime{runtime_} {}

bool TemporalUpscaler::Enabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("ORDER1886_DLSS_OUTPUT");
        return env && env[0] &&
               Ps4Settings::Get().requested_upscaler == Ps4Settings::UpscalerDlss;
    }();
    return enabled;
}

float TemporalUpscaler::SceneMipBias() const {
    static const bool wanted = [] {
        const char* env = std::getenv("ORDER1886_SR_MIP_BIAS");
        return env && env[0] == '1';
    }();
    if (!wanted || !Enabled() || !width || output_width <= width) {
        return 0.0f;
    }
    return std::log2(static_cast<float>(width) / static_cast<float>(output_width));
}

void TemporalUpscaler::FullBarrier() {
    scheduler.EndRendering();
    scheduler.Record([](vk::CommandBuffer cmdbuf) { Scheduler::RecordFullBarrier(cmdbuf); });
}

void TemporalUpscaler::Retire(Surface&& surface) {
    if (surface.image) {
        scheduler.DeferOperation([old = std::move(surface)] {});
    }
}

void TemporalUpscaler::Create(Surface& surface, vk::Format format, u32 w, u32 h, bool depth,
                              vk::ImageAspectFlags aspect) {
    Retire(std::move(surface));
    surface = Surface{};
    surface.image = VideoCore::UniqueImage(instance.GetDevice(), instance.GetAllocator());
    surface.image.Create(vk::ImageCreateInfo{
        .flags = depth ? vk::ImageCreateFlags{}
                       : vk::ImageCreateFlagBits::eMutableFormat |
                             vk::ImageCreateFlagBits::eExtendedUsage,
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {w, h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = depth ? vk::ImageUsageFlagBits::eDepthStencilAttachment |
                             vk::ImageUsageFlagBits::eSampled |
                             vk::ImageUsageFlagBits::eTransferDst
                       : vk::ImageUsageFlagBits::eColorAttachment |
                             vk::ImageUsageFlagBits::eSampled |
                             vk::ImageUsageFlagBits::eTransferSrc |
                             vk::ImageUsageFlagBits::eTransferDst,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    surface.format = format;
    surface.width = w;
    surface.height = h;
    // The images stay in General; only a display buffer moves, for the presenter. Depth and
    // display buffers start black.
    scheduler.EndRendering();
    scheduler.Record([image = vk::Image(surface.image), depth, aspect](vk::CommandBuffer cmdbuf) {
        const vk::ImageMemoryBarrier2 barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = image,
            .subresourceRange = {aspect, 0, 1, 0, 1},
        };
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
        if (!depth) {
            cmdbuf.clearColorImage(image, vk::ImageLayout::eGeneral,
                                   vk::ClearColorValue{std::array{0.0f, 0.0f, 0.0f, 1.0f}},
                                   ColorRange);
            Scheduler::RecordFullBarrier(cmdbuf);
        }
    });
}

vk::ImageView TemporalUpscaler::View(Surface& surface, vk::Format format,
                                     vk::ComponentMapping mapping, vk::ImageAspectFlags aspect) {
    for (const auto& entry : surface.views) {
        if (entry.format == format && entry.mapping == mapping) {
            return *entry.view;
        }
    }
    const bool depth = !(aspect & vk::ImageAspectFlagBits::eColor);
    const vk::ImageViewUsageCreateInfo usage{
        .usage = depth ? vk::ImageUsageFlagBits::eDepthStencilAttachment |
                             vk::ImageUsageFlagBits::eSampled
                       : vk::ImageUsageFlagBits::eSampled |
                             vk::ImageUsageFlagBits::eColorAttachment,
    };
    auto view = Check(instance.GetDevice().createImageViewUnique({
        .pNext = &usage,
        .image = vk::Image(surface.image),
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .components = mapping,
        .subresourceRange = {aspect, 0, 1, 0, 1},
    }));
    const vk::ImageView handle = *view;
    surface.views.push_back({format, mapping, std::move(view)});
    return handle;
}

TemporalUpscaler::Standin* TemporalUpscaler::Ensure(std::unordered_map<u64, Standin>& entries,
                                                    VideoCore::ImageId id, bool depth) {
    const auto& image = texture_cache.GetImage(id);
    const u32 w = static_cast<u32>((u64(image.info.size.width) * output_width + width / 2) / width);
    const u32 h =
        static_cast<u32>((u64(image.info.size.height) * output_height + height / 2) / height);
    auto& entry = entries[image.image_uid];
    entry.id = id;
    if (!entry.surface.image || entry.surface.format != image.info.pixel_format ||
        entry.surface.width != w || entry.surface.height != h) {
        Create(entry.surface, image.info.pixel_format, w, h, depth, image.aspect_mask);
        entry.epoch = 0;
    }
    return &entry;
}

const TemporalUpscaler::Standin* TemporalUpscaler::Live(VideoCore::ImageId id, u64* uid) const {
    if (!armed || !id) {
        return nullptr;
    }
    const u64 image_uid = texture_cache.GetImage(id).image_uid;
    const auto it = colors.find(image_uid);
    if (it == colors.end() || it->second.epoch != epoch) {
        return nullptr;
    }
    if (uid) {
        *uid = image_uid;
    }
    return &it->second;
}

bool TemporalUpscaler::DepthFits(VideoCore::ImageId depth) {
    if (!depth) {
        return false;
    }
    const auto& info = texture_cache.GetImage(depth).info;
    return info.props.is_depth && info.num_samples == 1 && info.size.width == width &&
           info.size.height == height;
}

TemporalUpscaler::Role TemporalUpscaler::Classify(u64 vs_hash, u64 ps_hash,
                                                  std::span<const VideoCore::ImageId> targets,
                                                  VideoCore::ImageId depth) {
    if (targets.size() != 1) {
        return Role::None;
    }
    const auto& image = texture_cache.GetImage(targets[0]);
    const auto& info = image.info;
    if (FrameCapture::IsDisplayBuffer(info.guest_address)) {
        const bool display = ps_hash == DisplayPs ||
                             (displayed && info.guest_address == display_address);
        return display && !depth ? Role::Display : Role::None;
    }
    if (depth && !DepthFits(depth)) {
        return Role::None;
    }
    const bool render_size = info.size.width == width && info.size.height == height;
    const bool hdr = info.pixel_format == vk::Format::eR16G16B16A16Sfloat;
    if (render_size && hdr && ps_hash == MotionBlurOffPs) {
        return Role::Blur;
    }
    if (render_size && hdr && ps_hash == DofOffPs) {
        return Role::Dof;
    }
    // Its sharp input is the blur pass's output, which only then is at output size.
    if (render_size && hdr && after_blur &&
        (ps_hash == FogCompositePs ||
         (ps_hash == FocusCompositePs && ExperimentalFocus() && !focus_refused))) {
        return Role::Composite;
    }
    if (render_size && (ps_hash == TonemapPs || ps_hash == TonemapAltPs)) {
        return Role::Tonemap;
    }
    if (render_size && ps_hash == FxaaPs) {
        return Role::Fxaa;
    }
    if (image.image_uid == fxaa_uid || (vs_hash == UiVs && image.image_uid == tonemap_uid)) {
        return Role::Hud;
    }
    // Forward draws into the resolve's output, before anything copies it.
    if (image.image_uid == output_uid && !after_blur) {
        return Role::Scene;
    }
    return Role::None;
}

void TemporalUpscaler::Invalidate(VAddr address) {
    std::scoped_lock lock{display_mutex};
    if (const auto it = displays.find(address); it != displays.end()) {
        it->second.valid = false;
    }
}

void TemporalUpscaler::Disarm() {
    WriteBack(0);
    armed = displayed = false;
    role = Role::None;
    write_uid = last_write = 0;
}

void TemporalUpscaler::Break(const char* what, u64 shader) {
    if (logged.insert(shader).second) {
        std::printf("Upscaler: output chain broken, shader %#llx %s a chain image; render-size "
                    "images for such frames\n",
                    static_cast<unsigned long long>(shader), what);
        std::fflush(stdout);
    }
    ++broken_frames; // once per frame: a disarmed chain reads and writes nothing
    ++broken_recent;
    Disarm();
}

bool TemporalUpscaler::FocusCompositeDraw() const {
    return armed && role == Role::Composite && hash == FocusCompositePs;
}

void TemporalUpscaler::CheckFocusFetch(u32 binding, bool redirected, u32 w, u32 h) {
    // Images 1 and 2 (the scene and its depth) are fetched at the output pixel.
    if (focus_refused || redirected || (binding != 1 && binding != 2) ||
        (w >= output_width && h >= output_height)) {
        return;
    }
    // This draw is already bound. From the next one the pass is unknown again, which ends the
    // chain for its frame as before the experiment.
    focus_refused = true;
    std::printf("Upscaler: experimental focus composite refused for this run, fetched image %u is "
                "%ux%u, below the %ux%u output\n",
                binding, w, h, output_width, output_height);
    std::fflush(stdout);
}

void TemporalUpscaler::OnDraw(u64 vs_hash, u64 ps_hash, std::span<const VideoCore::ImageId> targets,
                              VideoCore::ImageId depth) {
    hash = ps_hash;
    bool display_target = false;
    for (const auto id : targets) {
        const VAddr address = texture_cache.GetImage(id).info.guest_address;
        if (!FrameCapture::IsDisplayBuffer(address)) {
            continue;
        }
        display_target = true;
        if (ps_hash == DisplayPs && !(displayed && address == display_address)) {
            skipped |= !resolved;
            resolved = false;
        }
    }
    const auto invalidate = [&] {
        if (display_target) {
            for (const auto id : targets) {
                Invalidate(texture_cache.GetImage(id).info.guest_address);
            }
        }
    };
    if (!armed) {
        invalidate();
        return;
    }
    role = Classify(vs_hash, ps_hash, targets, depth);
    if (displayed && role != Role::Display) {
        Disarm(); // the frame is on the display buffer
        invalidate();
        return;
    }
    u64 write = 0;
    if (role == Role::Display) {
        write = texture_cache.GetImage(targets[0]).info.guest_address;
    } else if (role != Role::None) {
        write = texture_cache.GetImage(targets.empty() ? depth : targets[0]).image_uid;
    }
    write_uid = role == Role::Display ? 0 : write;
    // Depth-only draws stay on the guest's depth: offscreen UI passes share it with the HUD. A
    // draw left on it outdates the output-size copy.
    if (role == Role::None && depth) {
        if (const auto it = depths.find(texture_cache.GetImage(depth).image_uid);
            it != depths.end()) {
            it->second.epoch = 0;
        }
    }
    WriteBack(write_uid);
    if (role == Role::None) {
        invalidate();
        for (const auto id : targets) {
            if (Live(id)) {
                Break("writes", ps_hash);
                return;
            }
        }
    }
    after_blur |= role == Role::Blur;
    // A change of target: what was written before is read or written again from here on.
    if (write && write != last_write) {
        FullBarrier();
    }
    last_write = write;
}

void TemporalUpscaler::OnDispatch(u64 cs_hash) {
    if (!armed) {
        return;
    }
    if (displayed || IsOrderTemporalResolve(cs_hash)) {
        Disarm();
        return;
    }
    role = Role::None;
    hash = cs_hash;
    write_uid = last_write = 0;
    WriteBack(0);
}

void TemporalUpscaler::WriteBack(u64 keep) {
    bool kept = false;
    for (const u64 uid : dirty) {
        if (uid == keep) {
            kept = true;
            continue;
        }
        const auto it = colors.find(uid);
        if (it == colors.end()) {
            continue;
        }
        auto* image = texture_cache.TryGetImage(it->second.id, uid);
        if (!image) {
            continue;
        }
        if (image->backing->num_samples != 1 ||
            !(image->usage_flags & vk::ImageUsageFlagBits::eTransferDst)) {
            if (logged.insert(image->info.guest_address).second) {
                std::printf("Upscaler: chain image %#llx cannot be written back\n",
                            static_cast<unsigned long long>(image->info.guest_address));
            }
            continue;
        }
        const Surface& surface = it->second.surface;
        scheduler.EndRendering();
        runtime.FlushBarriers(); // one barrier per image and call
        runtime.Transit(image, vk::ImageLayout::eTransferDstOptimal,
                        vk::PipelineStageFlagBits2::eBlit, vk::AccessFlagBits2::eTransferWrite);
        runtime.FlushBarriers();
        // The display pass reads A2B10G10R10 texels as BGRA8: filtering them would mix channels.
        const auto filter = surface.format == vk::Format::eA2B10G10R10UnormPack32 ||
                                    surface.format == vk::Format::eA2R10G10B10UnormPack32
                                ? vk::Filter::eNearest
                                : vk::Filter::eLinear;
        const vk::Offset3D from{static_cast<s32>(surface.width), static_cast<s32>(surface.height),
                                1};
        const vk::Offset3D to{static_cast<s32>(image->info.size.width),
                              static_cast<s32>(image->info.size.height), 1};
        scheduler.Record([source = vk::Image(surface.image), target = image->GetImage(), from, to,
                          filter](vk::CommandBuffer cmdbuf) {
            Scheduler::RecordFullBarrier(cmdbuf);
            const vk::ImageSubresourceLayers layer{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
            const vk::ImageBlit region{
                .srcSubresource = layer,
                .srcOffsets = std::array{vk::Offset3D{}, from},
                .dstSubresource = layer,
                .dstOffsets = std::array{vk::Offset3D{}, to},
            };
            cmdbuf.blitImage(source, vk::ImageLayout::eGeneral, target,
                             vk::ImageLayout::eTransferDstOptimal, region, filter);
        });
        last_write = 0;
    }
    dirty.clear();
    if (kept) {
        dirty.push_back(keep);
    }
}

bool TemporalUpscaler::RedirectColor(VideoCore::ImageId color,
                                     const VideoCore::ImageViewInfo& view_info, Target& target) {
    if (!armed || role == Role::None) {
        return false;
    }
    if (role == Role::Display) {
        const auto& image = texture_cache.GetImage(color);
        const VAddr address = image.info.guest_address;
        std::scoped_lock lock{display_mutex};
        auto& display = displays[address];
        const u32 w =
            static_cast<u32>((u64(image.info.size.width) * output_width + width / 2) / width);
        const u32 h =
            static_cast<u32>((u64(image.info.size.height) * output_height + height / 2) / height);
        if (!display.surface.image || display.surface.format != image.info.pixel_format ||
            display.surface.width != w || display.surface.height != h) {
            Create(display.surface, image.info.pixel_format, w, h, false,
                   vk::ImageAspectFlagBits::eColor);
            display.layout = vk::ImageLayout::eGeneral;
            std::printf("Upscaler: display buffer %#llx composed at %ux%u\n",
                        static_cast<unsigned long long>(address), w, h);
            std::fflush(stdout);
        }
        if (display.layout != vk::ImageLayout::eGeneral) {
            // The presenter read it. Contents stay: the pass may not cover the bars.
            scheduler.EndRendering();
            scheduler.Record([image = vk::Image(display.surface.image),
                              layout = display.layout](vk::CommandBuffer cmdbuf) {
                const vk::ImageMemoryBarrier2 barrier{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                    .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                                     vk::AccessFlagBits2::eColorAttachmentWrite,
                    .oldLayout = layout,
                    .newLayout = vk::ImageLayout::eGeneral,
                    .image = image,
                    .subresourceRange = ColorRange,
                };
                cmdbuf.pipelineBarrier2(
                    {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
            });
            display.layout = vk::ImageLayout::eGeneral;
        }
        display.valid = true;
        displayed = true;
        display_address = address;
        target = {View(display.surface, view_info.format, {}, vk::ImageAspectFlagBits::eColor),
                  vk::ImageLayout::eGeneral, w, h};
        return true;
    }
    auto* entry = Ensure(colors, color, false);
    const u64 uid = texture_cache.GetImage(color).image_uid;
    entry->epoch = epoch;
    if (std::ranges::find(dirty, uid) == dirty.end()) {
        dirty.push_back(uid);
    }
    if (role == Role::Composite && hash == FocusCompositePs) {
        static std::once_flag announced;
        std::call_once(announced, [&] {
            std::printf("Upscaler: experimental focus composite target %ux%u -> %ux%u\n",
                        width, height, entry->surface.width, entry->surface.height);
            std::fflush(stdout);
        });
    }
    if (role == Role::Tonemap) {
        tonemap_uid = uid;
    } else if (role == Role::Fxaa) {
        fxaa_uid = uid;
    }
    target = {View(entry->surface, view_info.format, {}, vk::ImageAspectFlagBits::eColor),
              vk::ImageLayout::eGeneral, entry->surface.width, entry->surface.height};
    return true;
}

TemporalUpscaler::Standin& TemporalUpscaler::DepthCopy(VideoCore::ImageId depth) {
    auto* entry = Ensure(depths, depth, true);
    auto& image = texture_cache.GetImage(depth);
    const vk::ImageAspectFlags aspect = image.aspect_mask;
    if (entry->epoch != epoch) {
        // First use in this frame, or the guest's depth was drawn since: copy it, nearest.
        entry->epoch = epoch;
        scheduler.EndRendering();
        runtime.FlushBarriers(); // one barrier per image and call
        runtime.Transit(&image, vk::ImageLayout::eTransferSrcOptimal,
                        vk::PipelineStageFlagBits2::eBlit, vk::AccessFlagBits2::eTransferRead);
        runtime.FlushBarriers();
        const vk::Offset3D from{static_cast<s32>(width), static_cast<s32>(height), 1};
        const vk::Offset3D to{static_cast<s32>(entry->surface.width),
                              static_cast<s32>(entry->surface.height), 1};
        scheduler.Record([source = image.GetImage(), copy = vk::Image(entry->surface.image), from,
                          to, aspect](vk::CommandBuffer cmdbuf) {
            Scheduler::RecordFullBarrier(cmdbuf);
            const vk::ImageSubresourceLayers layer{aspect, 0, 0, 1};
            const vk::ImageBlit region{
                .srcSubresource = layer,
                .srcOffsets = std::array{vk::Offset3D{}, from},
                .dstSubresource = layer,
                .dstOffsets = std::array{vk::Offset3D{}, to},
            };
            cmdbuf.blitImage(source, vk::ImageLayout::eTransferSrcOptimal, copy,
                             vk::ImageLayout::eGeneral, region, vk::Filter::eNearest);
            Scheduler::RecordFullBarrier(cmdbuf);
        });
        // Back to the layout the draw's descriptors name if it also samples this depth.
        runtime.Transit(&image, vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead);
        runtime.FlushBarriers();
    }
    return *entry;
}

bool TemporalUpscaler::RedirectDepth(VideoCore::ImageId depth, Target& target) {
    if (!armed || role == Role::None || role == Role::Display || !DepthFits(depth)) {
        return false;
    }
    Surface& surface = DepthCopy(depth).surface;
    const vk::ImageAspectFlags aspect = texture_cache.GetImage(depth).aspect_mask;
    target = {View(surface, surface.format, {}, aspect), vk::ImageLayout::eGeneral, surface.width,
              surface.height};
    return true;
}

bool TemporalUpscaler::RedirectSampled(VideoCore::ImageId image,
                                       const VideoCore::ImageViewInfo& info, vk::ImageView& view,
                                       vk::ImageLayout& layout) {
    if (NativeFragCoord() && !info.is_storage && DepthFits(image)) {
        Surface& surface = DepthCopy(image).surface;
        view = View(surface, surface.format, info.mapping, vk::ImageAspectFlagBits::eDepth);
        layout = vk::ImageLayout::eGeneral;
        return true;
    }
    u64 uid = 0;
    if (!Live(image, &uid) || uid == write_uid) {
        return false;
    }
    if (role != Role::None && !info.is_storage) {
        view = View(colors.at(uid).surface, info.format, info.mapping,
                    vk::ImageAspectFlagBits::eColor);
        layout = vk::ImageLayout::eGeneral;
        return true;
    }
    if (!info.is_storage && ReadsRenderSize(hash)) {
        return false; // written back before this pass
    }
    Break(info.is_storage ? "writes" : "reads", hash);
    return false;
}

bool TemporalUpscaler::RedirectsSampled(VideoCore::ImageId image) {
    return Live(image) != nullptr || (NativeFragCoord() && DepthFits(image));
}

std::optional<TemporalUpscaler::Standing> TemporalUpscaler::StandIn(VideoCore::ImageId id) const {
    const Standin* entry = Live(id);
    if (!entry) {
        return std::nullopt;
    }
    return Standing{vk::Image(entry->surface.image), entry->surface.format, entry->surface.width,
                    entry->surface.height};
}

vk::Image TemporalUpscaler::ArmResolve(VideoCore::ImageId output, u32 w, u32 h, u32 ow, u32 oh) {
    if (w != width || h != height || ow != output_width || oh != output_height) {
        scheduler.Finish();
        std::scoped_lock lock{display_mutex};
        displays.clear();
        colors.clear();
        depths.clear();
        width = w;
        height = h;
        output_width = ow;
        output_height = oh;
        std::printf("Upscaler: output chain %ux%u -> %ux%u%s\n", w, h, ow, oh,
                    ExperimentalFocus() ? ", experimental depth of field" : "");
        std::fflush(stdout);
    }
    if (++resolved_frames % BrokenReportFrames == 0) {
        std::printf("Upscaler: output chain broke in %u of the last %llu resolved frames (%llu of "
                    "%llu in this run)\n",
                    broken_recent, static_cast<unsigned long long>(BrokenReportFrames),
                    static_cast<unsigned long long>(broken_frames),
                    static_cast<unsigned long long>(resolved_frames));
        std::fflush(stdout);
        broken_recent = 0;
    }
    // Stand-ins of guest images the cache has since dropped.
    for (auto* entries : {&colors, &depths}) {
        for (auto it = entries->begin(); it != entries->end();) {
            if (texture_cache.TryGetImage(it->second.id, it->first)) {
                ++it;
                continue;
            }
            Retire(std::move(it->second.surface));
            it = entries->erase(it);
        }
    }
    ++epoch;
    armed = resolved = true;
    after_blur = displayed = false;
    role = Role::None;
    write_uid = last_write = tonemap_uid = fxaa_uid = 0;
    dirty.clear();
    auto* entry = Ensure(colors, output, false);
    entry->epoch = epoch;
    output_uid = texture_cache.GetImage(output).image_uid;
    return vk::Image(entry->surface.image);
}

bool TemporalUpscaler::DisplayOverride(VAddr address, Display& display) {
    std::scoped_lock lock{display_mutex};
    const auto it = displays.find(address);
    if (it == displays.end() || !it->second.valid) {
        return false;
    }
    auto& entry = it->second;
    display = {vk::Image(entry.surface.image), entry.surface.format, entry.surface.width,
               entry.surface.height, entry.layout};
    entry.layout = vk::ImageLayout::eShaderReadOnlyOptimal;
    return true;
}

} // namespace Vulkan
