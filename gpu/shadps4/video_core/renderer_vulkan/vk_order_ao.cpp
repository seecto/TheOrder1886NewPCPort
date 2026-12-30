// SPDX-License-Identifier: GPL-2.0-or-later
// See vk_order_ao.h.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include <fmt/format.h>
#include "video_core/renderdoc.h"
#include "video_core/host_shaders/order_ao_comp.h"
#include "video_core/host_shaders/order_ao_shared_comp.h"
#include "video_core/host_shaders/order_rt_comp.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_order_ao.h"
#include "video_core/renderer_vulkan/order_ao_denoise_options.h"
#include "video_core/renderer_vulkan/order_rt_switch.h"
#include "video_core/renderer_vulkan/vk_order_reflections.h"
#include "shader_recompiler/order_reflections.h"
#include "video_core/renderer_vulkan/vk_order_scene.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/texture_cache.h"
#include "ps4_toggles.h"

#include <vk_mem_alloc.h>
#include <filesystem>
#include <vector>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "../../../../private/nrd/bridge.h"
#include "video_core/host_shaders/order_reblur_comp.h"

namespace Vulkan {

namespace {

/// ORDER1886_RT_CONTROL=<file>, unattended tests: "<serial> on|off shot|-". A new serial applies
/// the switch and, with "shot", saves the game's frame as F12 does. No keyboard or window focus.
void PollControl(OrderRtSwitch::State& rt_switch) {
    static const char* path = std::getenv("ORDER1886_RT_CONTROL");
    static u32 calls = 0, seen = 0;
    if (!path || !*path || ++calls % 8 != 0) {
        return;
    }
    FILE* const file = std::fopen(path, "r");
    if (!file) {
        return;
    }
    u32 serial = 0;
    char state[8]{}, shot[8]{};
    const int read = std::fscanf(file, "%u %7s %7s", &serial, state, shot);
    std::fclose(file);
    if (read != 3 || serial == seen) {
        return;
    }
    seen = serial;
    rt_switch.Set(std::strcmp(state, "on") == 0);
    if (std::strcmp(shot, "shot") == 0) {
        VideoCore::RequestScreenshot(VideoCore::ScreenshotRequest::GameOnly);
    }
    std::printf("RT control: serial=%u ambient=%s shot=%s\n", serial, state, shot);
    std::fflush(stdout);
}
// Lighting invocations that asked for ray-traced ambient occlusion: low word all of them, high
// word those whose occlusion came from rays. The others kept the screen-space horizons.
std::atomic<u64> rt_ao_coverage{};

constexpr u64 CapsuleOcclusion = 0xf371a798;
constexpr u64 OcclusionUpsample = 0xc1a458ad;
constexpr u32 Mips = 5;

enum Stage : u32 {
    Linearize, Downsample, Occlusion, Denoise, Apply, StageCount,
    RayOcclusion = StageCount, RayCheck, RayHit, RayCopy, ///< order_rt.comp
};

struct Push {
    float world_to_view[3][4];
    float ndc_to_view[2];
    u32 size[2];
    float radius, power, specular;
    u32 mip;
    u32 noise_index;
};
static_assert(sizeof(Push) <= 128);

struct RayPush { // order_rt.comp
    float world_to_view[3][4];
    float ndc_to_view[2];
    u32 size[2];
    float eye[3];
    float radius;
    u64 scene, report;
    u32 noise_index, rays;
    u64 cutouts;
    float march, velocity_scale;
};
static_assert(sizeof(RayPush) == 120);

struct Target {
    std::optional<VideoCore::UniqueImage> image;
    vk::UniqueImageView view;
};

float Setting(const char* name, float fallback) {
    const char* env = std::getenv(name);
    return env && env[0] ? std::strtof(env, nullptr) : fallback;
}

/// The ambient occlusion's numbers. They start from the environment; ORDER1886_RT_TUNING=<file>
/// with "name value" lines changes them while the game runs (scripts/feature_tuner.py).
struct Tuning {
    float radius, power, specular, length, march, rays, normals, passes;
    float reflections; ///< scales the screen-space reflections, not the occlusion
};

const Tuning& PollTuning(OrderRtSwitch::State& rt_switch) {
    static Tuning tuning{Setting("ORDER1886_AO_RADIUS", 0.7f),
                         Setting("ORDER1886_AO_POWER", 1.2f),
                         Setting("ORDER1886_AO_SPECULAR", 0.8f),
                         Setting("ORDER1886_RT_AO_LENGTH", 0.6f),
                         Setting("ORDER1886_RT_AO_MARCH", 0.08f),
                         Setting("ORDER1886_RT_AO_RAYS", 2.0f),
                         Setting("ORDER1886_RT_AO_NORMALS", 32.0f),
                         Setting("ORDER1886_RT_AO_PASSES", 2.0f),
                         Setting("ORDER1886_REFLECTION_STRENGTH", 1.0f)};
    static const char* path = std::getenv("ORDER1886_RT_TUNING");
    static u32 calls = 0;
    static int asked = -1; // the last "ambient" line, so that F8 stays in charge between changes
    if (!path || !*path || ++calls % 8 != 0) {
        return tuning;
    }
    FILE* const file = std::fopen(path, "r");
    if (!file) {
        return tuning;
    }
    char name[16]{};
    float value = 0;
    while (std::fscanf(file, "%15s %f", name, &value) == 2) {
        const auto take = [&](const char* wanted, float& into, float low, float high) {
            if (std::strcmp(name, wanted) == 0 && value >= low && value <= high) {
                into = value;
            }
        };
        take("radius", tuning.radius, 0.05f, 5.0f);
        take("power", tuning.power, 0.1f, 6.0f);
        take("specular", tuning.specular, 0.0f, 1.0f);
        take("length", tuning.length, 0.05f, 5.0f);
        take("march", tuning.march, 0.0f, 0.5f);
        take("rays", tuning.rays, 1.0f, 16.0f);
        take("normals", tuning.normals, 1.0f, 128.0f);
        take("passes", tuning.passes, 1.0f, 2.0f);
        take("reflections", tuning.reflections, 0.0f, 1.0f);
        if (std::strcmp(name, "ambient") == 0 && int(value != 0) != asked) {
            asked = value != 0;
            rt_switch.Set(asked != 0);
        }
    }
    std::fclose(file);
    return tuning;
}


bool SharedDenoiseRequested() {
    static const bool requested=[] {
        const char* value=std::getenv("ORDER1886_AO_SHARED_DENOISE");
        return AoDenoise::Requested(value ? value : "");
    }();
    return requested;
}

struct Pass {
    vk::Device device;
    vk::UniqueSampler nearest;
    vk::UniqueDescriptorSetLayout set_layout;
    vk::UniquePipelineLayout layout;
    std::array<vk::UniquePipeline, StageCount> pipelines;
    vk::UniquePipeline shared_denoise;
    std::array<vk::UniquePipeline, 4> rays; ///< occlusion, check of the scene, hit, copy
    Target depth;                                  ///< linear, with mips
    std::array<vk::UniqueImageView, Mips> depth_mips;
    std::array<Target, 2> occlusion; ///< to go back and forth
    u32 width = 0, height = 0;
    bool images_ready = false; ///< in General layout
    bool announced = false, skipped = false;

    void Create(const Instance& instance) {
        device = instance.GetDevice();
        nearest = Check(device.createSamplerUnique({
            .magFilter = vk::Filter::eNearest,
            .minFilter = vk::Filter::eNearest,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
            .maxLod = VK_LOD_CLAMP_NONE,
        }));
        const auto stage = vk::ShaderStageFlagBits::eCompute;
        const std::array<vk::DescriptorSetLayoutBinding, 7> bindings{{
            {0, vk::DescriptorType::eSampledImage, 1, stage},
            {1, vk::DescriptorType::eSampledImage, 1, stage},
            {2, vk::DescriptorType::eCombinedImageSampler, 1, stage, &*nearest},
            {3, vk::DescriptorType::eStorageImage, 1, stage},
            {4, vk::DescriptorType::eSampledImage, 1, stage},
            {5, vk::DescriptorType::eStorageImage, 1, stage},
            {6, vk::DescriptorType::eStorageImage, 1, stage},
        }};
        set_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange range{stage, 0, 128};
        layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*set_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        }));
        const auto make = [&](std::span<const u32> code, std::span<vk::UniquePipeline> out,
                              u32 first=0, bool optional=false) {
            auto shader = device.createShaderModuleUnique({.codeSize=code.size_bytes(), .pCode=code.data()});
            if (optional && shader.result != vk::Result::eSuccess &&
                shader.result != vk::Result::eErrorDeviceLost) return false;
            auto module = Check(std::move(shader));
            for (u32 i = 0; i < out.size(); ++i) {
                const vk::SpecializationMapEntry entry{0, 0, sizeof(u32)};
                const u32 value=first+i;
                const vk::SpecializationInfo constants{1, &entry, sizeof(u32), &value};
                auto built = device.createComputePipelineUnique(
                    {}, vk::ComputePipelineCreateInfo{
                            .stage = {.stage = stage,
                                      .module = *module,
                                      .pName = "main",
                                      .pSpecializationInfo = &constants},
                            .layout = *layout,
                        });
                if (optional && built.result != vk::Result::eSuccess &&
                    built.result != vk::Result::eErrorDeviceLost) return false;
                out[i] = Check(std::move(built));
            }
            return true;
        };
        make(ORDER_AO_COMP, pipelines);
        if (SharedDenoiseRequested()) {
            if (instance.GetPhysicalDevice().getProperties().limits.maxComputeSharedMemorySize>=AoDenoise::SharedBytes) {
                make(ORDER_AO_SHARED_COMP,std::span{&shared_denoise,1},Denoise);
                std::printf("AO denoise: shared tile enabled, group=8x8 halo=2*stride LDS=5120 bytes AO_only=1\n");
            } else {
                std::printf("AO denoise: shared tile refused (device shared-memory limit); original path\n");
            }
        }
        if (OrderRayTracingRequested() && instance.IsRayQueryControlEnabled()) {
            make(ORDER_RT_COMP, std::span{rays}.first(2));
            if (Setting("ORDER1886_REBLUR", 0) == 1) {
                if (!make(ORDER_REBLUR_COMP, std::span{rays}.subspan(2,1), 0, true) ||
                    !make(ORDER_RT_COMP, std::span{rays}.subspan(3,1), 2, true)) {
                    rays[2].reset();
                    std::puts("REBLUR unavailable during shader setup");
                }
            }
        }
    }

    vk::UniqueImageView View(vk::Image image, vk::Format format, u32 mip, u32 mips) {
        return Check(device.createImageViewUnique({
            .image = image,
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, mip, mips, 0, 1},
        }));
    }

    void Allocate(Target& target, const Instance& instance, vk::Format format, u32 mips, bool readback = false, u32 divisor = 1) {
        target.view.reset();
        target.image.emplace(device, instance.GetAllocator());
        target.image->Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {(width + divisor - 1) / divisor, (height + divisor - 1) / divisor, 1},
            .mipLevels = mips,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage |
                     (readback ? vk::ImageUsageFlags{vk::ImageUsageFlagBits::eTransferSrc}
                               : vk::ImageUsageFlags{}),
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        target.view = View(*target.image, format, 0, mips);
    }

    /// The caller has waited for the GPU.
    void Resize(const Instance& instance, u32 w, u32 h) {
        width = w;
        height = h;
        images_ready = false;
        for (auto& view : depth_mips) {
            view.reset();
        }
        Allocate(depth, instance, vk::Format::eR32Sfloat, Mips);
        for (u32 i = 0; i < Mips; ++i) {
            depth_mips[i] = View(*depth.image, vk::Format::eR32Sfloat, i, 1);
        }
        for (auto& target : occlusion) {
            Allocate(target, instance, vk::Format::eR8Unorm, 1);
        }
    }

    void Skip(const char* why) {
        if (!skipped) {
            skipped = true;
            std::printf("Ambient occlusion: frame left to the game (%s)\n", why);
            std::fflush(stdout);
        }
    }
};

#include "../../../../private/nrd/vk_shadow_adapter.inl"

// No commands reference a first plan that failed. ResetExtent also restores
// first only after the scheduler has retired every use of the old targets.
void ReleaseUnusedAdapter(std::unique_ptr<ShadowAdapter>& adapter) {
    if (adapter && adapter->first) adapter.reset();
}

// One diagnostic sample. The three masks share the same depth pyramid,
// normals and camera. Apply is never run against the game's output here.
struct VisualSample {
    std::array<Target, 6> images;
    bool reblur{}, shared_hit{}, horizon_only{};
    VmaAllocator allocator{};
    VkBuffer buffer{};
    VmaAllocation memory{};
    VmaAllocationInfo info{};
    u32 width{}, height{}, serial{};
    u64 bytes{};
    std::string directory;

    ~VisualSample() {
        if (buffer) {
            vmaDestroyBuffer(allocator, buffer, memory);
        }
    }

    bool Create(const Instance& instance, Pass& pass, const char* dir, u32 index) {
        width = pass.width;
        height = pass.height;
        if (!dir || !*dir || !width || !height || u64(width) * height > 3840 * 2160) {
            return false;
        }
        directory = dir;
        serial = index;
        allocator = instance.GetAllocator();
        const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                    .size = u64(width) * height * 3,
                                    .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        const VmaAllocationCreateInfo alloc{
            .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
        if (vmaCreateBuffer(allocator, &ci, &alloc, &buffer, &memory, &info) != VK_SUCCESS ||
            !info.pMappedData) {
            return false;
        }
        bytes = info.size;
        for (auto& image : images) {
            pass.Allocate(image, instance, vk::Format::eR8Unorm, 1, true);
            bytes += pass.device.getImageMemoryRequirements(*image.image).size;
        }
        return true;
    }

    void Begin(vk::CommandBuffer cmd) const {
        std::array<vk::ImageMemoryBarrier2, 6> barriers{};
        for (u32 i = 0; i < barriers.size(); ++i) {
            barriers[i] = {.dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                           .dstAccessMask = vk::AccessFlagBits2::eShaderRead |
                                            vk::AccessFlagBits2::eShaderWrite,
                           .newLayout = vk::ImageLayout::eGeneral,
                           .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                           .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                           .image = *images[i].image,
                           .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
        }
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = static_cast<u32>(barriers.size()),
                              .pImageMemoryBarriers = barriers.data()});
    }

    void Copy(vk::CommandBuffer cmd, u32 slot, u32 plane) const {
        const vk::Image image = *images[slot].image;
        const vk::ImageMemoryBarrier2 barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eTransferSrcOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
        cmd.copyImageToBuffer(image, vk::ImageLayout::eTransferSrcOptimal, buffer,
                              vk::BufferImageCopy{.bufferOffset = u64(plane) * width * height,
                                  .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                  .imageExtent = {width, height, 1}});
    }

    void Save() const {
        if (vmaInvalidateAllocation(allocator, memory, 0, VK_WHOLE_SIZE) != VK_SUCCESS) {
            return;
        }
        constexpr const char* names[]{"ao_a", "ao_b", "ao_c"};
        const size_t size = size_t(width) * height;
        for (u32 i = 0; i < 3; ++i) {
            const auto path = directory + "/" + names[i] + "_" + std::to_string(width) + "x" +
                              std::to_string(height) + ".raw";
            FILE* file = std::fopen(path.c_str(), "wb");
            if (!file) {
                return;
            }
            const auto wrote = std::fwrite(static_cast<const char*>(info.pMappedData) + i * size,
                                           1, size, file);
            if (std::fclose(file) != 0 || wrote != size) {
                return;
            }
        }
        if (FILE* receipt = std::fopen((directory + "/ao.json").c_str(), "wb")) {
            std::fprintf(receipt, "{\"serial\":%u,\"width\":%u,\"height\":%u,"
                         "\"scratch_bytes\":%llu,\"reblur\":%s,\"shared_hit\":%s,\"horizon_only\":%s,\"completed\":true}\n",
                         serial, width, height,
                         static_cast<unsigned long long>(bytes), reblur ? "true" : "false",
                         shared_hit ? "true" : "false", horizon_only ? "true" : "false");
            std::fclose(receipt);
        }
    }
};

std::optional<OrderCamera> camera;
std::atomic<u64> camera_serial{0};

float Float(std::span<const u32> flatbuf, size_t index) {
    float value;
    std::memcpy(&value, &flatbuf[index], sizeof(value));
    return value;
}

/// Constants of cs f371a798: projection at 52, its inverse at 60, the view rotation at 76, then
/// near, far, the depth linearization and the render size.
std::optional<OrderCamera> ReadCamera(std::span<const u32> flatbuf) {
    if (flatbuf.size() < 94) {
        return std::nullopt;
    }
    OrderCamera c{
        .near_plane = Float(flatbuf, 88),
        .far_plane = Float(flatbuf, 89),
        .depth_a = Float(flatbuf, 90),
        .depth_b = Float(flatbuf, 91),
        .ndc_to_view_x = Float(flatbuf, 60),
        .ndc_to_view_y = Float(flatbuf, 65),
        .width = static_cast<u32>(Float(flatbuf, 92)),
        .height = static_cast<u32>(Float(flatbuf, 93)),
    };
    bool sane = c.near_plane > 0.0f && c.far_plane > c.near_plane && c.depth_b != 0.0f &&
                std::isfinite(c.ndc_to_view_x) && std::isfinite(c.ndc_to_view_y) &&
                c.ndc_to_view_x != 0.0f && c.ndc_to_view_y != 0.0f;
    for (u32 column = 0; column < 3; ++column) {
        float length = 0.0f;
        for (u32 row = 0; row < 3; ++row) {
            const float value = Float(flatbuf, 76 + column * 4 + row);
            c.world_to_view[column][row] = value;
            length += value * value;
        }
        sane = sane && std::abs(length - 1.0f) < 0.01f; // a rotation
    }
    return sane ? std::optional{c} : std::nullopt;
}

bool OcclusionEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("ORDER1886_AO");
        return env && env[0] == '1';
    }();
    return enabled;
}

Pass& State() {
    static Pass pass;
    return pass;
}

void Run(Rasterizer& rasterizer, std::span<const VideoCore::ImageId> images) {
    static auto& pass = State();
    static std::unique_ptr<ShadowAdapter> ambient;
    static bool ambient_unavailable = false;
    const Tuning& tuning = PollTuning(OrderRtSwitch::Get());
    const float radius = tuning.radius;
    const float power = tuning.power;
    const float specular = tuning.specular;
    const float ray_length = tuning.length;
    auto& rt_switch = OrderRtSwitch::Get();
    PollControl(rt_switch);
    // One reading per pass: the key may change the switch at any time.
    const auto effects = rt_switch.Resolve(OcclusionEnabled());
    const float march = tuning.march;
    const u32 ray_count = static_cast<u32>(tuning.rays);
    if (!camera) {
        return pass.Skip("no camera constants");
    }
    auto& runtime = rasterizer.GetRuntime();
    auto& texture_cache = rasterizer.GetTextureCache();
    auto& scheduler = runtime.GetScheduler();
    const u32 w = camera->width, h = camera->height;

    VideoCore::ImageId depth_id{}, normal_id{}, output_id{};
    for (const auto id : images) {
        const auto& image = texture_cache.GetImage(id);
        if (image.info.size.width != w || image.info.size.height != h) {
            continue;
        }
        const auto format = image.info.pixel_format;
        if (image.info.props.is_depth && image.info.num_samples > 1) {
            depth_id = id;
        } else if (format == vk::Format::eA2B10G10R10UnormPack32) {
            normal_id = id;
        } else if (format == vk::Format::eR8G8Unorm) {
            output_id = id;
        }
    }
    if (!depth_id || !normal_id || !output_id) {
        return pass.Skip("inputs not recognised");
    }
    if (!pass.layout) {
        pass.Create(runtime.GetInstance());
    }
    if (w != pass.width || h != pass.height) {
        scheduler.Finish(); // the previous images may still be in use
        if (ambient && !ambient->ResetExtent()) {
            std::puts("REBLUR unavailable after resize");
            ambient_unavailable = true;
            ambient.reset();
        }
        pass.Resize(runtime.GetInstance(), w, h);
    }
    auto& depth = texture_cache.GetImage(depth_id);
    auto& normal = texture_cache.GetImage(normal_id);
    auto& output = texture_cache.GetImage(output_id);
    const auto view = [](VideoCore::Image& image, bool storage) {
        VideoCore::ImageViewInfo info{};
        info.format = image.info.pixel_format;
        info.is_storage = storage;
        return *image.FindView(info).image_view;
    };
    const vk::ImageView depth_view = view(depth, false), normal_view = view(normal, false),
                        output_view = view(output, true);
    runtime.Transit(&depth, vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderRead);
    runtime.Transit(&normal, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderRead);
    runtime.Transit(&output, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                    vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
    runtime.FlushBarriers();

    Push push{
        .ndc_to_view = {camera->ndc_to_view_x, camera->ndc_to_view_y},
        .size = {w, h},
        .radius = radius,
        .power = power,
        .specular = specular,
    };
    for (u32 column = 0; column < 3; ++column) {
        std::memcpy(push.world_to_view[column], camera->world_to_view[column], 3 * sizeof(float));
    }
    push.world_to_view[0][3] = camera->depth_a;
    push.world_to_view[1][3] = camera->depth_b;
    push.world_to_view[2][3] = camera->far_plane;

    if (!pass.announced && OcclusionEnabled()) {
        pass.announced = true;
        std::printf("Ambient occlusion: full resolution %ux%u, radius %.2f m, power %.2f, specular "
                    "%.2f; camera near %.2f far %.0f vertical fov %.1f degrees\n",
                    w, h, radius, power, specular, camera->near_plane, camera->far_plane,
                    std::atan(std::abs(camera->ndc_to_view_y)) * 2.0f * 57.29578f);
        std::fflush(stdout);
    }
    const bool first = !pass.images_ready, occlusion = effects.scene_occlusion;
    pass.images_ready = true;
    std::optional<OrderSceneView> scene;
    u64 report = 0;
    RayPush ray_push{};
    if (pass.rays[0] && (scene = BuildOrderScene(rasterizer))) {
        std::memcpy(&ray_push, &push, offsetof(RayPush, eye));
        std::memcpy(ray_push.eye, scene->eye.data(), sizeof(ray_push.eye));
        report = OrderSceneReport(w, h);
        ray_push.radius = ray_length;
        ray_push.scene = scene->structure;
        ray_push.report = report;
        ray_push.cutouts = scene->cutouts;
        ray_push.noise_index = scene->frame % 64;
        ray_push.rays = std::max(ray_count, 1u);
        ray_push.march = march;
    }
    const bool ray_occlusion = effects.ambient;
    const bool trace = scene && ray_occlusion;
    const float ray_normals = tuning.normals;
    const bool two_passes = tuning.passes > 1.5f;
    const bool second = trace && two_passes;
    if (rt_switch.Live()) {
        // What this pass really does, once per change of the switch or of what it can reach.
        const u32 state = u32(effects.ambient) | u32(trace && occlusion) << 1;
        static u32 last = ~0u;
        if (state != last) {
            last = state;
            std::printf("RT switch: frame=%llu ambient=%s traced=%u\n",
                        static_cast<unsigned long long>(
                            Ps4Stats::gpu_frames.load(std::memory_order_relaxed)),
                        effects.ambient ? "on" : "off", u32(trace && occlusion));
            std::fflush(stdout);
        }
    }
    std::shared_ptr<ShadowPlan> ao_plan;
    vk::ImageView velocity_view{};
    bool ao_init = false;
    RayPush hit_push = ray_push;
    if (trace && occlusion && pass.rays[2] && !ambient_unavailable) {
        if (const auto mv = FindOrderMotionInput(rasterizer, *camera, depth_id, normal_id)) {
            if (!ambient) {
                ambient = std::make_unique<ShadowAdapter>();
                ambient_unavailable = !ambient->Init(pass, runtime.GetInstance());
            }
            if (!ambient_unavailable) {
                ao_init = ambient->first;
                ao_plan = ambient->Plan(pass, runtime.GetInstance(), ray_push, *scene, mv->jitter);
                ambient_unavailable = !ao_plan;
            }
            if (ambient_unavailable) {
                ReleaseUnusedAdapter(ambient);
                std::printf("REBLUR unavailable, using original occlusion path\n");
            } else {
                auto& velocity = texture_cache.GetImage(mv->velocity);
                velocity_view = view(velocity, false);
                runtime.Transit(&velocity, vk::ImageLayout::eShaderReadOnlyOptimal,
                                vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderRead);
                // The original AO input batch was flushed before we selected motion.
                runtime.FlushBarriers();
                hit_push.velocity_scale = mv->velocity_scale;
            }
        }
    }
    if (trace && occlusion && pass.rays[2]) {
        static u32 attempts{}, used{};
        used += bool(ao_plan);
        if (++attempts % 60 == 0)
            std::printf("REBLUR coverage: %u/%u resets=%u frame=%u scale=%.3f\n",
                        used, attempts, ambient ? ambient->restarts : 0, scene->frame,
                        ao_plan ? hit_push.velocity_scale : 0.f);
    }
    static const auto requested = Setting("ORDER1886_VISUAL_AO_SERIAL", 0.0f);
    static u32 serial{};
    std::shared_ptr<VisualSample> sample;
    if (occlusion && ray_occlusion && OrderRayTracingRequested()) {
        static u32 applied{}, eligible{};
        applied += trace;
        ++eligible;
        rt_ao_coverage.store((u64(applied) << 32) | eligible, std::memory_order_release);
        if (eligible % 120 == 0 || (applied == 1 && trace))
            std::printf("RT AO coverage: applied=%u eligible=%u\n", applied, eligible);
    }
    if (requested > 0 && ++serial == requested && (trace || !ray_occlusion) && occlusion) {
        sample = std::make_shared<VisualSample>();
        sample->horizon_only = !ray_occlusion;
        sample->reblur = bool(ao_plan);
        sample->shared_hit = ao_plan && Setting("ORDER1886_VISUAL_SHARED_HIT", 0) == 1;
        if (!sample->Create(runtime.GetInstance(), pass, std::getenv("ORDER1886_DUMP_DIR"),
                            serial)) {
            std::printf("Visual AO: allocation unavailable\n");
            sample.reset();
        }
    }
    scheduler.EndRendering();
    auto* const profiler = GpuProfiler::Get();
    std::array<u32, 3> stamps{};
    if (profiler) {
        profiler->Mark(0xA0A0, [] { return std::string{"occlusion: depth"}; });
        if (occlusion) {
            stamps = {requested > 0 && trace ? profiler->Reserve(0xA0A9, "occlusion: rays")
                                             : profiler->Reserve(0xA0A3, "occlusion: horizons"),
                      profiler->Reserve(0xA0A4, "occlusion: denoise"),
                      profiler->Reserve(0xA0A5, "occlusion: apply")};
        }
    }
    const auto stamp = [profiler](vk::CommandBuffer cmdbuf, u32 query) {
        if (profiler) {
            profiler->Stamp(cmdbuf, query);
        }
    };
    // Commands recorded on the worker must keep the exact adapter they were
    // scheduled with, even if the next plan fails before recording catches up.
    scheduler.Record([=, ao_adapter = ambient.get()](vk::CommandBuffer cmdbuf) mutable {
        const auto compute = vk::PipelineStageFlagBits2::eComputeShader;
        const auto settle = [&] {
            const vk::MemoryBarrier2 barrier{
                .srcStageMask = compute,
                .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                .dstStageMask = compute,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite};
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
        };
        if (first) {
            std::array<vk::ImageMemoryBarrier2, 3> barriers;
            const std::array<vk::Image, 3> own{*pass.depth.image, *pass.occlusion[0].image,
                                               *pass.occlusion[1].image};
            for (u32 i = 0; i < own.size(); ++i) {
                barriers[i] = {.dstStageMask = compute,
                               .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
                               .newLayout = vk::ImageLayout::eGeneral,
                               .image = own[i],
                               .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0,
                                                    VK_REMAINING_MIP_LEVELS, 0, 1}};
            }
            cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = static_cast<u32>(barriers.size()),
                                     .pImageMemoryBarriers = barriers.data()});
        } else {
            settle(); // the previous frame's passes
        }
        const auto general = vk::ImageLayout::eGeneral;
        constexpr u32 NoScratch = ~0u; // else the sample's image that `read` and `write` count from
        const auto run = [&](u32 stage, u32 target_mip, u32 read, u32 write, u32 gw, u32 gh,
                             u32 scratch = NoScratch) {
            const std::array<vk::DescriptorImageInfo, 7> infos{{
                {{}, depth_view, vk::ImageLayout::eDepthStencilReadOnlyOptimal},
                {{}, normal_view, vk::ImageLayout::eShaderReadOnlyOptimal},
                {{}, *pass.depth.view, general},
                {{}, stage == RayHit ? *ao_adapter->motion.view : *pass.depth_mips[target_mip], general},
                {{}, stage == RayHit ? velocity_view : stage == RayCopy ? (read == 2 ? *ao_adapter->penumbra.view : *ao_adapter->encoded.view) :
                     scratch != NoScratch ? *sample->images[scratch + read].view : *pass.occlusion[read].view,
                     stage == RayHit ? vk::ImageLayout::eShaderReadOnlyOptimal : general},
                {{}, stage == RayHit ? *ao_adapter->penumbra.view :
                     scratch != NoScratch ? *sample->images[scratch + write].view : *pass.occlusion[write].view, general},
                {{}, stage == RayHit ? *ao_adapter->packed.view : output_view, general},
            }};
            std::array<vk::WriteDescriptorSet, 7> writes{};
            for (u32 i = 0; i < writes.size(); ++i) {
                writes[i] = {.dstBinding = i,
                             .descriptorCount = 1,
                             .descriptorType = i == 2 ? vk::DescriptorType::eCombinedImageSampler
                                               : i == 0 || i == 1 || i == 4
                                                   ? vk::DescriptorType::eSampledImage
                                                   : vk::DescriptorType::eStorageImage,
                             .pImageInfo = &infos[i]};
            }
            const bool rays = stage >= StageCount;
            const bool tiled=AoDenoise::Eligible(stage==Denoise,bool(pass.shared_denoise),read,write,push.mip);
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute,
                                rays ? *pass.rays[stage - StageCount] : tiled ? *pass.shared_denoise
                                                                           : *pass.pipelines[stage]);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *pass.layout, 0, writes);
            cmdbuf.pushConstants(*pass.layout, vk::ShaderStageFlagBits::eCompute, 0,
                                 rays ? sizeof(ray_push) : sizeof(push),
                                 stage == RayHit ? static_cast<const void*>(&hit_push)
                                 : rays          ? static_cast<const void*>(&ray_push)
                                                 : &push);
            cmdbuf.dispatch((gw + 7) / 8, (gh + 7) / 8, 1);
            settle();
        };
        run(Linearize, 0, 1, 0, w, h);
        for (u32 mip = 0; mip + 1 < Mips; ++mip) {
            push.mip = mip;
            run(Downsample, mip + 1, 1, 0, std::max(w >> (mip + 1), 1u), std::max(h >> (mip + 1), 1u));
        }
        const auto reblur = [&] {
            cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{.pLabelName = "REBLUR diffuse occlusion"});
            ao_adapter->Begin(cmdbuf, ao_init);
            run(RayHit, 0, 1, 0, w, h);
            ao_adapter->Execute(cmdbuf, *ao_plan, *pass.depth_mips[0]);
            cmdbuf.endDebugUtilsLabelEXT();
        };
        if (sample) {
            sample->Begin(cmdbuf);
            // Temporal history advances once. All three arms now use the one
            // linear hit field produced by this dispatch when explicitly requested.
            if (sample->shared_hit) reblur();
            const Push original = push;
            for (u32 arm = 0; arm < 3; ++arm) {
                const bool candidate = arm == 1;
                const bool rays = trace && (candidate || bool(ao_plan));
                const u32 slot = arm * 2;
                cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
                    .pLabelName = candidate ? "Visual ON B" : arm == 0 ? "Visual OFF A" : "Visual OFF C"});
                push = original;
                if (ao_plan && candidate) {
                    if (!sample->shared_hit) reblur();
                    run(RayCopy, 0, 1, 0, w, h, slot);
                    sample->Copy(cmdbuf, slot, arm);
                } else {
                    if (sample->shared_hit)
                        run(RayCopy, 0, 2, 0, w, h, slot);
                    else
                        run(rays ? RayOcclusion : Occlusion, 0, 1, 0, w, h, slot);
                    push.mip = 1;
                    push.power = rays ? ray_normals : 4.0f;
                    run(Denoise, 0, 0, 1, w, h, slot);
                    if (rays && second) {
                        push.mip = 2;
                        run(Denoise, 0, 1, 0, w, h, slot);
                    }
                    sample->Copy(cmdbuf, slot + (rays && second ? 0 : 1), arm);
                }
                cmdbuf.endDebugUtilsLabelEXT();
            }
            push = original;
            const vk::MemoryBarrier2 host{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                .dstAccessMask = vk::AccessFlagBits2::eHostRead};
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &host});
        }
        if (occlusion) {
            stamp(cmdbuf, stamps[0]);
            if (ao_plan) {
                if (!sample) reblur();
                stamp(cmdbuf, stamps[1]);
                run(RayCopy, 0, second ? 1 : 0, second ? 0 : 1, w, h);
            } else {
                run(trace ? RayOcclusion : Occlusion, 0, 1, 0, w, h);
                stamp(cmdbuf, stamps[1]);
                push.mip = 1;
                push.power = trace ? ray_normals : 4.0f;
                run(Denoise, 0, 0, 1, w, h);
                if (second) {
                    push.mip = 2;
                    run(Denoise, 0, 1, 0, w, h);
                }
            }
            stamp(cmdbuf, stamps[2]);
            push.power = power;
            run(Apply, 0, second ? 0 : 1, second ? 1 : 0, w, h);
        }
        if (report) {
            run(RayCheck, 0, second ? 0 : 1, second ? 1 : 0, w, h);
        }
    });
    // The scene upload and RayCheck buffer belong to this submission tick.
    // Finishing during planning would prematurely retire their addresses.
    // On failure the fallback shares the original tick. Destruction follows
    // its completion, including all earlier uses of the same adapter.
    if (ambient_unavailable && ambient) {
        scheduler.DeferOperation(
            [failed_ao = std::move(ambient)]() mutable { failed_ao.reset(); });
    }
    if (sample) {
        // The scheduler waits for the submission tick before host access and destruction.
        scheduler.DeferPriorityOperation([sample] { sample->Save(); });
    }
    PublishOrderReflectionSource(rasterizer,depth_id,output_id);
    if (OrderReflectionsEnabled()) {
        TraceOrderReflections(rasterizer, *camera, *pass.depth_mips[0], normal_id, output_id,
                              scene ? &scene->eye : nullptr, tuning.reflections);
    }
}

} // namespace

void PrepareOrderOcclusionPipelines(const Instance& instance) {
    if (!OcclusionEnabled() || !OrderRayTracingRequested() || !instance.IsRayQueryControlEnabled() ||
        !OrderRtSwitch::Get().Live()) return;
    auto& pass = State();
    if (!pass.layout) pass.Create(instance);
}

void ReportOrderOcclusionCoverage() {
    if (const u64 ambient = rt_ao_coverage.load(std::memory_order_acquire)) {
        std::printf("RT AO totals: applied=%u eligible=%u\n", u32(ambient >> 32), u32(ambient));
    }
}

const std::optional<OrderCamera>& LatestOrderCamera() {
    return camera;
}

u64 LatestOrderCameraSerial() {
    return camera_serial.load(std::memory_order_acquire);
}

void OnOrderAmbientOcclusion(Rasterizer& rasterizer, u64 cs_hash,
                             std::span<const VideoCore::ImageId> images,
                             std::span<const u32> flatbuf) {
    if (cs_hash == CapsuleOcclusion) {
        if (const auto current = ReadCamera(flatbuf)) {
            camera = current;
            camera_serial.fetch_add(1, std::memory_order_release);
        }
    } else if (cs_hash == OcclusionUpsample &&
               (OcclusionEnabled() || OrderReflectionsEnabled() || Shader::OrderReflectionCoverageEnabled())) {
        Run(rasterizer, images);
    }
}

} // namespace Vulkan
