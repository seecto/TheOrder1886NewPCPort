// AMD FSR 3 frame interpolation behind the frame generation ABI (shim/order1886_fg.h), for cards
// without DLSS-G. One generated frame for each real one. The host keeps the swapchain and pacing;
// this only records optical flow and interpolation (FidelityFX SDK 1.1.4, portable Vulkan API).
#include "order1886_fg.h"
#include "ffx_vk_portable.h"
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <new>
#include <utility>

#ifdef _WIN32
#define FG_EXPORT extern "C" __declspec(dllexport)
#else
#define FG_EXPORT extern "C"
#endif

namespace {

struct Context {
    OrderUpscaleDevice device{};
    OrderFgConfig config{};
    PFN_vkCmdPipelineBarrier barrier{};
    // Made by the first dispatch, which is the first to know the back buffer and depth direction.
    FfxVkPortableFrameGenerationContext* backend{};
    uint32_t back_width{}, back_height{}, depth_inverted{};
    uint64_t frame_id{};
    std::chrono::steady_clock::time_point last{};
    bool failed_recording{};
};
std::mutex Mutex;
Context* Active{};

OrderUpscaleStatus Error(OrderUpscaleStatus status, char* error, size_t size,
                         const char* message) noexcept {
    if (error && size) std::snprintf(error, size, "%s", message);
    return status;
}
OrderUpscaleStatus FfxError(const char* operation, FfxVkPortableResult result, char* error,
                            size_t size) noexcept {
    if (error && size)
        std::snprintf(error, size, "FSR frame generation %s failed (%d)", operation, int(result));
    return result == FFX_VK_PORTABLE_ERROR_UNSUPPORTED ? ORDER_UPSCALE_UNSUPPORTED
                                                       : ORDER_UPSCALE_BACKEND_ERROR;
}

bool Image(const OrderUpscaleImage& i, VkFormat format, uint32_t w, uint32_t h,
           VkImageUsageFlags usage) noexcept {
    return i.image && i.view && i.format == format && i.width == w && i.height == h &&
           (i.usage & usage) == usage &&
           (i.layout == VK_IMAGE_LAYOUT_GENERAL ||
            i.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

bool Valid(const OrderFgFrame& f, const OrderFgConfig& config) noexcept {
    const uint32_t width = f.color.width, height = f.color.height;
    constexpr VkImageUsageFlags source = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const auto& camera = f.camera;
    return f.command_buffer && Image(f.color, config.format, width, height, source) &&
           Image(f.output, config.format, width, height,
                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT) &&
           f.output.layout == VK_IMAGE_LAYOUT_GENERAL && f.output.image != f.color.image &&
           (!f.hudless.image || (Image(f.hudless, config.format, width, height, source) &&
                                 f.hudless.image != f.output.image)) &&
           Image(f.depth, VK_FORMAT_R32_SFLOAT, config.render_width, config.render_height,
                 VK_IMAGE_USAGE_SAMPLED_BIT) &&
           Image(f.motion, VK_FORMAT_R16G16_SFLOAT, config.render_width, config.render_height,
                 VK_IMAGE_USAGE_SAMPLED_BIT) &&
           f.rect_x + config.width <= width && f.rect_y + config.height <= height &&
           std::isfinite(camera.near_plane) && camera.near_plane > 0 &&
           std::isfinite(camera.far_plane) && camera.far_plane > camera.near_plane &&
           std::isfinite(camera.vertical_fov) && camera.vertical_fov > 0 &&
           camera.vertical_fov < 3.14159265f;
}

FfxVkPortableImage Portable(const OrderUpscaleImage& image, FfxVkPortableResourceState state) noexcept {
    FfxVkPortableImage result{};
    result.structSize = sizeof(result);
    result.image = image.image;
    result.format = image.format;
    result.extent = {image.width, image.height};
    result.mipCount = 1;
    result.arrayLayers = 1;
    result.usage = image.usage;
    result.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    result.state = state;
    return result;
}

FfxVkPortableResult CreateBackend(Context& context, const OrderFgFrame& frame) {
    const auto& device = context.device;
    FfxVkPortableDeviceInfo info{};
    info.structSize = sizeof(info);
    info.instance = device.instance;
    info.physicalDevice = device.physical_device;
    info.device = device.device;
    info.getDeviceProcAddr = device.get_device_proc_addr;
    info.queue = device.graphics_queue;
    info.queueFamilyIndex = device.graphics_queue_family;
    info.shaderStorageImageWriteWithoutFormatEnabled = VK_TRUE;
    FfxVkPortableFrameGenerationCreateInfo create{};
    create.structSize = sizeof(create);
    create.flags = frame.depth_inverted ? FFX_VK_PORTABLE_CONTEXT_DEPTH_INVERTED : 0u;
    create.maxRenderSize = {context.config.render_width, context.config.render_height};
    create.displaySize = {frame.color.width, frame.color.height};
    create.interpolationSourceFormat = context.config.format;
    create.outputFormat = context.config.format;
    const auto result = ffxVkPortableFrameGenerationContextCreate(&info, &create, &context.backend);
    if (result == FFX_VK_PORTABLE_OK && !context.backend) return FFX_VK_PORTABLE_ERROR_BACKEND;
    if (result != FFX_VK_PORTABLE_OK) context.backend = nullptr;
    context.back_width = frame.color.width;
    context.back_height = frame.color.height;
    context.depth_inverted = frame.depth_inverted;
    return result;
}

// Optical flow and depth/motion preparation, then the interpolated frame.
FfxVkPortableResult Record(Context& context, const OrderFgFrame& f, float frame_time_ms, bool reset) {
    const bool has_hudless = f.hudless.image != VK_NULL_HANDLE;
    const auto read = FFX_VK_PORTABLE_RESOURCE_STATE_COMPUTE_READ;
    const auto color = Portable(f.color, read);
    FfxVkPortableImage hudless{};
    hudless.structSize = sizeof(hudless);
    if (has_hudless) hudless = Portable(f.hudless, read);
    const auto& camera = f.camera;

    FfxVkPortableFrameGenerationPrepareInfo prepare{};
    prepare.structSize = sizeof(prepare);
    prepare.commandBuffer = f.command_buffer;
    prepare.depth = Portable(f.depth, read);
    prepare.motionVectors = Portable(f.motion, read);
    prepare.renderSize = {context.config.render_width, context.config.render_height};
    prepare.motionVectorScale = {1.0f, 1.0f}; // already pixels of the motion image, un-jittered
    prepare.frameTimeMilliseconds = frame_time_ms;
    prepare.cameraNear = camera.near_plane;
    prepare.cameraFar = camera.far_plane;
    prepare.cameraVerticalFovRadians = camera.vertical_fov;
    prepare.viewSpaceToMeters = 1.0f;
    prepare.maxLuminance = 1.0f; // SDR only: the host refuses HDR
    prepare.transferFunction = FFX_VK_PORTABLE_TRANSFER_FUNCTION_SRGB;
    prepare.cameraPosition = {camera.position[0], camera.position[1], camera.position[2]};
    prepare.cameraUp = {camera.up[0], camera.up[1], camera.up[2]};
    prepare.cameraRight = {camera.right[0], camera.right[1], camera.right[2]};
    prepare.cameraForward = {camera.forward[0], camera.forward[1], camera.forward[2]};
    prepare.reset = reset ? VK_TRUE : VK_FALSE;
    prepare.frameId = context.frame_id;
    // Optical flow watches the picture that is interpolated: without the interface when known.
    const auto result = ffxVkPortableFrameGenerationContextPrepare(context.backend, &prepare,
                                                                   has_hudless ? &hudless : &color);
    if (result != FFX_VK_PORTABLE_OK) return result;

    FfxVkPortableFrameGenerationDispatchInfo dispatch{};
    dispatch.structSize = sizeof(dispatch);
    dispatch.commandBuffer = f.command_buffer;
    dispatch.currentColor = color;
    dispatch.hudlessColor = hudless;
    dispatch.distortionField.structSize = sizeof(dispatch.distortionField);
    dispatch.output = Portable(f.output, FFX_VK_PORTABLE_RESOURCE_STATE_UNORDERED_ACCESS);
    dispatch.displaySize = {context.back_width, context.back_height};
    dispatch.interpolationRect = {int32_t(f.rect_x), int32_t(f.rect_y), context.config.width,
                                  context.config.height};
    dispatch.frameTimeMilliseconds = frame_time_ms;
    dispatch.cameraNear = camera.near_plane;
    dispatch.cameraFar = camera.far_plane;
    dispatch.cameraVerticalFovRadians = camera.vertical_fov;
    dispatch.viewSpaceToMeters = 1.0f;
    dispatch.maxLuminance = 1.0f;
    dispatch.transferFunction = FFX_VK_PORTABLE_TRANSFER_FUNCTION_SRGB;
    dispatch.reset = prepare.reset;
    dispatch.frameId = context.frame_id;
    return ffxVkPortableFrameGenerationContextRecordDispatch(context.backend, &dispatch);
}

} // namespace

FG_EXPORT OrderUpscaleStatus order1886_fsr_fg_create(
    const OrderUpscaleDevice* device, const OrderFgConfig* config, OrderFgCapability* capability,
    void** output, char* error, size_t size) noexcept {
    if (output) *output = nullptr;
    if (capability) *capability = {-1, -1, -1, -1};
    if (!device || !config || !capability || !output || !device->instance ||
        !device->physical_device || !device->device || !device->graphics_queue ||
        !device->get_instance_proc_addr || !device->get_device_proc_addr)
        return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Invalid FSR frame generation device");
    if (config->width < 64 || config->height < 64 || config->width > 16384 ||
        config->height > 16384 || !config->render_width || !config->render_height ||
        config->render_width > 16384 || config->render_height > 16384 ||
        config->format == VK_FORMAT_UNDEFINED)
        return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Invalid FSR frame generation size");
    try {
        std::lock_guard<std::mutex> guard(Mutex);
        if (Active)
            return Error(ORDER_UPSCALE_UNSUPPORTED, error, size,
                         "Destroy the active FSR frame generation context first");
        FfxVkPortableDeviceCapabilities available{};
        available.structSize = sizeof(available);
        const auto query = ffxVkPortableQueryDeviceCapabilities(device->physical_device, &available);
        if (query != FFX_VK_PORTABLE_OK) return FfxError("capability query", query, error, size);
        if (!available.fsr3ComputePrerequisites ||
            device->shader_storage_image_write_without_format_enabled != VK_TRUE) {
            *capability = {0, 0, 0, -1};
            return Error(ORDER_UPSCALE_UNSUPPORTED, error, size,
                         "This GPU or device lacks what FSR 3 frame generation needs");
        }
        const auto barrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(
            device->get_device_proc_addr(device->device, "vkCmdPipelineBarrier"));
        if (!barrier)
            return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, "Required Vulkan entry points missing");
        auto* context = new (std::nothrow) Context;
        if (!context)
            return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "FSR context allocation failed");
        context->device = *device;
        context->config = *config;
        context->barrier = barrier;
        *capability = {1, 0, 1, 1}; // available, driver fine, initialised, one generated frame
        Active = context;
        *output = context;
        if (error && size) error[0] = 0;
        return ORDER_UPSCALE_OK;
    } catch (...) {
        return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Exception creating FSR frame generation");
    }
}

FG_EXPORT OrderUpscaleStatus order1886_fsr_fg_dispatch(void* pointer, const OrderFgFrame* frame,
                                                       char* error, size_t size) noexcept {
    if (!pointer || !frame)
        return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Missing FSR context/frame");
    std::unique_lock<std::mutex> guard(Mutex, std::defer_lock);
    try {
        guard.lock();
        if (pointer != Active)
            return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Unknown FSR context");
        auto& context = *Active;
        if (context.failed_recording)
            return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size,
                         "Previous FSR frame generation recording failed; recreate the context");
        const auto& f = *frame;
        if (f.multi_count > 1 || f.multi_index > 1)
            return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size,
                         "FSR frame generation writes one frame between two (2x)");
        if (!Valid(f, context.config))
            return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size,
                         "Invalid FSR frame generation frame");
        if (context.config.render_width > f.color.width ||
            context.config.render_height > f.color.height)
            return Error(ORDER_UPSCALE_UNSUPPORTED, error, size,
                         "FSR frame generation needs depth and motion no larger than the window");
        if (context.backend && (f.color.width != context.back_width ||
                                f.color.height != context.back_height ||
                                f.depth_inverted != context.depth_inverted))
            return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size,
                         "The back buffer or depth direction changed; recreate the context");
        const bool first = !context.backend;
        if (first) {
            const auto result = CreateBackend(context, f);
            if (result != FFX_VK_PORTABLE_OK) {
                context.failed_recording = true;
                return FfxError("context creation", result, error, size);
            }
        }

        // The SDK wants inputs readable and the output writable; the host's layouts come back.
        const bool has_hudless = f.hudless.image != VK_NULL_HANDLE;
        const OrderUpscaleImage* images[] = {&f.color, &f.depth, &f.motion, &f.output, &f.hudless};
        std::array<VkImageMemoryBarrier, 5> barriers{};
        const uint32_t count = has_hudless ? 5u : 4u;
        for (uint32_t n = 0; n < count; ++n) {
            auto& b = barriers[n];
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            b.dstAccessMask = n == 3 ? VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT
                                     : VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
            b.oldLayout = images[n]->layout;
            b.newLayout = n == 3 ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = images[n]->image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        constexpr VkPipelineStageFlags stages =
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        context.barrier(f.command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, stages, 0, 0, nullptr,
                        0, nullptr, count, barriers.data());

        // The ABI carries no frame time: the time between dispatches, within reason.
        const auto now = std::chrono::steady_clock::now();
        float frame_time_ms = 1000.0f / 60.0f;
        if (context.last.time_since_epoch().count()) {
            frame_time_ms = std::chrono::duration<float, std::milli>(now - context.last).count();
            frame_time_ms = frame_time_ms < 1.0f ? 1.0f : frame_time_ms > 200.0f ? 200.0f : frame_time_ms;
        }
        context.last = now;
        ++context.frame_id;
        const auto result = Record(context, f, frame_time_ms, first || f.reset_history);

        for (uint32_t n = 0; n < count; ++n) {
            auto& b = barriers[n];
            b.srcAccessMask = b.dstAccessMask;
            b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            std::swap(b.oldLayout, b.newLayout);
        }
        context.barrier(f.command_buffer, stages, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                        0, nullptr, count, barriers.data());
        if (result != FFX_VK_PORTABLE_OK) {
            context.failed_recording = true;
            return FfxError("dispatch", result, error, size);
        }
        if (error && size) error[0] = 0;
        return ORDER_UPSCALE_OK;
    } catch (...) {
        if (guard.owns_lock() && pointer == Active) Active->failed_recording = true;
        return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Exception dispatching FSR frame generation");
    }
}

FG_EXPORT void order1886_fsr_fg_destroy(void* pointer) noexcept {
    if (!pointer) return;
    try {
        std::lock_guard<std::mutex> guard(Mutex);
        if (pointer != Active) return;
        auto* context = Active;
        Active = nullptr;
        if (context->backend) ffxVkPortableFrameGenerationContextDestroy(context->backend);
        delete context;
    } catch (...) {
    }
}
