// Runtime selection, extension requests, DLSS INT8 and MFG Unlocker gating and the openNR call
// sequence on simulated graphics cards. NGX core, Vulkan and the card list are fakes; the helper
// order1886_nvngx.dll is the real one and loads tests/fake_nr.cpp. No NVIDIA code runs.
//   order_dlss_multihardware_tests <folder of the fake nvngx_dlssnr.dll> <folder of the fake dlssg_sm86.dll>
#include "../../shim/order1886_nr.h"
#include "../int8.h"
#include "../dlss_module.h"
#include "../mfg.h"
#include "../nr_compat.h"
#include "../nr_runtimes.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <io.h>
#include <iostream>
#include <map>
#include <string>
#include <vector>

extern "C" OrderUpscaleStatus order1886_dlss_get_api(uint32_t, OrderUpscaleProviderApi*) noexcept;
extern "C" OrderUpscaleStatus order1886_nr_create(const OrderUpscaleDevice*, uint32_t, uint32_t,
    OrderNrCapability*, void**, char*, size_t) noexcept;
extern "C" OrderUpscaleStatus order1886_nr_dispatch(void*, const OrderNrFrame*, char*, size_t) noexcept;
extern "C" void order1886_nr_destroy(void*) noexcept;
extern "C" const char* order1886_nr_provider(void*) noexcept;

namespace {

void Check(bool value, const std::string& message) {
    if (!value) { std::cerr << message << '\n'; std::exit(1); }
}

// ---- Simulated cards -------------------------------------------------------------------------
struct Card {
    const char* name;
    uint32_t vendor, device;
    unsigned architecture;
};
const Card Gtx1660{"NVIDIA GeForce GTX 1660 SUPER", 0x10de, 0x21c4, 0x160};
const Card Rtx2060{"NVIDIA GeForce RTX 2060", 0x10de, 0x1f08, 0x160};
const Card Rtx3070{"NVIDIA GeForce RTX 3070", 0x10de, 0x2484, 0x170};
const Card Rtx4090{"NVIDIA GeForce RTX 4090", 0x10de, 0x2684, 0x190};
const Card Rtx5080{"NVIDIA GeForce RTX 5080", 0x10de, 0x2c02, 0x1B0};
const Card Newer{"NVIDIA GeForce RTX 6090", 0x10de, 0x3000, 0x1C0};
const Card Unread{"NVIDIA GeForce RTX 3060", 0x10de, 0x2503, 0};
const Card Radeon{"AMD Radeon RX 7900 XTX", 0x1002, 0x744c, 0};
const Card Arc{"Intel(R) Arc(TM) B580 Graphics", 0x8086, 0xe20b, 0};

Card Current = Rtx3070;
unsigned DriverMajor = 610, DriverMinor = 88;
int CardQueries = 0;

std::vector<order_hw::Gpu> FakeGpus() {
    ++CardQueries;
    std::vector<order_hw::Gpu> gpus;
    // NvAPI lists NVIDIA cards only.
    if (Current.vendor == order_hw::Nvidia)
        gpus.push_back({Current.vendor, Current.device, Current.architecture, Current.name});
    return gpus;
}

// ---- Fake NGX core ---------------------------------------------------------------------------
std::vector<std::string> Events; ///< core calls, and the fake library's log when the core shuts down
std::string (*LibraryLog)() = nullptr;
int CoreInits = 0, CoreShutdowns = 0, LivingMaps = 0;
bool DlssOnCard = true, ExtDeviceAddress = false;
NVSDK_NGX_Result CreateResult = NVSDK_NGX_Result_Success, EvaluateResult = NVSDK_NGX_Result_Success;
int MapsDestroyedAfterLibraryShutdown = 0; ///< with the openNR helper still loaded

struct Parameters : NVSDK_NGX_Parameter {
    std::map<std::string, unsigned> unsigned_values;
#define FAKE_PARAMETER(TYPE) \
    void Set(const char*, TYPE) override {} \
    NVSDK_NGX_Result Get(const char*, TYPE* value) const override { *value = {}; return NVSDK_NGX_Result_Success; }
    FAKE_PARAMETER(unsigned long long)
    FAKE_PARAMETER(float)
    FAKE_PARAMETER(double)
    FAKE_PARAMETER(ID3D11Resource*)
    FAKE_PARAMETER(ID3D12Resource*)
    FAKE_PARAMETER(void*)
#undef FAKE_PARAMETER
    void Set(const char* name, unsigned value) override { unsigned_values[name] = value; }
    NVSDK_NGX_Result Get(const char*, unsigned* value) const override { *value = 0; return NVSDK_NGX_Result_Success; }
    void Set(const char*, int) override {}
    NVSDK_NGX_Result Get(const char* name, int* value) const override {
        *value = DlssOnCard && !std::strcmp(name, NVSDK_NGX_Parameter_SuperSampling_Available);
        return NVSDK_NGX_Result_Success;
    }
    void Reset() override {}
} Params;

// ---- Fake Vulkan -----------------------------------------------------------------------------
VKAPI_ATTR void VKAPI_CALL Properties(VkPhysicalDevice, VkPhysicalDeviceProperties* properties) {
    *properties = {};
    properties->vendorID = Current.vendor;
    properties->deviceID = Current.device;
    strcpy_s(properties->deviceName, Current.name);
    properties->driverVersion = (DriverMajor << 22) | (DriverMinor << 14);
    properties->apiVersion = VK_API_VERSION_1_3;
    properties->limits.maxImageDimension2D = 16384;
}
VKAPI_ATTR void VKAPI_CALL Barrier(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags,
    VkDependencyFlags, uint32_t, const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*,
    uint32_t, const VkImageMemoryBarrier*) {}
VKAPI_ATTR VkResult VKAPI_CALL DeviceExtensionList(VkPhysicalDevice, const char*, uint32_t* count,
                                                  VkExtensionProperties* properties) {
    const VkExtensionProperties all[] = {{"VK_TEST_super_resolution", 1}, {"VK_EXT_buffer_device_address", 1},
        {"VK_NVX_binary_import", 1}, {"VK_NVX_image_view_handle", 2}, {"VK_KHR_push_descriptor", 2},
        {"VK_KHR_buffer_device_address", 1}};
    if (properties) std::memcpy(properties, all, sizeof(all));
    *count = uint32_t(sizeof(all) / sizeof(all[0]));
    return VK_SUCCESS;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL InstanceFunction(VkInstance, const char* name) {
    if (!std::strcmp(name, "vkGetPhysicalDeviceProperties"))
        return reinterpret_cast<PFN_vkVoidFunction>(Properties);
    if (!std::strcmp(name, "vkEnumerateDeviceExtensionProperties"))
        return reinterpret_cast<PFN_vkVoidFunction>(DeviceExtensionList);
    return nullptr;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL DeviceFunction(VkDevice, const char* name) {
    return !std::strcmp(name, "vkCmdPipelineBarrier") ? reinterpret_cast<PFN_vkVoidFunction>(Barrier) : nullptr;
}

OrderUpscaleDevice Device() {
    return {reinterpret_cast<VkInstance>(1), reinterpret_cast<VkPhysicalDevice>(2),
            reinterpret_cast<VkDevice>(3), InstanceFunction, DeviceFunction,
            reinterpret_cast<VkQueue>(4), 0};
}
OrderNrFrame NrFrame() {
    OrderNrFrame frame{};
    frame.command_buffer = reinterpret_cast<VkCommandBuffer>(5);
    auto image = [](uintptr_t id, VkFormat format) {
        return OrderUpscaleImage{reinterpret_cast<VkImage>(id), reinterpret_cast<VkImageView>(id), format,
            1920, 1080, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
            VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_LAYOUT_GENERAL};
    };
    frame.color = image(1, VK_FORMAT_R8G8B8A8_UNORM);
    frame.output = image(2, VK_FORMAT_R8G8B8A8_UNORM);
    frame.depth = image(3, VK_FORMAT_R32_SFLOAT);
    frame.motion = image(4, VK_FORMAT_R16G16_SFLOAT);
    frame.motion_scale_x = frame.motion_scale_y = 1;
    frame.tuning = {0, 1, 1.0f, 0.0f, -1.0f, 1};
    return frame;
}
std::string DeviceExtensions(const OrderUpscaleProviderApi& api) {
    uint32_t count{};
    const char* const* names{};
    char error[128]{};
    Check(api.required_device_extensions(reinterpret_cast<VkInstance>(1), reinterpret_cast<VkPhysicalDevice>(2),
              &count, &names, error, sizeof(error)) == ORDER_UPSCALE_OK, "extension query failed");
    std::string all;
    for (uint32_t n = 0; n < count; ++n) all += std::string(names[n]) + ";";
    return all;
}

// ---- Files -----------------------------------------------------------------------------------
std::wstring Temporary(const wchar_t* leaf) {
    wchar_t temp[MAX_PATH]{};
    Check(GetTempPathW(MAX_PATH, temp) != 0, "no temporary folder");
    const std::wstring folder = std::wstring(temp) + leaf + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(folder.c_str(), nullptr);
    return folder;
}
void WriteText(const std::wstring& path, const std::string& text) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD written{};
    Check(file != INVALID_HANDLE_VALUE && WriteFile(file, text.data(), DWORD(text.size()), &written, nullptr),
          "cannot write a test file");
    CloseHandle(file);
}
std::string Env(const char* name) {
    char value[2048]{};
    const DWORD length = GetEnvironmentVariableA(name, value, sizeof(value));
    return length && length < sizeof(value) ? std::string(value, length) : std::string{};
}

// ---- Rules alone -----------------------------------------------------------------------------
void RouteTable() {
    using order_hw::NrRoute;
    struct Row {
        Card card;
        unsigned major, minor;
        bool signed_usable, force;
        NrRoute expected;
    };
    const Row rows[] = {
        {Gtx1660, 615, 0, false, false, NrRoute::Refused}, {Gtx1660, 615, 0, true, false, NrRoute::Signed},
        {Gtx1660, 615, 0, false, true, NrRoute::Refused},
        {Rtx2060, 610, 88, false, false, NrRoute::Community}, {Rtx2060, 610, 87, false, false, NrRoute::Refused},
        {Rtx2060, 609, 99, true, false, NrRoute::Refused}, {Rtx3070, 610, 88, true, false, NrRoute::Community},
        {Rtx3070, 620, 0, false, false, NrRoute::Community}, {Rtx4090, 610, 88, false, false, NrRoute::Community},
        {Rtx4090, 615, 0, true, false, NrRoute::Community},
        {Rtx5080, 615, 0, true, false, NrRoute::Signed}, {Rtx5080, 615, 0, false, false, NrRoute::Refused},
        {Rtx5080, 615, 0, true, true, NrRoute::Community}, {Rtx5080, 610, 87, true, true, NrRoute::Refused},
        {Newer, 700, 0, true, false, NrRoute::Signed}, {Newer, 700, 0, false, false, NrRoute::Refused},
        {Unread, 615, 0, true, false, NrRoute::Signed}, {Unread, 615, 0, false, false, NrRoute::Refused},
        {Unread, 615, 0, false, true, NrRoute::Refused},
        {Radeon, 615, 0, false, false, NrRoute::Refused}, {Arc, 615, 0, false, true, NrRoute::Refused},
    };
    for (const auto& row : rows) {
        const order_hw::Gpu gpu{row.card.vendor, row.card.device, row.card.architecture, row.card.name,
                                row.major, row.minor};
        const auto choice = order_hw::ChooseNr(gpu, nullptr, row.signed_usable, row.force);
        Check(choice.route == row.expected, std::string("wrong route for ") + row.card.name);
        Check((choice.route == NrRoute::Refused) == (choice.reason != nullptr), "a refusal without a reason");
        // A community file that is not the pinned one is never used.
        const auto bad = order_hw::ChooseNr(gpu, "bad file", row.signed_usable, row.force);
        Check(bad.route != NrRoute::Community, std::string("an unpinned file was routed for ") + row.card.name);
    }
}

void DlssModuleTable() {
    const std::wstring ours = L"C:\\port\\nvngx_dlss.dll";
    const std::wstring driver =
        L"C:\\ProgramData\\NVIDIA\\NGX\\models\\dlss\\versions\\20318480\\files\\160_E658700.bin";
    const std::wstring other = L"C:\\ProgramData\\NVIDIA\\NGX\\models\\dlssg\\versions\\1\\files\\a.bin";
    const auto none = order_ngx::FindDlss({L"C:\\Windows\\System32\\kernel32.dll", other});
    Check(none.path.empty() && !none.overridden, "a module was taken for DLSS");
    const auto local = order_ngx::FindDlss({ours, other});
    Check(local.path == ours && !local.overridden, "our DLSS file was not reported");
    const auto overridden = order_ngx::FindDlss({ours, driver});
    Check(overridden.path == driver && overridden.overridden, "the driver's override was not reported");
}

void Int8Table() {
    const auto one = [](const Card& card) {
        std::vector<order_hw::Gpu> gpus;
        if (card.vendor == order_hw::Nvidia)
            gpus.push_back({card.vendor, card.device, card.architecture, card.name});
        return gpus;
    };
    for (const auto& card : {Rtx2060, Rtx3070})
        Check(!order_hw::Int8Problem(one(card), false), std::string("INT8 refused for ") + card.name);
    for (const auto& card : {Gtx1660, Rtx4090, Rtx5080, Newer, Unread, Radeon, Arc})
        Check(order_hw::Int8Problem(one(card), false) != nullptr, std::string("INT8 offered for ") + card.name);
    for (const auto& card : {Rtx4090, Rtx5080, Newer})
        Check(!order_hw::Int8Problem(one(card), true), std::string("the force flag had no effect on ") + card.name);
    for (const auto& card : {Gtx1660, Unread, Radeon, Arc})
        Check(order_hw::Int8Problem(one(card), true) != nullptr,
              std::string("the force flag offered INT8 for ") + card.name);
    auto two = one(Rtx3070);
    two.push_back(one(Rtx4090)[0]);
    Check(order_hw::Int8Problem(two, false) != nullptr, "INT8 offered beside a newer card");
}

void MfgTable() {
    const auto one = [](const Card& card) {
        std::vector<order_hw::Gpu> gpus;
        if (card.vendor == order_hw::Nvidia)
            gpus.push_back({card.vendor, card.device, card.architecture, card.name});
        return gpus;
    };
    Check(!order_hw::MfgProblem(one(Rtx4090)), "the MFG Unlocker was refused for an RTX 4090");
    for (const auto& card : {Gtx1660, Rtx2060, Rtx3070, Rtx5080, Newer, Unread, Radeon, Arc})
        Check(order_hw::MfgProblem(one(card)) != nullptr,
              std::string("the MFG Unlocker was offered for ") + card.name);
    auto two = one(Rtx4090);
    two.push_back(one(Rtx3070)[0]);
    Check(order_hw::MfgProblem(two) != nullptr, "the MFG Unlocker was offered beside an older card");
    // With the unlocker resident an answer of 1 reads as 3; nothing else changes.
    Check(order_hw::FrameCountMax(1, true) == 3 && order_hw::FrameCountMax(1, false) == 1 &&
          order_hw::FrameCountMax(3, false) == 3 && order_hw::FrameCountMax(5, true) == 5 &&
          order_hw::FrameCountMax(-1, true) == -1, "wrong frame count");
}

// The unlocker's log: only a DLSS-G module it says it patched, in this run, counts.
void MfgLogTable() {
    const auto session = [](unsigned long process) {
        return "[15:52:08.918] Session: process " + std::to_string(process) + " started 2026-12-27\r\n";
    };
    const auto module = [](int ngx, int midpoint, const std::string& path, int candidate = 1) {
        return "[15:52:14.128] Loaded module: wrapperExport=0 wrapperCandidate=0 wrapperPatched=0 "
               "wrapperCompiledMaximum=0 ngxExport=1 d3d12=1 vulkan=1 ngxCandidate=" +
               std::to_string(candidate) + " ngxPatched=" + std::to_string(ngx) +
               " midpointPatched=" + std::to_string(midpoint) +
               " ngxRuntimeExport=0 runtimeD3D12=0 runtimeVulkan=0 path=" + path + "\r\n";
    };
    const std::string dlssg = "C:\\r\\nvngx_dlssg.dll", other = "C:\\models\\dlssg\\160_E658700.bin";
    const auto patched = [](const std::string& log) { return order_mfg::LogShowsPatched(log, 9596); };
    Check(patched(session(9596) + module(1, 1, dlssg)), "a patched DLSS-G was not recognised");
    Check(patched(session(9596) + module(0, 0, dlssg) + module(1, 1, "C:\\R\\NVNGX_DLSSG.DLL")),
          "the module's last line did not count");
    Check(patched(session(9596) + module(0, 0, "C:\\_nvngx.dll", 0) + module(1, 1, dlssg)),
          "a module that is not DLSS-G counted");
    // The line of the run on the RTX 5080: loaded, hooked and not patched.
    Check(!patched(session(9596) + module(0, 0, dlssg)), "an unpatched DLSS-G counted");
    Check(!patched(session(9596) + module(1, 0, dlssg)), "a missing midpoint patch counted");
    Check(!patched(session(9596) + module(1, 1, dlssg) + module(0, 0, other)),
          "one unpatched DLSS-G of two counted");
    Check(!patched(session(9596) + module(1, 1, dlssg) +
                   "[1] RTX 40: this DLSS-G provider has no multi-frame count/index check to restore; "
                   "frame generation is held at 2X with it: x\n"),
          "a provider held at 2X counted");
    Check(!patched(session(9596) + module(1, 1, dlssg) + "[1] D157 midpoint fix publication failed: path=x\n"),
          "a failed midpoint fix counted");
    Check(!patched(session(1234) + module(1, 1, dlssg)), "another run's log counted");
    Check(!patched(session(9596) + module(1, 1, dlssg) + session(95961)), "an older session counted");
    Check(!patched(module(1, 1, dlssg)) && !patched("") && !patched(session(9596)) &&
          !patched(session(9596) + "ngxPatched=1 midpointPatched=1\n"),
          "an unrecognised log counted");
}

// What `work` prints, so that the lines the launcher reads can be checked.
template <typename Work> std::string Printed(Work&& work) {
    std::fflush(stdout);
    FILE* file{};
    Check(!tmpfile_s(&file), "no temporary file");
    const int console = _dup(_fileno(stdout));
    Check(console >= 0 && !_dup2(_fileno(file), _fileno(stdout)), "cannot redirect stdout");
    work();
    std::fflush(stdout);
    _dup2(console, _fileno(stdout));
    _close(console);
    std::rewind(file);
    std::string text;
    char buffer[512];
    for (size_t read; (read = std::fread(buffer, 1, sizeof(buffer), file)) > 0;) text.append(buffer, read);
    std::fclose(file);
    return text;
}

// DLSS super resolution that fails to start, or later, with and without the INT8 package loaded.
void Int8Failures(const OrderUpscaleProviderApi& api, bool loaded) {
    const auto device = Device();
    const OrderUpscaleConfig config{1920, 1080, 3840, 2160, ORDER_UPSCALE_HDR};
    auto frame = NrFrame();
    const auto image = [](uintptr_t id, VkFormat format, uint32_t width, uint32_t height) {
        return OrderUpscaleImage{reinterpret_cast<VkImage>(id), reinterpret_cast<VkImageView>(id), format,
            width, height, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
            VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_LAYOUT_GENERAL};
    };
    OrderUpscaleFrame upscale{};
    upscale.command_buffer = frame.command_buffer;
    upscale.color = image(1, VK_FORMAT_R16G16B16A16_SFLOAT, 1920, 1080);
    upscale.depth = image(2, VK_FORMAT_R32_SFLOAT, 1920, 1080);
    upscale.motion = image(3, VK_FORMAT_R16G16_SFLOAT, 1920, 1080);
    upscale.output = image(4, VK_FORMAT_R16G16B16A16_SFLOAT, 3840, 2160);
    upscale.render_width = 1920; upscale.render_height = 1080;
    upscale.motion_scale_x = upscale.motion_scale_y = upscale.pre_exposure = 1;
    upscale.frame_time_ms = 16.67f; upscale.camera_near = 0.1f;
    upscale.camera_far = 1000; upscale.vertical_fov = 1;

    const std::string marker = "DLSS INT8: DLSS failed with NGX 0xbad00001";
    const auto missing = NVSDK_NGX_Result_FAIL_FeatureNotSupported;
    char error[160]{};
    void* context{};
    const auto dispatch = [&](OrderUpscaleStatus expected) {
        Check(api.dispatch(context, &upscale, error, sizeof(error)) == expected, error);
    };
    const auto create = [&] {
        Check(api.create(&device, &config, &context, error, sizeof(error)) == ORDER_UPSCALE_OK, error);
    };
    // Feature creation fails.
    CreateResult = missing;
    auto text = Printed([&] { create(); dispatch(ORDER_UPSCALE_BACKEND_ERROR); api.destroy(context); });
    Check((text.find(marker) != std::string::npos) == loaded, "creation failure: " + text);
    CreateResult = NVSDK_NGX_Result_Success;
    // The first evaluation fails.
    EvaluateResult = missing;
    text = Printed([&] { create(); dispatch(ORDER_UPSCALE_BACKEND_ERROR); api.destroy(context); });
    Check((text.find(marker) != std::string::npos) == loaded, "first evaluation failure: " + text);
    // The preset NGX was given is logged once the feature exists.
    Check(text.find(loaded ? "preset M asked for (named by the DLSS INT8 mode)" : "preset K asked for\n") != std::string::npos,
          "effective preset not logged: " + text);
    // A later evaluation fails: DLSS does start on this PC, so nothing is recorded.
    EvaluateResult = NVSDK_NGX_Result_Success;
    text = Printed([&] {
        create();
        dispatch(ORDER_UPSCALE_OK);
        EvaluateResult = missing;
        dispatch(ORDER_UPSCALE_BACKEND_ERROR);
        api.destroy(context);
    });
    Check(text.find(marker) == std::string::npos, "a later failure was reported: " + text);
    EvaluateResult = NVSDK_NGX_Result_Success;
}

// ---- openNR through the provider -------------------------------------------------------------
std::string (*Unused)() = nullptr;
using LogFunction = const char* (*)();
LogFunction FakeLog{};
void (*FakeClear)(){};

size_t Position(const std::string& text, const char* part) { return text.find(part); }

void CommunityRuns(const OrderUpscaleProviderApi& api) {
    const std::string nvx = "VK_NVX_binary_import;VK_NVX_image_view_handle;VK_KHR_push_descriptor;";
    struct Row { Card card; unsigned major, minor; bool community; const char* reason; };
    const Row rows[] = {
        {Gtx1660, 615, 0, false, "RTX 20, 30 or 40"}, {Rtx2060, 610, 88, true, ""},
        {Rtx3070, 610, 87, false, "610.88"}, {Rtx3070, 610, 88, true, ""}, {Rtx4090, 615, 0, true, ""},
        {Rtx5080, 615, 0, false, "signed runtime"}, {Newer, 615, 0, false, "signed runtime"},
        {Unread, 615, 0, false, "architecture"}, {Radeon, 615, 0, false, "RTX 20, 30 or 40"},
        {Arc, 615, 0, false, "RTX 20, 30 or 40"},
    };
    for (const auto& row : rows) {
        Current = row.card; DriverMajor = row.major; DriverMinor = row.minor;
        const std::string label = std::string(row.card.name) + ": ";
        const auto extensions = DeviceExtensions(api);
        Check((extensions.find(nvx) != std::string::npos) == row.community, label + "extensions " + extensions);
        Check(extensions.find("VK_TEST_super_resolution") != std::string::npos, label + "SR extensions lost");
        // SR asked for the EXT form of buffer device address here, so the KHR form is left out.
        Check(!ExtDeviceAddress || extensions.find("VK_KHR_buffer_device_address") == std::string::npos,
              label + "both buffer device address forms requested");
        FakeClear();
        Events.clear();
        const int inits = CoreInits, maps = LivingMaps, late = MapsDestroyedAfterLibraryShutdown;
        const auto device = Device();
        void* context{};
        OrderNrCapability capability{};
        char error[256]{};
        const auto status = order1886_nr_create(&device, 1920, 1080, &capability, &context, error, sizeof(error));
        if (!row.community) {
            Check(status == ORDER_UPSCALE_UNSUPPORTED && !context, label + "openNR was not refused");
            Check(std::string(error).find(row.reason) != std::string::npos, label + "reason: " + error);
            Check(CoreInits == inits && std::string(FakeLog()).empty(), label + "something ran after a refusal");
            continue;
        }
        Check(status == ORDER_UPSCALE_OK && context, label + error);
        Check(capability.available == 1 && capability.needs_updated_driver == 0, label + "capability");
        Check(std::string(order1886_nr_provider(context)) == "community-opennr", label + "provider name");
        const std::string init = "init(24480451,1,1,2,3,1,1,15,1);";
        Check(std::string(FakeLog()) == init, label + "init arguments: " + FakeLog());
        auto frame = NrFrame();
        Check(order1886_nr_dispatch(context, &frame, error, sizeof(error)) == ORDER_UPSCALE_OK, label + error);
        Check(order1886_nr_dispatch(context, &frame, error, sizeof(error)) == ORDER_UPSCALE_OK, label + error);
        auto bad = frame; bad.depth.image = VK_NULL_HANDLE;
        Check(order1886_nr_dispatch(context, &bad, error, sizeof(error)) == ORDER_UPSCALE_INVALID_ARGUMENT,
              label + "an invalid frame reached the library");
        Check(std::string(FakeLog()) == init + "create(1,1,18,1);evaluate;evaluate;", label + FakeLog());
        order1886_nr_destroy(context);
        Check(std::string(FakeLog()) == init + "create(1,1,18,1);evaluate;evaluate;release;shutdown;",
              label + "teardown: " + FakeLog());
        Check(!Events.empty() && Events.back() == "core_shutdown_after_library_shutdown",
              label + "the NGX core went before the library was shut down");
        Check(LivingMaps == maps, label + "a parameter map was leaked");
        Check(MapsDestroyedAfterLibraryShutdown == late + 1,
              label + "openNR's parameter map did not go between its shutdown and its unloading");
    }
    Current = Rtx3070; DriverMajor = 610; DriverMinor = 88;

    // Three passes share one initialisation; the last one shuts it down.
    const auto device = Device();
    OrderNrCapability capability{};
    char error[256]{};
    void* contexts[3]{};
    FakeClear();
    for (auto& context : contexts)
        Check(order1886_nr_create(&device, 1920, 1080, &capability, &context, error, sizeof(error)) ==
              ORDER_UPSCALE_OK, error);
    auto frame = NrFrame();
    for (auto* context : contexts)
        Check(order1886_nr_dispatch(context, &frame, error, sizeof(error)) == ORDER_UPSCALE_OK, error);
    order1886_nr_destroy(contexts[0]);
    order1886_nr_destroy(contexts[1]);
    std::string log = FakeLog();
    Check(Position(log, "shutdown;") == std::string::npos, "shut down while a context lived");
    order1886_nr_destroy(contexts[2]);
    log = FakeLog();
    Check(log.find("init(") == log.rfind("init(") && Position(log, "shutdown;") != std::string::npos,
          "not one initialisation and one shutdown: " + log);

    // Failures: each is reported, nothing runs after it, and the next context starts afresh.
    void* context{};
    SetEnvironmentVariableW(L"FAKE_NR_FAIL", L"init");
    FakeClear();
    Check(order1886_nr_create(&device, 1920, 1080, &capability, &context, error, sizeof(error)) ==
          ORDER_UPSCALE_UNSUPPORTED && !context && std::string(error).find("initialisation failed") !=
          std::string::npos, "a failed init was accepted");
    Check(Position(FakeLog(), "shutdown;") == std::string::npos && CoreInits == CoreShutdowns && !LivingMaps,
          "a failed init left a session behind");
    for (const wchar_t* failing : {L"create", L"evaluate"}) {
        SetEnvironmentVariableW(L"FAKE_NR_FAIL", failing);
        FakeClear();
        Check(order1886_nr_create(&device, 1920, 1080, &capability, &context, error, sizeof(error)) ==
              ORDER_UPSCALE_OK, error);
        Check(order1886_nr_dispatch(context, &frame, error, sizeof(error)) == ORDER_UPSCALE_BACKEND_ERROR,
              "an injected failure was ignored");
        const std::string after = FakeLog();
        Check(order1886_nr_dispatch(context, &frame, error, sizeof(error)) == ORDER_UPSCALE_BACKEND_ERROR &&
              after == FakeLog(), "a poisoned context reached the library again");
        order1886_nr_destroy(context);
        log = FakeLog();
        Check((Position(log, "release;") != std::string::npos) == (failing == std::wstring(L"evaluate")),
              "release without a feature, or a feature kept: " + log);
        Check(Position(log, "shutdown;") != std::string::npos && CoreInits == CoreShutdowns && !LivingMaps,
              "a failure left a session behind");
    }
    SetEnvironmentVariableW(L"FAKE_NR_FAIL", nullptr);

    // NGX says the card has no DLSS: the library is never initialised.
    DlssOnCard = false;
    FakeClear();
    Check(order1886_nr_create(&device, 1920, 1080, &capability, &context, error, sizeof(error)) ==
          ORDER_UPSCALE_UNSUPPORTED && std::string(FakeLog()).empty() && CoreInits == CoreShutdowns,
          "openNR ran on a card without DLSS");
    DlssOnCard = true;

    // The owner's test flag puts an RTX 50 card on the openNR route.
    Current = Rtx5080;
    SetEnvironmentVariableW(L"ORDER1886_NR_COMPAT_FORCE", L"1");
    Check(DeviceExtensions(api).find(nvx) != std::string::npos, "forced route: extensions");
    Check(order1886_nr_create(&device, 1920, 1080, &capability, &context, error, sizeof(error)) ==
          ORDER_UPSCALE_OK, error);
    order1886_nr_destroy(context);
    SetEnvironmentVariableW(L"ORDER1886_NR_COMPAT_FORCE", nullptr);
    Current = Rtx3070;
}

// ---- DLSS INT8 -------------------------------------------------------------------------------
std::vector<std::wstring> Int8Names{L"dlssg_sm86.dll", L"dlssg_sm86\\backend\\sm86_backend.dll"};
std::vector<std::string> Int8Hashes;
std::vector<order_int8::Member> Int8Members;

void Int8Runs(const OrderUpscaleProviderApi& api, const std::wstring& fake) {
    const auto folder = Temporary(L"order-int8-");
    CreateDirectoryW((folder + L"\\dlssg_sm86").c_str(), nullptr);
    CreateDirectoryW((folder + L"\\dlssg_sm86\\backend").c_str(), nullptr);
    Check(CopyFileW((fake + L"\\dlssg_sm86.dll").c_str(), (folder + L"\\dlssg_sm86.dll").c_str(), FALSE),
          "cannot copy the fake INT8 library");
    const auto backend = folder + L"\\" + Int8Names[1];
    WriteText(backend, "a fake backend");
    for (const auto& name : Int8Names) Int8Hashes.push_back(order_ngx::FileHash(folder + L"\\" + name));
    for (size_t n = 0; n < Int8Names.size(); ++n)
        Int8Members.push_back({Int8Names[n].c_str(), Int8Hashes[n].c_str()});
    order_int8::Members = Int8Members.data();
    order_int8::MemberCount = Int8Members.size();
    const auto ini = folder + L"\\dlssg_sm86.ini";

    const auto run = [&](const Card& card, const wchar_t* mode, const wchar_t* force) {
        order_int8::ResetForTest();
        DeleteFileW(ini.c_str());
        SetEnvironmentVariableA("FAKE_INT8_INI", nullptr);
        Current = card;
        SetEnvironmentVariableW(L"ORDER1886_DLSS_INT8_DIR", folder.c_str());
        SetEnvironmentVariableW(L"ORDER1886_DLSS_INT8_MODE", mode);
        SetEnvironmentVariableW(L"ORDER1886_DLSS_INT8_FORCE", force);
        // The provider loads it on its first query, ahead of NGX.
        uint32_t count{};
        const char* const* names{};
        char error[128]{};
        Check(api.required_instance_extensions(&count, &names, error, sizeof(error)) == ORDER_UPSCALE_OK, error);
        return !Env("FAKE_INT8_INI").empty();
    };
    const auto absent = [&] { return GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES; };
    for (const wchar_t* mode : {L"M-INT8", L"L-INT8", L"M-FP16", L"L-FP16"}) {
        Check(run(Rtx3070, mode, nullptr), "INT8 was not loaded on an RTX 3070");
        const auto text = Env("FAKE_INT8_INI");
        std::string wanted;
        for (const wchar_t* c = mode; *c; ++c) wanted += static_cast<char>(*c);
        Check(text.find("[General]\r\nEnabled=0\r\n") != std::string::npos &&
              text.find("[SuperResolution]\r\nMode=" + wanted + "\r\n") != std::string::npos,
              "wrong ini: " + text);
        const unsigned preset = mode[0] == L'L' ? NVSDK_NGX_DLSS_Hint_Render_Preset_L
                                                : NVSDK_NGX_DLSS_Hint_Render_Preset_M;
        Check(order_int8::Preset() == preset, "wrong preset for the mode");
        Params.unsigned_values.clear();
        const auto device = Device();
        const OrderUpscaleConfig config{1920, 1080, 3840, 2160, ORDER_UPSCALE_HDR};
        void* context{};
        char error[128]{};
        Check(api.create(&device, &config, &context, error, sizeof(error)) == ORDER_UPSCALE_OK, error);
        Check(Params.unsigned_values[NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance] == preset,
              "the mode's preset did not reach NGX");
        api.destroy(context);
    }
    // The package's own refusal ends the forced preset; its acceptance keeps it. The log keeps the
    // earlier runs' lines, which must not be read again.
    const auto gate = [&](const char* allowed, const char* reason) {
        const std::string line = std::string("2026-12-27 15:48:56.923  pid 1  x.exe  E  {\"allowed\":") +
            allowed + ",\"event\":\"sr_gate\",\"reason\":\"" + reason + "\"}";
        SetEnvironmentVariableA("FAKE_INT8_GATE", line.c_str());
    };
    gate("false", "device_not_supported");
    Check(run(Rtx3070, L"M-INT8", nullptr) && order_int8::Loaded() && !order_int8::Preset(),
          "a declined package still forced a preset");
    SetEnvironmentVariableA("FAKE_INT8_GATE", nullptr);
    Check(run(Rtx3070, L"L-INT8", nullptr) &&
              order_int8::Preset() == NVSDK_NGX_DLSS_Hint_Render_Preset_L,
          "an earlier run's refusal was read again");
    gate("true", "ok");
    Check(run(Rtx3070, L"M-INT8", nullptr) &&
              order_int8::Preset() == NVSDK_NGX_DLSS_Hint_Render_Preset_M,
          "an accepting package lost its preset");
    SetEnvironmentVariableA("FAKE_INT8_GATE", nullptr);
    std::string reason;
    Check(order_int8::ReadGate("", reason) == order_int8::Gate::Unknown &&
              order_int8::ReadGate("{\"allowed\":false,\"event\":\"sr_gate\"", reason) ==
                  order_int8::Gate::Unknown &&
              order_int8::ReadGate("{\"allowed\":false,\"event\":\"sr_gate\",\"reason\":\"r\"}\r\n", reason) ==
                  order_int8::Gate::Refused &&
              reason == "r",
          "the package's log was read wrongly");
    Check(run(Rtx3070, L"M-INT8", nullptr), "INT8 was not loaded");
    Int8Failures(api, true);
    Check(!run(Rtx4090, L"M-INT8", nullptr), "INT8 was loaded on an RTX 4090");
    Int8Failures(api, false);
    Check(run(Rtx2060, L"M-INT8", nullptr), "INT8 was not loaded on an RTX 2060");
    for (const auto& card : {Gtx1660, Rtx4090, Rtx5080, Newer, Unread, Radeon, Arc})
        Check(!run(card, L"M-INT8", nullptr) && absent() && !order_int8::Preset(),
              std::string("INT8 was loaded on ") + card.name);
    Check(run(Rtx5080, L"M-INT8", L"1"), "the force flag did not load INT8");
    Check(!run(Rtx3070, L"Auto-INT8", nullptr) && absent(), "an unknown mode was accepted");
    WriteText(backend, "tampered");
    Check(!run(Rtx3070, L"M-INT8", nullptr) && absent(), "a changed member was accepted");
    DeleteFileW(backend.c_str());
    Check(!run(Rtx3070, L"M-INT8", nullptr) && absent(), "a missing member was accepted");

    order_int8::ResetForTest();
    SetEnvironmentVariableW(L"ORDER1886_DLSS_INT8_DIR", nullptr);
    SetEnvironmentVariableW(L"ORDER1886_DLSS_INT8_MODE", nullptr);
    SetEnvironmentVariableW(L"ORDER1886_DLSS_INT8_FORCE", nullptr);
    DeleteFileW(ini.c_str());
    DeleteFileW((folder + L"\\dlssg_sm86.dll").c_str());
    RemoveDirectoryW((folder + L"\\dlssg_sm86\\backend").c_str());
    DeleteFileW((folder + L"\\dlssg_sm86\\logs\\dlssg_sm86.log").c_str());
    RemoveDirectoryW((folder + L"\\dlssg_sm86\\logs").c_str());
    RemoveDirectoryW((folder + L"\\dlssg_sm86").c_str());
    RemoveDirectoryW(folder.c_str());
}

// ---- MFG Unlocker ----------------------------------------------------------------------------
// The stand-in is the INT8 fake under the unlocker's name: it leaves "no ini" behind when loaded.
void MfgRuns(const OrderUpscaleProviderApi& api, const std::wstring& fake) {
    const auto folder = Temporary(L"order-mfg-");
    const auto library = folder + L"\\MFGUnlocker.dll";
    Check(CopyFileW((fake + L"\\dlssg_sm86.dll").c_str(), library.c_str(), FALSE),
          "cannot copy the fake unlocker");
    static const std::string pin = order_ngx::FileHash(library);
    Check(!pin.empty(), "no fake unlocker");
    const char* const real = order_mfg::Pin;

    struct Setting {
        const wchar_t *directory, *frames, *provider, *int8, *nr;
    };
    const auto run = [&](const Card& card, const Setting& setting) {
        order_mfg::ResetForTest();
        SetEnvironmentVariableA("FAKE_INT8_INI", nullptr);
        Current = card;
        SetEnvironmentVariableW(L"ORDER1886_MFG_UNLOCKER_DIR", setting.directory);
        SetEnvironmentVariableW(L"ORDER1886_FG", setting.frames);
        SetEnvironmentVariableW(L"ORDER1886_FG_PROVIDER", setting.provider);
        SetEnvironmentVariableW(L"ORDER1886_DLSS_INT8_DIR", setting.int8);
        SetEnvironmentVariableW(L"ORDER1886_DLSS_INT8_MODE", setting.int8 ? L"M-INT8" : nullptr);
        SetEnvironmentVariableW(L"ORDER1886_NR_COMPAT_DIR", setting.nr);
        uint32_t count{};
        const char* const* names{};
        char error[128]{};
        Check(api.required_instance_extensions(&count, &names, error, sizeof(error)) == ORDER_UPSCALE_OK, error);
        const bool loaded = !Env("FAKE_INT8_INI").empty();
        Check(loaded == order_mfg::Loaded(), "the unlocker's state does not match what was loaded");
        return loaded;
    };
    const Setting three{folder.c_str(), L"2", nullptr, nullptr, nullptr};
    // A file that is not the pinned one is never loaded.
    Check(!run(Rtx4090, three), "an unpinned unlocker was loaded");
    order_mfg::Pin = pin.c_str();
    Check(run(Rtx4090, three), "not loaded for 3x on an RTX 4090");
    Check(run(Rtx4090, {folder.c_str(), L"3", nullptr, nullptr, nullptr}), "not loaded for 4x");
    for (const wchar_t* frames : {L"0", L"1", static_cast<const wchar_t*>(nullptr)})
        Check(!run(Rtx4090, {folder.c_str(), frames, nullptr, nullptr, nullptr}), "loaded below 3x");
    Check(!run(Rtx4090, {folder.c_str(), L"2", L"fsr", nullptr, nullptr}), "loaded beside FSR");
    Check(!run(Rtx4090, {folder.c_str(), L"2", nullptr, L"X:\\int8", nullptr}), "loaded beside DLSS INT8");
    Check(!run(Rtx4090, {folder.c_str(), L"2", nullptr, nullptr, L"X:\\open"}), "loaded beside openNR");
    Check(!run(Rtx4090, {L"mfg", L"2", nullptr, nullptr, nullptr}), "a relative folder was accepted");
    Check(!run(Rtx4090, {nullptr, L"2", nullptr, nullptr, nullptr}), "loaded without the folder");
    for (const auto& card : {Gtx1660, Rtx2060, Rtx3070, Rtx5080, Newer, Unread, Radeon, Arc})
        Check(!run(card, three), std::string("the unlocker was loaded on ") + card.name);

    // NGX's own maximum, until the unlocker's log of this run beside the program says otherwise.
    Check(run(Rtx4090, three), "not loaded");
    wchar_t program[MAX_PATH]{};
    GetModuleFileNameW(nullptr, program, MAX_PATH);
    std::wstring log = program;
    const size_t slash = log.find_last_of(L'\\');
    log = log.substr(0, slash + 1) + L"RTXMFG-" +
          log.substr(slash + 1, log.find_last_of(L'.') - slash - 1) + L"-0123456789ABCDEF.log";
    DeleteFileW(log.c_str());
    SetEnvironmentVariableW(L"ORDER1886_MFG_UNLOCKER_ASSUME", nullptr);
    Check(order_mfg::Maximum(1, 0) == 1, "3 was offered without a log");
    const auto written = [&](int patched) {
        WriteText(log, "[1] Session: process " + std::to_string(GetCurrentProcessId()) +
                           " started\n[2] Loaded module: ngxExport=1 ngxCandidate=1 ngxPatched=" +
                           std::to_string(patched) + " midpointPatched=1 path=X:\\nvngx_dlssg.dll\n");
    };
    written(0);
    Check(order_mfg::Maximum(1, 0) == 1, "3 was offered for an unpatched DLSS-G");
    SetEnvironmentVariableW(L"ORDER1886_MFG_UNLOCKER_ASSUME", L"0");
    Check(order_mfg::Maximum(1, 0) == 1, "3 was offered with the override off");
    SetEnvironmentVariableW(L"ORDER1886_MFG_UNLOCKER_ASSUME", L"1");
    Check(order_mfg::Maximum(1, 0) == 3 && order_mfg::Maximum(-1, 0) == -1, "the override did not raise to 3");
    SetEnvironmentVariableW(L"ORDER1886_MFG_UNLOCKER_ASSUME", nullptr);
    written(1);
    Check(order_mfg::Maximum(1, 0) == 3 && order_mfg::Maximum(5, 0) == 5, "a patched DLSS-G was not offered 3");
    order_mfg::ResetForTest();
    SetEnvironmentVariableW(L"ORDER1886_MFG_UNLOCKER_ASSUME", L"1");
    Check(order_mfg::Maximum(1, 0) == 1, "raised without the unlocker");
    SetEnvironmentVariableW(L"ORDER1886_MFG_UNLOCKER_ASSUME", nullptr);
    DeleteFileW(log.c_str());
    order_mfg::Pin = real;
    for (const wchar_t* name : {L"ORDER1886_MFG_UNLOCKER_DIR", L"ORDER1886_FG", L"ORDER1886_FG_PROVIDER",
                                L"ORDER1886_DLSS_INT8_DIR", L"ORDER1886_DLSS_INT8_MODE",
                                L"ORDER1886_NR_COMPAT_DIR"})
        SetEnvironmentVariableW(name, nullptr);
    DeleteFileW(library.c_str());
    RemoveDirectoryW(folder.c_str());
    Current = Rtx3070;
}

} // namespace

extern "C" {
void NVSDK_CONV NVSDK_NGX_Parameter_SetUI(NVSDK_NGX_Parameter* p, const char* name, unsigned value) { p->Set(name,value); }
void NVSDK_CONV NVSDK_NGX_Parameter_SetI(NVSDK_NGX_Parameter* p, const char* name, int value) { p->Set(name,value); }
void NVSDK_CONV NVSDK_NGX_Parameter_SetF(NVSDK_NGX_Parameter* p, const char* name, float value) { p->Set(name,value); }
void NVSDK_CONV NVSDK_NGX_Parameter_SetVoidPointer(NVSDK_NGX_Parameter* p, const char* name, void* value) { p->Set(name,value); }
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_Init_with_ProjectID(const char*, NVSDK_NGX_EngineType,
    const char*, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice, PFN_vkGetInstanceProcAddr,
    PFN_vkGetDeviceProcAddr, const NVSDK_NGX_FeatureCommonInfo* common, NVSDK_NGX_Version) {
    // The community folder is never a place NGX searches.
    wchar_t compat[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"ORDER1886_NR_COMPAT_DIR", compat, MAX_PATH) && common)
        for (unsigned n = 0; n < common->PathListInfo.Length; ++n)
            Check(std::wstring(common->PathListInfo.Path[n]) != compat, "openNR folder on NGX's search path");
    ++CoreInits;
    return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_GetCapabilityParameters(NVSDK_NGX_Parameter** p) {
    ++LivingMaps;
    *p = &Params;
    return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_DestroyParameters(NVSDK_NGX_Parameter*) {
    --LivingMaps;
    if (FakeLog && std::string(FakeLog()).find("shutdown;") != std::string::npos &&
        GetModuleHandleW(L"order1886_nvngx.dll"))
        ++MapsDestroyedAfterLibraryShutdown;
    return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_Shutdown1(VkDevice) {
    ++CoreShutdowns;
    const std::string log = FakeLog ? FakeLog() : "";
    const bool library_open = log.find("init(") != std::string::npos && log.find("shutdown;") == std::string::npos;
    Events.push_back(library_open ? "core_shutdown_before_library_shutdown"
                                  : "core_shutdown_after_library_shutdown");
    return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_ReleaseFeature(NVSDK_NGX_Handle*) { return NVSDK_NGX_Result_Success; }
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_CreateFeature1(VkDevice, VkCommandBuffer,
    NVSDK_NGX_Feature feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle** handle) {
    Check(feature != NVSDK_NGX_Feature_Reserved18, "the NGX core was asked for the openNR feature");
    if (NVSDK_NGX_FAILED(CreateResult)) return CreateResult;
    *handle = reinterpret_cast<NVSDK_NGX_Handle*>(uintptr_t(9));
    return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_CreateFeature(VkCommandBuffer buffer, NVSDK_NGX_Feature feature,
    NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** handle) {
    return NVSDK_NGX_VULKAN_CreateFeature1({}, buffer, feature, params, handle);
}
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_EvaluateFeature_C(VkCommandBuffer,
    const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback_C) {
    return EvaluateResult;
}
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(
    const NVSDK_NGX_FeatureDiscoveryInfo*, uint32_t* count, VkExtensionProperties** properties) {
    *count = 0; *properties = nullptr; return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(VkInstance,
    VkPhysicalDevice, const NVSDK_NGX_FeatureDiscoveryInfo*, uint32_t* count, VkExtensionProperties** properties) {
    static VkExtensionProperties plain[] = {{"VK_TEST_super_resolution", 1}};
    static VkExtensionProperties with_address[] = {{"VK_TEST_super_resolution", 1},
                                                   {"VK_EXT_buffer_device_address", 1}};
    *properties = ExtDeviceAddress ? with_address : plain;
    *count = ExtDeviceAddress ? 2 : 1;
    return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_GetFeatureRequirements(VkInstance, VkPhysicalDevice,
    const NVSDK_NGX_FeatureDiscoveryInfo*, NVSDK_NGX_FeatureRequirement* requirement) {
    requirement->FeatureSupported = NVSDK_NGX_FeatureSupportResult_Supported;
    return NVSDK_NGX_Result_Success;
}
}

int wmain(int argc, wchar_t** argv) {
    Check(argc == 3, "usage: <fake nvngx_dlssnr folder> <fake dlssg_sm86 folder>");
    order_hw::Gpus = FakeGpus;
    order_ngx::Loader = InstanceFunction;
    for (const wchar_t* name : {L"ORDER1886_NR_DIR", L"ORDER1886_NR_COMPAT_DIR", L"ORDER1886_NR_COMPAT_FORCE",
                                L"ORDER1886_DLSS_INT8_DIR", L"ORDER1886_DLSS_INT8_MODE", L"ORDER1886_FG",
                                L"ORDER1886_WARP_DIR", L"ORDER1886_DLSS_DIR", L"ORDER1886_MFG_UNLOCKER_DIR",
                                L"ORDER1886_FG_PROVIDER", L"FAKE_NR_FAIL"})
        SetEnvironmentVariableW(name, nullptr);
    RouteTable();
    Int8Table();
    MfgTable();
    MfgLogTable();

    OrderUpscaleProviderApi api{};
    Check(order1886_dlss_get_api(ORDER1886_UPSCALE_ABI, &api) == ORDER_UPSCALE_OK, "missing ABI");

    // With none of the new variables, no card is queried and the answers are the old ones.
    Check(DeviceExtensions(api) == "VK_TEST_super_resolution;", "extensions changed without the new variables");
    {
        const auto device = Device();
        void* context{};
        OrderNrCapability capability{};
        char error[256]{};
        Check(order1886_nr_create(&device, 1920, 1080, &capability, &context, error, sizeof(error)) ==
              ORDER_UPSCALE_UNSUPPORTED && std::string(error) == "ORDER1886_NR_DIR is not set" && !CoreInits,
              "neural rendering changed without the new variables");
    }
    Check(!CardQueries, "the cards were queried without the new variables");

    const std::wstring library = std::wstring(argv[1]) + L"\\nvngx_dlssnr.dll";
    static const std::string pin = order_ngx::FileHash(library);
    Check(!pin.empty(), "the fake openNR library is missing");
    order_compat::Pin = pin.c_str();
    SetEnvironmentVariableW(L"ORDER1886_NR_COMPAT_DIR", argv[1]);
    // Held here as well, so that its record stays readable after the provider lets it go.
    const HMODULE fake = LoadLibraryW(library.c_str());
    Check(fake != nullptr, "cannot load the fake openNR library");
    FakeLog = reinterpret_cast<LogFunction>(reinterpret_cast<void*>(GetProcAddress(fake, "fake_nr_log")));
    FakeClear = reinterpret_cast<void (*)()>(reinterpret_cast<void*>(GetProcAddress(fake, "fake_nr_clear")));
    Check(FakeLog && FakeClear, "the fake openNR library lacks its test exports");

    // The stand-in refuses a caller that is not the helper, as the real file does.
    const auto direct = reinterpret_cast<NVSDK_NGX_Result (*)(VkDevice)>(
        reinterpret_cast<void*>(GetProcAddress(fake, "NVSDK_NGX_VULKAN_Shutdown1")));
    Check(direct && direct(reinterpret_cast<VkDevice>(3)) == NVSDK_NGX_Result_FAIL_PlatformError,
          "the stand-in accepted a caller that is not named nvngx.dll");

    for (const bool address : {false, true}) {
        ExtDeviceAddress = address;
        CommunityRuns(api);
    }
    ExtDeviceAddress = false;
    Check(CoreInits == CoreShutdowns && !LivingMaps, "an NGX session or map was left behind");

    DlssModuleTable();
    Int8Runs(api, argv[2]);
    MfgRuns(api, argv[2]);
    std::cout << "Multi-hardware tests passed: routes, extensions, INT8 and MFG Unlocker gating and the "
                 "openNR call sequence on simulated cards\n";
}
