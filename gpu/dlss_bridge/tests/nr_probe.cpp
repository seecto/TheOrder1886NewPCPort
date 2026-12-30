// Neural rendering on the real GPU without the game: prints the capability, and when it is
// available evaluates an image a few times and reports how much it changed, GPU time and memory.
// Opt-in: order_nr_probe --run-gpu PLUGIN_DLL WIDTH HEIGHT [INPUT_RGBA8 [OUTPUT_RGBA8]]
// with ORDER1886_NR_DIR set. Not part of CTest or the default build.
#include "../../shim/order1886_nr.h"
#include <windows.h>
#include <algorithm>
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

static int run(const wchar_t* plugin, uint32_t width, uint32_t height, const char* input, const char* output_path) {
    HMODULE vulkan = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!vulkan) throw std::runtime_error("No Vulkan loader");
    vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vulkan, "vkGetInstanceProcAddr"));
    HMODULE module = LoadLibraryExW(plugin, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module) throw std::runtime_error("Cannot load the plugin");
    const auto get_api = reinterpret_cast<OrderUpscaleGetApi>(GetProcAddress(module, "order1886_dlss_get_api"));
    const auto nr_create = reinterpret_cast<OrderNrCreate>(GetProcAddress(module, "order1886_nr_create"));
    const auto nr_dispatch = reinterpret_cast<OrderNrDispatch>(GetProcAddress(module, "order1886_nr_dispatch"));
    const auto nr_destroy = reinterpret_cast<OrderNrDestroy>(GetProcAddress(module, "order1886_nr_destroy"));
    OrderUpscaleProviderApi api{};
    if (!get_api || !nr_create || !nr_dispatch || !nr_destroy || get_api(ORDER1886_UPSCALE_ABI, &api) != ORDER_UPSCALE_OK)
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
    OrderNrCapability capability{};
    void* context{};
    const auto status = nr_create(&order, width, height, &capability, &context, error, sizeof(error));
    std::printf("NR: capability available=%d needs_updated_driver=%d feature_init_result=%#x latewarp_available=%d\n",
        capability.available, capability.needs_updated_driver, unsigned(capability.feature_init_result),
        capability.latewarp_available);
    if (status != ORDER_UPSCALE_OK) { std::printf("NR: create refused: %s\n", error); return 3; }

    constexpr auto transfer = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    auto color = image(width, height, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | transfer);
    auto result = image(width, height, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | transfer);
    auto depth = image(width, height, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | transfer);
    auto motion = image(width, height, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT | transfer);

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
    std::vector<uint8_t> original(bytes);
    if (input) {
        std::ifstream file(input, std::ios::binary);
        if (!file.read(reinterpret_cast<char*>(original.data()), std::streamsize(bytes)))
            throw std::runtime_error("Input is not WIDTH*HEIGHT*4 bytes");
    } else {
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x) {
                uint8_t* p = &original[(size_t(y) * width + x) * 4];
                p[0] = uint8_t(x * 255 / width); p[1] = uint8_t(y * 255 / height);
                p[2] = ((x / 32 + y / 32) & 1) ? 200 : 40; p[3] = 255;
            }
    }
    std::memcpy(pixels, original.data(), bytes);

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
    submit([&] {
        for (const auto* i : {&color, &result, &depth, &motion}) {
            VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, i->image, range};
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &barrier);
        }
        vkCmdCopyBufferToImage(command, buffer, color.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        const VkClearColorValue half{{0.5f, 0, 0, 0}}, zero{};
        vkCmdClearColorImage(command, depth.image, VK_IMAGE_LAYOUT_GENERAL, &half, 1, &range);
        vkCmdClearColorImage(command, motion.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
        vkCmdClearColorImage(command, result.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
    });
    OrderNrFrame frame{};
    frame.color = color; frame.output = result; frame.depth = depth; frame.motion = motion;
    frame.motion_scale_x = frame.motion_scale_y = 1.0f;
    frame.reset_history = 1;
    frame.tuning = {0, 1, 1.0f, 0.0f, -1.0f, 1};
    double last_ms = 0;
    for (int n = 0; n < 12; ++n) {
        OrderUpscaleStatus dispatched{};
        submit([&] {
            vkCmdResetQueryPool(command, queries, 0, 2);
            frame.command_buffer = command;
            vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 0);
            dispatched = nr_dispatch(context, &frame, error, sizeof(error));
            vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
        });
        if (dispatched != ORDER_UPSCALE_OK) { std::printf("NR: dispatch %d failed: %s\n", n, error); return 4; }
        uint64_t stamps[2]{};
        VK(vkGetQueryPoolResults(device, queries, 0, 2, sizeof(stamps), stamps, sizeof(uint64_t),
                                 VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
        last_ms = double(stamps[1] - stamps[0]) * properties.limits.timestampPeriod / 1e6;
        std::printf("NR: frame %d GPU %.3f ms%s\n", n, last_ms, n ? "" : " (with feature creation)");
        frame.reset_history = 0;
    }
    const uint64_t memory_after = device_usage();
    submit([&] { vkCmdCopyImageToBuffer(command, result.image, VK_IMAGE_LAYOUT_GENERAL, buffer, 1, &copy); });
    uint64_t sum = 0, changed = 0; unsigned peak = 0;
    for (VkDeviceSize i = 0; i < bytes; ++i) {
        if (i % 4 == 3) continue;
        const unsigned difference = unsigned(std::abs(int(pixels[i]) - int(original[i])));
        sum += difference; changed += difference > 1; peak = std::max(peak, difference);
    }
    const double channels = double(width) * height * 3;
    std::printf("NR: output vs input mean_abs=%.3f/255 changed=%.1f%% peak=%u\n", double(sum) / channels,
                100.0 * double(changed) / channels, peak);
    std::printf("NR: device-local memory use grew by %.1f MB (images about %.1f MB)\n",
                double(memory_after - memory_before) / 1e6, double(bytes) * 4 / 1e6);
    if (output_path) {
        std::ofstream file(output_path, std::ios::binary);
        file.write(reinterpret_cast<const char*>(pixels), std::streamsize(bytes));
    }
    nr_destroy(context);
    std::printf("NR: after destroy memory use is %.1f MB above the start\n",
                (double(device_usage()) - double(memory_before)) / 1e6);
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 5 || std::wcscmp(argv[1], L"--run-gpu")) {
        std::fputs("Explicit opt-in: order_nr_probe --run-gpu PLUGIN_DLL WIDTH HEIGHT [INPUT [OUTPUT]]\n", stderr);
        return 2;
    }
    char input[MAX_PATH]{}, output[MAX_PATH]{};
    if (argc > 5) WideCharToMultiByte(CP_ACP, 0, argv[5], -1, input, MAX_PATH, nullptr, nullptr);
    if (argc > 6) WideCharToMultiByte(CP_ACP, 0, argv[6], -1, output, MAX_PATH, nullptr, nullptr);
    try {
        return run(argv[2], uint32_t(_wtoi(argv[3])), uint32_t(_wtoi(argv[4])),
                   input[0] && std::strcmp(input, "-") ? input : nullptr, output[0] ? output : nullptr);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "NR probe failed: %s\n", error.what());
        return 1;
    }
}
