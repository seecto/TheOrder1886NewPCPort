// CPU contract of the FSR 3 frame generation exports: the real provider with the SDK boundary and
// the one Vulkan command replaced. No device, no GPU work.
#include "order1886_fg.h"
#include "ffx_vk_portable.h"
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

extern "C" {
OrderUpscaleStatus order1886_fsr_fg_create(const OrderUpscaleDevice*, const OrderFgConfig*,
                                           OrderFgCapability*, void**, char*, size_t);
OrderUpscaleStatus order1886_fsr_fg_dispatch(void*, const OrderFgFrame*, char*, size_t);
void order1886_fsr_fg_destroy(void*);
}

static int failures = 0, creates = 0, prepares = 0, records = 0, destroys = 0;
static FfxVkPortableResult prepare_result = FFX_VK_PORTABLE_OK, record_result = FFX_VK_PORTABLE_OK;
static FfxVkPortableFrameGenerationCreateInfo seen_create{};
static FfxVkPortableFrameGenerationPrepareInfo seen_prepare{};
static FfxVkPortableFrameGenerationDispatchInfo seen_dispatch{};
static VkImage seen_source{};
static bool prerequisites = true;
static std::vector<std::vector<VkImageMemoryBarrier>> barriers;
static uintptr_t backend;

#define CHECK(value) do { if (!(value)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #value); ++failures; } } while (0)
template <class T> static T handle(uintptr_t n) { return (T)n; }

extern "C" FfxVkPortableResult ffxVkPortableQueryDeviceCapabilities(
    VkPhysicalDevice, FfxVkPortableDeviceCapabilities* capabilities) {
    capabilities->fsr3ComputePrerequisites = prerequisites ? VK_TRUE : VK_FALSE;
    return FFX_VK_PORTABLE_OK;
}
extern "C" FfxVkPortableResult ffxVkPortableFrameGenerationContextCreate(
    const FfxVkPortableDeviceInfo*, const FfxVkPortableFrameGenerationCreateInfo* info,
    FfxVkPortableFrameGenerationContext** context) {
    ++creates;
    seen_create = *info;
    *context = reinterpret_cast<FfxVkPortableFrameGenerationContext*>(&backend);
    return FFX_VK_PORTABLE_OK;
}
extern "C" FfxVkPortableResult ffxVkPortableFrameGenerationContextPrepare(
    FfxVkPortableFrameGenerationContext*, const FfxVkPortableFrameGenerationPrepareInfo* info,
    const FfxVkPortableImage* source) {
    ++prepares;
    seen_prepare = *info;
    seen_source = source->image;
    return prepare_result;
}
extern "C" FfxVkPortableResult ffxVkPortableFrameGenerationContextRecordDispatch(
    FfxVkPortableFrameGenerationContext*, const FfxVkPortableFrameGenerationDispatchInfo* info) {
    ++records;
    seen_dispatch = *info;
    return record_result;
}
extern "C" FfxVkPortableResult ffxVkPortableFrameGenerationContextDestroy(
    FfxVkPortableFrameGenerationContext*) {
    ++destroys;
    return FFX_VK_PORTABLE_OK;
}

static void VKAPI_CALL barrier(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags,
                               VkDependencyFlags, uint32_t, const VkMemoryBarrier*, uint32_t,
                               const VkBufferMemoryBarrier*, uint32_t count,
                               const VkImageMemoryBarrier* list) {
    barriers.emplace_back(list, list + count);
}
static PFN_vkVoidFunction VKAPI_CALL instance_proc(VkInstance, const char*) { return nullptr; }
static PFN_vkVoidFunction VKAPI_CALL device_proc(VkDevice, const char* name) {
    return std::strcmp(name, "vkCmdPipelineBarrier") ? nullptr
                                                     : reinterpret_cast<PFN_vkVoidFunction>(barrier);
}
static OrderUpscaleImage image(uintptr_t n, VkFormat format, uint32_t w, uint32_t h,
                               VkImageUsageFlags usage) {
    return {handle<VkImage>(n), handle<VkImageView>(n + 10), format, w, h, usage,
            VK_IMAGE_LAYOUT_GENERAL};
}
static OrderFgFrame frame(bool hudless) {
    constexpr VkImageUsageFlags back = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    OrderFgFrame f{};
    f.command_buffer = handle<VkCommandBuffer>(5);
    f.color = image(1, VK_FORMAT_R8G8B8A8_UNORM, 2560, 1440, back);
    f.output = image(2, VK_FORMAT_R8G8B8A8_UNORM, 2560, 1440,
                     VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
    f.depth = image(3, VK_FORMAT_R32_SFLOAT, 1280, 536, VK_IMAGE_USAGE_SAMPLED_BIT);
    f.motion = image(4, VK_FORMAT_R16G16_SFLOAT, 1280, 536, VK_IMAGE_USAGE_SAMPLED_BIT);
    if (hudless) f.hudless = image(6, VK_FORMAT_R8G8B8A8_UNORM, 2560, 1440, back);
    f.rect_y = 184;
    f.depth_inverted = 1;
    f.camera.near_plane = 0.1f;
    f.camera.far_plane = 1000.0f;
    f.camera.vertical_fov = 0.8f;
    f.multi_count = 1;
    f.multi_index = 1;
    return f;
}
// Every input was made readable and the output writable, then both came back as they were.
static bool restored(size_t images) {
    if (barriers.size() != 2 || barriers[0].size() != images || barriers[1].size() != images)
        return false;
    for (size_t n = 0; n < images; ++n) {
        const auto& in = barriers[0][n];
        const auto& out = barriers[1][n];
        if (in.image != out.image || in.oldLayout != out.newLayout || in.newLayout != out.oldLayout ||
            in.oldLayout != VK_IMAGE_LAYOUT_GENERAL)
            return false;
        if (in.newLayout != (n == 3 ? VK_IMAGE_LAYOUT_GENERAL
                                    : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL))
            return false;
    }
    return true;
}

int main() {
    OrderUpscaleDevice device{};
    device.instance = handle<VkInstance>(1); device.physical_device = handle<VkPhysicalDevice>(2);
    device.device = handle<VkDevice>(3); device.graphics_queue = handle<VkQueue>(4);
    device.get_instance_proc_addr = instance_proc; device.get_device_proc_addr = device_proc;
    device.shader_storage_image_write_without_format_enabled = VK_TRUE;
    const OrderFgConfig config{2560, 1072, 1280, 536, VK_FORMAT_R8G8B8A8_UNORM};
    OrderFgCapability capability{};
    void* context = reinterpret_cast<void*>(1);
    char error[200]{};

    CHECK(order1886_fsr_fg_create(nullptr, &config, &capability, &context, error, sizeof(error)) ==
          ORDER_UPSCALE_INVALID_ARGUMENT);
    CHECK(!context && capability.available == -1 && error[0]);
    auto bad = config; bad.width = 32;
    CHECK(order1886_fsr_fg_create(&device, &bad, &capability, &context, error, sizeof(error)) ==
          ORDER_UPSCALE_INVALID_ARGUMENT && !context);
    prerequisites = false;
    CHECK(order1886_fsr_fg_create(&device, &config, &capability, &context, error, sizeof(error)) ==
          ORDER_UPSCALE_UNSUPPORTED && !context && capability.available == 0);
    prerequisites = true;
    CHECK(order1886_fsr_fg_create(&device, &config, &capability, &context, error, sizeof(error)) ==
          ORDER_UPSCALE_OK && context);
    CHECK(capability.available == 1 && capability.needs_updated_driver == 0 &&
          capability.feature_init_result == 1 && capability.multi_frame_max == 1);
    CHECK(creates == 0); // no GPU objects before the first dispatch
    void* second{};
    CHECK(order1886_fsr_fg_create(&device, &config, &capability, &second, error, sizeof(error)) ==
          ORDER_UPSCALE_UNSUPPORTED && !second);

    // Refused arguments record nothing and do not poison the context.
    auto f = frame(false);
    CHECK(order1886_fsr_fg_dispatch(nullptr, &f, error, sizeof(error)) == ORDER_UPSCALE_INVALID_ARGUMENT);
    CHECK(order1886_fsr_fg_dispatch(context, nullptr, error, sizeof(error)) == ORDER_UPSCALE_INVALID_ARGUMENT);
    auto refused = f; refused.multi_count = 2;
    CHECK(order1886_fsr_fg_dispatch(context, &refused, error, sizeof(error)) == ORDER_UPSCALE_INVALID_ARGUMENT);
    refused = f; refused.camera.near_plane = std::numeric_limits<float>::quiet_NaN();
    CHECK(order1886_fsr_fg_dispatch(context, &refused, error, sizeof(error)) == ORDER_UPSCALE_INVALID_ARGUMENT);
    refused = f; refused.color.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    CHECK(order1886_fsr_fg_dispatch(context, &refused, error, sizeof(error)) == ORDER_UPSCALE_INVALID_ARGUMENT);
    CHECK(creates == 0 && prepares == 0 && records == 0 && barriers.empty());

    // The first dispatch creates the SDK context from the back buffer and render sizes, and resets.
    CHECK(order1886_fsr_fg_dispatch(context, &f, error, sizeof(error)) == ORDER_UPSCALE_OK);
    CHECK(creates == 1 && prepares == 1 && records == 1 && restored(4));
    CHECK(seen_create.displaySize.width == 2560 && seen_create.displaySize.height == 1440 &&
          seen_create.maxRenderSize.width == 1280 && seen_create.maxRenderSize.height == 536 &&
          seen_create.flags == FFX_VK_PORTABLE_CONTEXT_DEPTH_INVERTED);
    CHECK(seen_prepare.reset == VK_TRUE && seen_dispatch.reset == VK_TRUE);
    CHECK(seen_prepare.motionVectorScale.x == 1.0f && seen_prepare.motionVectorScale.y == 1.0f &&
          seen_prepare.jitterOffset.x == 0.0f && seen_prepare.jitterOffset.y == 0.0f);
    CHECK(seen_dispatch.interpolationRect.y == 184 && seen_dispatch.interpolationRect.width == 2560 &&
          seen_dispatch.interpolationRect.height == 1072);
    CHECK(seen_source == f.color.image && seen_dispatch.hudlessColor.image == VK_NULL_HANDLE);
    CHECK(seen_prepare.frameTimeMilliseconds > 0 && seen_prepare.frameTimeMilliseconds <= 200.0f);
    const uint64_t first_frame = seen_prepare.frameId;

    // The next one continues the history; optical flow then watches the picture without interface.
    barriers.clear();
    f = frame(true);
    CHECK(order1886_fsr_fg_dispatch(context, &f, error, sizeof(error)) == ORDER_UPSCALE_OK);
    CHECK(creates == 1 && restored(5));
    CHECK(seen_prepare.reset == VK_FALSE && seen_prepare.frameId == first_frame + 1 &&
          seen_dispatch.frameId == seen_prepare.frameId);
    CHECK(seen_source == f.hudless.image && seen_dispatch.hudlessColor.image == f.hudless.image);
    CHECK(seen_prepare.frameTimeMilliseconds >= 1.0f && seen_prepare.frameTimeMilliseconds <= 200.0f);
    barriers.clear();
    f.reset_history = 1;
    CHECK(order1886_fsr_fg_dispatch(context, &f, error, sizeof(error)) == ORDER_UPSCALE_OK);
    CHECK(seen_prepare.reset == VK_TRUE && seen_dispatch.reset == VK_TRUE);

    // A failed recording still restores layouts; nothing more is recorded afterwards.
    for (int stage = 0; stage < 2; ++stage) {
        barriers.clear();
        (stage ? record_result : prepare_result) = FFX_VK_PORTABLE_ERROR_BACKEND;
        CHECK(order1886_fsr_fg_dispatch(context, &f, error, sizeof(error)) == ORDER_UPSCALE_BACKEND_ERROR);
        CHECK(restored(5) && error[0]);
        prepare_result = record_result = FFX_VK_PORTABLE_OK;
        const int before = prepares + records;
        barriers.clear();
        CHECK(order1886_fsr_fg_dispatch(context, &f, error, sizeof(error)) == ORDER_UPSCALE_BACKEND_ERROR);
        CHECK(prepares + records == before && barriers.empty());
        const int destroyed = destroys;
        order1886_fsr_fg_destroy(context);
        CHECK(destroys == destroyed + 1);
        order1886_fsr_fg_destroy(context); // already gone
        CHECK(destroys == destroyed + 1);
        CHECK(order1886_fsr_fg_create(&device, &config, &capability, &context, error, sizeof(error)) ==
              ORDER_UPSCALE_OK);
        barriers.clear();
        CHECK(order1886_fsr_fg_dispatch(context, &f, error, sizeof(error)) == ORDER_UPSCALE_OK);
    }

    // Depth and motion larger than the window cannot be interpolated by the SDK.
    order1886_fsr_fg_destroy(context);
    const OrderFgConfig large{1280, 536, 3840, 1608, VK_FORMAT_R8G8B8A8_UNORM};
    CHECK(order1886_fsr_fg_create(&device, &large, &capability, &context, error, sizeof(error)) ==
          ORDER_UPSCALE_OK);
    f = frame(false);
    f.color.width = f.output.width = 1280; f.color.height = f.output.height = 720;
    f.depth.width = f.motion.width = 3840; f.depth.height = f.motion.height = 1608;
    f.rect_y = 92;
    const int made = creates;
    CHECK(order1886_fsr_fg_dispatch(context, &f, error, sizeof(error)) == ORDER_UPSCALE_UNSUPPORTED);
    CHECK(creates == made);
    order1886_fsr_fg_destroy(context);
    order1886_fsr_fg_destroy(nullptr);

    if (failures) return 1;
    std::printf("FSR frame generation contract passed (SDK and Vulkan replaced)\n");
    return 0;
}
