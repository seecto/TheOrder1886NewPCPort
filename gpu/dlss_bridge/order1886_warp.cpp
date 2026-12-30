// Reflex 2 Frame Warp: NGX Latewarp, feature 15 (shim/order1886_warp.h), through the ordinary NGX
// core with its DLL found on the second search path (ngx_session.h). The SDK has no header for it;
// parameter names, types and the four-matrix form follow the D3D12 contract recorded for this
// title and the names the DLL itself holds.
#include "../shim/order1886_warp.h"
#include "ngx_session.h"
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>
#include <utility>

namespace {

constexpr auto FeatureWarp = static_cast<NVSDK_NGX_Feature>(15);

struct Context {
    OrderUpscaleDevice device{};
    uint32_t width{}, height{};
    NVSDK_NGX_Parameter* parameters{};
    NVSDK_NGX_Handle* feature{};
    PFN_vkCmdPipelineBarrier barrier{};
    // The matrices NGX is given by pointer.
    float matrices[4][16]{};
    bool session{};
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

// Mutex held.
void Release(Context* context) noexcept {
    if (!context) return;
    if (context->feature) NVSDK_NGX_VULKAN_ReleaseFeature(context->feature);
    if (context->parameters) NVSDK_NGX_VULKAN_DestroyParameters(context->parameters);
    if (context->session) order_ngx::Release();
    delete context;
}

bool Valid(const OrderWarpFrame& f, const Context& context) noexcept {
    const auto image = [](const OrderUpscaleImage& i, uint32_t w, uint32_t h) {
        return i.image && i.view && i.width == w && i.height == h &&
               (i.layout == VK_IMAGE_LAYOUT_GENERAL ||
                i.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    };
    if (!f.command_buffer || !image(f.hudless, context.width, context.height) ||
        !image(f.output, context.width, context.height) || f.hudless.format != f.output.format ||
        f.output.layout != VK_IMAGE_LAYOUT_GENERAL || f.output.image == f.hudless.image ||
        !(f.output.usage & VK_IMAGE_USAGE_STORAGE_BIT) || !f.depth.width || !f.depth.height ||
        !image(f.depth, f.depth.width, f.depth.height) || f.depth.format != VK_FORMAT_R32_SFLOAT)
        return false;
    for (const float* matrix : {f.world_to_view, f.view_to_clip, f.prev_world_to_view,
                                f.prev_view_to_clip})
        for (int n = 0; n < 16; ++n)
            if (!std::isfinite(matrix[n])) return false;
    return true;
}

} // namespace

extern "C" __declspec(dllexport) OrderUpscaleStatus order1886_warp_create(
    const OrderUpscaleDevice* device, uint32_t width, uint32_t height,
    OrderWarpCapability* capability, void** output, char* error, size_t size) noexcept {
    if (output) *output = nullptr;
    if (capability) *capability = {-1, -1, -1};
    if (!device || !capability || !output || !device->instance || !device->physical_device ||
        !device->device || !device->get_instance_proc_addr || !device->get_device_proc_addr)
        return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Invalid frame warp device");
    if (width < 64 || height < 64 || width > 16384 || height > 16384)
        return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Invalid frame warp size");
    Context* context{};
    std::unique_lock<std::mutex> guard(order_ngx::Mutex, std::defer_lock);
    try {
        guard.lock();
        if (Active) return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, "Destroy the active frame warp context first");
        if (const char* problem = order_ngx::LatewarpProblem())
            return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, problem);
        const auto barrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(
            device->get_device_proc_addr(device->device, "vkCmdPipelineBarrier"));
        if (!barrier) return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, "Required Vulkan entry points missing");
        context = new (std::nothrow) Context;
        if (!context) return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Frame warp context allocation failed");
        context->device = *device; context->width = width; context->height = height;
        context->barrier = barrier;
        auto result = order_ngx::Acquire(*device);
        if (NVSDK_NGX_FAILED(result)) { Release(context); return NgxError("Frame warp NGX initialization", result, error, size); }
        context->session = true;
        result = NVSDK_NGX_VULKAN_GetCapabilityParameters(&context->parameters);
        if (NVSDK_NGX_FAILED(result)) { Release(context); return NgxError("Frame warp capabilities", result, error, size); }
        *capability = {Capability(*context->parameters, "Latewarp.Available"),
                       Capability(*context->parameters, "Latewarp.NeedsUpdatedDriver"),
                       Capability(*context->parameters, "Latewarp.FeatureInitResult")};
        if (capability->available != 1 || capability->needs_updated_driver == 1) {
            const bool driver = capability->needs_updated_driver == 1;
            Release(context);
            return Error(ORDER_UPSCALE_UNSUPPORTED, error, size,
                         driver ? "Update the NVIDIA driver for Frame Warp"
                                : "Frame Warp is not available");
        }
        context->parameters->Set(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1u);
        Active = context;
        *output = context;
        if (error && size) error[0] = 0;
        return ORDER_UPSCALE_OK;
    } catch (...) {
        Release(context);
        return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Exception creating the frame warp context");
    }
}

extern "C" __declspec(dllexport) OrderUpscaleStatus order1886_warp_dispatch(
    void* pointer, const OrderWarpFrame* frame, char* error, size_t size) noexcept {
    if (!pointer || !frame) return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Missing frame warp context/frame");
    std::unique_lock<std::mutex> guard(order_ngx::Mutex, std::defer_lock);
    try {
        guard.lock();
        if (pointer != Active) return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Unknown frame warp context");
        auto& context = *Active;
        if (context.failed_recording)
            return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Previous frame warp recording failed; recreate the context");
        if (!Valid(*frame, context)) return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Invalid frame warp frame");
        auto& map = *context.parameters;
        if (!context.feature) {
            map.Set("Latewarp.Output.Width", context.width);
            map.Set("Latewarp.Output.Height", context.height);
            map.Set("CreationNodeMask", 1u);
            map.Set("VisibilityNodeMask", 1u);
            const auto result = NVSDK_NGX_VULKAN_CreateFeature1(context.device.device, frame->command_buffer,
                                                                FeatureWarp, &map, &context.feature);
            if (NVSDK_NGX_FAILED(result) || !context.feature) {
                context.failed_recording = true;
                if (context.feature) { NVSDK_NGX_VULKAN_ReleaseFeature(context.feature); context.feature = nullptr; }
                return NgxError("Frame warp feature creation", result, error, size);
            }
        }

        const OrderUpscaleImage* images[] = {&frame->hudless, &frame->depth, &frame->output};
        std::array<VkImageMemoryBarrier, 3> barriers{};
        for (size_t n = 0; n < barriers.size(); ++n) {
            auto& b = barriers[n]; b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            b.dstAccessMask = n == 2 ? VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT
                                     : VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = images[n]->layout;
            b.newLayout = n == 2 ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = images[n]->image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        constexpr VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        context.barrier(frame->command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, stages, 0, 0, nullptr, 0,
                        nullptr, uint32_t(barriers.size()), barriers.data());

        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        const auto resource = [&](const OrderUpscaleImage& i, bool write) {
            return NVSDK_NGX_Create_ImageView_Resource_VK(i.view, i.image, range, i.format, i.width,
                                                          i.height, write);
        };
        auto hudless = resource(frame->hudless, false), depth = resource(frame->depth, false);
        auto output = resource(frame->output, true);
        map.Set("Latewarp.HudlessColor", static_cast<void*>(&hudless));
        map.Set("Depth", static_cast<void*>(&depth));
        map.Set("Output", static_cast<void*>(&output));
        // No back buffer, interface plane, mask, motion or matrix buffer: the picture alone is
        // warped and the host draws the interface over it.
        for (const char* name : {"Latewarp.Backbuffer", "Latewarp.UIColorAlpha", "MotionVectors",
                                 "Latewarp.NoWarpMask", "Latewarp.MatrixBuffer"})
            map.Set(name, static_cast<void*>(nullptr));
        std::memcpy(context.matrices[0], frame->world_to_view, sizeof(context.matrices[0]));
        std::memcpy(context.matrices[1], frame->view_to_clip, sizeof(context.matrices[1]));
        std::memcpy(context.matrices[2], frame->prev_world_to_view, sizeof(context.matrices[2]));
        std::memcpy(context.matrices[3], frame->prev_view_to_clip, sizeof(context.matrices[3]));
        map.Set("Latewarp.WorldToViewMatrix", static_cast<void*>(context.matrices[0]));
        map.Set("Latewarp.ViewToClipMatrix", static_cast<void*>(context.matrices[1]));
        map.Set("Latewarp.PrevRenderedWorldToViewMatrix", static_cast<void*>(context.matrices[2]));
        map.Set("Latewarp.PrevRenderedViewToClipMatrix", static_cast<void*>(context.matrices[3]));
        const auto subrect = [&](const char* x, const char* y, const char* w, const char* h,
                                 uint32_t wide, uint32_t high) {
            map.Set(x, 0u); map.Set(y, 0u); map.Set(w, wide); map.Set(h, high);
        };
#define SUBRECT(name, wide, high)                                                                  \
    subrect("Latewarp." name ".Subrect.Base.X", "Latewarp." name ".Subrect.Base.Y",               \
            "Latewarp." name ".Subrect.Width", "Latewarp." name ".Subrect.Height", wide, high)
        SUBRECT("HudlessColor", context.width, context.height);
        SUBRECT("Output", context.width, context.height);
        SUBRECT("Depth", frame->depth.width, frame->depth.height);
#undef SUBRECT
        map.Set("Latewarp.DepthInverted", frame->depth_inverted ? 1 : 0);
        map.Set("Latewarp.IsRenderedFrame", 0);
        map.Set("Latewarp.EvalFlags", 0u);
        map.Set("Latewarp.UsePremultiplyUIAlpha", 0u);
        map.Set("Latewarp.FrameID", frame->frame_id);
        const auto result = NVSDK_NGX_VULKAN_EvaluateFeature_C(frame->command_buffer, context.feature, &map,
                                                               nullptr);
        // The resources live only as long as this call.
        for (const char* name : {"Latewarp.HudlessColor", "Depth", "Output"})
            map.Set(name, static_cast<void*>(nullptr));

        for (auto& b : barriers) {
            b.srcAccessMask = b.dstAccessMask;
            b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            std::swap(b.oldLayout, b.newLayout);
        }
        context.barrier(frame->command_buffer, stages, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                        nullptr, uint32_t(barriers.size()), barriers.data());
        if (NVSDK_NGX_FAILED(result)) {
            context.failed_recording = true;
            return NgxError("Frame warp evaluation", result, error, size);
        }
        if (error && size) error[0] = 0;
        return ORDER_UPSCALE_OK;
    } catch (...) {
        if (guard.owns_lock() && pointer == Active) Active->failed_recording = true;
        return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Exception dispatching frame warp");
    }
}

extern "C" __declspec(dllexport) void order1886_warp_destroy(void* pointer) noexcept {
    if (!pointer) return;
    try {
        std::lock_guard<std::mutex> guard(order_ngx::Mutex);
        if (pointer == Active) { auto* context = Active; Active = nullptr; Release(context); }
    } catch (...) {}
}
