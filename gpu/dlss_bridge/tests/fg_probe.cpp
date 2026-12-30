// DLSS Frame Generation on the real GPU without the game: prints the capability, then moves a red
// square over a still background inside a letterboxed back buffer and reports where it is in the
// generated frame (half way is right), whether the bars are untouched, GPU time and memory.
// Opt-in: order_fg_probe --run-gpu PLUGIN_DLL WIDTH HEIGHT [DUMP_DIR]. Not part of CTest.
#include "../../shim/order1886_fg.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#define GLOBAL_FUNCTIONS(X) X(vkCreateInstance)
#define FUNCTIONS(X) \
 X(vkGetDeviceProcAddr) X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) \
 X(vkGetPhysicalDeviceFeatures2) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkCreateDevice) X(vkDestroyDevice) \
 X(vkGetDeviceQueue) X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceMemoryProperties2) \
 X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkBindBufferMemory) X(vkMapMemory) \
 X(vkCreateImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView) \
 X(vkCmdPipelineBarrier) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) X(vkCmdClearColorImage) \
 X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) \
 X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkResetCommandBuffer) X(vkCreateQueryPool) X(vkCmdResetQueryPool) \
 X(vkCmdWriteTimestamp) X(vkGetQueryPoolResults)
#define DECLARE(name) static PFN_##name name{};
static PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr{};
GLOBAL_FUNCTIONS(DECLARE) FUNCTIONS(DECLARE)

#define VK(call) do { if (const VkResult r = (call); r != VK_SUCCESS) \
    throw std::runtime_error(std::string(#call) + " = " + std::to_string(int(r))); } while (0)

static VkPhysicalDevice physical{};
static VkDevice device{};

static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags flags) {
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(physical, &properties);
    for (uint32_t i = 0; i < properties.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (properties.memoryTypes[i].propertyFlags & flags) == flags) return i;
    throw std::runtime_error("No memory type");
}
static uint64_t device_usage() {
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &budget};
    vkGetPhysicalDeviceMemoryProperties2(physical, &properties);
    uint64_t total = 0;
    for (uint32_t i = 0; i < properties.memoryProperties.memoryHeapCount; ++i)
        if (properties.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) total += budget.heapUsage[i];
    return total;
}

static OrderUpscaleImage image(uint32_t w, uint32_t h, VkFormat format, VkImageUsageFlags usage) {
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D; info.format = format; info.extent = {w, h, 1};
    info.mipLevels = info.arrayLayers = 1; info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.usage = usage;
    OrderUpscaleImage result{}; result.format = format; result.width = w; result.height = h;
    result.usage = usage; result.layout = VK_IMAGE_LAYOUT_GENERAL;
    VK(vkCreateImage(device, &info, nullptr, &result.image));
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(device, result.image, &requirements);
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, requirements.size,
        memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VkDeviceMemory memory{};
    VK(vkAllocateMemory(device, &allocate, nullptr, &memory));
    VK(vkBindImageMemory(device, result.image, memory, 0));
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = result.image; view.viewType = VK_IMAGE_VIEW_TYPE_2D; view.format = format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VK(vkCreateImageView(device, &view, nullptr, &result.view));
    return result;
}

static int run(const wchar_t* plugin, uint32_t width, uint32_t height, const char* dump) {
    HMODULE vulkan = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!vulkan) throw std::runtime_error("No Vulkan loader");
    vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vulkan, "vkGetInstanceProcAddr"));
    HMODULE module = LoadLibraryExW(plugin, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module) throw std::runtime_error("Cannot load the plugin");
    const auto get_api = reinterpret_cast<OrderUpscaleGetApi>(GetProcAddress(module, "order1886_dlss_get_api"));
    const auto fg_create = reinterpret_cast<OrderFgCreate>(GetProcAddress(module, "order1886_fg_create"));
    const auto fg_dispatch = reinterpret_cast<OrderFgDispatch>(GetProcAddress(module, "order1886_fg_dispatch"));
    const auto fg_destroy = reinterpret_cast<OrderFgDestroy>(GetProcAddress(module, "order1886_fg_destroy"));
    OrderUpscaleProviderApi api{};
    if (!get_api || !fg_create || !fg_dispatch || !fg_destroy || get_api(ORDER1886_UPSCALE_ABI, &api) != ORDER_UPSCALE_OK)
        throw std::runtime_error("Plugin exports missing");
    char error[256]{};
    uint32_t count = 0; const char* const* names = nullptr;
    if (api.required_instance_extensions(&count, &names, error, sizeof(error)) != ORDER_UPSCALE_OK)
        throw std::runtime_error(error);
    std::vector<const char*> instance_extensions(names, names + count);
    std::printf("Instance extensions:");
    for (auto name : instance_extensions) std::printf(" %s", name);
    std::puts("");
#define LOAD_GLOBAL(name) name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(nullptr, #name));
    GLOBAL_FUNCTIONS(LOAD_GLOBAL)
    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO}; application.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo instance_info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    instance_info.pApplicationInfo = &application;
    instance_info.enabledExtensionCount = uint32_t(instance_extensions.size());
    instance_info.ppEnabledExtensionNames = instance_extensions.data();
    VkInstance instance{};
    VK(vkCreateInstance(&instance_info, nullptr, &instance));
#define LOAD(name) name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(instance, #name)); \
    if (!name) throw std::runtime_error("Missing " #name);
    FUNCTIONS(LOAD)
    uint32_t devices = 0; VK(vkEnumeratePhysicalDevices(instance, &devices, nullptr));
    std::vector<VkPhysicalDevice> list(devices); VK(vkEnumeratePhysicalDevices(instance, &devices, list.data()));
    VkPhysicalDeviceProperties properties{};
    for (auto candidate : list) {
        vkGetPhysicalDeviceProperties(candidate, &properties);
        if (properties.vendorID == 0x10de) { physical = candidate; break; }
    }
    if (!physical) throw std::runtime_error("No NVIDIA GPU");
    count = 0;
    if (api.required_device_extensions(instance, physical, &count, &names, error, sizeof(error)) != ORDER_UPSCALE_OK)
        throw std::runtime_error(error);
    std::vector<const char*> device_extensions(names, names + count);
    std::printf("Device %s, extensions:", properties.deviceName);
    for (auto name : device_extensions) std::printf(" %s", name);
    std::puts("");
    device_extensions.push_back("VK_EXT_memory_budget");
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
    VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f11};
    vkGetPhysicalDeviceFeatures2(physical, &features);
    uint32_t families = 0; vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, nullptr);
    std::vector<VkQueueFamilyProperties> family_list(families);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, family_list.data());
    uint32_t family = 0;
    while (family < families && !(family_list[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++family;
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, family, 1, &priority};
    VkDeviceCreateInfo device_info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features, 0, 1, &queue_info};
    device_info.enabledExtensionCount = uint32_t(device_extensions.size());
    device_info.ppEnabledExtensionNames = device_extensions.data();
    VK(vkCreateDevice(physical, &device_info, nullptr, &device));
    VkQueue queue{}; vkGetDeviceQueue(device, family, 0, &queue);

    const OrderUpscaleDevice order{instance, physical, device, vkGetInstanceProcAddr, vkGetDeviceProcAddr,
        queue, family, features.features.shaderStorageImageWriteWithoutFormat};
    const uint64_t memory_before = device_usage();
    // A 2.4:1 picture in the back buffer, depth and motion at half its size.
    const uint32_t rect_w = width, rect_h = std::min(height, width * 5 / 12 / 2 * 2);
    const uint32_t rect_y = (height - rect_h) / 2, render_w = rect_w / 2, render_h = rect_h / 2;
    const OrderFgConfig config{rect_w, rect_h, render_w, render_h, VK_FORMAT_R8G8B8A8_UNORM};
    OrderFgCapability capability{};
    void* context{};
    const auto status = fg_create(&order, &config, &capability, &context, error, sizeof(error));
    std::printf("FG: capability available=%d needs_updated_driver=%d feature_init_result=%#x multi_frame_max=%d\n",
        capability.available, capability.needs_updated_driver, unsigned(capability.feature_init_result),
        capability.multi_frame_max);
    if (status != ORDER_UPSCALE_OK) { std::printf("FG: create refused: %s\n", error); return 3; }

    constexpr auto transfer = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    auto color = image(width, height, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | transfer);
    auto result = image(width, height, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | transfer);
    auto depth = image(render_w, render_h, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | transfer);
    auto motion = image(render_w, render_h, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | transfer);

    const VkDeviceSize bytes = VkDeviceSize(width) * height * 4;
    const auto host_buffer = [&](VkDeviceSize size, void** mapped) {
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = size; info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VkBuffer buffer{}; VK(vkCreateBuffer(device, &info, nullptr, &buffer));
        VkMemoryRequirements requirements{}; vkGetBufferMemoryRequirements(device, buffer, &requirements);
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, requirements.size,
            memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
        VkDeviceMemory memory{}; VK(vkAllocateMemory(device, &allocate, nullptr, &memory));
        VK(vkBindBufferMemory(device, buffer, memory, 0));
        VK(vkMapMemory(device, memory, 0, size, 0, mapped));
        return buffer;
    };
    void *color_map{}, *depth_map{}, *motion_map{}, *output_map{};
    const VkBuffer color_buffer = host_buffer(bytes, &color_map);
    const VkBuffer depth_buffer = host_buffer(VkDeviceSize(render_w) * render_h * 4, &depth_map);
    const VkBuffer motion_buffer = host_buffer(VkDeviceSize(render_w) * render_h * 4, &motion_map);
    const VkBuffer output_buffer = host_buffer(bytes, &output_map);

    constexpr uint32_t Square = 200, Step = 64, Start = 400;
    const uint32_t top = rect_y + (rect_h - Square) / 2;
    const auto half = [](float value) {
        uint32_t bits; std::memcpy(&bits, &value, 4);
        if (value == 0.0f) return uint16_t(0);
        return uint16_t(((bits >> 16) & 0x8000) | ((((bits >> 23) & 0xff) - 112) << 10) | ((bits >> 13) & 0x3ff));
    };
    const auto draw = [&](uint32_t left) {
        auto* pixels = static_cast<uint8_t*>(color_map);
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x) {
                uint8_t* p = &pixels[(size_t(y) * width + x) * 4];
                const bool bar = y < rect_y || y >= rect_y + rect_h;
                const bool in = x >= left && x < left + Square && y >= top && y < top + Square;
                const uint8_t noise = uint8_t((x * 7 + y * 13) % 23);
                p[0] = bar ? 0 : in ? 250 : uint8_t(20 + noise);
                p[1] = bar ? 0 : in ? uint8_t(noise) : uint8_t(60 + ((x / 48 + y / 48) & 1) * 90 + noise);
                p[2] = bar ? 0 : in ? uint8_t(noise * 3) : uint8_t(90 + noise * 4);
                p[3] = 255;
            }
        auto* z = static_cast<float*>(depth_map);
        auto* mv = static_cast<uint16_t*>(motion_map);
        for (uint32_t y = 0; y < render_h; ++y)
            for (uint32_t x = 0; x < render_w; ++x) {
                const uint32_t bx = x * 2, by = rect_y + y * 2;
                const bool in = bx >= left && bx < left + Square && by >= top && by < top + Square;
                z[size_t(y) * render_w + x] = in ? 0.95f : 0.99f;
                mv[(size_t(y) * render_w + x) * 2] = half(in ? -float(Step) / 2 : 0.0f); // previous - current
                mv[(size_t(y) * render_w + x) * 2 + 1] = 0;
            }
    };

    VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
        VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
    VkCommandPool pool{}; VK(vkCreateCommandPool(device, &pool_info, nullptr, &pool));
    VkCommandBufferAllocateInfo command_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool,
        VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer command{}; VK(vkAllocateCommandBuffers(device, &command_info, &command));
    VkQueryPoolCreateInfo query_info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 2};
    VkQueryPool queries{}; VK(vkCreateQueryPool(device, &query_info, nullptr, &queries));
    const auto submit = [&](auto&& record) {
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        VK(vkResetCommandBuffer(command, 0)); VK(vkBeginCommandBuffer(command, &begin));
        record();
        VK(vkEndCommandBuffer(command));
        VkSubmitInfo submit_info{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit_info.commandBufferCount = 1; submit_info.pCommandBuffers = &command;
        VK(vkQueueSubmit(queue, 1, &submit_info, VK_NULL_HANDLE)); VK(vkQueueWaitIdle(queue));
    };
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    const auto copy_of = [](uint32_t w, uint32_t h) {
        return VkBufferImageCopy{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {w, h, 1}};
    };
    const VkBufferImageCopy whole = copy_of(width, height), guides = copy_of(render_w, render_h);
    submit([&] {
        for (const auto* i : {&color, &result, &depth, &motion}) {
            VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, i->image, range};
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &barrier);
        }
    });

    OrderFgFrame frame{};
    frame.color = color; frame.output = result; frame.depth = depth; frame.motion = motion;
    frame.rect_x = 0; frame.rect_y = rect_y;
    auto& camera = frame.camera;
    const float n = 0.1f, f = 1000.0f, a = f / (f - n), b = -n * f / (f - n);
    const float ty = std::tan(0.4f), tx = ty * float(rect_w) / float(rect_h);
    camera.view_to_clip[0] = 1 / tx; camera.view_to_clip[5] = 1 / ty;
    camera.view_to_clip[10] = a; camera.view_to_clip[11] = 1; camera.view_to_clip[14] = b;
    camera.clip_to_view[0] = tx; camera.clip_to_view[5] = ty;
    camera.clip_to_view[11] = 1 / b; camera.clip_to_view[14] = 1; camera.clip_to_view[15] = -a / b;
    for (int i = 0; i < 4; ++i) camera.clip_to_prev_clip[i * 5] = camera.prev_clip_to_clip[i * 5] = 1;
    camera.up[1] = camera.right[0] = camera.forward[2] = 1;
    camera.near_plane = n; camera.far_plane = f; camera.vertical_fov = 0.8f; camera.aspect = tx / ty;

    for (int k = 0; k < 10; ++k) {
        const uint32_t left = Start + Step * k;
        if (left + Square + Step >= width) break;
        draw(left);
        submit([&] {
            vkCmdCopyBufferToImage(command, color_buffer, color.image, VK_IMAGE_LAYOUT_GENERAL, 1, &whole);
            vkCmdCopyBufferToImage(command, depth_buffer, depth.image, VK_IMAGE_LAYOUT_GENERAL, 1, &guides);
            vkCmdCopyBufferToImage(command, motion_buffer, motion.image, VK_IMAGE_LAYOUT_GENERAL, 1, &guides);
        });
        frame.reset_history = k == 0;
        OrderUpscaleStatus dispatched{};
        submit([&] {
            vkCmdResetQueryPool(command, queries, 0, 2);
            frame.command_buffer = command;
            vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 0);
            dispatched = fg_dispatch(context, &frame, error, sizeof(error));
            vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
        });
        if (dispatched != ORDER_UPSCALE_OK) { std::printf("FG: dispatch %d failed: %s\n", k, error); return 4; }
        uint64_t stamps[2]{};
        VK(vkGetQueryPoolResults(device, queries, 0, 2, sizeof(stamps), stamps, sizeof(uint64_t),
                                 VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
        submit([&] { vkCmdCopyImageToBuffer(command, result.image, VK_IMAGE_LAYOUT_GENERAL, output_buffer, 1, &whole); });
        const auto* out = static_cast<const uint8_t*>(output_map);
        const auto* in = static_cast<const uint8_t*>(color_map);
        double sum = 0, count = 0; uint64_t bars = 0, differ = 0;
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x) {
                const size_t i = (size_t(y) * width + x) * 4;
                const bool bar = y < rect_y || y >= rect_y + rect_h;
                if (bar) bars += out[i] || out[i + 1] || out[i + 2];
                else differ += std::abs(int(out[i + 1]) - int(in[i + 1])) > 2;
                if (!bar && out[i] > 200 && out[i + 1] < 45) { sum += x; ++count; }
            }
        std::printf("FG: frame %d GPU %.3f ms; square centre %.1f (previous %u, half way %u, current %u), "
                    "red pixels %.0f of %u, non-black bar pixels %llu, pixels unlike current %llu\n",
                    k, double(stamps[1] - stamps[0]) * properties.limits.timestampPeriod / 1e6,
                    count ? sum / count : -1.0, left - Step + Square / 2, left - Step / 2 + Square / 2,
                    left + Square / 2, count, Square * Square, static_cast<unsigned long long>(bars),
                    static_cast<unsigned long long>(differ));
        if (dump && (k == 4 || k == 5)) {
            const auto write = [&](const char* name, const void* data) {
                std::ofstream file(std::string(dump) + "\\probe_" + name + std::to_string(k) + ".raw", std::ios::binary);
                file.write(static_cast<const char*>(data), std::streamsize(bytes));
            };
            write("color", color_map);
            write("generated", output_map);
        }
    }
    std::printf("FG: device-local memory use grew by %.1f MB (images about %.1f MB)\n",
                double(device_usage() - memory_before) / 1e6, double(bytes) * 2 / 1e6 + double(render_w) * render_h * 8 / 1e6);
    fg_destroy(context);
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 5 || std::wcscmp(argv[1], L"--run-gpu")) {
        std::fputs("Explicit opt-in: order_fg_probe --run-gpu PLUGIN_DLL WIDTH HEIGHT [DUMP_DIR]\n", stderr);
        return 2;
    }
    char dump[MAX_PATH]{};
    if (argc > 5) WideCharToMultiByte(CP_ACP, 0, argv[5], -1, dump, MAX_PATH, nullptr, nullptr);
    SetEnvironmentVariableW(L"ORDER1886_FG", L"1");
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        return run(argv[2], uint32_t(_wtoi(argv[3])), uint32_t(_wtoi(argv[4])), dump[0] ? dump : nullptr);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FG probe failed: %s\n", error.what());
        return 1;
    }
}
