// DLSS 5 neural rendering: NGX feature 18 (shim/order1886_nr.h). With NVIDIA's signed runtime it
// goes through the ordinary NGX core, with its DLL found on the second search path (ngx_session.h).
// With the community openNR file (nr_compat.h) its own exports are called instead, through the
// helper. Parameter names and types follow the D3D12 contract recorded for this title.
#include "../shim/order1886_nr.h"
#include "ngx_session.h"
#include "nr_runtimes.h"
#include "nr_compat.h"
#include <array>
#include <cmath>
#include <cstdio>
#include <new>
#include <utility>

namespace {

constexpr auto FeatureNr = NVSDK_NGX_Feature_Reserved18;

// The feature calls of the two routes.
struct Calls {
    NVSDK_NGX_Result (*create)(VkDevice, VkCommandBuffer, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
                               NVSDK_NGX_Handle**);
    NVSDK_NGX_Result (*evaluate)(VkCommandBuffer, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*);
    NVSDK_NGX_Result (*release)(NVSDK_NGX_Handle*);
};
const Calls Core{
    [](VkDevice device, VkCommandBuffer commands, NVSDK_NGX_Feature feature,
       NVSDK_NGX_Parameter* parameters, NVSDK_NGX_Handle** handle) {
        return NVSDK_NGX_VULKAN_CreateFeature1(device, commands, feature, parameters, handle);
    },
    [](VkCommandBuffer commands, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* parameters) {
        return NVSDK_NGX_VULKAN_EvaluateFeature_C(commands, handle, parameters, nullptr);
    },
    [](NVSDK_NGX_Handle* handle) { return NVSDK_NGX_VULKAN_ReleaseFeature(handle); }};
const Calls Community{
    [](VkDevice device, VkCommandBuffer commands, NVSDK_NGX_Feature feature,
       NVSDK_NGX_Parameter* parameters, NVSDK_NGX_Handle** handle) {
        return order_compat::Api().create(device, commands, feature, parameters, handle);
    },
    [](VkCommandBuffer commands, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* parameters) {
        return order_compat::Api().evaluate(commands, handle, parameters);
    },
    [](NVSDK_NGX_Handle* handle) { return order_compat::Api().release(handle); }};

struct Context {
    const Calls* calls{&Core};
    bool community{}; ///< holds one use of the openNR session
    OrderUpscaleDevice device{};
    uint32_t width{}, height{};
    NVSDK_NGX_Parameter* parameters{};
    NVSDK_NGX_Handle* feature{};
    PFN_vkCmdPipelineBarrier barrier{};
    bool session{};
    bool first_frame{true};
    bool failed_recording{};
};
// One per pass of a host that runs the model over its own result: each keeps its own history.
std::array<Context*, 3> Active{};

Context** Find(const void* pointer) noexcept {
    for (auto& context : Active)
        if (context == pointer) return &context;
    return nullptr;
}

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
    if (context->feature) context->calls->release(context->feature);
    if (context->parameters) NVSDK_NGX_VULKAN_DestroyParameters(context->parameters);
    if (context->community) order_compat::Close(); // before the core goes
    if (context->session) order_ngx::Release();
    delete context;
}

void SetTuning(NVSDK_NGX_Parameter& map, const OrderNrTuning& tuning) noexcept {
    map.Set("DLSSNR.Intensity", 1.0f);
    map.Set("DLSSNR.Style", tuning.style);
    map.Set("DLSSNR.LocalStructureStrength", tuning.local_structure);
    map.Set("DLSSNR.LocalToneStrength", tuning.local_tone);
    map.Set("DLSSNR.SkinStructureStrength", tuning.skin_structure);
    map.Set("DLSSNR.UseAutoMask", tuning.auto_mask);
}

bool Valid(const OrderNrFrame& f, const Context& context) noexcept {
    const auto image = [](const OrderUpscaleImage& i, VkFormat format, uint32_t w, uint32_t h) {
        return i.image && i.view && i.format == format && i.width == w && i.height == h &&
               (i.layout == VK_IMAGE_LAYOUT_GENERAL ||
                i.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    };
    const auto& t = f.tuning;
    return f.command_buffer &&
           image(f.color, VK_FORMAT_R8G8B8A8_UNORM, context.width, context.height) &&
           (f.color.usage & VK_IMAGE_USAGE_SAMPLED_BIT) &&
           image(f.output, VK_FORMAT_R8G8B8A8_UNORM, context.width, context.height) &&
           f.output.layout == VK_IMAGE_LAYOUT_GENERAL && f.output.image != f.color.image &&
           (f.output.usage & (VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) ==
               (VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
           f.depth.width && f.depth.height && f.depth.width <= context.width &&
           f.depth.height <= context.height &&
           image(f.depth, VK_FORMAT_R32_SFLOAT, f.depth.width, f.depth.height) &&
           image(f.motion, VK_FORMAT_R16G16_SFLOAT, f.depth.width, f.depth.height) &&
           std::isfinite(f.motion_scale_x) && std::isfinite(f.motion_scale_y) &&
           f.motion_scale_x != 0 && f.motion_scale_y != 0 && t.preset <= 2 && t.style <= 2 &&
           t.local_structure >= 0 && t.local_structure <= 1 && t.local_tone >= 0 &&
           t.local_tone <= 1 && (t.skin_structure == -1 || (t.skin_structure >= 0 && t.skin_structure <= 1));
}

// Mutex held. Records the feature's creation into `command_buffer`.
OrderUpscaleStatus EnsureFeature(Context& context, VkCommandBuffer command_buffer,
                                 const OrderNrTuning& tuning, char* error, size_t size) {
    if (context.feature) return ORDER_UPSCALE_OK;
    auto& map = *context.parameters;
    map.Set("DLSSNR.Enabled", 1u);
    map.Set("DLSSNR.Width", context.width);
    map.Set("DLSSNR.Height", context.height);
    map.Set("CreationNodeMask", 1u);
    map.Set("VisibilityNodeMask", 1u);
    map.Set("DLSSNR.Hint.Render.Preset", tuning.preset);
    map.Set("DLSSNR.UICorrection", 1u);
    SetTuning(map, tuning);
    // No interface, mask or back buffer inputs.
    for (const char* name : {"DLSSNR.ControlMask", "DLSSNR.UI", "DLSSNR.UIAlpha", "DLSSNR.Backbuffer"})
        map.Set(name, static_cast<void*>(nullptr));
    for (const char* name : {"DLSSNR.UISubrectBaseX", "DLSSNR.UISubrectBaseY", "DLSSNR.UISubrectWidth",
                             "DLSSNR.UISubrectHeight", "DLSSNR.UIAlphaSubrectBaseX",
                             "DLSSNR.UIAlphaSubrectBaseY", "DLSSNR.UIAlphaSubrectWidth",
                             "DLSSNR.UIAlphaSubrectHeight", "DLSSNR.BackbufferSubrectBaseX",
                             "DLSSNR.BackbufferSubrectBaseY", "DLSSNR.BackbufferSubrectWidth",
                             "DLSSNR.BackbufferSubrectHeight"})
        map.Set(name, 0u);
    const auto result = context.calls->create(context.device.device, command_buffer, FeatureNr, &map,
                                              &context.feature);
    if (NVSDK_NGX_FAILED(result) || !context.feature) {
        context.failed_recording = true;
        if (context.feature) { context.calls->release(context.feature); context.feature = nullptr; }
        return NgxError("NR feature creation", result, error, size);
    }
    return ORDER_UPSCALE_OK;
}

} // namespace

extern "C" __declspec(dllexport) OrderUpscaleStatus order1886_nr_create(
    const OrderUpscaleDevice* device, uint32_t width, uint32_t height,
    OrderNrCapability* capability, void** output, char* error, size_t size) noexcept {
    if (output) *output = nullptr;
    if (capability) *capability = {-1, -1, -1, -1};
    if (!device || !capability || !output || !device->instance || !device->physical_device ||
        !device->device || !device->get_instance_proc_addr || !device->get_device_proc_addr)
        return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Invalid NR device");
    if (width < 64 || height < 64 || width > 16384 || height > 16384 || (width | height) & 1)
        return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "NR needs an even size of at least 64x64");
    Context* context{};
    std::unique_lock<std::mutex> guard(order_ngx::Mutex, std::defer_lock);
    try {
        guard.lock();
        if (!Find(nullptr)) return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, "Destroy an active NR context first");
        auto route = order_hw::NrRoute::Signed;
        if (order_compat::Requested()) {
            const auto properties_of = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
                device->get_instance_proc_addr(device->instance, "vkGetPhysicalDeviceProperties"));
            if (!properties_of)
                return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, "Required Vulkan entry points missing");
            VkPhysicalDeviceProperties properties{};
            properties_of(device->physical_device, &properties);
            const auto choice = order_compat::Choose(properties);
            if (choice.route == order_hw::NrRoute::Refused)
                return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, choice.reason);
            route = choice.route;
        }
        if (route == order_hw::NrRoute::Signed && !order_ngx::NrDirectory())
            return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, order_ngx::NrDirectoryProblem());
        const auto barrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(
            device->get_device_proc_addr(device->device, "vkCmdPipelineBarrier"));
        if (!barrier) return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, "Required Vulkan entry points missing");
        context = new (std::nothrow) Context;
        if (!context) return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "NR context allocation failed");
        context->device = *device; context->width = width; context->height = height;
        context->barrier = barrier;
        auto result = order_ngx::Acquire(*device);
        if (NVSDK_NGX_FAILED(result)) { Release(context); return NgxError("NR NGX initialization", result, error, size); }
        context->session = true;
        result = NVSDK_NGX_VULKAN_GetCapabilityParameters(&context->parameters);
        if (NVSDK_NGX_FAILED(result)) { Release(context); return NgxError("NR capabilities", result, error, size); }
        *capability = {Capability(*context->parameters, "DLSSNR.Available"),
                       Capability(*context->parameters, "DLSSNR.NeedsUpdatedDriver"),
                       Capability(*context->parameters, "DLSSNR.FeatureInitResult"),
                       Capability(*context->parameters, "Latewarp.Available")};
        if (route == order_hw::NrRoute::Community) {
            // The core's DLSSNR keys describe NVIDIA's runtime, not this file: the card and driver
            // were checked above, and NGX's own word on DLSS stands for the tensor hardware.
            if (Capability(*context->parameters, NVSDK_NGX_Parameter_SuperSampling_Available) != 1) {
                Release(context);
                return Error(ORDER_UPSCALE_UNSUPPORTED, error, size,
                             "openNR neural rendering needs a card with DLSS");
            }
            std::string message;
            result = order_compat::Open(*device, message);
            if (NVSDK_NGX_FAILED(result)) {
                Release(context);
                return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, message.c_str());
            }
            context->community = true;
            context->calls = &Community;
            capability->available = 1;
            capability->needs_updated_driver = 0;
            capability->feature_init_result = static_cast<int32_t>(result);
        } else if (capability->available != 1 || capability->needs_updated_driver == 1) {
            NVSDK_NGX_FeatureRequirement requirement{};
            const unsigned support = NVSDK_NGX_SUCCEED(order_ngx::Requirements(
                device->instance, device->physical_device, FeatureNr, requirement))
                ? unsigned(requirement.FeatureSupported) : 0u;
            const auto reason = order_nr::Unavailable(
                support & NVSDK_NGX_FeatureSupportResult_AdapterUnsupported,
                capability->needs_updated_driver == 1 ||
                    (support & NVSDK_NGX_FeatureSupportResult_DriverVersionUnsupported),
                capability->available, capability->feature_init_result);
            Release(context);
            return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, reason.c_str());
        }
        context->parameters->Set(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1u);
        *Find(nullptr) = context;
        *output = context;
        if (error && size) error[0] = 0;
        return ORDER_UPSCALE_OK;
    } catch (...) {
        Release(context);
        return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Exception creating the NR context");
    }
}

extern "C" __declspec(dllexport) OrderUpscaleStatus order1886_nr_dispatch(
    void* pointer, const OrderNrFrame* frame, char* error, size_t size) noexcept {
    if (!pointer || !frame) return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Missing NR context/frame");
    std::unique_lock<std::mutex> guard(order_ngx::Mutex, std::defer_lock);
    try {
        guard.lock();
        const auto slot = Find(pointer);
        if (!slot) return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Unknown NR context");
        auto& context = **slot;
        if (context.failed_recording)
            return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Previous NR recording failed; recreate the context");
        if (!Valid(*frame, context)) return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Invalid NR frame");
        if (const auto status = EnsureFeature(context, frame->command_buffer, frame->tuning, error, size);
            status != ORDER_UPSCALE_OK)
            return status;

        const OrderUpscaleImage* images[] = {&frame->color, &frame->depth, &frame->motion, &frame->output};
        std::array<VkImageMemoryBarrier, 4> barriers{};
        for (size_t n = 0; n < barriers.size(); ++n) {
            auto& b = barriers[n]; b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            b.dstAccessMask = n == 3 ? VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT
                                     : VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = images[n]->layout;
            b.newLayout = n == 3 ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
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
        auto color = resource(frame->color, false), depth = resource(frame->depth, false);
        auto motion = resource(frame->motion, false), output = resource(frame->output, true);
        auto& map = *context.parameters;
        map.Set("DLSSNR.Color", static_cast<void*>(&color));
        map.Set("DLSSNR.Depth", static_cast<void*>(&depth));
        map.Set("DLSSNR.MVec", static_cast<void*>(&motion));
        map.Set("DLSSNR.Output", static_cast<void*>(&output));
        map.Set("DLSSNR.Enabled", 1u);
        map.Set("DLSSNR.Width", context.width);
        map.Set("DLSSNR.Height", context.height);
        map.Set("DLSSNR.DepthInverted", frame->depth_inverted ? 1u : 0u);
        map.Set("DLSSNR.Reset", frame->reset_history || context.first_frame ? 1u : 0u);
        const auto subrect = [&](const char* x, const char* y, const char* w, const char* h,
                                 const OrderUpscaleImage& i) {
            map.Set(x, 0u); map.Set(y, 0u); map.Set(w, i.width); map.Set(h, i.height);
        };
#define SUBRECT(name, image)                                                                      \
    subrect("DLSSNR." name "SubrectBaseX", "DLSSNR." name "SubrectBaseY",                        \
            "DLSSNR." name "SubrectWidth", "DLSSNR." name "SubrectHeight", image)
        SUBRECT("Color", frame->color);
        SUBRECT("Output", frame->output);
        SUBRECT("Depth", frame->depth);
        SUBRECT("MVec", frame->motion);
#undef SUBRECT
        map.Set("DLSSNR.MVecScaleX", frame->motion_scale_x);
        map.Set("DLSSNR.MVecScaleY", frame->motion_scale_y);
        SetTuning(map, frame->tuning);
        const auto result = context.calls->evaluate(frame->command_buffer, context.feature, &map);
        // The resources live only as long as this call.
        for (const char* name : {"DLSSNR.Color", "DLSSNR.Depth", "DLSSNR.MVec", "DLSSNR.Output"})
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
            return NgxError("NR evaluation", result, error, size);
        }
        context.first_frame = false;
        if (error && size) error[0] = 0;
        return ORDER_UPSCALE_OK;
    } catch (...) {
        if (const auto slot = guard.owns_lock() ? Find(pointer) : nullptr) (*slot)->failed_recording = true;
        return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Exception dispatching NR");
    }
}

// Which runtime the context runs, for the host's log.
extern "C" __declspec(dllexport) const char* order1886_nr_provider(void* pointer) noexcept {
    try {
        std::lock_guard<std::mutex> guard(order_ngx::Mutex);
        const auto slot = pointer ? Find(pointer) : nullptr;
        return !slot ? "none" : (*slot)->community ? "community-opennr" : "native-nvidia";
    } catch (...) {
        return "none";
    }
}

extern "C" __declspec(dllexport) void order1886_nr_destroy(void* pointer) noexcept {
    if (!pointer) return;
    try {
        std::lock_guard<std::mutex> guard(order_ngx::Mutex);
        if (const auto slot = Find(pointer)) { auto* context = *slot; *slot = nullptr; Release(context); }
    } catch (...) {}
}
