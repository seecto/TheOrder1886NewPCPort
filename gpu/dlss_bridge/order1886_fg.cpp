// DLSS Frame Generation: NGX DLSS-G (shim/order1886_fg.h) through the SDK's Vulkan helpers.
#include "../shim/order1886_fg.h"
#include "mfg.h"
#include "ngx_session.h"
#include "nr_compat.h"
#include <nvsdk_ngx_helpers_dlssg_vk.h>
#include <array>
#include <cstdio>
#include <cstring>
#include <new>
#include <utility>

namespace {

struct Context {
    OrderUpscaleDevice device{};
    OrderFgConfig config{};
    NVSDK_NGX_Parameter* parameters{};
    NVSDK_NGX_Handle* feature{};
    PFN_vkCmdPipelineBarrier barrier{};
    bool session{};
    bool first_frame{true};
    bool failed_recording{};
};
Context* Active{};

OrderUpscaleStatus Error(OrderUpscaleStatus status, char* error, size_t size,
                         const char* message) noexcept {
    if (error && size) std::snprintf(error, size, "%s", message);
    return status;
}
OrderUpscaleStatus NgxError(const char* operation, NVSDK_NGX_Result result, char* error,
                            size_t size) noexcept {
    if (error && size) std::snprintf(error, size, "%s failed (NGX 0x%08x)", operation, unsigned(result));
    return ORDER_UPSCALE_BACKEND_ERROR;
}

int32_t Capability(const NVSDK_NGX_Parameter& map, const char* name) noexcept {
    int value = -1;
    return NVSDK_NGX_SUCCEED(map.Get(name, &value)) ? value : -1;
}

// Why the capability says no, with NGX's own feature result and what the player can do.
void Unavailable(const OrderUpscaleDevice& device, const OrderFgCapability& capability,
                 char* message, size_t size) {
    const auto properties_of = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
        device.get_instance_proc_addr(device.instance, "vkGetPhysicalDeviceProperties"));
    unsigned architecture = 0;
    if (properties_of) {
        VkPhysicalDeviceProperties properties{};
        properties_of(device.physical_device, &properties);
        architecture = order_compat::Identify(properties).architecture;
    }
    const char* text = "Frame generation is not available; check that Hardware-Accelerated GPU "
                       "Scheduling is on in Windows graphics settings";
    if (architecture && architecture < order_hw::Ada)
        text = "DLSS Frame Generation needs GeForce RTX 40 or newer; use AMD FSR 3 frame "
               "generation on this card (--fg-provider fsr)";
    else if (capability.needs_updated_driver == 1)
        text = "Update the NVIDIA driver for frame generation";
    std::snprintf(message, size, "%s (NGX feature init 0x%x)", text,
                  unsigned(capability.feature_init_result));
}

// Mutex held.
void Release(Context* context) noexcept {
    if (!context) return;
    if (context->feature) NVSDK_NGX_VULKAN_ReleaseFeature(context->feature);
    if (context->parameters) NVSDK_NGX_VULKAN_DestroyParameters(context->parameters);
    if (context->session) order_ngx::Release();
    delete context;
}

bool Valid(const OrderFgFrame& f, const OrderFgConfig& config) noexcept {
    const uint32_t back_width = f.color.width, back_height = f.color.height;
    const auto image = [](const OrderUpscaleImage& i, VkFormat format, uint32_t w, uint32_t h) {
        return i.image && i.view && i.format == format && i.width == w && i.height == h &&
               (i.layout == VK_IMAGE_LAYOUT_GENERAL ||
                i.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    };
    return f.command_buffer && image(f.color, config.format, back_width, back_height) &&
           image(f.output, config.format, back_width, back_height) &&
           (!f.hudless.image || (image(f.hudless, config.format, back_width, back_height) &&
                                 f.hudless.image != f.output.image)) &&
           f.output.layout == VK_IMAGE_LAYOUT_GENERAL && f.output.image != f.color.image &&
           (f.output.usage & (VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) ==
               (VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
           image(f.depth, VK_FORMAT_R32_SFLOAT, config.render_width, config.render_height) &&
           image(f.motion, VK_FORMAT_R16G16_SFLOAT, config.render_width, config.render_height) &&
           f.rect_x + config.width <= back_width && f.rect_y + config.height <= back_height &&
           f.multi_index <= (f.multi_count ? f.multi_count : 1) && f.multi_count <= 5;
}

} // namespace

extern "C" __declspec(dllexport) OrderUpscaleStatus order1886_fg_create(
    const OrderUpscaleDevice* device, const OrderFgConfig* config, OrderFgCapability* capability,
    void** output, char* error, size_t size) noexcept {
    if (output) *output = nullptr;
    if (capability) *capability = {-1, -1, -1, -1, 0};
    if (!device || !config || !capability || !output || !device->instance ||
        !device->physical_device || !device->device || !device->get_instance_proc_addr ||
        !device->get_device_proc_addr)
        return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Invalid DLSS-G device");
    if (config->width < 64 || config->height < 64 || config->width > 16384 ||
        config->height > 16384 || !config->render_width || !config->render_height ||
        config->render_width > 16384 || config->render_height > 16384)
        return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Invalid DLSS-G size");
    Context* context{};
    std::unique_lock<std::mutex> guard(order_ngx::Mutex, std::defer_lock);
    try {
        guard.lock();
        if (Active) return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, "Destroy the active DLSS-G context first");
        const auto barrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(
            device->get_device_proc_addr(device->device, "vkCmdPipelineBarrier"));
        if (!barrier) return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, "Required Vulkan entry points missing");
        context = new (std::nothrow) Context;
        if (!context) return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "DLSS-G context allocation failed");
        context->device = *device; context->config = *config; context->barrier = barrier;
        auto result = order_ngx::Acquire(*device);
        if (NVSDK_NGX_FAILED(result)) { Release(context); return NgxError("DLSS-G NGX initialization", result, error, size); }
        context->session = true;
        result = NVSDK_NGX_VULKAN_GetCapabilityParameters(&context->parameters);
        if (NVSDK_NGX_FAILED(result)) { Release(context); return NgxError("DLSS-G capabilities", result, error, size); }
        *capability = {Capability(*context->parameters, NVSDK_NGX_Parameter_FrameGeneration_Available),
                       Capability(*context->parameters, NVSDK_NGX_Parameter_FrameGeneration_NeedsUpdatedDriver),
                       Capability(*context->parameters, NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult),
                       Capability(*context->parameters, NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax), 0};
        if (capability->available != 1 || capability->needs_updated_driver == 1) {
            char message[224]{};
            Unavailable(*device, *capability, message, sizeof(message));
            Release(context);
            return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, message);
        }
        capability->multi_frame_max = order_mfg::Maximum(capability->multi_frame_max);
        // The unlocker loads on an RTX 40 only, which without it takes one generated frame.
        capability->raised = order_mfg::Loaded() && capability->multi_frame_max > 1;
        Active = context;
        *output = context;
        if (error && size) error[0] = 0;
        return ORDER_UPSCALE_OK;
    } catch (...) {
        Release(context);
        return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Exception creating the DLSS-G context");
    }
}

extern "C" __declspec(dllexport) OrderUpscaleStatus order1886_fg_dispatch(
    void* pointer, const OrderFgFrame* frame, char* error, size_t size) noexcept {
    if (!pointer || !frame) return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Missing DLSS-G context/frame");
    std::unique_lock<std::mutex> guard(order_ngx::Mutex, std::defer_lock);
    try {
        guard.lock();
        if (pointer != Active) return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Unknown DLSS-G context");
        auto& context = *Active;
        if (context.failed_recording)
            return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Previous DLSS-G recording failed; recreate the context");
        if (!Valid(*frame, context.config)) return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Invalid DLSS-G frame");
        auto& map = *context.parameters;
        if (!context.feature) {
            NVSDK_NGX_DLSSG_Create_Params create{};
            create.Width = context.config.width;
            create.Height = context.config.height;
            create.NativeBackbufferFormat = unsigned(context.config.format);
            create.RenderWidth = context.config.render_width;
            create.RenderHeight = context.config.render_height;
            const auto result = NGX_VK_CREATE_DLSSG(frame->command_buffer, 1, 1, &context.feature, &map, &create);
            if (NVSDK_NGX_FAILED(result) || !context.feature) {
                context.failed_recording = true;
                context.feature = nullptr;
                return NgxError("DLSS-G feature creation", result, error, size);
            }
        }

        const bool has_hudless = frame->hudless.image != VK_NULL_HANDLE;
        const OrderUpscaleImage* images[] = {&frame->color, &frame->depth, &frame->motion, &frame->output,
                                             &frame->hudless};
        std::array<VkImageMemoryBarrier, 5> barriers{};
        const uint32_t barrier_count = has_hudless ? 5u : 4u;
        for (size_t n = 0; n < barrier_count; ++n) {
            auto& b = barriers[n]; b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            b.dstAccessMask = n == 3 ? VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT
                              : n == 0 ? VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT
                                       : VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = images[n]->layout;
            // DLSS-G leaves the colour image in GENERAL (its own barrier, then a copy from it), so
            // it is handed over in GENERAL: the restore below then names the layout it is in.
            b.newLayout = n == 0 || n == 3 ? VK_IMAGE_LAYOUT_GENERAL
                                           : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = images[n]->image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        constexpr VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        context.barrier(frame->command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, stages, 0, 0, nullptr, 0,
                        nullptr, barrier_count, barriers.data());

        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        const auto resource = [&](const OrderUpscaleImage& i, bool write) {
            return NVSDK_NGX_Create_ImageView_Resource_VK(i.view, i.image, range, i.format, i.width,
                                                          i.height, write);
        };
        auto color = resource(frame->color, false), depth = resource(frame->depth, false);
        auto motion = resource(frame->motion, false), output = resource(frame->output, true);
        NVSDK_NGX_Resource_VK hudless{};
        NVSDK_NGX_VK_DLSSG_Eval_Params eval{};
        eval.pBackbuffer = &color;
        if (has_hudless) {
            hudless = resource(frame->hudless, false);
            eval.pHudless = &hudless;
        }
        eval.pDepth = &depth;
        eval.pMVecs = &motion;
        eval.pOutputInterpFrame = &output;

        const auto& camera = frame->camera;
        NVSDK_NGX_DLSSG_Opt_Eval_Params opt{};
        opt.multiFrameCount = frame->multi_count ? frame->multi_count : 1;
        opt.multiFrameIndex = frame->multi_index ? frame->multi_index : 1;
        std::memcpy(opt.cameraViewToClip, camera.view_to_clip, sizeof(opt.cameraViewToClip));
        std::memcpy(opt.clipToCameraView, camera.clip_to_view, sizeof(opt.clipToCameraView));
        std::memcpy(opt.clipToPrevClip, camera.clip_to_prev_clip, sizeof(opt.clipToPrevClip));
        std::memcpy(opt.prevClipToClip, camera.prev_clip_to_clip, sizeof(opt.prevClipToClip));
        for (int n = 0; n < 4; ++n) opt.clipToLensClip[n][n] = 1.0f;
        std::memcpy(opt.cameraPos, camera.position, sizeof(opt.cameraPos));
        std::memcpy(opt.cameraUp, camera.up, sizeof(opt.cameraUp));
        std::memcpy(opt.cameraRight, camera.right, sizeof(opt.cameraRight));
        std::memcpy(opt.cameraFwd, camera.forward, sizeof(opt.cameraFwd));
        opt.cameraNear = camera.near_plane;
        opt.cameraFar = camera.far_plane;
        opt.cameraFOV = camera.vertical_fov;
        opt.cameraAspectRatio = camera.aspect;
        opt.mvecScale[0] = opt.mvecScale[1] = 1.0f; // already pixels of the motion image
        opt.depthInverted = frame->depth_inverted != 0;
        opt.cameraMotionIncluded = true;
        opt.reset = frame->reset_history || context.first_frame;
        opt.motionVectorsInvalidValue = -1.0e30f; // every vector is valid
        opt.mvecsSubrectSize = opt.depthSubrectSize = {context.config.render_width,
                                                       context.config.render_height};
        opt.backbufferSubrectBase = opt.outputInterpSubrectBase = {frame->rect_x, frame->rect_y};
        opt.backbufferSubrectSize = opt.outputInterpSubrectSize = {context.config.width,
                                                                    context.config.height};
        if (has_hudless) {
            opt.hudLessSubrectBase = opt.backbufferSubrectBase;
            opt.hudLessSubrectSize = opt.backbufferSubrectSize;
        }
        const auto result = NGX_VK_EVALUATE_DLSSG(frame->command_buffer, context.feature, &map, &eval, &opt);
        // The resources and matrices live only as long as this call.
        for (const char* name : {NVSDK_NGX_DLSSG_Parameter_Backbuffer, NVSDK_NGX_DLSSG_Parameter_Depth,
                                 NVSDK_NGX_DLSSG_Parameter_MVecs, NVSDK_NGX_DLSSG_Parameter_OutputInterpolated,
                                 NVSDK_NGX_DLSSG_Parameter_HUDLess,
                                 NVSDK_NGX_DLSSG_Parameter_CameraViewToClip,
                                 NVSDK_NGX_DLSSG_Parameter_ClipToCameraView,
                                 NVSDK_NGX_DLSSG_Parameter_ClipToLensClip,
                                 NVSDK_NGX_DLSSG_Parameter_ClipToPrevClip,
                                 NVSDK_NGX_DLSSG_Parameter_PrevClipToClip})
            map.Set(name, static_cast<void*>(nullptr));

        for (uint32_t n = 0; n < barrier_count; ++n) {
            auto& b = barriers[n];
            b.srcAccessMask = b.dstAccessMask;
            b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            std::swap(b.oldLayout, b.newLayout);
        }
        context.barrier(frame->command_buffer, stages, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                        nullptr, barrier_count, barriers.data());
        if (NVSDK_NGX_FAILED(result)) {
            context.failed_recording = true;
            return NgxError("DLSS-G evaluation", result, error, size);
        }
        context.first_frame = false;
        if (error && size) error[0] = 0;
        return ORDER_UPSCALE_OK;
    } catch (...) {
        if (guard.owns_lock() && pointer == Active) Active->failed_recording = true;
        return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Exception dispatching DLSS-G");
    }
}

extern "C" __declspec(dllexport) void order1886_fg_destroy(void* pointer) noexcept {
    if (!pointer) return;
    try {
        std::lock_guard<std::mutex> guard(order_ngx::Mutex);
        if (pointer == Active) { auto* context = Active; Active = nullptr; Release(context); }
    } catch (...) {}
}
