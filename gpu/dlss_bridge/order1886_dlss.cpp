#include "validation.h"
#include "init_timing.h"
#include "ngx_session.h"
#include "nr_runtimes.h"
#include "nr_compat.h"
#include "int8.h"
#include "dlss_module.h"
#include "mfg.h"
#include <bcrypt.h>
#include <array>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <new>
#include <utility>

namespace order_ngx {
bool PluginDirectory(wchar_t (&path)[MAX_PATH]) noexcept {
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&PluginDirectory), &module)) return false;
    const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
    if (!length || length >= MAX_PATH) return false;
    auto* separator = wcsrchr(path, L'\\');
    if (!separator) return false;
    *separator = 0;
    return true;
}

std::string FileHash(const std::wstring& path) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    BCRYPT_ALG_HANDLE algorithm{};
    BCRYPT_HASH_HANDLE hash{};
    std::string text;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
        BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0) {
        std::vector<unsigned char> buffer(1u << 20);
        DWORD read{};
        bool okay = true;
        while (okay) {
            okay = ReadFile(file, buffer.data(), DWORD(buffer.size()), &read, nullptr) != 0;
            if (!okay || !read) break;
            okay = BCryptHashData(hash, buffer.data(), read, 0) >= 0;
        }
        unsigned char digest[32]{};
        if (okay && BCryptFinishHash(hash, digest, sizeof(digest), 0) >= 0) {
            char byte[3];
            for (const auto value : digest) {
                std::snprintf(byte, sizeof(byte), "%02x", value);
                text += byte;
            }
        }
    }
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    CloseHandle(file);
    return text;
}

} // namespace order_ngx

namespace {
using order_ngx::FileHash;
using order_ngx::PluginDirectory;
constexpr char ProjectId[] = "8cbe68e3-9aa9-414c-aa9e-a0a045df1886";

// The value of an optional folder variable; empty when unset.
std::wstring Variable(const wchar_t* name) {
    wchar_t value[MAX_PATH]{};
    const DWORD length = GetEnvironmentVariableW(name, value, MAX_PATH);
    return length && length < MAX_PATH ? std::wstring(value, length) : std::wstring{};
}
bool Absolute(const std::wstring& folder) noexcept { return folder.size() > 2 && folder[1] == L':'; }

// ORDER1886_DLSS_DIR replaces the plugin's folder as the place of nvngx_dlss.dll and
// nvngx_dlssg.dll. Empty, so the plugin's folder, when unset or not an existing folder.
const std::wstring& DlssFolder() {
    static const std::wstring folder = [] {
        std::wstring value = Variable(L"ORDER1886_DLSS_DIR");
        if (value.empty()) return value;
        const DWORD attributes = Absolute(value) ? GetFileAttributesW(value.c_str()) : INVALID_FILE_ATTRIBUTES;
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
            std::printf("ORDER1886_DLSS_DIR is not an existing absolute folder; using the plugin's\n");
            value.clear();
        }
        return value;
    }();
    return folder;
}
// ORDER1886_WARP_DIR names the folder of nvngx_latewarp.dll in place of ORDER1886_NR_DIR.
const std::wstring& WarpFolder() {
    static const std::wstring folder = Variable(L"ORDER1886_WARP_DIR");
    return folder;
}

struct NrFolder {
    std::wstring path;
    const char* problem = nullptr;
    NrFolder() {
        wchar_t value[MAX_PATH]{};
        const DWORD length = GetEnvironmentVariableW(L"ORDER1886_NR_DIR", value, MAX_PATH);
        if (!length || length >= MAX_PATH) {
            problem = "ORDER1886_NR_DIR is not set";
            return;
        }
        std::wstring folder = value;
        const bool absolute = Absolute(folder);
        const auto hash = absolute ? FileHash(folder + L"\\nvngx_dlssnr.dll") : std::string{};
        // Only the signed files of nr_runtimes.h reach NGX.
        problem = order_nr::FileProblem(hash);
        if (problem) return;
        path = std::move(folder);
    }
};
const NrFolder& Folder() noexcept {
    static const NrFolder folder;
    return folder;
}

// The one Latewarp DLL this title was tested with.
constexpr char LatewarpRuntimeHash[] = "4cd075c1602458f731480db39c8c84965fb15c36e77c5ecc3304a6c199a893d2";
const char* CheckLatewarp() {
    const bool own = !WarpFolder().empty();
    if (!own && Folder().path.empty()) return Folder().problem;
    const std::wstring& folder = own ? WarpFolder() : Folder().path;
    const auto hash = Absolute(folder) ? FileHash(folder + L"\\nvngx_latewarp.dll") : std::string{};
    if (hash.empty())
        return own ? "no readable nvngx_latewarp.dll in ORDER1886_WARP_DIR"
                   : "no readable nvngx_latewarp.dll in ORDER1886_NR_DIR";
    if (hash == LatewarpRuntimeHash) return nullptr;
    return own ? "nvngx_latewarp.dll in ORDER1886_WARP_DIR is not the tested file"
               : "nvngx_latewarp.dll in ORDER1886_NR_DIR is not the tested file";
}

struct {
    VkDevice device{};
    unsigned users{};
} Session;
} // namespace

namespace order_ngx {
std::mutex Mutex;
PFN_vkGetInstanceProcAddr Loader{};

const wchar_t* NrDirectory() noexcept {
    try {
        return Folder().path.empty() ? nullptr : Folder().path.c_str();
    } catch (...) {
        return nullptr;
    }
}
const char* NrDirectoryProblem() noexcept {
    try {
        return Folder().problem ? Folder().problem : "";
    } catch (...) {
        return "ORDER1886_NR_DIR could not be checked";
    }
}
const char* LatewarpProblem() noexcept {
    try {
        static const char* const problem = CheckLatewarp();
        return problem;
    } catch (...) {
        return "nvngx_latewarp.dll could not be checked";
    }
}
unsigned SearchPaths(const wchar_t* (&paths)[3], wchar_t (&plugin)[MAX_PATH]) noexcept {
    if (!PluginDirectory(plugin)) return 0;
    unsigned count = 0;
    try {
        paths[count++] = DlssFolder().empty() ? plugin : DlssFolder().c_str();
        // Before ORDER1886_NR_DIR, so that NGX finds the named file first.
        if (!WarpFolder().empty() && !LatewarpProblem()) paths[count++] = WarpFolder().c_str();
    } catch (...) {
        return 0;
    }
    if (NrDirectory()) paths[count++] = NrDirectory();
    return count;
}

NVSDK_NGX_Result Acquire(const OrderUpscaleDevice& device) noexcept {
    if (Session.users) {
        if (device.device != Session.device) return NVSDK_NGX_Result_FAIL_InvalidParameter;
        ++Session.users;
        return NVSDK_NGX_Result_Success;
    }
    wchar_t directory[MAX_PATH]{}, data[MAX_PATH]{};
    const wchar_t* paths[3]{};
    const DWORD temp_length = GetTempPathW(MAX_PATH, data);
    const unsigned count = SearchPaths(paths, directory);
    if (!count || !temp_length || temp_length >= MAX_PATH) return NVSDK_NGX_Result_FAIL_PlatformError;
    NVSDK_NGX_FeatureCommonInfo common{};
    common.PathListInfo = {paths, count};
    // ORDER1886_NGX_LOG=1 prints NGX's own messages, which name a rejected parameter.
    if (GetEnvironmentVariableW(L"ORDER1886_NGX_LOG", nullptr, 0)) {
        common.LoggingInfo.LoggingCallback = [](const char* message, NVSDK_NGX_Logging_Level,
                                                NVSDK_NGX_Feature) {
            std::printf("NGX: %s", message);
            std::fflush(stdout);
        };
        common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_VERBOSE;
    }
    const auto begin = order_dlss::QpcNs();
    const auto result = NVSDK_NGX_VULKAN_Init_with_ProjectID(ProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1",
        data, device.instance, device.physical_device, device.device,
        device.get_instance_proc_addr, device.get_device_proc_addr, &common);
    order_dlss::InitTiming("ngx_init", begin, unsigned(result));
    if (NVSDK_NGX_SUCCEED(result)) Session = {device.device, 1};
    return result;
}

void Release() noexcept {
    if (Session.users && --Session.users == 0) NVSDK_NGX_VULKAN_Shutdown1(Session.device);
}

NVSDK_NGX_Result Requirements(VkInstance instance, VkPhysicalDevice physical,
                              NVSDK_NGX_Feature feature,
                              NVSDK_NGX_FeatureRequirement& requirement) noexcept {
    wchar_t directory[MAX_PATH]{};
    const wchar_t* paths[3]{};
    const unsigned count = SearchPaths(paths, directory);
    if (!count) return NVSDK_NGX_Result_FAIL_PlatformError;
    NVSDK_NGX_FeatureCommonInfo common{};
    common.PathListInfo = {paths, count};
    NVSDK_NGX_FeatureDiscoveryInfo info{};
    info.SDKVersion = NVSDK_NGX_Version_API;
    info.FeatureID = feature;
    info.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
    info.Identifier.v.ProjectDesc = {ProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1"};
    info.ApplicationDataPath = L".";
    info.FeatureInfo = &common;
    return NVSDK_NGX_VULKAN_GetFeatureRequirements(instance, physical, &info, &requirement);
}
} // namespace order_ngx

namespace {
using order_ngx::Mutex;
struct Context {
    OrderUpscaleDevice device{};
    OrderUpscaleConfig config{};
    NVSDK_NGX_Parameter* parameters{};
    NVSDK_NGX_Handle* feature{};
    PFN_vkCmdPipelineBarrier barrier{};
    bool initialized{};
    bool first_frame{true};
    bool failed_recording{};
};
Context* Active{};
std::array<const char*, 64> InstanceNames{}, DeviceNames{};
std::array<VkExtensionProperties, 64> InstanceProperties{}, DeviceProperties{};

OrderUpscaleStatus Error(OrderUpscaleStatus status, char* error, size_t size,
                         const char* message) noexcept {
    order_dlss::Fail(error, size, message);
    return status;
}
// The line order1886.py looks for. With the INT8 package loaded a DLSS that will not start would not
// start on any later run either, so the next one leaves the package out. There is no retry here:
// the package's hooks cannot be taken out of this process, so it would not be plain DLSS.
void ReportInt8Failure(NVSDK_NGX_Result result) noexcept {
    // A package that declined the card still has its hooks in the process.
    if (!order_int8::Loaded()) return;
    std::printf("DLSS INT8: DLSS failed with NGX 0x%08x\n", unsigned(result));
    std::fflush(stdout);
}
// `starting` is false for a frame after DLSS has already evaluated one.
OrderUpscaleStatus NgxError(const char* operation, NVSDK_NGX_Result result,
                            char* error, size_t size, bool starting = true) noexcept {
    if (starting) ReportInt8Failure(result);
    if (error && size) std::snprintf(error, size, "%s failed (NGX 0x%08x)", operation, unsigned(result));
    return ORDER_UPSCALE_BACKEND_ERROR;
}

// ORDER1886_DLSS_PRESET=J|K|L|M compares the SDK's supported models; K is the default, and
// "auto" leaves the choice to NGX.
unsigned Preset() noexcept {
    // The INT8 package's mode names its own preset.
    if (const unsigned int8 = order_int8::Preset()) return int8;
    const char* text = std::getenv("ORDER1886_DLSS_PRESET");
    if (text && !std::strcmp(text, "auto")) return NVSDK_NGX_DLSS_Hint_Render_Preset_Default;
    switch (text && text[0] && !text[1] ? text[0] : 'K') {
    case 'J': return NVSDK_NGX_DLSS_Hint_Render_Preset_J;
    case 'L': return NVSDK_NGX_DLSS_Hint_Render_Preset_L;
    case 'M': return NVSDK_NGX_DLSS_Hint_Render_Preset_M;
    default: return NVSDK_NGX_DLSS_Hint_Render_Preset_K;
    }
}
// "auto" or the preset's letter. Valid until the next call; Mutex or the single caller of get_api.
const char* PresetName() noexcept {
    static char letter[2];
    const unsigned preset = Preset();
    if (preset == NVSDK_NGX_DLSS_Hint_Render_Preset_Default) return "auto";
    letter[0] = char('A' + preset - 1);
    return letter;
}
const char* Version() noexcept {
    static char text[32];
    std::snprintf(text, sizeof(text), "310.9.16 / preset %s", PresetName());
    return text;
}

NVSDK_NGX_FeatureDiscoveryInfo Discovery(const NVSDK_NGX_FeatureCommonInfo* common) noexcept {
    NVSDK_NGX_FeatureDiscoveryInfo info{};
    info.SDKVersion = NVSDK_NGX_Version_API;
    info.FeatureID = NVSDK_NGX_Feature_SuperSampling;
    info.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
    info.Identifier.v.ProjectDesc = {ProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1"};
    info.ApplicationDataPath = L".";
    info.FeatureInfo = common;
    return info;
}

PFN_vkGetInstanceProcAddr InstanceLoader() noexcept {
    auto get = order_ngx::Loader;
    if (!get)
        if (const HMODULE loader = GetModuleHandleW(L"vulkan-1.dll"))
            get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                reinterpret_cast<void*>(GetProcAddress(loader, "vkGetInstanceProcAddr")));
    return get;
}

// What the openNR library asks of the device (its own GetFeatureDeviceExtensionRequirements list;
// the NGX core cannot ask it, because it does not load an unsigned file).
VkExtensionProperties CommunityExtensions[] = {{"VK_NVX_binary_import", 1},
                                               {"VK_NVX_image_view_handle", 2},
                                               {"VK_KHR_push_descriptor", 2},
                                               {"VK_KHR_buffer_device_address", 1}};

// Whether neural rendering takes the openNR route on `physical`; says once why not.
bool CommunityRoute(VkInstance instance, VkPhysicalDevice physical, bool log) {
    const auto get = InstanceLoader();
    const auto properties_of = get ? reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
        get(instance, "vkGetPhysicalDeviceProperties")) : nullptr;
    if (!properties_of) return false;
    VkPhysicalDeviceProperties properties{};
    properties_of(physical, &properties);
    const auto choice = order_compat::Choose(properties);
    if (log) {
        const auto gpu = order_compat::Identify(properties);
        std::printf("NGX neural rendering: %s (GPU architecture 0x%x, driver %u.%02u)%s%s\n",
                    choice.route == order_hw::NrRoute::Community ? "community openNR route"
                    : choice.route == order_hw::NrRoute::Signed ? "NVIDIA's signed runtime route"
                                                               : "no route",
                    gpu.architecture, gpu.driver_major, gpu.driver_minor, choice.reason ? ": " : "",
                    choice.reason ? choice.reason : "");
    }
    return choice.route == order_hw::NrRoute::Community;
}

// The extensions `physical` offers (null: the instance's); empty when they cannot be listed.
std::vector<VkExtensionProperties> Offered(VkInstance instance, VkPhysicalDevice physical) {
    const auto get = InstanceLoader();
    if (!get) return {};
    const auto device = physical ? reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        get(instance, "vkEnumerateDeviceExtensionProperties")) : nullptr;
    const auto global = physical ? nullptr : reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        get(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
    const auto list = [&](uint32_t* count, VkExtensionProperties* properties) {
        return device ? device(physical, nullptr, count, properties) : global(nullptr, count, properties);
    };
    uint32_t count{};
    if ((!device && !global) || list(&count, nullptr) != VK_SUCCESS || !count) return {};
    std::vector<VkExtensionProperties> offered(count);
    if (list(&count, offered.data()) != VK_SUCCESS) return {};
    offered.resize(count);
    return offered;
}

// DLSS-G's extensions are wanted when it can run: ORDER1886_FG is set, and it is not left at 0
// with nothing that could switch it on during play (the launcher's live settings or the menu),
// and another provider was not chosen.
bool GenerationWanted() noexcept {
    wchar_t value[4]{}, provider[4]{};
    if (GetEnvironmentVariableW(L"ORDER1886_FG_PROVIDER", provider, 4) == 3 && !wcscmp(provider, L"fsr"))
        return false;
    if (!GetEnvironmentVariableW(L"ORDER1886_FG", nullptr, 0)) return false;
    const DWORD length = GetEnvironmentVariableW(L"ORDER1886_FG", value, 4);
    if (length != 1 || value[0] != L'0') return true;
    wchar_t menu[4]{};
    return GetEnvironmentVariableW(L"ORDER1886_LIVE_SETTINGS", nullptr, 0) != 0 ||
           (GetEnvironmentVariableW(L"ORDER1886_SETTINGS_MENU", menu, 4) == 1 && menu[0] == L'1');
}

const char* FeatureName(NVSDK_NGX_Feature feature) noexcept {
    return feature == NVSDK_NGX_Feature_SuperSampling ? "super resolution"
           : feature == NVSDK_NGX_Feature_Reserved18  ? "neural rendering"
                                                      : "frame generation";
}

OrderUpscaleStatus Extensions(VkInstance instance, VkPhysicalDevice physical,
                              bool device, uint32_t* count, const char* const** names,
                              char* error, size_t size) noexcept {
    if (count) *count = 0;
    if (names) *names = nullptr;
    if (!count || !names || (device && (!instance || !physical)))
        return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Missing DLSS extension query arguments");
    try {
        std::lock_guard<std::mutex> guard(Mutex);
        // Before the first NGX call of the process: the package hooks NGX.
        order_int8::Load();
        order_mfg::Load();
        wchar_t directory[MAX_PATH]{};
        const wchar_t* paths[3]{};
        const unsigned path_count = order_ngx::SearchPaths(paths, directory);
        if (!path_count)
            return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Cannot resolve DLSS plugin directory");
        NVSDK_NGX_FeatureCommonInfo common{};
        common.PathListInfo = {paths, path_count};
        auto info = Discovery(&common);
        auto& copied = device ? DeviceProperties : InstanceProperties;
        auto& pointers = device ? DeviceNames : InstanceNames;
        uint32_t total{};
        // Super Resolution, then what neural rendering adds to it when its folder is there, and
        // what frame generation adds when it can run. An optional feature that this GPU or driver
        // does not support is left out, so that it cannot take Super Resolution with it.
        const bool generation = GenerationWanted();
        static bool logged[2];
        const bool log = !logged[device];
        logged[device] = true;
        const char* const kind = device ? "device" : "instance";
        std::vector<VkExtensionProperties> offered;
        const bool community = device && order_compat::Requested() &&
                               CommunityRoute(instance, physical, log);
        for (const auto feature : {NVSDK_NGX_Feature_SuperSampling, NVSDK_NGX_Feature_Reserved18,
                                   NVSDK_NGX_Feature_FrameGeneration}) {
            const bool optional = feature != NVSDK_NGX_Feature_SuperSampling;
            const bool own_list = community && feature == NVSDK_NGX_Feature_Reserved18;
            if (feature == NVSDK_NGX_Feature_Reserved18 && !own_list && !order_ngx::NrDirectory()) continue;
            if (feature == NVSDK_NGX_Feature_FrameGeneration && !generation) continue;
            info.FeatureID = feature;
            if (device && optional && !own_list) {
                // Only a clear "unsupported" leaves it out; any other answer keeps it.
                NVSDK_NGX_FeatureRequirement requirement{};
                const auto verdict = order_ngx::Requirements(instance, physical, feature, requirement);
                const unsigned support = unsigned(requirement.FeatureSupported);
                const bool unsupported = NVSDK_NGX_SUCCEED(verdict) &&
                    (support & (NVSDK_NGX_FeatureSupportResult_AdapterUnsupported |
                                NVSDK_NGX_FeatureSupportResult_DriverVersionUnsupported));
                if (log)
                    std::printf("NGX %s: requirement result 0x%x, support 0x%x, minimum GPU "
                                "architecture 0x%x: %s\n", FeatureName(feature), unsigned(verdict), support,
                                requirement.MinHWArchitecture,
                                unsupported ? "unsupported, its extensions are not requested" : "kept");
                if (unsupported) continue;
            }
            VkExtensionProperties* properties{};
            uint32_t wanted{};
            NVSDK_NGX_Result result = NVSDK_NGX_Result_Success;
            if (own_list) {
                properties = CommunityExtensions;
                wanted = uint32_t(sizeof(CommunityExtensions) / sizeof(CommunityExtensions[0]));
                // A device may not enable both forms of buffer device address: when an earlier
                // feature asked for the EXT one, the KHR one, last in the list, is left out.
                for (uint32_t n = 0; n < total; ++n)
                    if (!std::strcmp(copied[n].extensionName, "VK_EXT_buffer_device_address")) --wanted;
            } else {
                result = device
                    ? NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(instance, physical, &info, &wanted, &properties)
                    : NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(&info, &wanted, &properties);
            }
            if (NVSDK_NGX_FAILED(result)) {
                if (optional) continue;
                return NgxError("DLSS extension query", result, error, size);
            }
            if (wanted && !properties)
                return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Invalid NGX extension list");
            if (optional && wanted) {
                if (offered.empty()) offered = Offered(instance, device ? physical : VK_NULL_HANDLE);
                const char* missing = nullptr;
                for (uint32_t n = 0; n < wanted && !offered.empty() && !missing; ++n) {
                    bool found = false;
                    for (const auto& extension : offered)
                        found = found || !std::strncmp(extension.extensionName, properties[n].extensionName,
                                                       VK_MAX_EXTENSION_NAME_SIZE);
                    if (!found) missing = properties[n].extensionName;
                }
                if (missing) {
                    if (log)
                        std::printf("NGX %s: %s extension %.*s is not offered, none of its extensions "
                                    "are requested\n", FeatureName(feature), kind,
                                    VK_MAX_EXTENSION_NAME_SIZE, missing);
                    continue;
                }
            }
            for (uint32_t n = 0; n < wanted; ++n) {
                if (!std::memchr(properties[n].extensionName, 0, VK_MAX_EXTENSION_NAME_SIZE))
                    return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Invalid NGX extension name");
                uint32_t known = 0;
                while (known < total && std::strcmp(copied[known].extensionName, properties[n].extensionName))
                    ++known;
                if (known < total) continue;
                if (total == copied.size())
                    return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Invalid NGX extension list");
                copied[total] = properties[n];
                pointers[total] = copied[total].extensionName;
                ++total;
            }
        }
        *count = total;
        *names = total ? pointers.data() : nullptr;
        if (log) {
            std::printf("NGX %s extensions (%u):", kind, total);
            for (uint32_t n = 0; n < total; ++n) std::printf(" %s", pointers[n]);
            std::printf("\n");
            std::fflush(stdout);
        }
        if (error && size) error[0] = 0;
        return ORDER_UPSCALE_OK;
    } catch (...) {
        return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Exception querying DLSS extensions");
    }
}
OrderUpscaleStatus InstanceExtensions(uint32_t* count, const char* const** names,
                                      char* error, size_t size) noexcept {
    return Extensions({}, {}, false, count, names, error, size);
}
OrderUpscaleStatus DeviceExtensions(VkInstance instance, VkPhysicalDevice physical,
                                    uint32_t* count, const char* const** names,
                                    char* error, size_t size) noexcept {
    return Extensions(instance, physical, true, count, names, error, size);
}

void Release(Context* context) noexcept {
    if (!context) return;
    if (context->feature) NVSDK_NGX_VULKAN_ReleaseFeature(context->feature);
    if (context->parameters) NVSDK_NGX_VULKAN_DestroyParameters(context->parameters);
    if (context->initialized) order_ngx::Release();
    delete context;
}

OrderUpscaleStatus Create(const OrderUpscaleDevice* device, const OrderUpscaleConfig* config,
                          void** output, char* error, size_t size) noexcept {
    if (output) *output = nullptr;
    if (!output || !device || !config || !device->instance || !device->physical_device ||
        !device->device || !device->get_instance_proc_addr || !device->get_device_proc_addr ||
        !device->graphics_queue)
        return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Invalid DLSS device/configuration");
    if (!order_dlss::ValidateConfig(*config, error, size)) return ORDER_UPSCALE_INVALID_ARGUMENT;
    Context* context{};
    std::unique_lock<std::mutex> guard(Mutex, std::defer_lock);
    try {
        guard.lock();
        if (Active) return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, "Destroy the active DLSS context before creating another");
        const auto get_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
            device->get_instance_proc_addr(device->instance, "vkGetPhysicalDeviceProperties"));
        const auto barrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(
            device->get_device_proc_addr(device->device, "vkCmdPipelineBarrier"));
        if (!get_properties || !barrier)
            return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, "Required Vulkan entry points missing");
        VkPhysicalDeviceProperties properties{};
        get_properties(device->physical_device, &properties);
        if (properties.vendorID != 0x10de || properties.apiVersion < VK_API_VERSION_1_1 ||
            config->output_width > properties.limits.maxImageDimension2D ||
            config->output_height > properties.limits.maxImageDimension2D)
            return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, "DLSS requires a supported NVIDIA GPU, Vulkan 1.1 and valid image limits");
        context = new (std::nothrow) Context;
        if (!context) return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "DLSS context allocation failed");
        context->device = *device; context->config = *config; context->barrier = barrier;
        auto result = order_ngx::Acquire(*device);
        if (NVSDK_NGX_FAILED(result)) { Release(context); return NgxError("DLSS NGX initialization", result, error, size); }
        context->initialized = true;
        result = NVSDK_NGX_VULKAN_GetCapabilityParameters(&context->parameters);
        if (NVSDK_NGX_FAILED(result)) { Release(context); return NgxError("DLSS capabilities", result, error, size); }
        int available{}, driver{};
        const auto capability = context->parameters->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &available);
        context->parameters->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &driver);
        if (NVSDK_NGX_FAILED(capability) || !available || driver) {
            ReportInt8Failure(NVSDK_NGX_FAILED(capability) ? capability
                                                           : NVSDK_NGX_Result_FAIL_FeatureNotSupported);
            Release(context);
            return Error(ORDER_UPSCALE_UNSUPPORTED, error, size, driver ? "Update NVIDIA driver for DLSS" : "DLSS Super Resolution unavailable");
        }
        const char* presets[] = {NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,
            NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,
            NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance};
        for (const auto* preset : presets)
            context->parameters->Set(preset, Preset());
        context->parameters->Set(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1u);
        Active = context;
        *output = context;
        if (error && size) error[0] = 0;
        return ORDER_UPSCALE_OK;
    } catch (...) {
        Release(context);
        return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Exception creating DLSS context");
    }
}

// What NGX loaded, which need not be the file we gave it (dlss_module.h).
void ReportDlssModule() {
    const auto model = order_ngx::FindDlss(order_ngx::LoadedModules());
    char path[1024]{};
    if (model.path.empty() || !WideCharToMultiByte(CP_UTF8, 0, model.path.c_str(), -1, path,
                                                   sizeof(path), nullptr, nullptr)) {
        std::printf("DLSS: the model file NGX loaded was not identified\n");
        return;
    }
    std::printf("DLSS: model loaded from %s\n", path);
    if (model.overridden)
        std::printf("DLSS: warning, the NVIDIA driver's DLSS override is on: that file is used in "
                    "place of ours, and the driver may replace the preset too (NVIDIA app, "
                    "Graphics, DLSS override)\n");
}

// Mutex is held by either Prepare or Dispatch. Creating never evaluates a frame.
OrderUpscaleStatus EnsureFeature(Context& context, VkCommandBuffer command_buffer,
                                  char* error, size_t size) {
    if (context.feature) {
        if (error && size) error[0]=0;
        return ORDER_UPSCALE_OK;
    }
    NVSDK_NGX_DLSS_Create_Params create{};
    const float ratio = float(context.config.max_render_width) / context.config.output_width;
    const auto quality = ratio <= 0.34f ? NVSDK_NGX_PerfQuality_Value_UltraPerformance :
        ratio <= 0.50f ? NVSDK_NGX_PerfQuality_Value_MaxPerf :
        ratio <= 0.605f ? NVSDK_NGX_PerfQuality_Value_Balanced :
        ratio < 0.99f ? NVSDK_NGX_PerfQuality_Value_MaxQuality : NVSDK_NGX_PerfQuality_Value_DLAA;
    create.Feature = {context.config.max_render_width, context.config.max_render_height,
        context.config.output_width, context.config.output_height, quality};
    create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
    if (context.config.flags & ORDER_UPSCALE_HDR) create.InFeatureCreateFlags |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
    if (context.config.flags & ORDER_UPSCALE_DEPTH_INVERTED) create.InFeatureCreateFlags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
    if (context.config.flags & ORDER_UPSCALE_MOTION_JITTERED) create.InFeatureCreateFlags |= NVSDK_NGX_DLSS_Feature_Flags_MVJittered;
    const auto feature_begin = order_dlss::QpcNs();
    const auto result = NGX_VULKAN_CREATE_DLSS_EXT1(context.device.device, command_buffer,
                                                   1, 1, &context.feature, context.parameters, &create);
    order_dlss::InitTiming("feature_create", feature_begin, unsigned(result));
    if (NVSDK_NGX_FAILED(result)) {
        context.failed_recording = true;
        if (context.feature) { NVSDK_NGX_VULKAN_ReleaseFeature(context.feature); context.feature = nullptr; }
        return NgxError("DLSS feature creation (discard recording and recreate context)", result, error, size);
    }
    // The version string was made before the INT8 package was loaded; this is what NGX was given.
    std::printf("DLSS: super resolution created, %ux%u to %ux%u, preset %s asked for%s\n",
                context.config.max_render_width, context.config.max_render_height,
                context.config.output_width, context.config.output_height, PresetName(),
                order_int8::Preset() ? " (named by the DLSS INT8 mode)" : "");
    ReportDlssModule();
    std::fflush(stdout);
    if (error && size) error[0]=0;
    return ORDER_UPSCALE_OK;
}

OrderUpscaleStatus Prepare(void* pointer, VkCommandBuffer command_buffer,
                           char* error, size_t size) noexcept {
    if (!pointer || !command_buffer)
        return Error(ORDER_UPSCALE_INVALID_ARGUMENT,error,size,"Missing DLSS context/creation command buffer");
    std::unique_lock<std::mutex> guard(Mutex,std::defer_lock);
    try {
        guard.lock();
        if (pointer != Active)
            return Error(ORDER_UPSCALE_INVALID_ARGUMENT,error,size,"Unknown DLSS context");
        if (Active->failed_recording)
            return Error(ORDER_UPSCALE_BACKEND_ERROR,error,size,"Previous DLSS recording failed; recreate context");
        return EnsureFeature(*Active,command_buffer,error,size);
    } catch (...) {
        // The caller must discard the isolated command buffer on every failure.
        if (guard.owns_lock() && pointer==Active) Active->failed_recording=true;
        return Error(ORDER_UPSCALE_BACKEND_ERROR,error,size,"Exception preparing DLSS feature; discard recording");
    }
}

NVSDK_NGX_Resource_VK Resource(const OrderUpscaleImage& image, bool output) noexcept {
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return NVSDK_NGX_Create_ImageView_Resource_VK(image.view, image.image, range,
                                                 image.format, image.width, image.height, output);
}

OrderUpscaleStatus Dispatch(void* pointer, const OrderUpscaleFrame* frame,
                            char* error, size_t size) noexcept {
    if (!pointer || !frame) return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Missing DLSS context/frame");
    std::unique_lock<std::mutex> guard(Mutex, std::defer_lock);
    try {
        guard.lock();
        if (pointer != Active) return Error(ORDER_UPSCALE_INVALID_ARGUMENT, error, size, "Unknown DLSS context");
        auto& context = *Active;
        if (context.failed_recording)
            return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Previous DLSS recording failed; destroy/recreate context before dispatch");
        if (!order_dlss::ValidateFrame(*frame, context.config, error, size)) return ORDER_UPSCALE_INVALID_ARGUMENT;
        if (const auto result=EnsureFeature(context,frame->command_buffer,error,size); result!=ORDER_UPSCALE_OK)
            return result;
        const OrderUpscaleImage* images[] = {&frame->color, &frame->depth, &frame->motion, &frame->output};
        std::array<VkImageMemoryBarrier, 4> barriers{};
        for (size_t n = 0; n < barriers.size(); ++n) {
            auto& b = barriers[n]; b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            b.dstAccessMask = n == 3 ? VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = images[n]->layout;
            b.newLayout = n == 3 ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = images[n]->image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        // NGX uses both compute shaders and transfer clears, including on the caller's output image.
        constexpr VkPipelineStageFlags ngx_stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        context.barrier(frame->command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, ngx_stages,
                         0, 0, nullptr, 0, nullptr, uint32_t(barriers.size()), barriers.data());
        auto color = Resource(frame->color, false), depth = Resource(frame->depth, false);
        auto motion = Resource(frame->motion, false), output = Resource(frame->output, true);
        NVSDK_NGX_VK_DLSS_Eval_Params eval{};
        eval.Feature.pInColor = &color; eval.Feature.pInOutput = &output;
        eval.pInDepth = &depth; eval.pInMotionVectors = &motion;
        eval.InJitterOffsetX = frame->jitter_x; eval.InJitterOffsetY = frame->jitter_y;
        eval.InRenderSubrectDimensions = {frame->render_width, frame->render_height};
        eval.InReset = frame->reset_history || context.first_frame;
        eval.InMVScaleX = frame->motion_scale_x; eval.InMVScaleY = frame->motion_scale_y;
        eval.InPreExposure = frame->pre_exposure; eval.InExposureScale = 1;
        eval.InFrameTimeDeltaInMsec = frame->frame_time_ms;
        const auto evaluation_begin=context.first_frame ? order_dlss::QpcNs() : 0;
        const auto result = NGX_VULKAN_EVALUATE_DLSS_EXT(frame->command_buffer, context.feature, context.parameters, &eval);
        if (context.first_frame) order_dlss::InitTiming("first_evaluate",evaluation_begin,unsigned(result));
        for (size_t n = 0; n < barriers.size(); ++n) {
            auto& b = barriers[n];
            b.srcAccessMask = b.dstAccessMask;
            b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            std::swap(b.oldLayout, b.newLayout);
        }
        context.barrier(frame->command_buffer, ngx_stages, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 0, nullptr, 0, nullptr, uint32_t(barriers.size()), barriers.data());
        if (NVSDK_NGX_FAILED(result)) {
            // Feature creation records GPU initialization; a discarded recording cannot leave a reusable feature.
            context.failed_recording = true;
            return NgxError("DLSS evaluation (discard recording and recreate context)", result, error, size,
                            context.first_frame);
        }
        context.first_frame = false;
        if (error && size) error[0] = 0;
        return ORDER_UPSCALE_OK;
    } catch (...) {
        if (guard.owns_lock() && pointer == Active) Active->failed_recording = true;
        return Error(ORDER_UPSCALE_BACKEND_ERROR, error, size, "Exception dispatching DLSS (discard recording and recreate context)");
    }
}

void Destroy(void* pointer) noexcept {
    if (!pointer) return;
    try {
        std::lock_guard<std::mutex> guard(Mutex);
        if (pointer == Active) { auto* context = Active; Active = nullptr; Release(context); }
    } catch (...) {}
}
}

extern "C" __declspec(dllexport) OrderUpscaleStatus order1886_dlss_get_api(
    uint32_t abi, OrderUpscaleProviderApi* api) noexcept {
    if (!api) return ORDER_UPSCALE_INVALID_ARGUMENT;
    *api = {};
    if (abi != ORDER1886_UPSCALE_ABI) return ORDER_UPSCALE_UNSUPPORTED;
    *api = {ORDER1886_UPSCALE_ABI, "DLSS", Version(), InstanceExtensions,
             DeviceExtensions, Create, Dispatch, Destroy};
    return ORDER_UPSCALE_OK;
}

extern "C" __declspec(dllexport) OrderUpscaleStatus order1886_dlss_prepare(
    void* context, VkCommandBuffer command_buffer, char* error, size_t size) noexcept {
    return Prepare(context,command_buffer,error,size);
}
