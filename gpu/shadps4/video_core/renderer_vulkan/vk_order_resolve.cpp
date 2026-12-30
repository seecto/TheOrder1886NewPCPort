// SPDX-License-Identifier: GPL-2.0-or-later
// See vk_order_resolve.h. Ported from IgorAugustoHH/The-Order-1886-PC-Port (vk_order_dlss.cpp),
// onto the provider ABI (shim/order1886_upscale.h) instead of a DLSS-only bridge.

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

#include "ps4_settings.h"
#include "video_core/host_shaders/order_resolve_prep_comp.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/order_output_chain.h"
#include "video_core/renderer_vulkan/vk_order_ao.h"
#include "video_core/renderer_vulkan/vk_order_resolve.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/vk_upscale_providers.h"
#include "video_core/renderer_vulkan/order_upscale_startup.h"
#include "video_core/texture_cache/texture_cache.h"

#include <vk_mem_alloc.h>
#ifdef _WIN32
#include <windows.h>
#endif

namespace Vulkan {

namespace {

struct Push {
    u32 width, height;
    float velocity_scale;
    float log2_exposure;
    u32 samples;
    u32 exposure_from_texture;
    // order_camera_turn.glsl; limit 0 leaves the game's motion.
    float ndc_to_view[2];
    float limit;
    float pad[3]; ///< the rows below are vec4s
    float to_previous[3][4];
};
static_assert(offsetof(Push, to_previous) == 48 && sizeof(Push) <= 128);

/// One image the prep pass writes and the provider reads (or, for output, writes).
struct Target {
    std::optional<VideoCore::UniqueImage> image;
    vk::UniqueImageView view;
    vk::Format format;
    vk::ImageUsageFlags usage;
};

/// ORDER1886_DLSS_OUTPUT=<w>x<h>: DLSS reconstructs the w x h scene to this size and the result is
/// blitted back down into the game's image. Unset, or another provider: the output is w x h.
std::array<u32, 2> OutputSize(const UpscaleProvider& provider, u32 w, u32 h) {
    static const std::array<u32, 2> wanted = [] {
        std::array<u32, 2> size{};
        const char* env = std::getenv("ORDER1886_DLSS_OUTPUT");
        if (env && std::sscanf(env, "%ux%u", &size[0], &size[1]) != 2) {
            size = {};
        }
        return size;
    }();
    if (std::string_view{provider.key} != "dlss" || wanted[0] < w || wanted[1] < h) {
        return {w, h};
    }
    return wanted;
}

/// "WxH", or "WxH -> WxH" when the output differs from the render size.
std::string Sizes(u32 w, u32 h, u32 output_w, u32 output_h) {
    std::string text = std::to_string(w) + 'x' + std::to_string(h);
    if (output_w != w || output_h != h) {
        text += " -> " + std::to_string(output_w) + 'x' + std::to_string(output_h);
    }
    return text;
}

struct Resolve {
    const UpscaleProvider* provider = nullptr;
    void* context = nullptr;
    std::atomic<bool> failed{false};
    bool depth_inverted = false;  ///< seen on the scene's depth-writing draws
    bool context_inverted = false; ///< what the provider context was created with
    VideoCore::ImageId scene_color{}, scene_depth{};

    vk::Device device;
    vk::UniqueDescriptorSetLayout set_layout;
    vk::UniquePipelineLayout layout;
    vk::UniquePipeline pipeline;
    std::array<Target, 4> targets; // color, motion, depth, output
    u32 width = 0, height = 0;               ///< render size: the scene and the game's images
    u32 output_width = 0, output_height = 0; ///< what the provider reconstructs to

    bool reset = true;
    std::optional<OrderGuides> guides; ///< of the latest resolve, until taken
    std::optional<OrderGuides> latest; ///< the same, kept
    u64 serial = 0;
    std::chrono::steady_clock::time_point last_time{};
    std::atomic<u64> frames{0};
    u32 skips_logged = 0;
    u32 jitter_phase = 0;
    std::array<float, 2> jitter{}; ///< of the frame being drawn; zero until a provider runs
    u32 dump_frames = 0, dump_index = 0;
    std::optional<OrderCamera> previous_camera; ///< of the last resolve, for the motion repair

    /// ORDER1886_SR_MOTION_REPAIR=1 (off by default): where the game clipped its motion, the
    /// prep pass takes the camera's turn since the previous resolve instead. No repair after a
    /// gap or a cut (more than 25 degrees in one frame).
    void SetMotionRepair(Push& push) {
        static const bool wanted = [] {
            const char* env = std::getenv("ORDER1886_SR_MOTION_REPAIR");
            return env && env[0] == '1';
        }();
        if (!wanted) {
            return;
        }
        const auto& camera = LatestOrderCamera();
        if (!camera || reset || !previous_camera) {
            previous_camera = camera;
            return;
        }
        float trace = 0.0f;
        for (int previous = 0; previous < 3; ++previous) {
            for (int current = 0; current < 3; ++current) {
                float value = 0.0f;
                for (int k = 0; k < 3; ++k) { // the game keeps the matrix by columns
                    value += camera->world_to_view[k][current] *
                             previous_camera->world_to_view[k][previous];
                }
                push.to_previous[previous][current] = value;
                if (previous == current) {
                    trace += value;
                }
            }
        }
        previous_camera = camera;
        if (trace < 1.0f + 2.0f * std::cos(0.44f)) {
            return;
        }
        push.ndc_to_view[0] = camera->ndc_to_view_x;
        push.ndc_to_view[1] = camera->ndc_to_view_y;
        // The stored velocity is 10-bit: a clipped one reads a little under the limit.
        push.limit = std::abs(push.velocity_scale) * 0.98f;
        static bool said = false;
        if (!said) {
            said = true;
            std::printf("Upscaler: clipped motion is repaired from the camera's turn (limit %.1f "
                        "px)\n",
                        push.limit);
            std::fflush(stdout);
        }
    }

    /// The next frame's sub-pixel offset: Halton(2,3), eight phases at 1:1, times the area ratio
    /// when upscaling.
    void AdvanceJitter() {
        static const bool wanted = [] {
            const char* env = std::getenv("ORDER1886_SCENE_JITTER");
            return !(env && env[0] == '0');
        }();
        if (!wanted) {
            return;
        }
        const auto halton = [](u32 index, u32 base) {
            float result = 0.0f, fraction = 1.0f;
            for (; index; index /= base) {
                fraction /= static_cast<float>(base);
                result += fraction * static_cast<float>(index % base);
            }
            return result;
        };
        const double scale = static_cast<double>(output_width) / width;
        const u32 phases = static_cast<u32>(std::ceil(8.0 * scale * scale));
        jitter_phase = jitter_phase % phases + 1;
        jitter = {halton(jitter_phase, 2) - 0.5f, halton(jitter_phase, 3) - 0.5f};
    }

    /// The directory of ORDER1886_RESOLVE_DUMP when this frame is to be written there. The file
    /// `trigger` in it, holding a frame count, starts a run of consecutive frames.
    const char* DumpDirectory() {
        static const char* directory = std::getenv("ORDER1886_RESOLVE_DUMP");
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

    void CreatePipeline(const Instance& instance) {
        device = instance.GetDevice();
        std::array<vk::DescriptorSetLayoutBinding, 7> bindings{};
        for (u32 i = 0; i < bindings.size(); ++i) {
            bindings[i] = {.binding = i,
                           .descriptorType = i >= 4 ? vk::DescriptorType::eStorageImage
                                                    : vk::DescriptorType::eSampledImage,
                           .descriptorCount = 1,
                           .stageFlags = vk::ShaderStageFlagBits::eCompute};
        }
        set_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange range{vk::ShaderStageFlagBits::eCompute, 0, sizeof(Push)};
        layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*set_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        }));
        const auto module = CompileSPV(ORDER_RESOLVE_PREP_COMP, device);
        pipeline = Check(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = module,
                              .pName = "main"},
                    .layout = *layout,
                }));
        device.destroyShaderModule(module);
        const auto sampled = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled;
        targets[0].format = vk::Format::eR16G16B16A16Sfloat;
        targets[1].format = vk::Format::eR16G16Sfloat;
        targets[2].format = vk::Format::eR32Sfloat;
        targets[3].format = vk::Format::eR16G16B16A16Sfloat;
        for (auto& target : targets) {
            target.usage = sampled;
        }
        // Frame generation keeps a copy of the motion and depth of each presented frame.
        targets[1].usage |= vk::ImageUsageFlagBits::eTransferSrc;
        targets[2].usage |= vk::ImageUsageFlagBits::eTransferSrc;
        // DLSS clears its output with a transfer, so the output is also a transfer destination.
        targets[3].usage |= vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst;
    }

    /// Images and provider context for a w x h scene reconstructed to ow x oh. The caller has
    /// waited for the GPU.
    bool Resize(const Instance& instance, u32 w, u32 h, u32 ow, u32 oh) {
        if (context) {
            provider->api.destroy(context);
            context = nullptr;
        }
        for (auto& target : targets) {
            const bool is_output = &target == &targets[3];
            target.view.reset();
            target.image.emplace(device, instance.GetAllocator());
            target.image->Create(vk::ImageCreateInfo{
                .imageType = vk::ImageType::e2D,
                .format = target.format,
                .extent = {is_output ? ow : w, is_output ? oh : h, 1},
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = vk::SampleCountFlagBits::e1,
                .usage = target.usage,
                .initialLayout = vk::ImageLayout::eUndefined,
            });
            target.view = Check(device.createImageViewUnique({
                .image = *target.image,
                .viewType = vk::ImageViewType::e2D,
                .format = target.format,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            }));
        }
        width = w;
        height = h;
        output_width = ow;
        output_height = oh;
        context_inverted = depth_inverted;
        reset = true;
        const auto& dispatch = VULKAN_HPP_DEFAULT_DISPATCHER;
        const OrderUpscaleDevice upscale_device{
            .instance = static_cast<VkInstance>(instance.GetInstance()),
            .physical_device = static_cast<VkPhysicalDevice>(instance.GetPhysicalDevice()),
            .device = static_cast<VkDevice>(device),
            .get_instance_proc_addr = dispatch.vkGetInstanceProcAddr,
            .get_device_proc_addr = dispatch.vkGetDeviceProcAddr,
            .graphics_queue = static_cast<VkQueue>(instance.GetGraphicsQueue()),
            .graphics_queue_family = instance.GetGraphicsQueueFamilyIndex(),
            .shader_storage_image_write_without_format_enabled =
                instance.IsStorageImageWriteWithoutFormatEnabled(),
        };
        // ponytail: no camera planes captured yet, so depth is treated as infinite-far.
        const OrderUpscaleConfig config{
            .max_render_width = w,
            .max_render_height = h,
            .output_width = ow,
            .output_height = oh,
            .flags = ORDER_UPSCALE_HDR | ORDER_UPSCALE_DEPTH_INFINITE |
                     (depth_inverted ? ORDER_UPSCALE_DEPTH_INVERTED : 0u),
        };
        char error[256]{};
        if (provider->api.create(&upscale_device, &config, &context, error, sizeof(error)) !=
            ORDER_UPSCALE_OK) {
            std::printf("Upscaler: %s cannot start (%s); the game's temporal resolve stays\n",
                        provider->key, error);
            std::fflush(stdout);
            failed = true;
            return false;
        }
        std::printf("Upscaler: %s %s replaces The Order's temporal resolve at %s "
                    "(%sdepth inverted %d)\n",
                    provider->name.c_str(), provider->version.c_str(),
                    Sizes(w, h, ow, oh).c_str(), ow == w && oh == h ? "native, " : "",
                    depth_inverted ? 1 : 0);
        std::fflush(stdout);
        return true;
    }

    void Skip(const char* why) {
        guides.reset();
        if (FrameCapture::Audit()) {
            FrameCapture::AuditNote(std::string{"upscaler skipped: "} + why);
        }
        if (skips_logged < 8) {
            ++skips_logged;
            std::printf("Upscaler: game resolve kept (%s)\n", why);
            std::fflush(stdout);
        }
    }
};

Resolve& State() {
    static Resolve resolve;
    return resolve;
}

/// The provider for the launcher's upscaler, when it loads on this device.
const UpscaleProvider* Selected(const Instance& instance) {
    static const UpscaleProvider* selected = [&]() -> const UpscaleProvider* {
        const int requested = Ps4Settings::Get().requested_upscaler;
        if (requested == Ps4Settings::UpscalerOff) {
            return nullptr;
        }
        const std::string_view key = Ps4Settings::UpscalerName(requested);
        for (const auto& provider : DetectUpscaleProviders(instance)) {
            if (provider.available && key == provider.key) {
                return &provider;
            }
        }
        return nullptr;
    }();
    return selected;
}

bool Wanted() {
    static const bool wanted = Ps4Settings::Get().requested_upscaler != Ps4Settings::UpscalerOff;
    return wanted;
}

float Float(std::span<const u32> flatbuf, size_t index) {
    float value;
    std::memcpy(&value, &flatbuf[index], sizeof(value));
    return value;
}

/// ORDER1886_JITTER_SIGN=<x><y>, each '+' or '-' (default "++"): for checking the convention.
float JitterSign(size_t axis) {
    static const std::string_view signs = [] {
        const char* env = std::getenv("ORDER1886_JITTER_SIGN");
        return std::string_view{env && std::strlen(env) == 2 ? env : "++"};
    }();
    return signs[axis] == '-' ? -1.0f : 1.0f;
}

} // namespace

void DumpOrderImage(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                    vk::Image image, vk::ImageLayout layout, u32 w, u32 h, u32 texel,
                    std::string path) {
    const VkBufferCreateInfo buffer_ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size = VkDeviceSize(w) * h * texel,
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
    cmdbuf.copyImageToBuffer(
        image, layout, buffer,
        vk::BufferImageCopy{.imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                            .imageExtent = {w, h, 1}});
    scheduler.DeferPriorityOperation([allocator = instance.GetAllocator(), buffer, allocation, info,
                                      size = buffer_ci.size, path = std::move(path)] {
        vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
        if (FILE* file = std::fopen(path.c_str(), "wb")) {
            std::fwrite(info.pMappedData, 1, size, file);
            std::fclose(file);
        }
        vmaDestroyBuffer(allocator, buffer, allocation);
    });
}

std::optional<OrderGuides> PeekOrderGuides() {
    const auto& resolve = State();
    return resolve.failed ? std::nullopt : resolve.latest;
}

std::optional<OrderGuides> TakeOrderGuides() {
    auto& resolve = State();
    if (resolve.failed) {
        return std::nullopt;
    }
    auto guides = resolve.guides;
    resolve.guides.reset();
    return guides;
}

void PrepareOrderUpscaler(Rasterizer& rasterizer) {
    if (Ps4Settings::Get().requested_upscaler != Ps4Settings::UpscalerDlss) return;
    const auto steady_ns=[] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    u64 qpc_ns=0;
#ifdef _WIN32
    LARGE_INTEGER ticks{},frequency{};
    if (QueryPerformanceCounter(&ticks) && QueryPerformanceFrequency(&frequency) && frequency.QuadPart>0) {
        const auto count=u64(ticks.QuadPart), hz=u64(frequency.QuadPart);
        qpc_ns=count/hz*1000000000ull + count%hz*1000000000ull/hz;
    }
#endif
    std::printf("Upscaler clock: steady_ns=%llu qpc_ns=%llu\n",
        (unsigned long long)steady_ns(),(unsigned long long)qpc_ns);
    const char* wanted=std::getenv("ORDER1886_PREPARE_DLSS");
    if (wanted && std::string_view(wanted)=="0") {
        std::printf("Upscaler prepare: disabled; first-use creation retained\n");
        return;
    }
    const char* text=std::getenv("ORDER1886_STARTUP_SCENE");
    const auto scene=UpscaleStartup::Scene(text ? text : "");
    if (!scene) {
        std::printf("Upscaler prepare: no validated startup scene; first-use creation retained\n");
        return;
    }
    auto& runtime=rasterizer.GetRuntime();
    const auto& instance=runtime.GetInstance();
    const auto* provider=Selected(instance);
    if (!provider || !provider->prepare) {
        std::printf("Upscaler prepare: provider has no create-only entry; first-use creation retained\n");
        return;
    }
    auto& resolve=State();
    if (resolve.context || resolve.failed) return;
    const auto begin=steady_ns();
    resolve.provider=provider;
    if (!resolve.pipeline) resolve.CreatePipeline(instance);
    // The Order's recorded native scene uses forward depth. Actual depth flags
    // and dimensions are checked again by ReplaceTemporalResolve before reuse.
    resolve.depth_inverted=false;
    const auto output=OutputSize(*provider,(*scene)[0],(*scene)[1]);
    if (!resolve.Resize(instance,(*scene)[0],(*scene)[1],output[0],output[1])) return;
    bool prepared=false;
    char error[256]{};
    {
        // Feature creation may record commands even when it fails. Isolate those
        // commands, so a failed partial recording is destroyed without submission.
        // Successful submission uses Scheduler's shared queue lock and completes
        // here while the title has not started. No fabricated frame is evaluated.
        Scheduler creation{instance,false};
        const auto status=provider->prepare(resolve.context,
            static_cast<VkCommandBuffer>(creation.CommandBuffer()),error,sizeof(error));
        if (status==ORDER_UPSCALE_OK) {
            creation.Finish();
            prepared=true;
        }
    }
    if (!prepared) {
        provider->api.destroy(resolve.context);
        resolve.context=nullptr;
        resolve.failed=true;
        std::printf("Upscaler prepare: failed (%s); the game's temporal resolve stays\n",error);
        return;
    }
    resolve.reset=true;
    resolve.last_time={};
    std::printf("Upscaler prepare: DLSS ready before play %s depth_inverted=0 "
        "begin_steady_ns=%llu end_steady_ns=%llu ms=%.3f history_advanced=0\n",
        Sizes((*scene)[0],(*scene)[1],output[0],output[1]).c_str(),(unsigned long long)begin,(unsigned long long)steady_ns(),
        double(steady_ns()-begin)/1000000.0);
    std::fflush(stdout);
}

std::array<float, 2> SceneJitter(VideoCore::ImageId depth) {
    if (!Wanted() || !depth) {
        return {};
    }
    const auto& resolve = State();
    return depth == resolve.scene_depth && !resolve.failed ? resolve.jitter
                                                           : std::array<float, 2>{};
}

bool IsSceneDepth(VideoCore::ImageId depth) {
    return Wanted() && depth && depth == State().scene_depth && !State().failed;
}

void OnSceneTargets(VideoCore::TextureCache& texture_cache, VideoCore::ImageId color,
                    VideoCore::ImageId depth, const AmdGpu::DepthControl& depth_control) {
    if (!Wanted() || !color || !depth) {
        return;
    }
    const auto& image = texture_cache.GetImage(color);
    if (image.info.num_samples > 1 && image.info.pixel_format == vk::Format::eR16G16B16A16Sfloat) {
        auto& resolve = State();
        resolve.scene_color = color;
        resolve.scene_depth = depth;
        // The scene's depth-writing draws tell near from far: Greater tests mean reversed depth.
        using Func = AmdGpu::CompareFunc;
        const auto func = depth_control.depth_func;
        if (depth_control.depth_enable && depth_control.depth_write_enable &&
            func != Func::Always && func != Func::Equal && func != Func::NotEqual &&
            func != Func::Never) {
            resolve.depth_inverted = func == Func::Greater || func == Func::GreaterEqual;
        }
    }
}

void ReplaceTemporalResolve(Rasterizer& rasterizer, std::span<const VideoCore::ImageId> images,
                            std::span<const u32> flatbuf) {
    if (!Wanted()) {
        return;
    }
    auto& runtime = rasterizer.GetRuntime();
    auto& texture_cache = rasterizer.GetTextureCache();
    auto& scheduler = runtime.GetScheduler();
    const auto& instance = runtime.GetInstance();
    auto& resolve = State();
    if (resolve.failed) {
        return;
    }
    if (!resolve.provider) {
        resolve.provider = Selected(instance);
        if (!resolve.provider) {
            resolve.failed = true; // ReportUpscalerFallback already logged why
            return;
        }
        resolve.CreatePipeline(instance);
    }
    auto& chain = rasterizer.GetUpscaler();
    if (chain.Enabled() && chain.TakeSkippedFrame()) {
        resolve.reset = true; // frames reached the display without a resolve
    }

    VideoCore::ImageId exposure_id{}, velocity_id{}, color_id{}, output_id{};
    for (const auto id : images) {
        const auto& image = texture_cache.GetImage(id);
        const auto format = image.info.pixel_format;
        if (format == vk::Format::eR32Sfloat && image.info.size.width == 1) {
            exposure_id = id;
        } else if (format == vk::Format::eA2B10G10R10UnormPack32) {
            velocity_id = id;
        } else if (format == vk::Format::eR16G16B16A16Sfloat && image.info.num_samples > 1) {
            color_id = id;
        } else if (format == vk::Format::eR16G16B16A16Sfloat &&
                   image.backing->state.layout == vk::ImageLayout::eGeneral) {
            output_id = id; // bound for storage; the history is bound for sampling
        }
    }
    if (!exposure_id || !velocity_id || !color_id || !output_id || flatbuf.size() < 66) {
        return resolve.Skip("resolve resources not recognised");
    }
    if (color_id != resolve.scene_color || !resolve.scene_depth) {
        return resolve.Skip("no depth target drawn with the scene color");
    }
    auto& color = texture_cache.GetImage(color_id);
    auto& velocity = texture_cache.GetImage(velocity_id);
    auto& exposure = texture_cache.GetImage(exposure_id);
    auto& depth = texture_cache.GetImage(resolve.scene_depth);
    auto& output = texture_cache.GetImage(output_id);
    const u32 w = output.info.size.width, h = output.info.size.height;
    const auto same = [&](const VideoCore::Image& image) {
        return image.info.size.width == w && image.info.size.height == h;
    };
    if (!same(color) || !same(velocity) || !same(depth) || !depth.info.props.is_depth ||
        depth.info.num_samples != color.info.num_samples ||
        !(output.usage_flags & vk::ImageUsageFlagBits::eTransferDst)) {
        return resolve.Skip("resource sizes, samples or usage differ");
    }
    const auto wanted = OutputSize(*resolve.provider, w, h);
    if (w != resolve.width || h != resolve.height || wanted[0] != resolve.output_width ||
        wanted[1] != resolve.output_height ||
        resolve.depth_inverted != resolve.context_inverted) {
        if (resolve.context)
            std::printf("Upscaler: configuration changed %ux%u depth=%d -> %ux%u depth=%d; recreating\n",
                resolve.width,resolve.height,resolve.context_inverted ? 1 : 0,w,h,
                resolve.depth_inverted ? 1 : 0);
        scheduler.Finish(); // the previous images and context may still be in use
        if (!resolve.Resize(instance, w, h, wanted[0], wanted[1])) {
            return;
        }
    }

    const auto now = std::chrono::steady_clock::now();
    float frame_ms = std::chrono::duration<float, std::milli>(now - resolve.last_time).count();
    if (frame_ms <= 0.0f || frame_ms > 250.0f) {
        resolve.reset = true; // paused, loading or a skipped resolve: the history is stale
        frame_ms = 33.3f;
    }
    resolve.last_time = now;

    const auto view = [](VideoCore::Image& image) {
        VideoCore::ImageViewInfo info{};
        info.format = image.info.pixel_format;
        return *image.FindView(info).image_view;
    };
    const vk::ImageView color_in = view(color), velocity_in = view(velocity),
                        exposure_in = view(exposure), depth_in = view(depth);
    const auto read = [&](VideoCore::Image& image, vk::ImageLayout layout) {
        runtime.Transit(&image, layout, vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead);
    };
    read(color, vk::ImageLayout::eShaderReadOnlyOptimal);
    read(velocity, vk::ImageLayout::eShaderReadOnlyOptimal);
    read(exposure, vk::ImageLayout::eShaderReadOnlyOptimal);
    read(depth, vk::ImageLayout::eDepthStencilReadOnlyOptimal);
    // The copy target; the game's own result stays in it until the provider succeeds.
    runtime.Transit(&output, vk::ImageLayout::eTransferDstOptimal,
                    vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
    runtime.FlushBarriers();

    Push push{
        .width = w,
        .height = h,
        .velocity_scale = Float(flatbuf, 63),
        .log2_exposure = Float(flatbuf, 60),
        .samples = color.info.num_samples,
        .exposure_from_texture = Float(flatbuf, 61) != 0.0f ? 1u : 0u,
    };
    std::array<vk::Image, 4> own;
    std::array<vk::ImageView, 4> own_views;
    for (u32 i = 0; i < own.size(); ++i) {
        own[i] = *resolve.targets[i].image;
        own_views[i] = *resolve.targets[i].view;
    }
    const vk::Image game_output = output.GetImage();
    resolve.SetMotionRepair(push);
    const bool reset = resolve.reset;
    resolve.reset = false;
    if (FrameCapture::Audit()) {
        char text[256];
        std::snprintf(text, sizeof(text),
                      "resolve color=%#llx output=%#llx exposure=%#llx texture=%g fallback=%g "
                      "reset=%d",
                      static_cast<unsigned long long>(color.info.guest_address),
                      static_cast<unsigned long long>(output.info.guest_address),
                      static_cast<unsigned long long>(exposure.info.guest_address),
                      Float(flatbuf, 61), Float(flatbuf, 60), reset ? 1 : 0);
        FrameCapture::AuditNote(text);
    }
    const std::array<float, 2> jitter = resolve.jitter;
    resolve.AdvanceJitter();
    const char* dump = resolve.DumpDirectory();
    const std::optional<OrderCamera> camera = LatestOrderCamera();
    const u32 dump_index = resolve.dump_index;
    const u32 ow = resolve.output_width, oh = resolve.output_height;
    // The output-size image standing in for the resolve output in the rest of the frame.
    const vk::Image chain_output =
        chain.Enabled() && (ow != w || oh != h) ? chain.ArmResolve(output_id, w, h, ow, oh)
                                                : vk::Image{};
    // Neural rendering reads the same guides later in the frame (vk_order_neural.cpp). A dumped
    // frame leaves them in General.
    resolve.guides = OrderGuides{
        .depth = own[2],
        .motion = own[1],
        .depth_view = own_views[2],
        .motion_view = own_views[1],
        .layout = dump ? vk::ImageLayout::eGeneral : vk::ImageLayout::eShaderReadOnlyOptimal,
        .width = w,
        .height = h,
        .output_width = ow,
        .output_height = oh,
        .velocity_scale = push.velocity_scale,
        .depth_inverted = resolve.context_inverted,
        .reset = reset,
        .serial = ++resolve.serial,
    };
    resolve.latest = resolve.guides;
    scheduler.EndRendering();
    auto* const profiler = GpuProfiler::Get();
    std::array<u32, 2> stamps{};
    if (profiler) {
        profiler->Mark(0x5C41E, [] { return std::string{"upscaler: inputs"}; });
        stamps = {profiler->Reserve(0x5C41F, "upscaler: provider"),
                  profiler->Reserve(0x5C420, "upscaler: copy")};
    }
    scheduler.Record([=, &resolve, &instance, &scheduler](vk::CommandBuffer cmdbuf) {
        const auto barrier = [&](vk::Image image, vk::ImageLayout from, vk::ImageLayout to,
                                 vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
                                 vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access) {
            return vk::ImageMemoryBarrier2{
                .srcStageMask = src_stage,
                .srcAccessMask = src_access,
                .dstStageMask = dst_stage,
                .dstAccessMask = dst_access,
                .oldLayout = from,
                .newLayout = to,
                .image = image,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
            };
        };
        const auto compute = vk::PipelineStageFlagBits2::eComputeShader;
        const auto all = vk::PipelineStageFlagBits2::eAllCommands;
        const auto rw = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite;
        // Every image is rewritten each frame: the provider keeps its own history.
        std::array<vk::ImageMemoryBarrier2, 4> start;
        for (u32 i = 0; i < own.size(); ++i) {
            start[i] = barrier(own[i], vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral, all,
                               rw, compute, rw);
        }
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 4, .pImageMemoryBarriers = start.data()});

        const std::array<vk::DescriptorImageInfo, 7> infos{{
            {{}, color_in, vk::ImageLayout::eShaderReadOnlyOptimal},
            {{}, velocity_in, vk::ImageLayout::eShaderReadOnlyOptimal},
            {{}, depth_in, vk::ImageLayout::eDepthStencilReadOnlyOptimal},
            {{}, exposure_in, vk::ImageLayout::eShaderReadOnlyOptimal},
            {{}, own_views[0], vk::ImageLayout::eGeneral},
            {{}, own_views[1], vk::ImageLayout::eGeneral},
            {{}, own_views[2], vk::ImageLayout::eGeneral},
        }};
        std::array<vk::WriteDescriptorSet, 7> writes{};
        for (u32 i = 0; i < writes.size(); ++i) {
            writes[i] = {.dstBinding = i,
                         .descriptorCount = 1,
                         .descriptorType = i >= 4 ? vk::DescriptorType::eStorageImage
                                                  : vk::DescriptorType::eSampledImage,
                         .pImageInfo = &infos[i]};
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *resolve.pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *resolve.layout, 0, writes);
        cmdbuf.pushConstants(*resolve.layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push),
                             &push);
        cmdbuf.dispatch((w + 7) / 8, (h + 7) / 8, 1);

        std::array<vk::ImageMemoryBarrier2, 3> inputs;
        for (u32 i = 0; i < inputs.size(); ++i) {
            inputs[i] = barrier(own[i], vk::ImageLayout::eGeneral,
                                vk::ImageLayout::eShaderReadOnlyOptimal, compute,
                                vk::AccessFlagBits2::eShaderWrite, compute,
                                vk::AccessFlagBits2::eShaderRead);
        }
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 3, .pImageMemoryBarriers = inputs.data()});

        const auto image = [&](u32 i, vk::ImageLayout layout) {
            const auto& target = resolve.targets[i];
            return OrderUpscaleImage{static_cast<VkImage>(own[i]), static_cast<VkImageView>(own_views[i]),
                                     static_cast<VkFormat>(target.format),
                                     i == 3 ? ow : w, i == 3 ? oh : h,
                                     static_cast<VkImageUsageFlags>(target.usage),
                                     static_cast<VkImageLayout>(layout)};
        };
        const auto read_only = vk::ImageLayout::eShaderReadOnlyOptimal;
        const OrderUpscaleFrame frame{
            .command_buffer = static_cast<VkCommandBuffer>(cmdbuf),
            .color = image(0, read_only),
            .depth = image(2, read_only),
            .motion = image(1, read_only),
            .output = image(3, vk::ImageLayout::eGeneral),
            .render_width = w,
            .render_height = h,
            .jitter_x = jitter[0] * JitterSign(0), // what SceneJitter added to the viewports
            .jitter_y = jitter[1] * JitterSign(1),
            .motion_scale_x = 1.0f, // motion is already in pixels
            .motion_scale_y = 1.0f,
            .frame_time_ms = frame_ms,
            .pre_exposure = 1.0f,
            .camera_near = camera ? camera->near_plane : 0.1f,
            .camera_far = camera ? camera->far_plane : 1000.0f,
            .vertical_fov = camera ? 2.0f * std::atan(std::abs(camera->ndc_to_view_y)) : 0.7f,
            .reset_history = reset ? 1u : 0u,
        };
        char error[256]{};
        if (profiler) {
            profiler->Stamp(cmdbuf, stamps[0]);
        }
        const auto result =
            resolve.provider->api.dispatch(resolve.context, &frame, error, sizeof(error));
        if (profiler) {
            profiler->Stamp(cmdbuf, stamps[1]);
        }
        if (result != ORDER_UPSCALE_OK) {
            if (chain_output) {
                // The chain already expects an output-size frame: the game's result, scaled up.
                Scheduler::RecordFullBarrier(cmdbuf);
                const vk::ImageSubresourceLayers color_layer{vk::ImageAspectFlagBits::eColor, 0, 0,
                                                             1};
                const vk::ImageBlit up{
                    .srcSubresource = color_layer,
                    .srcOffsets = std::array{vk::Offset3D{},
                                             vk::Offset3D{s32(w), s32(h), 1}},
                    .dstSubresource = color_layer,
                    .dstOffsets = std::array{vk::Offset3D{},
                                             vk::Offset3D{s32(ow), s32(oh), 1}},
                };
                // The output is in TransferDst, which a blit cannot read: copy from General.
                const auto to_general = barrier(game_output, vk::ImageLayout::eTransferDstOptimal,
                                                vk::ImageLayout::eGeneral, all, rw, all, rw);
                const auto back = barrier(game_output, vk::ImageLayout::eGeneral,
                                          vk::ImageLayout::eTransferDstOptimal, all, rw, all, rw);
                cmdbuf.pipelineBarrier2(
                    {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_general});
                cmdbuf.blitImage(game_output, vk::ImageLayout::eGeneral, chain_output,
                                 vk::ImageLayout::eGeneral, up, vk::Filter::eLinear);
                cmdbuf.pipelineBarrier2(
                    {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &back});
                Scheduler::RecordFullBarrier(cmdbuf);
            }
            // The game's result is still in its output; it stays from now on.
            std::printf("Upscaler: %s failed (%s); the game's temporal resolve takes over\n",
                        resolve.provider->key, error);
            std::fflush(stdout);
            resolve.failed = true;
            return;
        }
        if (FrameCapture::Audit()) {
            const auto to_copy =
                barrier(own[0], read_only, vk::ImageLayout::eGeneral, compute,
                        vk::AccessFlagBits2::eShaderRead, vk::PipelineStageFlagBits2::eTransfer,
                        vk::AccessFlagBits2::eTransferRead);
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_copy});
            FrameCapture::AuditThumb(instance, scheduler, cmdbuf, own[0],
                                     vk::ImageLayout::eGeneral, w, h,
                                     vk::Format::eR16G16B16A16Sfloat, "scene");
            const auto to_read = barrier(own[0], vk::ImageLayout::eGeneral, read_only,
                                         vk::PipelineStageFlagBits2::eTransfer,
                                         vk::AccessFlagBits2::eTransferRead, all, rw);
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_read});
        }
        if (dump) {
            const auto path = [&](const char* name, u32 image_w, u32 image_h) {
                char text[512];
                std::snprintf(text, sizeof(text), "%s/%03u_%s_%ux%u.raw", dump, dump_index, name,
                              image_w, image_h);
                return std::string{text};
            };
            const vk::MemoryBarrier2 settle{
                .srcStageMask = all,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
            };
            std::array<vk::ImageMemoryBarrier2, 4> sources;
            for (u32 i = 0; i < 3; ++i) {
                sources[i] = barrier(own[i], read_only, vk::ImageLayout::eGeneral, all, rw,
                                     vk::PipelineStageFlagBits2::eTransfer,
                                     vk::AccessFlagBits2::eTransferRead);
            }
            sources[3] = barrier(game_output, vk::ImageLayout::eTransferDstOptimal,
                                 vk::ImageLayout::eTransferSrcOptimal, all,
                                 vk::AccessFlagBits2::eMemoryWrite,
                                 vk::PipelineStageFlagBits2::eTransfer,
                                 vk::AccessFlagBits2::eTransferRead);
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1,
                                     .pMemoryBarriers = &settle,
                                     .imageMemoryBarrierCount = 4,
                                     .pImageMemoryBarriers = sources.data()});
            const auto general = vk::ImageLayout::eGeneral;
            DumpOrderImage(instance, scheduler, cmdbuf, own[0], general, w, h, 8, path("color", w, h));
            DumpOrderImage(instance, scheduler, cmdbuf, own[1], general, w, h, 4, path("motion", w, h));
            DumpOrderImage(instance, scheduler, cmdbuf, own[2], general, w, h, 4, path("depth", w, h));
            DumpOrderImage(instance, scheduler, cmdbuf, own[3], general, ow, oh, 8,
                      path("output", ow, oh));
            DumpOrderImage(instance, scheduler, cmdbuf, game_output,
                      vk::ImageLayout::eTransferSrcOptimal, w, h, 8, path("game", w, h));
            const auto back = barrier(game_output, vk::ImageLayout::eTransferSrcOptimal,
                                      vk::ImageLayout::eTransferDstOptimal,
                                      vk::PipelineStageFlagBits2::eTransfer,
                                      vk::AccessFlagBits2::eTransferRead,
                                      vk::PipelineStageFlagBits2::eTransfer,
                                      vk::AccessFlagBits2::eTransferWrite);
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &back});
        }
        const auto copy = barrier(own[3], vk::ImageLayout::eGeneral,
                                  vk::ImageLayout::eTransferSrcOptimal, all, rw,
                                  vk::PipelineStageFlagBits2::eTransfer,
                                  vk::AccessFlagBits2::eTransferRead);
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &copy});
        const vk::ImageSubresourceLayers layer{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
        if (chain_output) {
            Scheduler::RecordFullBarrier(cmdbuf);
            const vk::ImageCopy whole{
                .srcSubresource = layer,
                .dstSubresource = layer,
                .extent = {ow, oh, 1},
            };
            cmdbuf.copyImage(own[3], vk::ImageLayout::eTransferSrcOptimal, chain_output,
                             vk::ImageLayout::eGeneral, whole);
            Scheduler::RecordFullBarrier(cmdbuf);
        }
        if (ow == w && oh == h) {
            const vk::ImageCopy region{
                .srcSubresource = layer,
                .dstSubresource = layer,
                .extent = {w, h, 1},
            };
            cmdbuf.copyImage(own[3], vk::ImageLayout::eTransferSrcOptimal, game_output,
                             vk::ImageLayout::eTransferDstOptimal, region);
        } else {
            // Back down to the render size: everything after the resolve still works there.
            const auto corner = [](u32 x, u32 y) {
                return vk::Offset3D{static_cast<s32>(x), static_cast<s32>(y), 1};
            };
            const vk::ImageBlit region{
                .srcSubresource = layer,
                .srcOffsets = std::array{vk::Offset3D{}, corner(ow, oh)},
                .dstSubresource = layer,
                .dstOffsets = std::array{vk::Offset3D{}, corner(w, h)},
            };
            cmdbuf.blitImage(own[3], vk::ImageLayout::eTransferSrcOptimal, game_output,
                             vk::ImageLayout::eTransferDstOptimal, region, vk::Filter::eLinear);
        }
        const u64 count = ++resolve.frames;
        if (count == 1 || count % 1800 == 0) {
            std::printf("Upscaler: %s reconstructed %llu frames (%s, %u samples, velocity "
                        "scale %g)\n",
                        resolve.provider->key, static_cast<unsigned long long>(count),
                        Sizes(w, h, ow, oh).c_str(), push.samples, push.velocity_scale);
            std::fflush(stdout);
        }
    });
}

} // namespace Vulkan
