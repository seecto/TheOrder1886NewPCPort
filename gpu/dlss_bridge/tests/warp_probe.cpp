// Frame warp on the real GPU without the game: warps a picture of markers by a known turn of the
// camera and reports where the markers went, against where a pinhole camera puts them.
// Opt-in: order_warp_probe --run-gpu PLUGIN_DLL [WIDTH HEIGHT [DUMP_DIR]], with ORDER1886_NR_DIR
// set to the folder holding nvngx_latewarp.dll. Not part of CTest or the default build.
#include "../../shim/order1886_warp.h"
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
 X(vkGetDeviceProcAddr) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) \
 X(vkGetPhysicalDeviceFeatures2) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkCreateDevice) \
 X(vkGetDeviceQueue) X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) \
 X(vkAllocateMemory) X(vkBindBufferMemory) X(vkMapMemory) X(vkCreateImage) X(vkGetImageMemoryRequirements) \
 X(vkBindImageMemory) X(vkCreateImageView) X(vkCmdPipelineBarrier) X(vkCmdCopyBufferToImage) \
 X(vkCmdCopyImageToBuffer) X(vkCmdClearColorImage) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) \
 X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkResetCommandBuffer) \
 X(vkCreateQueryPool) X(vkCmdResetQueryPool) X(vkCmdWriteTimestamp) X(vkGetQueryPoolResults)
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

// A pinhole camera as The Order's constants describe it (the image's top is at ndc y +1), and the
// matrices the host builds from it (renderer_vulkan/vk_order_warp.cpp): row major, for row
// vectors.
struct Camera { float ndc_x, ndc_y, a, b; };
static void world_to_view(const float (&rows)[3][3], float (&out)[16]) {
    std::memset(out, 0, sizeof(out));
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) out[i * 4 + j] = rows[j][i];
    out[15] = 1.0f;
}
static void view_to_clip(const Camera& c, float (&out)[16]) {
    std::memset(out, 0, sizeof(out));
    const float sign = c.b / (0.5f - c.a) < 0.0f ? -1.0f : 1.0f;
    out[0] = sign / c.ndc_x; out[5] = sign / c.ndc_y;
    out[10] = sign * c.a; out[11] = sign; out[14] = sign * c.b;
}

static int run(const wchar_t* plugin, uint32_t width, uint32_t height, const std::wstring& dump) {
    HMODULE vulkan = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!vulkan) throw std::runtime_error("No Vulkan loader");
    vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vulkan, "vkGetInstanceProcAddr"));
    HMODULE module = LoadLibraryExW(plugin, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module) throw std::runtime_error("Cannot load the plugin");
    const auto get_api = reinterpret_cast<OrderUpscaleGetApi>(GetProcAddress(module, "order1886_dlss_get_api"));
    const auto warp_create = reinterpret_cast<OrderWarpCreate>(GetProcAddress(module, "order1886_warp_create"));
    const auto warp_dispatch = reinterpret_cast<OrderWarpDispatch>(GetProcAddress(module, "order1886_warp_dispatch"));
    const auto warp_destroy = reinterpret_cast<OrderWarpDestroy>(GetProcAddress(module, "order1886_warp_destroy"));
    OrderUpscaleProviderApi api{};
    if (!get_api || !warp_create || !warp_dispatch || !warp_destroy || get_api(ORDER1886_UPSCALE_ABI, &api) != ORDER_UPSCALE_OK)
        throw std::runtime_error("Plugin exports missing");
    char error[256]{};
    uint32_t count = 0; const char* const* names = nullptr;
    if (api.required_instance_extensions(&count, &names, error, sizeof(error)) != ORDER_UPSCALE_OK)
        throw std::runtime_error(error);
    std::vector<const char*> instance_extensions(names, names + count);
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
    OrderWarpCapability capability{};
    void* context{};
    const auto status = warp_create(&order, width, height, &capability, &context, error, sizeof(error));
    std::printf("Warp: capability available=%d needs_updated_driver=%d feature_init_result=%#x\n",
        capability.available, capability.needs_updated_driver, unsigned(capability.feature_init_result));
    if (status != ORDER_UPSCALE_OK) { std::printf("Warp: create refused: %s\n", error); return 3; }


    constexpr auto transfer = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    constexpr auto storage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | transfer;
    auto hudless = image(width, height, VK_FORMAT_R8G8B8A8_UNORM, storage);
    auto result = image(width, height, VK_FORMAT_R8G8B8A8_UNORM, storage);
    auto depth = image(width * 3 / 4, height * 3 / 4, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | transfer);

    const VkDeviceSize bytes = VkDeviceSize(width) * height * 4;
    VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = bytes; buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buffer{}; VK(vkCreateBuffer(device, &buffer_info, nullptr, &buffer));
    VkMemoryRequirements requirements{}; vkGetBufferMemoryRequirements(device, buffer, &requirements);
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, requirements.size,
        memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    VkDeviceMemory memory{}; VK(vkAllocateMemory(device, &allocate, nullptr, &memory));
    VK(vkBindBufferMemory(device, buffer, memory, 0));
    void* mapped{}; VK(vkMapMemory(device, memory, 0, bytes, 0, &mapped));
    auto* pixels = static_cast<uint8_t*>(mapped);

    // Nine white squares on grey.
    struct Point { double x, y; };
    std::vector<Point> markers;
    for (int row = 0; row < 3; ++row)
        for (int column = 0; column < 3; ++column)
            markers.push_back({width * (0.2 + 0.3 * column), height * (0.2 + 0.3 * row)});
    std::vector<uint8_t> original(bytes, 0);
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            uint8_t* p = &original[(size_t(y) * width + x) * 4];
            uint8_t value = 60;
            for (const auto& m : markers)
                if (std::abs(x + 0.5 - m.x) <= 8 && std::abs(y + 0.5 - m.y) <= 8) value = 250;
            p[0] = p[1] = p[2] = value; p[3] = 255;
        }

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
    const VkBufferImageCopy copy{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {width, height, 1}};
    std::memcpy(pixels, original.data(), bytes);
    submit([&] {
        for (const auto* i : {&hudless, &result, &depth}) {
            VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, i->image, range};
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &barrier);
        }
        vkCmdCopyBufferToImage(command, buffer, hudless.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        const VkClearColorValue half{{0.5f, 0, 0, 0}};
        vkCmdClearColorImage(command, depth.image, VK_IMAGE_LAYOUT_GENERAL, &half, 1, &range);
    });

    // Near 0.1, far 1000, 60 degrees across.
    const float near_plane = 0.1f, far_plane = 1000.0f;
    const float tan_x = std::tan(0.5235987756f), tan_y = tan_x * float(height) / float(width);
    const Camera camera{tan_x, tan_y, far_plane / (far_plane - near_plane),
                        -far_plane * near_plane / (far_plane - near_plane)};
    const double focal = 0.5 * width / tan_x;

    struct Turn { const char* name; float yaw, pitch; };
    uint32_t frame_id = 0;
    for (const Turn turn : {Turn{"none", 0.0f, 0.0f}, Turn{"right 1 deg", 1.0f, 0.0f},
                            Turn{"up 1 deg", 0.0f, 1.0f}, Turn{"right 3 deg", 3.0f, 0.0f},
                            Turn{"up 3 deg", 0.0f, 3.0f}, Turn{"right 1.9 deg", 1.9f, 0.0f},
                            Turn{"left 1 up 1 deg", -1.0f, 1.0f}}) {
        const float yaw = turn.yaw * 0.01745329252f, pitch = turn.pitch * 0.01745329252f;
        const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
        // Rows: the view's right, up and forward axes in the world.
        const float drawn[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
        const float shown[3][3] = {{cy, 0, -sy}, {-sp * sy, cp, -sp * cy}, {cp * sy, sp, cp * cy}};
        OrderWarpFrame frame{};
        frame.hudless = hudless; frame.output = result; frame.depth = depth;
        frame.frame_id = ++frame_id;
        world_to_view(shown, frame.world_to_view);
        view_to_clip(camera, frame.view_to_clip);
        world_to_view(drawn, frame.prev_world_to_view);
        view_to_clip(camera, frame.prev_view_to_clip);
        OrderUpscaleStatus dispatched{};
        for (int n = 0; n < 3 && !(n && dispatched != ORDER_UPSCALE_OK); ++n) {
            submit([&] {
                const VkClearColorValue magenta{{1.0f, 0.0f, 1.0f, 1.0f}};
                vkCmdClearColorImage(command, result.image, VK_IMAGE_LAYOUT_GENERAL, &magenta, 1, &range);
                vkCmdResetQueryPool(command, queries, 0, 2);
                frame.command_buffer = command;
                vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 0);
                dispatched = warp_dispatch(context, &frame, error, sizeof(error));
                vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
            });
        }
        if (dispatched != ORDER_UPSCALE_OK) { std::printf("Warp: %s: dispatch failed: %s\n", turn.name, error); return 4; }
        uint64_t stamps[2]{};
        VK(vkGetQueryPoolResults(device, queries, 0, 2, sizeof(stamps), stamps, sizeof(uint64_t),
                                 VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
        const double ms = double(stamps[1] - stamps[0]) * properties.limits.timestampPeriod / 1e6;
        submit([&] { vkCmdCopyImageToBuffer(command, result.image, VK_IMAGE_LAYOUT_GENERAL, buffer, 1, &copy); });

        if (!dump.empty()) {
            std::ofstream file(dump + L"\\warp-" + std::to_wstring(frame_id) + L".rgba", std::ios::binary);
            file.write(reinterpret_cast<const char*>(pixels), std::streamsize(bytes));
        }

        std::printf("Warp: %s: GPU %.3f ms\n", turn.name, ms);
        for (size_t index = 0; index < markers.size(); index += 4) {
            const Point m = markers[index];
            // Where a pinhole camera turned that way sees the marker's direction.
            const double nx = (m.x - 0.5 * width) / focal, ny = (0.5 * height - m.y) / focal;
            const double wx = nx, wy = ny, wz = 1.0;
            const double vx = shown[0][0] * wx + shown[0][1] * wy + shown[0][2] * wz;
            const double vy = shown[1][0] * wx + shown[1][1] * wy + shown[1][2] * wz;
            const double vz = shown[2][0] * wx + shown[2][1] * wy + shown[2][2] * wz;
            const double ex = 0.5 * width + focal * vx / vz, ey = 0.5 * height - focal * vy / vz;
            double sum = 0, sx = 0, sy_ = 0;
            for (int y = int(ey) - 40; y <= int(ey) + 40; ++y)
                for (int x = int(ex) - 40; x <= int(ex) + 40; ++x) {
                    if (x < 0 || y < 0 || x >= int(width) || y >= int(height)) continue;
                    const double weight = std::max(0, int(pixels[(size_t(y) * width + x) * 4 + 1]) - 150);
                    sum += weight; sx += weight * (x + 0.5); sy_ += weight * (y + 0.5);
                }
            if (sum > 0)
                std::printf("Warp:   marker %zu from (%.0f,%.0f): at (%.1f,%.1f), pinhole (%.1f,%.1f)\n",
                            index, m.x, m.y, sx / sum, sy_ / sum, ex, ey);
            else
                std::printf("Warp:   marker %zu from (%.0f,%.0f): not found near pinhole (%.1f,%.1f)\n",
                            index, m.x, m.y, ex, ey);
        }
    }
    warp_destroy(context);
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 3 || std::wcscmp(argv[1], L"--run-gpu")) {
        std::fputs("Explicit opt-in: order_warp_probe --run-gpu PLUGIN_DLL [WIDTH HEIGHT [DUMP_DIR]]\n", stderr);
        return 2;
    }
    try {
        return run(argv[2], argc > 4 ? uint32_t(_wtoi(argv[3])) : 1920u, argc > 4 ? uint32_t(_wtoi(argv[4])) : 800u,
                   argc > 5 ? argv[5] : L"");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Warp probe failed: %s\n", error.what());
        return 1;
    }
}
