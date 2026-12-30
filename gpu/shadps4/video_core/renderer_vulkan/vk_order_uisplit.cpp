// SPDX-License-Identifier: GPL-2.0-or-later
// See vk_order_uisplit.h.

#include <array>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <utility>

#include "ps4_settings.h"
#include "video_core/host_shaders/order_uicompose_comp.h"
#include "video_core/host_shaders/order_uimask_comp.h"
#include "video_core/renderer_vulkan/order_output_chain.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_order_uisplit.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/texture_cache.h"

#include <vulkan/vulkan_format_traits.hpp> // after vk_common.h, which configures vulkan.hpp

namespace Vulkan {

namespace {

constexpr vk::ImageSubresourceRange ColorRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};

/// order_uicompose.comp's push constants.
struct ComposeConstants {
    std::array<float, 4> picture;
    u32 layered;
};

/// The picture before the interface. GPU command thread only.
struct Scene {
    std::optional<VideoCore::UniqueImage> image;
    vk::Format format{}; ///< the bytes of the copy, as the display pass reads them
    vk::Format source{}; ///< of the image it was copied from
    u32 width = 0, height = 0;
    bool fresh = false;        ///< copied since the last flip
    VideoCore::ImageId target; ///< what it was copied from, the HUD's canvas
    u64 target_uid = 0;
    bool said = false;
};

Scene& State() {
    static Scene scene;
    return scene;
}

/// The same bytes with no sRGB curve: blits between these formats only reorder channels.
vk::Format Plain(vk::Format format) {
    switch (format) {
    case vk::Format::eR8G8B8A8Srgb:
        return vk::Format::eR8G8B8A8Unorm;
    case vk::Format::eB8G8R8A8Srgb:
        return vk::Format::eB8G8R8A8Unorm;
    case vk::Format::eA8B8G8R8SrgbPack32:
        return vk::Format::eA8B8G8R8UnormPack32;
    // The game's 10 bit canvas holds 8 bit texels, which the display pass reads as BGRA8
    // (order_output_chain.cpp).
    case vk::Format::eA2B10G10R10UnormPack32:
    case vk::Format::eA2R10G10B10UnormPack32:
        return vk::Format::eB8G8R8A8Unorm;
    default:
        return format;
    }
}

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

template <size_t N>
void Barriers(vk::CommandBuffer cmdbuf, const std::array<vk::ImageMemoryBarrier2, N>& barriers) {
    cmdbuf.pipelineBarrier2(
        {.imageMemoryBarrierCount = u32(N), .pImageMemoryBarriers = barriers.data()});
}

} // namespace

void OrderComputePass::Create(vk::Device device, std::span<const vk::DescriptorType> bindings,
                              u32 push_size, std::span<const u32> code) {
    types.assign(bindings.begin(), bindings.end());
    std::vector<vk::DescriptorSetLayoutBinding> layout_bindings;
    for (const auto type : types) {
        layout_bindings.push_back(
            {u32(layout_bindings.size()), type, 1, vk::ShaderStageFlagBits::eCompute});
    }
    set_layout = Check(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = u32(layout_bindings.size()),
        .pBindings = layout_bindings.data(),
    }));
    const vk::PushConstantRange range{vk::ShaderStageFlagBits::eCompute, 0, push_size};
    layout = Check(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*set_layout,
        .pushConstantRangeCount = push_size ? 1u : 0u,
        .pPushConstantRanges = push_size ? &range : nullptr,
    }));
    const auto module = CompileSPV(code, device);
    pipeline = Check(device.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = module,
                          .pName = "main"},
                .layout = *layout,
            }));
    device.destroyShaderModule(module);
}

void OrderComputePass::Dispatch(vk::CommandBuffer cmdbuf,
                                std::span<const vk::DescriptorImageInfo> images, const void* push,
                                u32 push_size, u32 width, u32 height) const {
    std::vector<vk::WriteDescriptorSet> writes;
    for (u32 i = 0; i < types.size() && i < images.size(); ++i) {
        writes.push_back(vk::WriteDescriptorSet{
            .dstBinding = i,
            .descriptorCount = 1,
            .descriptorType = types[i],
            .pImageInfo = &images[i],
        });
    }
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *layout, 0, writes);
    if (push_size) {
        cmdbuf.pushConstants(*layout, vk::ShaderStageFlagBits::eCompute, 0, push_size, push);
    }
    cmdbuf.dispatch((width + 7) / 8, (height + 7) / 8, 1);
}

void OrderUiCompose::Create(vk::Device device) {
    nearest = Check(device.createSamplerUnique({
        .magFilter = vk::Filter::eNearest,
        .minFilter = vk::Filter::eNearest,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
    }));
    using Type = vk::DescriptorType;
    const std::array types{Type::eSampledImage, Type::eSampledImage, Type::eCombinedImageSampler,
                           Type::eSampledImage, Type::eStorageImage};
    pass.Create(device, types, sizeof(ComposeConstants), ORDER_UICOMPOSE_COMP);
}

void OrderUiCompose::Record(vk::CommandBuffer cmdbuf, vk::ImageView bottom, vk::ImageView top,
                            vk::ImageView mask, vk::ImageView result,
                            const std::array<float, 4>& picture, vk::Extent2D size,
                            vk::ImageView under) const {
    const std::array<vk::DescriptorImageInfo, 5> images{{
        {{}, bottom, vk::ImageLayout::eGeneral},
        {{}, top, vk::ImageLayout::eGeneral},
        {*nearest, mask, vk::ImageLayout::eGeneral},
        {{}, under ? under : top, vk::ImageLayout::eGeneral},
        {{}, result, vk::ImageLayout::eGeneral},
    }};
    const ComposeConstants constants{picture, under ? 1u : 0u};
    pass.Dispatch(cmdbuf, images, &constants, sizeof(constants), size.width, size.height);
}

bool OrderUiSplitWanted() {
    static const bool forced = [] {
        const char* env = std::getenv("ORDER1886_UI_SPLIT");
        return env && env[0] == '1';
    }();
    const auto& settings = Ps4Settings::Get();
    return forced || (settings.frame_generation.load() != 0 && settings.fg_hudless.load()) ||
           (settings.frame_generation.load() == 0 && settings.frame_warp.load());
}

void CaptureOrderScene(Rasterizer& rasterizer, VideoCore::ImageId target) {
    auto& scene = State();
    auto& runtime = rasterizer.GetRuntime();
    auto& scheduler = runtime.GetScheduler();
    const auto& instance = runtime.GetInstance();
    if (!OrderUiSplitWanted()) {
        if (scene.image) {
            scheduler.DeferOperation([old = std::move(*scene.image)] {});
            scene.image.reset();
        }
        scene.fresh = false;
        return;
    }
    if (!target) {
        return;
    }
    auto& chain = rasterizer.GetUpscaler();
    const auto standin = chain.Enabled() ? chain.StandIn(target) : std::nullopt;
    auto& image = rasterizer.GetTextureCache().GetImage(target);
    const vk::Format source_format = standin ? standin->format : image.info.pixel_format;
    const vk::Format format = Plain(source_format);
    const u32 width = standin ? standin->width : image.info.size.width;
    const u32 height = standin ? standin->height : image.info.size.height;
    if (vk::blockSize(source_format) != 4 ||
        (!standin && (image.info.num_samples != 1 ||
                      !(image.usage_flags & vk::ImageUsageFlagBits::eTransferSrc) ||
                      !(image.usage_flags & vk::ImageUsageFlagBits::eSampled)))) {
        if (!scene.said) {
            scene.said = true;
            std::printf("UI split: the filter's target (%s %ux%u) cannot be copied\n",
                        vk::to_string(source_format).c_str(), width, height);
            std::fflush(stdout);
        }
        return;
    }
    if (!scene.image || scene.source != source_format || scene.width != width ||
        scene.height != height) {
        if (scene.image) {
            scheduler.DeferOperation([old = std::move(*scene.image)] {});
        }
        scene.image.emplace(instance.GetDevice(), instance.GetAllocator());
        scene.image->Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst |
                     vk::ImageUsageFlagBits::eSampled,
        });
        scene.format = format;
        scene.source = source_format;
        scene.width = width;
        scene.height = height;
        std::printf("UI split: picture before the interface %ux%u %s read as %s\n", width, height,
                    vk::to_string(source_format).c_str(), vk::to_string(format).c_str());
        std::fflush(stdout);
    }
    scheduler.EndRendering();
    if (!standin) {
        runtime.Transit(&image, vk::ImageLayout::eGeneral,
                        vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eTransferRead);
        runtime.FlushBarriers();
    }
    const vk::Image source = standin ? standin->image : image.GetImage();
    const vk::Image copy = *scene.image;
    scheduler.Record([source, copy, width, height](vk::CommandBuffer cmdbuf) {
        Scheduler::RecordFullBarrier(cmdbuf); // the filter's draw
        Barriers(cmdbuf, std::array{Move(copy, vk::ImageLayout::eUndefined,
                                         vk::ImageLayout::eGeneral)});
        const vk::ImageSubresourceLayers layer{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
        cmdbuf.copyImage(source, vk::ImageLayout::eGeneral, copy, vk::ImageLayout::eGeneral,
                         vk::ImageCopy{.srcSubresource = layer,
                                       .dstSubresource = layer,
                                       .extent = {width, height, 1}});
        Scheduler::RecordFullBarrier(cmdbuf);
    });
    scene.fresh = true;
    scene.target = target;
    scene.target_uid = image.image_uid;
}

OrderUiSplit::OrderUiSplit(const Instance& instance_, u32 frames_, vk::Format surface_format_)
    : instance{instance_}, slots(frames_), frames{frames_}, surface_format{surface_format_} {}

OrderUiSplit::~OrderUiSplit() = default;

void OrderUiSplit::Create(Picture& picture, vk::Format format, vk::Format view_format, u32 width,
                          u32 height, vk::ImageUsageFlags usage) {
    picture = {};
    picture.image = VideoCore::UniqueImage(instance.GetDevice(), instance.GetAllocator());
    picture.image.Create(vk::ImageCreateInfo{
        .flags = view_format != format ? vk::ImageCreateFlagBits::eMutableFormat
                                       : vk::ImageCreateFlags{},
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = usage,
    });
    // A picture only sampled is read as the presenter reads the display buffer: alpha one.
    const bool sampled_only =
        !(usage & (vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eStorage));
    picture.view = Check(instance.GetDevice().createImageViewUnique({
        .image = vk::Image(picture.image),
        .viewType = vk::ImageViewType::e2D,
        .format = view_format,
        .components = {vk::ComponentSwizzle::eIdentity, vk::ComponentSwizzle::eIdentity,
                       vk::ComponentSwizzle::eIdentity,
                       sampled_only ? vk::ComponentSwizzle::eOne
                                    : vk::ComponentSwizzle::eIdentity},
        .subresourceRange = ColorRange,
    }));
    picture.format = format;
    picture.width = width;
    picture.height = height;
}

void OrderUiSplit::CreatePasses() {
    const vk::Device device = instance.GetDevice();
    fsr_pass.Create(device, instance.GetAllocator(), frames);
    pp_pass.Create(device, surface_format);
    using Type = vk::DescriptorType;
    const std::array mask_types{Type::eSampledImage, Type::eSampledImage, Type::eStorageImage};
    mask_pass.Create(device, mask_types, 0, ORDER_UIMASK_COMP);
    compose.Create(device);
}

void OrderUiSplit::Release(Scheduler& scheduler) {
    for (auto* picture : {&display, &replayed}) {
        if (picture->view) {
            scheduler.DeferOperation([old = std::move(*picture)] {});
            *picture = {};
        }
    }
    for (auto& slot : slots) {
        if (slot.result.view) {
            scheduler.DeferOperation([old = std::move(slot)] {});
            slot = Slot{};
        }
    }
}

OrderHudlessFrame OrderUiSplit::Compose(Rasterizer& rasterizer, Scheduler& scheduler, u32 id,
                                        const Flip& flip) {
    auto& scene = State();
    const bool fresh = std::exchange(scene.fresh, false);
    if (!OrderUiSplitWanted()) {
        Release(scheduler);
        return {};
    }
    // No picture this flip (menus and movies draw no edge filter), or nothing this can match.
    if (!fresh || !scene.image || flip.hdr || flip.frame_format != surface_format ||
        id >= slots.size() || vk::blockSize(flip.display_format) != 4) {
        return {};
    }
    // The HUD's canvas as it is now.
    auto& chain = rasterizer.GetUpscaler();
    auto& runtime = rasterizer.GetRuntime();
    auto* const canvas =
        rasterizer.GetTextureCache().TryGetImage(scene.target, scene.target_uid);
    if (!canvas) {
        return {};
    }
    const auto standin = chain.Enabled() ? chain.StandIn(scene.target) : std::nullopt;
    const vk::Format format = standin ? standin->format : canvas->info.pixel_format;
    const u32 width = standin ? standin->width : canvas->info.size.width;
    const u32 height = standin ? standin->height : canvas->info.size.height;
    if (format != scene.source || width != scene.width || height != scene.height) {
        return {};
    }
    if (!created) {
        created = true;
        CreatePasses();
    }
    Slot& slot = slots[id];
    using Usage = vk::ImageUsageFlagBits;
    const auto fit = [&](Picture& picture, vk::Format picture_format, vk::Format view_format,
                         vk::Extent2D size, vk::ImageUsageFlags usage) {
        if (picture.view && picture.format == picture_format && picture.width == size.width &&
            picture.height == size.height) {
            return;
        }
        if (picture.view) {
            scheduler.DeferOperation([old = std::move(picture)] {});
            picture = {};
        }
        Create(picture, picture_format, view_format, size.width, size.height, usage);
    };
    const vk::Extent2D window = flip.window;
    fit(display, Plain(flip.display_format), flip.view_format, flip.display_size,
        Usage::eSampled | Usage::eTransferSrc | Usage::eTransferDst);
    fit(replayed, surface_format, surface_format, window,
        Usage::eColorAttachment | Usage::eSampled);
    fit(slot.mask, vk::Format::eR32Sfloat, vk::Format::eR32Sfloat, {scene.width, scene.height},
        Usage::eStorage | Usage::eSampled);
    fit(slot.result, vk::Format::eR8G8B8A8Unorm, vk::Format::eR8G8B8A8Unorm, window,
        Usage::eStorage | Usage::eSampled | Usage::eTransferSrc);

    scheduler.EndRendering();
    const vk::Device device = instance.GetDevice();
    const auto view_of = [&](vk::Image image) {
        const vk::ImageView view = Check(device.createImageView({
            .image = image,
            .viewType = vk::ImageViewType::e2D,
            .format = scene.format,
            .subresourceRange = ColorRange,
        }));
        scheduler.DeferOperation([device, view] { device.destroyImageView(view); });
        return view;
    };
    const vk::ImageView before_ui = view_of(vk::Image(*scene.image));
    vk::ImageView with_ui{};
    if (standin) {
        with_ui = view_of(standin->image);
    } else {
        VideoCore::ImageViewInfo info{};
        info.format = scene.format;
        with_ui = *canvas->FindView(info).image_view;
        runtime.Transit(canvas, vk::ImageLayout::eGeneral,
                        vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead);
        runtime.FlushBarriers();
    }

    // Where the game's picture is in the display buffer: letterboxed, its shape kept.
    float picture_width = 1.0f, picture_height = 1.0f;
    const double picture_shape = double(scene.width) / scene.height;
    const double display_shape = double(flip.display_size.width) / flip.display_size.height;
    if (picture_shape > display_shape) {
        picture_height = float(display_shape / picture_shape);
    } else {
        picture_width = float(picture_shape / display_shape);
    }
    const std::array<float, 4> picture{(1.0f - picture_width) / 2, (1.0f - picture_height) / 2,
                                       picture_width, picture_height};
    const auto edge = [](float at, u32 size) { return s32(at * size + 0.5f); };

    const vk::Image source = *scene.image;
    const vk::Image shown = display.image;
    const vk::Image clean = replayed.image;
    const vk::Image mask = slot.mask.image;
    const vk::Image result = slot.result.image;

    const auto cmdbuf = scheduler.CommandBuffer();
    Scheduler::RecordFullBarrier(cmdbuf); // the HUD's draws and the frame's passes

    // The copy, through the same steps as the display buffer.
    Barriers(cmdbuf, std::array{Move(shown, vk::ImageLayout::eUndefined,
                                     vk::ImageLayout::eTransferDstOptimal)});
    cmdbuf.clearColorImage(shown, vk::ImageLayout::eTransferDstOptimal,
                           vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}},
                           ColorRange);
    Barriers(cmdbuf, std::array{Move(shown, vk::ImageLayout::eTransferDstOptimal,
                                     vk::ImageLayout::eTransferDstOptimal)});
    const vk::ImageSubresourceLayers layer{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    const vk::Offset3D top_left{edge(picture[0], flip.display_size.width),
                                edge(picture[1], flip.display_size.height), 0};
    const vk::Offset3D bottom_right{
        edge(picture[0] + picture[2], flip.display_size.width),
        edge(picture[1] + picture[3], flip.display_size.height), 1};
    cmdbuf.blitImage(
        source, vk::ImageLayout::eGeneral, shown, vk::ImageLayout::eTransferDstOptimal,
        vk::ImageBlit{
            .srcSubresource = layer,
            .srcOffsets = std::array{vk::Offset3D{},
                                     vk::Offset3D{s32(scene.width), s32(scene.height), 1}},
            .dstSubresource = layer,
            .dstOffsets = std::array{top_left, bottom_right},
        },
        vk::Filter::eLinear);
    Barriers(cmdbuf, std::array{
                         Move(shown, vk::ImageLayout::eTransferDstOptimal,
                              vk::ImageLayout::eShaderReadOnlyOptimal),
                         Move(clean, vk::ImageLayout::eUndefined,
                              vk::ImageLayout::eColorAttachmentOptimal),
                     });
    const vk::Extent2D size = flip.display_size;
    const vk::ImageView sharpened =
        fsr_pass.Render(cmdbuf, *display.view, size, window, flip.fsr, flip.hdr);
    Frame target{};
    target.width = window.width;
    target.height = window.height;
    target.image = clean;
    target.image_view = *replayed.view;
    pp_pass.Render(cmdbuf, sharpened, size, target, flip.post);
    Scheduler::RecordFullBarrier(cmdbuf);

    // Where the HUD drew, then the finished frame with the copy in those places.
    Barriers(cmdbuf, std::array{
                         Move(mask, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral),
                         Move(result, vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral),
                     });
    const std::array<vk::DescriptorImageInfo, 3> mask_images{{
        {{}, before_ui, vk::ImageLayout::eGeneral},
        {{}, with_ui, vk::ImageLayout::eGeneral},
        {{}, *slot.mask.view, vk::ImageLayout::eGeneral},
    }};
    mask_pass.Dispatch(cmdbuf, mask_images, nullptr, 0, scene.width, scene.height);
    Scheduler::RecordFullBarrier(cmdbuf);
    compose.Record(cmdbuf, flip.frame, *replayed.view, *slot.mask.view, *slot.result.view,
                   picture, window);
    Scheduler::RecordFullBarrier(cmdbuf);

    return OrderHudlessFrame{
        .valid = true,
        .image = result,
        .view = *slot.result.view,
        .width = window.width,
        .height = window.height,
        .mask = *slot.mask.view,
        .picture = picture,
    };
}

} // namespace Vulkan
