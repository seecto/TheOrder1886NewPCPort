// SPDX-License-Identifier: GPL-2.0-or-later
// See vk_order_neural.h.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>

#include "ps4_settings.h"
#include "video_core/host_shaders/order_neural_guides_comp.h"
#include "video_core/host_shaders/order_neural_merge_comp.h"
#include "video_core/host_shaders/order_neural_scale_comp.h"
#include "video_core/renderer_vulkan/order_output_chain.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_order_neural.h"
#include "video_core/renderer_vulkan/vk_order_resolve.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/vk_upscale_providers.h"
#include "video_core/texture_cache/texture_cache.h"

#include <vk_mem_alloc.h>

namespace Vulkan {

namespace {

/// What creating the feature has been seen to take at 3840x1600, with room to spare.
constexpr u64 NeededMemory = 1200ull << 20;
/// What each further pass's feature is allowed for.
constexpr u64 NeededPerPass = 900ull << 20;
constexpr u32 MaxFailures = 8;
constexpr u32 MaxPasses = 3;

struct Push {
    u32 width, height;
    float strength;
    u32 scaled; ///< the model is smaller than the picture
};

struct ScalePush { // order_neural_scale.comp and order_neural_guides.comp
    u32 source[2], size[2];
    u32 depth_inverted;
};

struct Picture {
    std::optional<VideoCore::UniqueImage> image;
    vk::UniqueImageView view;
    vk::ImageUsageFlags usage;
    vk::Format format{};
    u32 width = 0, height = 0;

    void Create(const Instance& instance, vk::Format wanted, u32 wide, u32 high,
                vk::ImageUsageFlags flags) {
        Destroy();
        const auto device = instance.GetDevice();
        format = wanted;
        width = wide;
        height = high;
        usage = flags;
        image.emplace(device, instance.GetAllocator());
        image->Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = usage,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        view = Check(device.createImageViewUnique({
            .image = *image,
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
    }

    void Destroy() {
        view.reset();
        image.reset();
    }
};

/// A compute pass of its own: sampled images, then storage images.
struct Pass {
    vk::UniqueDescriptorSetLayout set_layout;
    vk::UniquePipelineLayout layout;
    vk::UniquePipeline pipeline;
    u32 sampled = 0, stored = 0;

    template <typename Code>
    void Create(vk::Device device, const Code& code, u32 sampled_, u32 stored_, u32 push_size) {
        sampled = sampled_;
        stored = stored_;
        std::vector<vk::DescriptorSetLayoutBinding> bindings;
        for (u32 i = 0; i < sampled + stored; ++i) {
            bindings.push_back({.binding = i,
                                .descriptorType = i < sampled
                                                      ? vk::DescriptorType::eSampledImage
                                                      : vk::DescriptorType::eStorageImage,
                                .descriptorCount = 1,
                                .stageFlags = vk::ShaderStageFlagBits::eCompute});
        }
        set_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange range{vk::ShaderStageFlagBits::eCompute, 0, push_size};
        layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*set_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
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

    /// `infos`: the sampled images, then the storage images.
    template <typename Constants>
    void Run(vk::CommandBuffer cmdbuf, const vk::DescriptorImageInfo* infos, const Constants& push,
             u32 width, u32 height) const {
        std::array<vk::WriteDescriptorSet, 4> writes{};
        for (u32 i = 0; i < sampled + stored; ++i) {
            writes[i] = {.dstBinding = i,
                         .descriptorCount = 1,
                         .descriptorType = i < sampled ? vk::DescriptorType::eSampledImage
                                                       : vk::DescriptorType::eStorageImage,
                         .pImageInfo = &infos[i]};
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *layout, 0, sampled + stored,
                                    writes.data());
        cmdbuf.pushConstants(*layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
        cmdbuf.dispatch((width + 7) / 8, (height + 7) / 8, 1);
    }
};

struct Neural {
    const UpscaleProvider* provider = nullptr;
    std::array<void*, MaxPasses> contexts{}; ///< one per pass, each with its own history
    u32 width = 0, height = 0, preset = 0;   ///< of the picture
    u32 scale = 100, wanted_passes = 1, passes_run = 1;
    u32 model_width = 0, model_height = 0;
    u32 guides_width = 0, guides_height = 0; ///< of the resolve's depth and motion
    /// The film's copy, the blend, the copy at the model's size, one result per pass, and the
    /// guides brought down when they are larger than the model.
    Picture film, blend, input, small_depth, small_motion;
    std::array<Picture, MaxPasses> model;
    Pass merge, shrink, shrink_guides;

    bool gave_up = false; ///< until the setting is switched off
    u64 films = 0, no_guides = 0, skipped = 0, next_serial = 0;
    u32 failures = 0, skips_logged = 0;
    std::atomic<u64> evaluated{0}, failed{0};
    std::atomic<bool> broken{false}; ///< the context's last recording failed
    bool announced = false;          ///< the context has evaluated a frame
    u32 dump_frames = 0, dump_index = 0;

    void CreatePipelines(vk::Device device) {
        merge.Create(device, ORDER_NEURAL_MERGE_COMP, 3, 1, sizeof(Push));
        shrink.Create(device, ORDER_NEURAL_SCALE_COMP, 1, 1, sizeof(ScalePush));
        shrink_guides.Create(device, ORDER_NEURAL_GUIDES_COMP, 2, 2, sizeof(ScalePush));
    }

    bool Scaled() const {
        return model_width != width || model_height != height;
    }

    bool SmallGuides() const {
        return guides_width > model_width || guides_height > model_height;
    }

    void CreatePictures(const Instance& instance) {
        using Usage = vk::ImageUsageFlagBits;
        const auto common = Usage::eTransferSrc | Usage::eTransferDst;
        const auto rgba8 = vk::Format::eR8G8B8A8Unorm;
        const auto written = common | Usage::eSampled | Usage::eStorage;
        film.Create(instance, rgba8, width, height, common | Usage::eSampled);
        blend.Create(instance, rgba8, width, height, common | Usage::eStorage);
        for (u32 i = 0; i < passes_run; ++i) {
            model[i].Create(instance, rgba8, model_width, model_height, written);
        }
        if (Scaled()) {
            input.Create(instance, rgba8, model_width, model_height, written);
        }
        if (SmallGuides()) {
            const u32 w = std::min(guides_width, model_width);
            const u32 h = std::min(guides_height, model_height);
            small_depth.Create(instance, vk::Format::eR32Sfloat, w, h,
                               Usage::eSampled | Usage::eStorage);
            small_motion.Create(instance, vk::Format::eR16G16Sfloat, w, h,
                                Usage::eSampled | Usage::eStorage);
        }
    }

    void DestroyContexts() {
        for (auto& context : contexts) {
            if (context) {
                provider->nr_destroy(context);
                context = nullptr;
            }
        }
    }

    /// Frees the features and the pictures, once the GPU is done with them.
    void Release(Scheduler& scheduler) {
        if (!contexts[0]) {
            return;
        }
        scheduler.Finish();
        DestroyContexts();
        for (Picture* picture : {&film, &blend, &input, &small_depth, &small_motion}) {
            picture->Destroy();
        }
        for (auto& picture : model) {
            picture.Destroy();
        }
        announced = false;
        std::printf("NR: feature 18 released\n");
        std::fflush(stdout);
    }

    void Skip(const std::string& why) {
        ++skipped;
        if (skips_logged < 8) {
            ++skips_logged;
            std::printf("NR: frame skipped (%s)\n", why.c_str());
            std::fflush(stdout);
        }
    }

    void GiveUp(const std::string& why) {
        gave_up = true;
        std::printf("NR: off, %s\nNR: provider disabled\n", why.c_str());
        std::fflush(stdout);
    }

    /// The directory of ORDER1886_NR_DUMP when this frame's input and result are to be written
    /// there; the file `trigger` in it, holding a frame count, starts a run.
    const char* DumpDirectory() {
        static const char* directory = std::getenv("ORDER1886_NR_DUMP");
        if (!directory || !directory[0]) {
            return nullptr;
        }
        if (!dump_frames) {
            const std::string trigger = std::string{directory} + "/trigger";
            if (FILE* file = std::fopen(trigger.c_str(), "r")) {
                if (std::fscanf(file, "%u", &dump_frames) != 1 || dump_frames > 16) {
                    dump_frames = 1;
                }
                std::fclose(file);
                std::remove(trigger.c_str());
            }
        }
        if (!dump_frames) {
            return nullptr;
        }
        --dump_frames;
        ++dump_index;
        return directory;
    }
};

Neural& State() {
    static Neural neural;
    return neural;
}

const UpscaleProvider* Provider(const Instance& instance) {
    if (Ps4Settings::Get().requested_upscaler != Ps4Settings::UpscalerDlss) {
        return nullptr;
    }
    for (const auto& provider : DetectUpscaleProviders(instance)) {
        if (provider.available && std::string_view{provider.key} == "dlss" && provider.nr_create &&
            provider.nr_dispatch && provider.nr_destroy) {
            return &provider;
        }
    }
    return nullptr;
}

/// The model's size for a `side` of the picture at `scale` percent: even, and 64 at least.
u32 ModelSide(u32 side, u32 scale) {
    return std::min(side, std::max(64u, (side * scale / 100 + 1) & ~1u));
}

/// The NR contexts and pictures for a `w` x `h` film target; false leaves the frame as it is.
bool Prepare(Neural& neural, const Instance& instance, u32 w, u32 h) {
    u32 passes = neural.wanted_passes;
    if (instance.CanReportMemoryUsage()) {
        const u64 budget = instance.GetDeviceMemoryBudgetNow();
        const u64 used = instance.GetDeviceMemoryUsage();
        const u64 free = budget > used ? budget - used : 0;
        if (budget && free < NeededMemory) {
            neural.GiveUp("not enough GPU memory: " + std::to_string(free >> 20) +
                          " MiB free, needs " + std::to_string(NeededMemory >> 20));
            return false;
        }
        while (budget && passes > 1 && free < NeededMemory + (passes - 1) * NeededPerPass) {
            --passes;
        }
        if (passes != neural.wanted_passes) {
            std::printf("NR: %llu MiB free: %u passes instead of %u\n",
                        static_cast<unsigned long long>(free >> 20), passes,
                        neural.wanted_passes);
        }
    }
    neural.passes_run = passes;
    neural.width = w;
    neural.height = h;
    neural.model_width = ModelSide(w, neural.scale);
    neural.model_height = ModelSide(h, neural.scale);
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
    const auto begin = std::chrono::steady_clock::now();
    const u64 used_before = instance.CanReportMemoryUsage() ? instance.GetDeviceMemoryUsage() : 0;
    OrderNrCapability capability{};
    char error[256]{};
    for (u32 i = 0; i < passes; ++i) {
        const auto status = neural.provider->nr_create(&device, neural.model_width,
                                                       neural.model_height, &capability,
                                                       &neural.contexts[i], error, sizeof(error));
        if (i == 0) {
            std::printf("NR: capability available=%d needs_updated_driver=%d "
                        "feature_init_result=%#x latewarp_available=%d\n",
                        capability.available, capability.needs_updated_driver,
                        static_cast<unsigned>(capability.feature_init_result),
                        capability.latewarp_available);
        }
        if (status != ORDER_UPSCALE_OK) {
            neural.contexts[i] = nullptr;
            neural.DestroyContexts();
            neural.GiveUp(error);
            return false;
        }
    }
    if (!neural.merge.pipeline) {
        neural.CreatePipelines(instance.GetDevice());
    }
    neural.CreatePictures(instance);
    std::printf("NR: provider %s\n", neural.provider->nr_provider
                                          ? neural.provider->nr_provider(neural.contexts[0])
                                          : "native-nvidia");
    std::printf("NR: %u context%s for %ux%u (picture %ux%u, scale %u%%) ready in %.0f ms, GPU "
                "memory in use before %llu MiB\n",
                passes, passes > 1 ? "s" : "", neural.model_width, neural.model_height, w, h,
                neural.scale,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin)
                    .count(),
                static_cast<unsigned long long>(used_before >> 20));
    std::fflush(stdout);
    return true;
}

} // namespace

void RunOrderNeural(Rasterizer& rasterizer, VideoCore::ImageId film) {
    auto& settings = Ps4Settings::Get();
    auto& neural = State();
    auto& runtime = rasterizer.GetRuntime();
    auto& scheduler = runtime.GetScheduler();
    if (!settings.neural_rendering.load()) {
        neural.Release(scheduler);
        neural.gave_up = false;
        neural.failures = 0;
        return;
    }
    if (neural.gave_up || !film) {
        return;
    }
    const auto& instance = runtime.GetInstance();
    if (!neural.provider) {
        neural.provider = Provider(instance);
        if (!neural.provider) {
            neural.GiveUp("it needs the DLSS upscaler and a driver and DLL that offer it");
            return;
        }
    }
    if (++neural.films % 1800 == 0) {
        std::printf("NR: evaluated %llu, no guides %llu, skipped %llu, failed %llu\n",
                    static_cast<unsigned long long>(neural.evaluated.load()),
                    static_cast<unsigned long long>(neural.no_guides),
                    static_cast<unsigned long long>(neural.skipped),
                    static_cast<unsigned long long>(neural.failed.load()));
        std::fflush(stdout);
    }
    const auto guides = TakeOrderGuides();
    if (!guides) {
        ++neural.no_guides;
        return;
    }
    if (neural.broken.exchange(false)) {
        neural.Release(scheduler);
        if (++neural.failures >= MaxFailures) {
            neural.GiveUp("it failed " + std::to_string(MaxFailures) + " times");
            return;
        }
    }

    // What the film pass drew into: the output chain's image, or the game's own.
    auto& chain = rasterizer.GetUpscaler();
    const auto standin = chain.Enabled() ? chain.StandIn(film) : std::nullopt;
    auto& image = rasterizer.GetTextureCache().GetImage(film);
    const vk::Format format = standin ? standin->format : image.info.pixel_format;
    const u32 w = standin ? standin->width : image.info.size.width;
    const u32 h = standin ? standin->height : image.info.size.height;
    if (format != vk::Format::eR8G8B8A8Srgb && format != vk::Format::eR8G8B8A8Unorm) {
        return neural.Skip("film target format " + vk::to_string(format));
    }
    if (w != guides->output_width || h != guides->output_height || w < 64 || h < 64 ||
        ((w | h) & 1)) {
        return neural.Skip("film target " + std::to_string(w) + 'x' + std::to_string(h) +
                           ", reconstructed scene " + std::to_string(guides->output_width) + 'x' +
                           std::to_string(guides->output_height));
    }
    if (!standin && (image.info.num_samples != 1 ||
                     !(image.usage_flags & vk::ImageUsageFlagBits::eTransferSrc) ||
                     !(image.usage_flags & vk::ImageUsageFlagBits::eTransferDst))) {
        return neural.Skip("film target cannot be copied");
    }
    const u32 preset = static_cast<u32>(settings.neural_preset.load());
    const u32 scale = static_cast<u32>(settings.neural_scale.load());
    const u32 passes = static_cast<u32>(settings.neural_passes.load());
    if (neural.contexts[0] &&
        (w != neural.width || h != neural.height || preset != neural.preset ||
         scale != neural.scale || passes != neural.wanted_passes ||
         guides->width != neural.guides_width || guides->height != neural.guides_height)) {
        neural.Release(scheduler);
    }
    if (!neural.contexts[0]) {
        neural.preset = preset;
        neural.scale = scale;
        neural.wanted_passes = passes;
        neural.guides_width = guides->width;
        neural.guides_height = guides->height;
        if (!Prepare(neural, instance, w, h)) {
            return;
        }
        neural.next_serial = 0;
    }

    scheduler.EndRendering();
    if (!standin) {
        runtime.Transit(&image, vk::ImageLayout::eGeneral,
                        vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite);
        runtime.FlushBarriers();
    }
    // A gap since the last evaluated frame: the model's history is stale.
    const bool reset = guides->reset || guides->serial != neural.next_serial;
    neural.next_serial = guides->serial + 1;

    const int skin = settings.neural_skin.load();
    const OrderNrTuning tuning{
        .preset = preset,
        .style = static_cast<u32>(settings.neural_style.load()),
        .local_structure = settings.neural_detail.load() / 100.0f,
        .local_tone = settings.neural_local_tone.load() / 100.0f,
        .skin_structure = skin < 0 ? -1.0f : skin / 100.0f,
        .auto_mask = settings.neural_auto_mask.load() ? 1u : 0u,
    };
    const Push push{w, h, settings.neural_strength.load() / 100.0f, neural.Scaled() ? 1u : 0u};
    const vk::Image target = standin ? standin->image : image.GetImage();
    const char* dump = neural.DumpDirectory();
    const u32 dump_index = neural.dump_index;
    auto* const profiler = GpuProfiler::Get();
    std::array<u32, 2> stamps{};
    if (profiler) {
        stamps = {profiler->Reserve(0x5C421, "neural rendering"),
                  profiler->Reserve(0x5C422, "neural rendering: blend")};
    }
    // The pictures stay as they are until Release, which waits for the GPU first.
    scheduler.Record([=, guides = *guides, &neural, &instance,
                      &scheduler](vk::CommandBuffer cmdbuf) {
        const auto barrier = [](vk::Image image, vk::ImageLayout from, vk::ImageLayout to) {
            return vk::ImageMemoryBarrier2{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = vk::AccessFlagBits2::eMemoryRead |
                                 vk::AccessFlagBits2::eMemoryWrite,
                .oldLayout = from,
                .newLayout = to,
                .image = image,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
        };
        using Layout = vk::ImageLayout;
        const auto move = [&](const Picture& picture, Layout from, Layout to) {
            const auto change = barrier(*picture.image, from, to);
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &change});
        };
        const auto read = [](const Picture& picture, Layout layout) {
            return vk::DescriptorImageInfo{{}, *picture.view, layout};
        };
        Scheduler::RecordFullBarrier(cmdbuf); // the film draw
        move(neural.film, Layout::eUndefined, Layout::eTransferDstOptimal);
        move(neural.blend, Layout::eUndefined, Layout::eGeneral);
        for (u32 i = 0; i < neural.passes_run; ++i) {
            move(neural.model[i], Layout::eUndefined, Layout::eGeneral);
        }
        const vk::ImageSubresourceLayers layer{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
        const vk::ImageCopy whole{
            .srcSubresource = layer,
            .dstSubresource = layer,
            .extent = {push.width, push.height, 1},
        };
        cmdbuf.copyImage(target, Layout::eGeneral, *neural.film.image, Layout::eTransferDstOptimal,
                         whole);
        move(neural.film, Layout::eTransferDstOptimal, Layout::eShaderReadOnlyOptimal);

        // What the model is shown: the film's bits, or their area average at the model's size.
        const Picture* shown = &neural.film;
        if (neural.Scaled()) {
            move(neural.input, Layout::eUndefined, Layout::eGeneral);
            const std::array<vk::DescriptorImageInfo, 2> infos{
                read(neural.film, Layout::eShaderReadOnlyOptimal),
                read(neural.input, Layout::eGeneral)};
            const ScalePush shrink{{push.width, push.height},
                                   {neural.model_width, neural.model_height},
                                   0};
            neural.shrink.Run(cmdbuf, infos.data(), shrink, neural.model_width,
                              neural.model_height);
            move(neural.input, Layout::eGeneral, Layout::eShaderReadOnlyOptimal);
            shown = &neural.input;
        }

        const auto described = [](vk::Image image, vk::ImageView view, vk::Format format, u32 wide,
                                  u32 high, vk::ImageUsageFlags usage, vk::ImageLayout layout) {
            return OrderUpscaleImage{static_cast<VkImage>(image), static_cast<VkImageView>(view),
                                     static_cast<VkFormat>(format), wide, high,
                                     static_cast<VkImageUsageFlags>(usage),
                                     static_cast<VkImageLayout>(layout)};
        };
        const auto own = [&](const Picture& picture, Layout layout) {
            return described(*picture.image, *picture.view, picture.format, picture.width,
                             picture.height, picture.usage, layout);
        };
        const auto sampled = vk::ImageUsageFlagBits::eSampled;
        OrderUpscaleImage depth = described(guides.depth, guides.depth_view,
                                            vk::Format::eR32Sfloat, guides.width, guides.height,
                                            sampled, guides.layout);
        OrderUpscaleImage motion = described(guides.motion, guides.motion_view,
                                             vk::Format::eR16G16Sfloat, guides.width,
                                             guides.height, sampled, guides.layout);
        if (neural.SmallGuides()) {
            move(neural.small_depth, Layout::eUndefined, Layout::eGeneral);
            move(neural.small_motion, Layout::eUndefined, Layout::eGeneral);
            const std::array<vk::DescriptorImageInfo, 4> infos{
                vk::DescriptorImageInfo{{}, guides.depth_view, guides.layout},
                vk::DescriptorImageInfo{{}, guides.motion_view, guides.layout},
                read(neural.small_depth, Layout::eGeneral),
                read(neural.small_motion, Layout::eGeneral)};
            const ScalePush shrink{{guides.width, guides.height},
                                   {neural.small_depth.width, neural.small_depth.height},
                                   guides.depth_inverted ? 1u : 0u};
            neural.shrink_guides.Run(cmdbuf, infos.data(), shrink, neural.small_depth.width,
                                     neural.small_depth.height);
            Scheduler::RecordFullBarrier(cmdbuf);
            depth = own(neural.small_depth, Layout::eGeneral);
            motion = own(neural.small_motion, Layout::eGeneral);
        }

        // Each pass reads the one before it and keeps its own history.
        OrderNrFrame frame{
            .command_buffer = static_cast<VkCommandBuffer>(cmdbuf),
            .color = own(*shown, Layout::eShaderReadOnlyOptimal),
            .depth = depth,
            .motion = motion,
            .motion_scale_x = 1.0f, // pixels of the guides, as DLSS is given them
            .motion_scale_y = 1.0f,
            .depth_inverted = guides.depth_inverted ? 1u : 0u,
            .reset_history = reset ? 1u : 0u,
            .tuning = tuning,
        };
        char error[256]{};
        if (profiler) {
            profiler->Stamp(cmdbuf, stamps[0]);
        }
        auto result = ORDER_UPSCALE_OK;
        for (u32 i = 0; i < neural.passes_run && result == ORDER_UPSCALE_OK; ++i) {
            if (i) {
                frame.color = own(neural.model[i - 1], Layout::eGeneral);
            }
            frame.output = own(neural.model[i], Layout::eGeneral);
            result = neural.provider->nr_dispatch(neural.contexts[i], &frame, error,
                                                  sizeof(error));
            Scheduler::RecordFullBarrier(cmdbuf);
        }
        if (profiler) {
            profiler->Stamp(cmdbuf, stamps[1]);
        }
        if (result != ORDER_UPSCALE_OK) {
            // The film target has not been touched.
            ++neural.failed;
            neural.broken = true;
            std::printf("NR: %s\n", error);
            std::fflush(stdout);
            return;
        }
        const Picture& last = neural.model[neural.passes_run - 1];
        const std::array<vk::DescriptorImageInfo, 4> infos{
            read(neural.film, Layout::eShaderReadOnlyOptimal), read(last, Layout::eGeneral),
            read(*shown, Layout::eShaderReadOnlyOptimal), read(neural.blend, Layout::eGeneral)};
        neural.merge.Run(cmdbuf, infos.data(), push, push.width, push.height);
        Scheduler::RecordFullBarrier(cmdbuf);
        cmdbuf.copyImage(*neural.blend.image, Layout::eGeneral, target, Layout::eGeneral, whole);
        Scheduler::RecordFullBarrier(cmdbuf);

        if (dump) {
            move(neural.film, Layout::eShaderReadOnlyOptimal, Layout::eGeneral);
            const auto write = [&](const Picture& picture, const char* name) {
                char path[512];
                std::snprintf(path, sizeof(path), "%s/%03u_%s_%ux%u.raw", dump, dump_index, name,
                              picture.width, picture.height);
                DumpOrderImage(instance, scheduler, cmdbuf, *picture.image, Layout::eGeneral,
                               picture.width, picture.height, 4, path);
            };
            write(neural.film, "film");
            write(last, "model");
            write(neural.blend, "shown");
            if (neural.Scaled()) {
                move(neural.input, Layout::eShaderReadOnlyOptimal, Layout::eGeneral);
                write(neural.input, "input");
            }
        }
        const u64 count = ++neural.evaluated;
        if (!neural.announced) {
            neural.announced = true;
            std::printf("NR: feature 18 created %ux%u\n", neural.model_width, neural.model_height);
            std::printf("NR: first frame evaluated (frame %llu; guides %ux%u, depth inverted %u, "
                        "preset %u, style %u, strength %g, picture %ux%u, passes %u)\n",
                        static_cast<unsigned long long>(count), depth.width, depth.height,
                        frame.depth_inverted, tuning.preset, tuning.style, push.strength,
                        push.width, push.height, neural.passes_run);
            std::fflush(stdout);
        }
    });
}

} // namespace Vulkan
