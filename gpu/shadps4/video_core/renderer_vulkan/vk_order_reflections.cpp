// SPDX-License-Identifier: GPL-2.0-or-later
// See vk_order_reflections.h.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "shader_recompiler/order_reflections.h"
#include <fmt/format.h>
#include "video_core/renderer_vulkan/order_reflection_publication.h"
#include "video_core/host_shaders/order_reflections_colour_comp.h"
#include "video_core/host_shaders/order_reflections_keep_comp.h"
#include "video_core/host_shaders/order_reflections_nearest_comp.h"
#include "video_core/host_shaders/order_reflections_pack_comp.h"
#include "video_core/host_shaders/order_reflections_trace_comp.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_order_ao.h"
#include "video_core/renderer_vulkan/vk_order_reflections.h"
#include "video_core/renderer_vulkan/vk_order_resolve.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/texture_cache.h"

#include <vk_mem_alloc.h>

namespace Vulkan {

namespace {
u32 override_binds{}; ///< ORDER1886_FRAME_AUDIT: binds of the traced image since Trace

constexpr auto General = vk::ImageLayout::eGeneral;
constexpr auto ReadOnly = vk::ImageLayout::eShaderReadOnlyOptimal;
constexpr auto Compute = vk::PipelineStageFlagBits2::eComputeShader;

enum Stage : u32 { Keep, Colour, Nearest, Trace, Pack, StageCount };

struct Push {
    float world_to_view[3][4];
    float ndc_to_view[2];
    u32 size[2];
    u32 mip;
    float velocity_scale;
    float strength;
    u32 probe;
    float reprojection[3][4];
};
static_assert(sizeof(Push) == 128);

struct Target {
    std::optional<VideoCore::UniqueImage> image;
    std::vector<vk::UniqueImageView> mips;
    vk::UniqueImageView view; ///< every mip
};

struct Binding {
    vk::DescriptorType type;
    vk::ImageView view;
    vk::ImageLayout layout = General;
};

/// Native diagnostic readback, following the resolve dump's deferred-fence write path.
void DumpReflectionImage(const Instance& instance, Scheduler& scheduler, vk::CommandBuffer cmdbuf,
                         vk::Image image, u32 w, u32 h, u32 texel, std::string path, u32 mip = 0) {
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
        std::printf("Reflections: diagnostic readback allocation failed\n");
        return;
    }
    cmdbuf.copyImageToBuffer(image, General, buffer,
        vk::BufferImageCopy{.imageSubresource = {vk::ImageAspectFlagBits::eColor, mip, 0, 1},
                            .imageExtent = {w, h, 1}});
    scheduler.DeferPriorityOperation([allocator = instance.GetAllocator(), buffer, allocation, info,
                                      size = buffer_ci.size, path = std::move(path)] {
        vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
        if (FILE* file = std::fopen(path.c_str(), "wb")) {
            const auto written = std::fwrite(info.pMappedData, 1, size, file);
            if (written != size) {
                std::printf("Reflections: incomplete diagnostic image write\n");
            }
            std::fclose(file);
        } else {
            std::printf("Reflections: diagnostic image open failed\n");
        }
        vmaDestroyBuffer(allocator, buffer, allocation);
    });
}

bool TrackOrderMotion() {
    static const bool enabled = [] {
        const char* env = std::getenv("ORDER1886_REBLUR");
        return env && std::string_view{env} == "1";
    }();
    return enabled;
}

struct MotionReceipt {
    VideoCore::ImageId velocity;
    u64 uid, frame;
    float scale;
    std::chrono::steady_clock::time_point resolved;
};

struct Reflections {
    vk::Device device;
    vk::UniqueSampler nearest, linear;
    std::array<vk::UniquePipeline, StageCount> pipelines;
    std::array<vk::UniqueDescriptorSetLayout, StageCount> set_layouts;
    std::array<vk::UniquePipelineLayout, StageCount> layouts;
    Target colour, normal, depth, sharp, wide, packed;
    u32 width = 0, height = 0;
    bool images_ready = false; ///< in the General layout
    bool history = false;      ///< colour and normal hold the previous frame
    std::chrono::steady_clock::time_point last_keep{};
    bool announced = false, skipped = false;
    std::vector<std::string_view> skip_reasons;

    VideoCore::ImageId prepass[2]{}, shading_normal{};
    u64 prepass_uid[2]{}, shading_normal_uid{};
    VideoCore::ImageId replaced{}; ///< the occlusion image `packed` stands in for
    OrderReflectionPublication publication;
    VideoCore::ImageId coverage_depth{},coverage_source{};
    float velocity_scale = 16.0f;
    struct View3 {
        float rotation[3][3];
        std::array<float, 3> eye;
        std::chrono::steady_clock::time_point when;
    };
    std::optional<View3> last_view; ///< of the last traced frame
    std::optional<MotionReceipt> motion_receipt;
    u64 motion_frame = 0, prepass_frame = 0;
    u32 dump_frames = 0, dump_index = 0;

    std::string DumpDirectory() {
        static const char* directory = std::getenv("ORDER1886_REFLECTION_DUMP");
        if (!directory || !directory[0]) {
            return {};
        }
        if (!dump_frames) {
            const std::string trigger = std::string{directory} + "/trigger";
            if (FILE* file = std::fopen(trigger.c_str(), "r")) {
                if (std::fscanf(file, "%u", &dump_frames) != 1 || dump_frames > 2) {
                    dump_frames = 1;
                }
                std::fclose(file);
                std::remove(trigger.c_str());
            }
        }
        if (!dump_frames) {
            return {};
        }
        --dump_frames;
        ++dump_index;
        return directory;
    }

    void CreateStage(Stage stage, std::span<const u32> code, std::string_view types) {
        // s: sampler2D (nearest), l: sampler2D (linear), t: texture, i: storage image
        std::vector<vk::DescriptorSetLayoutBinding> bindings;
        for (const char type : types) {
            bindings.push_back({
                .binding = static_cast<u32>(bindings.size()),
                .descriptorType = type == 'i'   ? vk::DescriptorType::eStorageImage
                                  : type == 't' ? vk::DescriptorType::eSampledImage
                                                : vk::DescriptorType::eCombinedImageSampler,
                .descriptorCount = 1,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
                .pImmutableSamplers = type == 's' ? &*nearest : type == 'l' ? &*linear : nullptr,
            });
        }
        set_layouts[stage] = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange range{vk::ShaderStageFlagBits::eCompute, 0, sizeof(Push)};
        layouts[stage] = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*set_layouts[stage],
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        }));
        const auto module = CompileSPV(code, device);
        pipelines[stage] = Check(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"},
                    .layout = *layouts[stage],
                }));
        device.destroyShaderModule(module);
    }

    void Create(const Instance& instance) {
        device = instance.GetDevice();
        vk::SamplerCreateInfo info{
            .magFilter = vk::Filter::eNearest,
            .minFilter = vk::Filter::eNearest,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
            .maxLod = VK_LOD_CLAMP_NONE,
        };
        nearest = Check(device.createSamplerUnique(info));
        info.magFilter = info.minFilter = vk::Filter::eLinear;
        info.mipmapMode = vk::SamplerMipmapMode::eLinear;
        linear = Check(device.createSamplerUnique(info));
        CreateStage(Keep, ORDER_REFLECTIONS_KEEP_COMP, "ti");
        CreateStage(Colour, ORDER_REFLECTIONS_COLOUR_COMP, "li");
        CreateStage(Nearest, ORDER_REFLECTIONS_NEAREST_COMP, "si");
        CreateStage(Trace, ORDER_REFLECTIONS_TRACE_COMP, "sttslii");
        CreateStage(Pack, ORDER_REFLECTIONS_PACK_COMP, "stttti");
    }

    void Allocate(Target& target, const Instance& instance, vk::Format format, u32 mips = 1) {
        target.mips.clear();
        target.view.reset();
        target.image.emplace(device, instance.GetAllocator());
        target.image->Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {width, height, 1},
            .mipLevels = mips,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage |
                     vk::ImageUsageFlagBits::eTransferSrc,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        const auto view = [&](u32 first, u32 count) {
            return Check(device.createImageViewUnique({
                .image = *target.image,
                .viewType = vk::ImageViewType::e2D,
                .format = format,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, first, count, 0, 1},
            }));
        };
        target.view = view(0, mips);
        for (u32 i = 0; i < mips; ++i) {
            target.mips.push_back(view(i, 1));
        }
    }

    /// Creates everything on first use and after a change of the render size.
    void Prepare(Rasterizer& rasterizer, u32 w, u32 h) {
        const auto& instance = rasterizer.GetRuntime().GetInstance();
        if (!nearest) {
            Create(instance);
        }
        if (w == width && h == height) {
            return;
        }
        rasterizer.GetRuntime().GetScheduler().Finish(); // the previous images may still be in use
        width = w;
        height = h;
        images_ready = history = false;
        replaced = {};
        Allocate(colour, instance, vk::Format::eR16G16B16A16Sfloat, 8);
        Allocate(normal, instance, vk::Format::eA2B10G10R10UnormPack32);
        Allocate(depth, instance, vk::Format::eR32Sfloat, 7);
        Allocate(sharp, instance, vk::Format::eR16G16B16A16Sfloat);
        Allocate(wide, instance, vk::Format::eR16G16B16A16Sfloat);
        Allocate(packed, instance, vk::Format::eR32G32B32A32Sfloat);
    }

    /// What earlier passes wrote becomes visible to compute; new images get their layout.
    void Begin(vk::CommandBuffer cmdbuf, bool first) {
        std::array<vk::ImageMemoryBarrier2, 6> barriers;
        const std::array<vk::Image, 6> own{*colour.image, *normal.image, *depth.image,
                                           *sharp.image,  *wide.image,   *packed.image};
        for (u32 i = 0; i < own.size(); ++i) {
            barriers[i] = {.dstStageMask = Compute,
                           .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
                           .newLayout = General,
                           .image = own[i],
                           .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0,
                                                VK_REMAINING_MIP_LEVELS, 0, 1}};
        }
        const vk::MemoryBarrier2 memory{
            // the previous frame's lighting reads `packed`, its compute passes the rest
            .srcStageMask = Compute | vk::PipelineStageFlagBits2::eFragmentShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = Compute,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite};
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1,
                                 .pMemoryBarriers = &memory,
                                 .imageMemoryBarrierCount = first ? static_cast<u32>(own.size()) : 0,
                                 .pImageMemoryBarriers = barriers.data()});
    }

    void Run(vk::CommandBuffer cmdbuf, Stage stage, const Push& push, u32 w, u32 h,
             std::initializer_list<Binding> bindings) {
        std::array<vk::DescriptorImageInfo, 8> infos;
        std::array<vk::WriteDescriptorSet, 8> writes;
        u32 count = 0;
        for (const auto& binding : bindings) {
            infos[count] = {{}, binding.view, binding.layout};
            writes[count] = {.dstBinding = count,
                             .descriptorCount = 1,
                             .descriptorType = binding.type,
                             .pImageInfo = &infos[count]};
            ++count;
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *pipelines[stage]);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *layouts[stage], 0, count,
                                    writes.data());
        cmdbuf.pushConstants(*layouts[stage], vk::ShaderStageFlagBits::eCompute, 0, sizeof(push),
                             &push);
        cmdbuf.dispatch((w + 7) / 8, (h + 7) / 8, 1);
        const vk::MemoryBarrier2 written{
            .srcStageMask = Compute,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = Compute | vk::PipelineStageFlagBits2::eFragmentShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite};
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});
    }

    void Skip(const char* why) {
        if (FrameCapture::Audit()) {
            FrameCapture::AuditNote(std::string{"reflection delivery: skipped, "} + why);
        }
        if (std::find(skip_reasons.begin(), skip_reasons.end(), why) == skip_reasons.end()) {
            skip_reasons.emplace_back(why);
            skipped = true;
            std::printf("Reflections: frame left to the probes (%s)\n", why);
            std::fflush(stdout);
        }
    }
};

Reflections& State() {
    static Reflections state;
    return state;
}

struct PrepassMatch {
    VideoCore::ImageId id{};
    VideoCore::Image* velocity{};
};

PrepassMatch FindPrepassVelocity(VideoCore::TextureCache& cache, const Reflections& state,
                                 VideoCore::ImageId normals) {
    const u32 normal_index = state.prepass[0] == normals ? 0 : 1;
    const u32 velocity_index = 1 - normal_index;
    if (!normals || state.prepass[normal_index] != normals ||
        !cache.TryGetImage(normals, state.prepass_uid[normal_index])) {
        return {};
    }
    const auto id = state.prepass[velocity_index];
    return {id, cache.TryGetImage(id, state.prepass_uid[velocity_index])};
}

constexpr auto Sampler = vk::DescriptorType::eCombinedImageSampler;
constexpr auto Texture = vk::DescriptorType::eSampledImage;
constexpr auto Storage = vk::DescriptorType::eStorageImage;

vk::ImageView View(VideoCore::Image& image) {
    VideoCore::ImageViewInfo info{};
    info.format = image.info.pixel_format;
    return *image.FindView(info).image_view;
}

void Read(Runtime& runtime, VideoCore::Image& image) {
    runtime.Transit(&image, ReadOnly, Compute, vk::AccessFlagBits2::eShaderRead);
}

} // namespace

bool OrderReflectionsEnabled() {
    return Shader::OrderReflectionMode() == Shader::OrderReflections::On;
}

std::optional<OrderMotionInput> FindOrderMotionInput(Rasterizer& rasterizer,
                                                      const OrderCamera& camera,
                                                      VideoCore::ImageId depth,
                                                      VideoCore::ImageId normals) {
    if (!TrackOrderMotion() || !depth) {
        return {};
    }
    const auto& state = State();
    // Missing resolves, scene changes, texture-slot reuse and pauses all drop the receipt.
    // The current frame's scale is unavailable until its own late resolve.
    if (!state.motion_receipt || state.prepass_frame != state.motion_frame) {
        return {};
    }
    const auto& receipt = *state.motion_receipt;
    if (receipt.frame + 1 != state.motion_frame ||
        std::chrono::steady_clock::now() - receipt.resolved > std::chrono::milliseconds{250}) {
        return {};
    }
    const auto [id, image] = FindPrepassVelocity(rasterizer.GetTextureCache(), state, normals);
    if (!image || id != receipt.velocity || image->image_uid != receipt.uid ||
        image->info.pixel_format != vk::Format::eA2B10G10R10UnormPack32 ||
        image->info.num_samples != 1 || image->info.size.width != camera.width ||
        image->info.size.height != camera.height) {
        return {};
    }
    return OrderMotionInput{id, SceneJitter(depth), receipt.scale};
}

void NoteOrderTargets(VideoCore::TextureCache& texture_cache, VideoCore::ImageId color0,
                      VideoCore::ImageId color1) {
    if ((!OrderReflectionsEnabled() && !TrackOrderMotion()) || !color0 || !color1) {
        return;
    }
    auto& state = State();
    const auto& first_image = texture_cache.GetImage(color0);
    const auto& second_image = texture_cache.GetImage(color1);
    const auto& first = first_image.info;
    const auto& second = second_image.info;
    constexpr auto packed = vk::Format::eA2B10G10R10UnormPack32;
    if (second.pixel_format != packed) {
        return;
    }
    if (first.pixel_format == packed && first.num_samples == 1 && second.num_samples == 2 &&
        first.size.width == second.size.width && first.size.height == second.size.height) {
        state.prepass[0] = color0;
        state.prepass[1] = color1;
        state.prepass_uid[0] = first_image.image_uid;
        state.prepass_uid[1] = second_image.image_uid;
        state.prepass_frame = state.motion_frame;
    } else if (first.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
               first.num_samples == 2 && second.num_samples == 1 &&
               first.size.width == second.size.width && first.size.height == second.size.height) {
        // The lighting pass uses mixed samples: 2x scene colour, single-sample shading normals.
        // See the native pass census (cap-ao, pass 46); KEEP must sample this as texture2D.
        state.shading_normal = color1;
        state.shading_normal_uid = second_image.image_uid;
    }
}

void NoteOrderResolve(VideoCore::TextureCache& texture_cache, VideoCore::ImageId source,
                      VideoCore::ImageId destination) {
    if (!OrderReflectionsEnabled() && !TrackOrderMotion()) {
        return;
    }
    auto& state = State();
    // The prepass geometric normals are 2x; the occlusion pass reads their resolved image.
    // Follow the actual copy, rather than associating unrelated images by format or size.
    const auto* from = texture_cache.TryGetImage(source, state.prepass_uid[1]);
    auto* to = texture_cache.TryGetImage(destination, 0);
    if (state.prepass[1] != source || !from || !to || from->info.num_samples != 2 ||
        to->info.num_samples != 1 || from->info.pixel_format != to->info.pixel_format ||
        from->info.size.width != to->info.size.width ||
        from->info.size.height != to->info.size.height) {
        return;
    }
    state.prepass[1] = destination;
    state.prepass_uid[1] = to->image_uid;
    static bool reported = false;
    if (!reported) {
        reported = true;
        std::printf("Reflections: prepass normal resolve %#llx (uid %llu) -> %#llx (uid %llu), %ux%u 2x -> 1x\n",
                    static_cast<unsigned long long>(from->info.guest_address),
                    static_cast<unsigned long long>(from->image_uid),
                    static_cast<unsigned long long>(to->info.guest_address),
                    static_cast<unsigned long long>(to->image_uid),
                    to->info.size.width, to->info.size.height);
        std::fflush(stdout);
    }
}

void TraceOrderReflections(Rasterizer& rasterizer, const OrderCamera& camera,
                           vk::ImageView linear_depth, VideoCore::ImageId normals,
                           VideoCore::ImageId occlusion, const std::array<float, 3>* eye,
                           float strength) {
    auto& state = State();
    auto& runtime = rasterizer.GetRuntime();
    auto& texture_cache = rasterizer.GetTextureCache();
    auto& scheduler = runtime.GetScheduler();
    state.replaced = {};
    const auto match = FindPrepassVelocity(texture_cache, state, normals);
    if (!match.velocity) {
        state.history = false;
        return state.Skip("prepass targets not recognised");
    }
    auto& velocity = *match.velocity;
    if (velocity.info.size.width != camera.width || velocity.info.size.height != camera.height ||
        velocity.info.num_samples > 1) {
        return state.Skip("velocity size or samples differ");
    }
    if (state.width != camera.width || state.height != camera.height || !state.history) {
        if (FrameCapture::Audit()) {
            FrameCapture::AuditNote("reflection delivery: skipped, nothing kept of the frame before");
        }
        return; // nothing kept yet
    }
    if (std::chrono::steady_clock::now() - state.last_keep > std::chrono::milliseconds{250}) {
        state.history = false;
        return state.Skip("history interrupted by loading or a pause");
    }
    auto& normal = texture_cache.GetImage(normals);
    auto& game = texture_cache.GetImage(occlusion);
    const vk::ImageView velocity_view = View(velocity), normal_view = View(normal),
                        game_view = View(game);
    Read(runtime, velocity);
    Read(runtime, normal);
    Read(runtime, game);
    runtime.FlushBarriers();

    static const u32 probe = [] {
        const char* env = std::getenv("ORDER1886_REFLECTION_PROBE");
        return env ? static_cast<u32>(std::clamp(std::atoi(env), 0, 2)) : 0u;
    }();
    Push push{.ndc_to_view = {camera.ndc_to_view_x, camera.ndc_to_view_y},
              .size = {state.width, state.height},
              .velocity_scale = state.velocity_scale,
              .strength = strength,
              .probe = probe};
    for (u32 column = 0; column < 3; ++column) {
        std::memcpy(push.world_to_view[column], camera.world_to_view[column], 3 * sizeof(float));
    }
    push.world_to_view[2][3] = camera.far_plane;
    const auto now = std::chrono::steady_clock::now();
    if (eye && state.last_view && now - state.last_view->when < std::chrono::milliseconds{100}) {
        const auto& last = *state.last_view;
        float delta[3][4]{}, trace = 0.0f, travelled = 0.0f;
        for (u32 row = 0; row < 3; ++row) {
            for (u32 i = 0; i < 3; ++i) {
                for (u32 column = 0; column < 3; ++column) {
                    delta[column][row] += last.rotation[i][row] * camera.world_to_view[i][column];
                }
                delta[row][3] += last.rotation[i][row] * ((*eye)[i] - last.eye[i]);
            }
            trace += delta[row][row];
            travelled += delta[row][3] * delta[row][3];
        }
        // A camera cut is not a movement: leave it unknown.
        if (trace > 2.5f && travelled < 1.0f) {
            std::memcpy(push.reprojection, delta, sizeof(delta));
        }
    }
    if (eye) {
        Reflections::View3 view{.eye = *eye, .when = now};
        std::memcpy(view.rotation, camera.world_to_view, sizeof(view.rotation));
        state.last_view = view;
    }
    if (!state.announced) {
        state.announced = true;
        std::printf("Reflections: traced at %ux%u, velocity scale %.1f, strength %.2f, diagnostic probe %u\n",
                    state.width, state.height, state.velocity_scale, strength, probe);
        std::fflush(stdout);
    }
    state.replaced = occlusion;
    override_binds = 0;
    if (FrameCapture::Audit()) {
        FrameCapture::AuditNote("reflection delivery: installed");
    }
    scheduler.EndRendering();
    auto* const profiler = GpuProfiler::Get();
    std::array<u32, 2> stamps{};
    if (profiler) {
        profiler->Mark(0xA0A1, [] { return std::string{"reflections: depth"}; });
        stamps = {profiler->Reserve(0xA0A6, "reflections: trace"),
                  profiler->Reserve(0xA0A7, "reflections: pack")};
    }
    const std::string dump_directory = state.DumpDirectory();
    const u32 dump_index = state.dump_index;
    const auto& instance = runtime.GetInstance();
    scheduler.Record([=, &state, &instance, &scheduler](vk::CommandBuffer cmdbuf) mutable {
        const u32 w = state.width, h = state.height;
        state.Begin(cmdbuf, false);
        for (u32 mip = 0; mip < state.depth.mips.size(); ++mip) {
            push.mip = mip;
            state.Run(cmdbuf, Nearest, push, std::max(w >> mip, 1u), std::max(h >> mip, 1u),
                      {{Sampler, mip ? *state.depth.mips[mip - 1] : linear_depth},
                       {Storage, *state.depth.mips[mip]}});
        }
        if (profiler) {
            profiler->Stamp(cmdbuf, stamps[0]);
        }
        state.Run(cmdbuf, Trace, push, w, h,
                  {{Sampler, *state.depth.view},
                   {Texture, normal_view, ReadOnly},
                   {Texture, velocity_view, ReadOnly},
                   {Sampler, *state.normal.view},
                   {Sampler, *state.colour.view},
                   {Storage, *state.sharp.view},
                   {Storage, *state.wide.view}});
        if (profiler) {
            profiler->Stamp(cmdbuf, stamps[1]);
        }
        state.Run(cmdbuf, Pack, push, w, h,
                  {{Sampler, *state.depth.view},
                   {Texture, normal_view, ReadOnly},
                   {Texture, *state.sharp.view},
                   {Texture, *state.wide.view},
                   {Texture, game_view, ReadOnly},
                   {Storage, *state.packed.view}});
        if (!dump_directory.empty()) {
            const vk::MemoryBarrier2 ready{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead};
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &ready});
            const auto dump = [&](const Target& target, const char* tag, u32 texel) {
                const std::string path = dump_directory + "/" + std::to_string(dump_index) +
                    "_" + tag + "_" + std::to_string(w) + "x" + std::to_string(h) + ".raw";
                DumpReflectionImage(instance, scheduler, cmdbuf, *target.image, w, h, texel, path);
            };
            dump(state.packed, "packed_rgba32f", 16);
            dump(state.sharp, "sharp_rgba16f", 8);
            dump(state.wide, "wide_rgba16f", 8);
            dump(state.colour, "history_rgba16f", 8);
            dump(state.normal, "normal_rgb10a2", 4);
            for (const u32 mip : {1u, 2u, 7u}) {
                const u32 mw = std::max(w >> mip, 1u), mh = std::max(h >> mip, 1u);
                const std::string path = dump_directory + "/" + std::to_string(dump_index) +
                    "_history-mip" + std::to_string(mip) + "_rgba16f_" +
                    std::to_string(mw) + "x" + std::to_string(mh) + ".raw";
                DumpReflectionImage(instance, scheduler, cmdbuf, *state.colour.image,
                                    mw, mh, 8, path, mip);
            }
            const vk::MemoryBarrier2 done{
                .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
                .srcAccessMask = vk::AccessFlagBits2::eTransferRead,
                .dstStageMask = Compute | vk::PipelineStageFlagBits2::eFragmentShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite};
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &done});
        }
    });
}

void KeepOrderFrame(Rasterizer& rasterizer, std::span<const VideoCore::ImageId> images,
                    std::span<const u32> flatbuf) {
    const bool reflections = OrderReflectionsEnabled();
    const bool motion = TrackOrderMotion();
    if (!reflections && !motion) {
        return;
    }
    auto& state = State();
    auto& texture_cache = rasterizer.GetTextureCache();
    if (motion) {
        state.motion_receipt.reset();
        const auto velocity = state.prepass[0]; // The packed single-sample target.
        const auto uid = state.prepass_uid[0];
        if (velocity && uid && state.prepass_frame == state.motion_frame &&
            flatbuf.size() > 63 && std::find(images.begin(), images.end(), velocity) != images.end() &&
            texture_cache.TryGetImage(velocity, uid)) {
            float scale;
            std::memcpy(&scale, &flatbuf[63], sizeof(scale));
            if (std::isfinite(scale) && scale > 0.f && scale <= 65504.f) {
                state.motion_receipt = MotionReceipt{velocity, uid, state.motion_frame, scale,
                                                     std::chrono::steady_clock::now()};
            }
        }
    }
    if (!reflections) {
        state.prepass[0] = state.prepass[1] = {};
        state.prepass_uid[0] = state.prepass_uid[1] = 0;
        return;
    }
    auto& runtime = rasterizer.GetRuntime();
    auto& scheduler = runtime.GetScheduler();
    if (FrameCapture::Audit()) {
        FrameCapture::AuditNote(fmt::format(
            "reflection delivery: lighting bound the traced image {} times", override_binds));
        override_binds = 0;
    }
    state.replaced = {}; // lighting is over
    state.history = false;
    // IDs are recycled by the texture cache. Accept only targets observed in this frame,
    // with the same image generation, even when a scene change skips part of its lighting.
    const auto shading_normal = std::exchange(state.shading_normal, {});
    const auto shading_normal_uid = std::exchange(state.shading_normal_uid, 0);
    state.prepass[0] = state.prepass[1] = {};
    state.prepass_uid[0] = state.prepass_uid[1] = 0;
    auto* current_normal = texture_cache.TryGetImage(shading_normal, shading_normal_uid);

    // The resolve binds one RGBA16F image for storage, its output; the rest it samples.
    VideoCore::ImageId output_id{};
    for (const auto id : images) {
        const auto& image = texture_cache.GetImage(id);
        if (image.info.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
            image.info.num_samples == 1 && image.usage.storage &&
            image.backing->state.layout != ReadOnly) {
            output_id = id;
        }
    }
    if (!output_id || !current_normal || flatbuf.size() < 64) {
        if (!state.skipped) {
            for (const auto id : images) {
                const auto& image = texture_cache.GetImage(id);
                std::printf("Reflections: resolve image %ux%u %s samples %u layout %s storage %u\n",
                            image.info.size.width, image.info.size.height,
                            vk::to_string(image.info.pixel_format).c_str(), image.info.num_samples,
                            vk::to_string(image.backing->state.layout).c_str(),
                            u32(image.usage.storage));
            }
            std::printf("Reflections: shading normals %u, constants %zu\n",
                        u32(current_normal != nullptr), flatbuf.size());
        }
        return state.Skip("resolve output or shading normals not recognised");
    }
    auto& output = texture_cache.GetImage(output_id);
    auto& normal = *current_normal;
    const u32 w = output.info.size.width, h = output.info.size.height;
    if (normal.info.size.width != w || normal.info.size.height != h) {
        return state.Skip("shading normals differ in size");
    }
    std::memcpy(&state.velocity_scale, &flatbuf[63], sizeof(float));
    state.Prepare(rasterizer, w, h);
    const vk::ImageView output_view = View(output), normal_view = View(normal);
    Read(runtime, output);
    Read(runtime, normal);
    runtime.FlushBarriers();
    const bool first = !state.images_ready;
    state.images_ready = state.history = true;
    state.last_keep = std::chrono::steady_clock::now();
    scheduler.EndRendering();
    if (auto* profiler = GpuProfiler::Get()) {
        profiler->Mark(0xA0A2, [] { return std::string{"reflections: keep the frame"}; });
    }
    scheduler.Record([=, &state](vk::CommandBuffer cmdbuf) {
        Push push{.size = {w, h}};
        state.Begin(cmdbuf, first);
        state.Run(cmdbuf, Keep, push, w, h,
                  {{Texture, normal_view, ReadOnly}, {Storage, *state.normal.view}});
        for (u32 mip = 0; mip < state.colour.mips.size(); ++mip) {
            push.mip = mip;
            state.Run(cmdbuf, Colour, push, std::max(w >> mip, 1u), std::max(h >> mip, 1u),
                      {{Sampler, mip ? *state.colour.mips[mip - 1] : output_view,
                        mip ? General : ReadOnly},
                       {Storage, *state.colour.mips[mip]}});
        }
    });
}

vk::ImageView OrderOcclusionOverride(VideoCore::ImageId image) {
    if (!OrderReflectionsEnabled()) {
        return {};
    }
    const auto& state = State();
    if (!state.replaced || state.replaced != image) {
        return {};
    }
    ++override_binds;
    return *state.packed.view;
}

void NewOrderReflectionFrame() {
    if (TrackOrderMotion()) ++State().motion_frame;
    if (Shader::OrderReflectionCoverageEnabled()) State().publication.NewFrame();
}

void PublishOrderReflectionSource(Rasterizer& rasterizer,VideoCore::ImageId depth,
                                  VideoCore::ImageId source) {
    if (!Shader::OrderReflectionCoverageEnabled() || !depth || !source) return;
    auto& cache=rasterizer.GetTextureCache();
    const auto& d=cache.GetImage(depth);
    const auto& s=cache.GetImage(source);
    if (!d.backing || !s.backing || !d.info.props.is_depth ||
        s.info.pixel_format != vk::Format::eR8G8Unorm ||
        d.info.size.width!=s.info.size.width || d.info.size.height!=s.info.size.height) return;
    auto& state=State();
    state.coverage_depth=depth;state.coverage_source=source;
    state.publication.Publish(d.info.guest_address,d.image_uid,s.image_uid,
                               s.info.size.width,s.info.size.height);
}

OrderReflectionImage ExtraOrderReflectionImage(Rasterizer& rasterizer,u64 depth_address,
    u32 width,u32 height,bool opaque_normal_pass,bool& barrier) {
    if (!Shader::OrderReflectionCoverageEnabled()) return {};
    auto& state=State();auto& cache=rasterizer.GetTextureCache();
    const auto* depth=cache.TryGetImage(state.coverage_depth,state.publication.depth_uid);
    auto* source=cache.TryGetImage(state.coverage_source,state.publication.source_uid);
    if (!depth || !source || !state.publication.Matches(depth_address,depth->image_uid,
        source->image_uid,width,height,opaque_normal_pass)) return {};
    if (Shader::OrderReflectionMode()==Shader::OrderReflections::Tint) {
        // Tint tests eligible consumers, not SSR hits. The native RG8 view has
        // implicit alpha 1; the required null descriptor load has alpha zero.
        auto& runtime=rasterizer.GetRuntime();
        barrier|=runtime.Transit(source,ReadOnly,vk::PipelineStageFlagBits2::eFragmentShader,
                                  vk::AccessFlagBits2::eShaderRead);
        return {View(*source),ReadOnly,state.coverage_source};
    }
    const auto view=OrderOcclusionOverride(state.coverage_source);
    return {view,General,{}};
}

} // namespace Vulkan
