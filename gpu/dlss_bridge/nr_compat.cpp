#include "nr_compat.h"
#include "nr_runtimes.h"
#include <cstdio>
#include <cwchar>

namespace order_compat {
namespace {

// The application number passed to the library's init; no NGX core sees it.
constexpr unsigned long long ApplicationId = 0x24480451;

struct {
    VkDevice device{};
    unsigned users{};
    HANDLE file{INVALID_HANDLE_VALUE}; ///< held so that the checked file cannot be replaced
    HMODULE helper{};
    OrderNvngxClose close{};
    OrderNvngxApi api{};
    NVSDK_NGX_Parameter* parameters{};
} Session;

std::wstring Environment(const wchar_t* name) {
    wchar_t value[MAX_PATH]{};
    const DWORD length = GetEnvironmentVariableW(name, value, MAX_PATH);
    return length && length < MAX_PATH ? std::wstring(value, length) : std::wstring{};
}

// Read once, as the signed folder is.
struct Folder {
    std::wstring library;
    const char* problem = nullptr;
    Folder() {
        const std::wstring folder = Environment(L"ORDER1886_NR_COMPAT_DIR");
        const bool absolute = folder.size() > 2 && folder[1] == L':';
        if (absolute) library = folder + L"\\nvngx_dlssnr.dll";
        const auto hash = absolute ? order_ngx::FileHash(library) : std::string{};
        problem = order_nr::CommunityFileProblem(hash, Pin);
    }
};
const Folder& Compat() {
    static const Folder folder;
    return folder;
}

// Everything but the session's library and NGX objects.
void Unload() noexcept {
    // The library was given this map: it goes after the shutdown and before the library does.
    if (Session.parameters) NVSDK_NGX_VULKAN_DestroyParameters(Session.parameters);
    if (Session.close) Session.close();
    if (Session.helper) FreeLibrary(Session.helper);
    if (Session.file != INVALID_HANDLE_VALUE) CloseHandle(Session.file);
    Session = {};
}

} // namespace

const char* Pin = order_nr::CommunityHash;

bool Requested() noexcept {
    wchar_t value[2]{};
    return GetEnvironmentVariableW(L"ORDER1886_NR_COMPAT_DIR", value, 2) != 0;
}

order_hw::Gpu Identify(const VkPhysicalDeviceProperties& properties) {
    order_hw::Gpu gpu;
    gpu.vendor = properties.vendorID;
    gpu.device = properties.deviceID;
    gpu.name = properties.deviceName;
    if (gpu.vendor != order_hw::Nvidia) return gpu;
    gpu.driver_major = properties.driverVersion >> 22; // NVIDIA's own packing
    gpu.driver_minor = (properties.driverVersion >> 14) & 0xff;
    for (const auto& card : order_hw::Gpus())
        if (card.device == gpu.device) gpu.architecture = card.architecture;
    return gpu;
}

order_hw::NrChoice Choose(const VkPhysicalDeviceProperties& properties) {
    const bool force = Environment(L"ORDER1886_NR_COMPAT_FORCE") == L"1";
    return order_hw::ChooseNr(Identify(properties), Compat().problem,
                              order_ngx::NrDirectory() != nullptr, force);
}

NVSDK_NGX_Result Open(const OrderUpscaleDevice& device, std::string& message) {
    if (Session.users) {
        if (device.device != Session.device) {
            message = "openNR is initialised for another Vulkan device";
            return NVSDK_NGX_Result_FAIL_InvalidParameter;
        }
        ++Session.users;
        return NVSDK_NGX_Result_Success;
    }
    const auto fail = [&](NVSDK_NGX_Result result, const std::string& why) {
        message = why;
        Unload();
        return result;
    };
    const std::wstring& library = Compat().library;
    Session.file = CreateFileW(library.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0,
                               nullptr);
    if (Session.file == INVALID_HANDLE_VALUE || order_ngx::FileHash(library) != Pin)
        return fail(NVSDK_NGX_Result_FAIL_FeatureNotFound,
                    "nvngx_dlssnr.dll in ORDER1886_NR_COMPAT_DIR changed since it was checked");
    wchar_t plugin[MAX_PATH]{}, data[MAX_PATH]{};
    if (!order_ngx::PluginDirectory(plugin))
        return fail(NVSDK_NGX_Result_FAIL_PlatformError, "cannot resolve the plugin folder for openNR");
    const std::wstring helper = std::wstring(plugin) + L"\\order1886_nvngx.dll";
    // The library reads its caller's path into MAX_PATH characters.
    if (helper.size() >= MAX_PATH)
        return fail(NVSDK_NGX_Result_FAIL_PlatformError, "the game folder's path is too long for openNR");
    Session.helper = LoadLibraryExW(helper.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    OrderNvngxOpen open{};
    if (Session.helper) {
        open = reinterpret_cast<OrderNvngxOpen>(
            reinterpret_cast<void*>(GetProcAddress(Session.helper, "order1886_nvngx_open")));
        Session.close = reinterpret_cast<OrderNvngxClose>(
            reinterpret_cast<void*>(GetProcAddress(Session.helper, "order1886_nvngx_close")));
    }
    if (!open || !Session.close)
        return fail(NVSDK_NGX_Result_FAIL_FeatureNotFound,
                    "order1886_nvngx.dll is missing from the release or is not ours");
    if (const DWORD error = open(library.c_str(), &Session.api)) {
        char text[80];
        std::snprintf(text, sizeof(text), "openNR could not be loaded (Windows error %lu)", error);
        return fail(NVSDK_NGX_Result_FAIL_FeatureNotFound, text);
    }
    const DWORD length = GetTempPathW(MAX_PATH, data);
    if (!length || length >= MAX_PATH)
        return fail(NVSDK_NGX_Result_FAIL_PlatformError, "no temporary folder for openNR");
    // A map of its own, kept until after the shutdown.
    auto result = NVSDK_NGX_VULKAN_GetCapabilityParameters(&Session.parameters);
    if (NVSDK_NGX_FAILED(result)) return fail(result, "NGX parameters for openNR");
    result = Session.api.init(ApplicationId, data, device.instance, device.physical_device,
                              device.device, device.get_instance_proc_addr,
                              device.get_device_proc_addr, NVSDK_NGX_Version_API, Session.parameters);
    if (NVSDK_NGX_FAILED(result)) {
        char text[64];
        std::snprintf(text, sizeof(text), "openNR initialisation failed (NGX 0x%08x)", unsigned(result));
        return fail(result, text);
    }
    Session.device = device.device;
    Session.users = 1;
    std::printf("NR: community-opennr runtime loaded: modified, unsigned community copy of NVIDIA's "
                "library from ORDER1886_NR_COMPAT_DIR, not supported by NVIDIA\n");
    std::fflush(stdout);
    return result;
}

const OrderNvngxApi& Api() noexcept { return Session.api; }

void Close() noexcept {
    if (!Session.users || --Session.users) return;
    Session.api.shutdown(Session.device);
    Unload();
}

} // namespace order_compat
