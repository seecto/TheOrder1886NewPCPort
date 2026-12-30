#include "../../shim/order1886_nr.h"
#include "../ngx_session.h"
#include <windows.h>
#include <nvsdk_ngx_helpers_vk.h>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

extern "C" OrderUpscaleStatus order1886_dlss_get_api(uint32_t, OrderUpscaleProviderApi*) noexcept;
extern "C" OrderUpscaleStatus order1886_dlss_prepare(void*,VkCommandBuffer,char*,size_t) noexcept;
extern "C" OrderUpscaleStatus order1886_nr_create(const OrderUpscaleDevice*,uint32_t,uint32_t,
    OrderNrCapability*,void**,char*,size_t) noexcept;
namespace {
int Creates{}, Evaluations{}, Releases{}, Shutdowns{}, Barriers{}, LastReset{};
bool FailCreate{}, FailEvaluate{};
// What the fake NGX and Vulkan loader say about the optional feature (frame generation).
NVSDK_NGX_Result RequirementResult = NVSDK_NGX_Result_Success;
int Support{}, RequirementCalls{};
bool OfferOptional = true;
void Check(bool value, const char* message) {
    if (!value) { std::cerr << message << '\n'; std::exit(1); }
}
struct Parameters : NVSDK_NGX_Parameter {
#define FAKE_PARAMETER(TYPE) \
    void Set(const char*, TYPE) override {} \
    NVSDK_NGX_Result Get(const char*, TYPE* value) const override { *value = {}; return NVSDK_NGX_Result_Success; }
    FAKE_PARAMETER(unsigned long long)
    FAKE_PARAMETER(float)
    FAKE_PARAMETER(double)
    FAKE_PARAMETER(unsigned int)
    FAKE_PARAMETER(ID3D11Resource*)
    FAKE_PARAMETER(ID3D12Resource*)
    FAKE_PARAMETER(void*)
#undef FAKE_PARAMETER
    void Set(const char* name, int value) override {
        if (!std::strcmp(name, NVSDK_NGX_Parameter_Reset)) LastReset = value;
    }
    NVSDK_NGX_Result Get(const char* name, int* value) const override {
        *value = !std::strcmp(name, NVSDK_NGX_Parameter_SuperSampling_Available);
        return NVSDK_NGX_Result_Success;
    }
    void Reset() override {}
} Params;
VKAPI_ATTR void VKAPI_CALL Properties(VkPhysicalDevice, VkPhysicalDeviceProperties* properties) {
    *properties = {}; properties->vendorID = 0x10de;
    properties->apiVersion = VK_API_VERSION_1_1; properties->limits.maxImageDimension2D = 16384;
}
VKAPI_ATTR void VKAPI_CALL Barrier(VkCommandBuffer, VkPipelineStageFlags source, VkPipelineStageFlags destination,
    VkDependencyFlags, uint32_t, const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*,
    uint32_t count, const VkImageMemoryBarrier* barriers) {
    Check(count == 4, "expected input/output barriers");
    if (source == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)
        Check((destination & VK_PIPELINE_STAGE_TRANSFER_BIT) &&
              (barriers[3].dstAccessMask & VK_ACCESS_TRANSFER_WRITE_BIT),
              "NGX output clear not synchronized before evaluation");
    else
        Check((source & VK_PIPELINE_STAGE_TRANSFER_BIT) &&
              (barriers[3].srcAccessMask & VK_ACCESS_TRANSFER_WRITE_BIT),
              "NGX output clear not synchronized after evaluation");
    ++Barriers;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL InstanceFunction(VkInstance, const char* name) {
    return !std::strcmp(name, "vkGetPhysicalDeviceProperties") ? reinterpret_cast<PFN_vkVoidFunction>(Properties) : nullptr;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL DeviceFunction(VkDevice, const char* name) {
    return !std::strcmp(name, "vkCmdPipelineBarrier") ? reinterpret_cast<PFN_vkVoidFunction>(Barrier) : nullptr;
}
OrderUpscaleFrame Frame() {
    OrderUpscaleFrame frame{};
    frame.command_buffer = reinterpret_cast<VkCommandBuffer>(1);
    auto image = [](uintptr_t id, VkFormat format, VkImageUsageFlags usage, uint32_t w, uint32_t h) {
        return OrderUpscaleImage{reinterpret_cast<VkImage>(id), reinterpret_cast<VkImageView>(id), format,
                                  w, h, usage, VK_IMAGE_LAYOUT_GENERAL};
    };
    frame.color = image(1, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT, 1920,1080);
    frame.depth = image(2, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT,1920,1080);
    frame.motion = image(3, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_SAMPLED_BIT,1920,1080);
    frame.output = image(4, VK_FORMAT_R16G16B16A16_SFLOAT,
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,3840,2160);
    frame.render_width = 1920; frame.render_height = 1080;
    frame.motion_scale_x = frame.motion_scale_y = frame.pre_exposure = 1;
    frame.frame_time_ms = 16.67f; frame.camera_near = 0.1f;
    frame.camera_far = 1000; frame.vertical_fov = 1;
    return frame;
}
}

extern "C" {
void NVSDK_CONV NVSDK_NGX_Parameter_SetUI(NVSDK_NGX_Parameter* p, const char* name, unsigned value) { p->Set(name,value); }
void NVSDK_CONV NVSDK_NGX_Parameter_SetI(NVSDK_NGX_Parameter* p, const char* name, int value) { p->Set(name,value); }
void NVSDK_CONV NVSDK_NGX_Parameter_SetF(NVSDK_NGX_Parameter* p, const char* name, float value) { p->Set(name,value); }
void NVSDK_CONV NVSDK_NGX_Parameter_SetVoidPointer(NVSDK_NGX_Parameter* p, const char* name, void* value) { p->Set(name,value); }
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_Init_with_ProjectID(const char*, NVSDK_NGX_EngineType,
    const char*, const wchar_t*, VkInstance, VkPhysicalDevice, VkDevice, PFN_vkGetInstanceProcAddr,
    PFN_vkGetDeviceProcAddr, const NVSDK_NGX_FeatureCommonInfo*, NVSDK_NGX_Version) { return NVSDK_NGX_Result_Success; }
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_GetCapabilityParameters(NVSDK_NGX_Parameter** p) {
    *p = &Params; return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_DestroyParameters(NVSDK_NGX_Parameter*) { return NVSDK_NGX_Result_Success; }
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_Shutdown1(VkDevice) { ++Shutdowns; return NVSDK_NGX_Result_Success; }
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_ReleaseFeature(NVSDK_NGX_Handle* handle) {
    Check(handle != nullptr, "releasing null feature"); ++Releases; return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_CreateFeature1(VkDevice, VkCommandBuffer,
    NVSDK_NGX_Feature feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle** handle) {
    Check(feature == NVSDK_NGX_Feature_SuperSampling, "non-SR feature requested");
    *handle = reinterpret_cast<NVSDK_NGX_Handle*>(uintptr_t(++Creates));
    return FailCreate ? NVSDK_NGX_Result_FAIL_PlatformError : NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_CreateFeature(VkCommandBuffer buffer, NVSDK_NGX_Feature feature,
    NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** handle) {
    return NVSDK_NGX_VULKAN_CreateFeature1({},buffer,feature,params,handle);
}
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_EvaluateFeature_C(VkCommandBuffer,
    const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback_C) {
    ++Evaluations; return FailEvaluate ? NVSDK_NGX_Result_FAIL_PlatformError : NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(
    const NVSDK_NGX_FeatureDiscoveryInfo*, uint32_t* count, VkExtensionProperties** properties) {
    *count = 0; *properties = nullptr; return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(VkInstance,
    VkPhysicalDevice, const NVSDK_NGX_FeatureDiscoveryInfo* info, uint32_t* count, VkExtensionProperties** properties) {
    static VkExtensionProperties required[] = {{"VK_TEST_super_resolution", 1}};
    static VkExtensionProperties optional[] = {{"VK_TEST_generation", 1}};
    const bool generation = info->FeatureID == NVSDK_NGX_Feature_FrameGeneration;
    *count = 1; *properties = generation ? optional : required;
    return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_GetFeatureRequirements(VkInstance, VkPhysicalDevice,
    const NVSDK_NGX_FeatureDiscoveryInfo* info, NVSDK_NGX_FeatureRequirement* requirement) {
    Check(info->FeatureID != NVSDK_NGX_Feature_SuperSampling, "super resolution gated by a requirement");
    ++RequirementCalls;
    requirement->FeatureSupported = NVSDK_NGX_Feature_Support_Result(Support);
    return RequirementResult;
}
}

namespace {
VKAPI_ATTR VkResult VKAPI_CALL DeviceExtensionList(VkPhysicalDevice, const char*, uint32_t* count,
                                                  VkExtensionProperties* properties) {
    const VkExtensionProperties all[] = {{"VK_TEST_super_resolution", 1}, {"VK_TEST_generation", 1}};
    const uint32_t offered = OfferOptional ? 2 : 1;
    if (properties) std::memcpy(properties, all, offered * sizeof(all[0]));
    *count = offered;
    return VK_SUCCESS;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL LoaderFunction(VkInstance, const char* name) {
    return !std::strcmp(name, "vkEnumerateDeviceExtensionProperties")
        ? reinterpret_cast<PFN_vkVoidFunction>(DeviceExtensionList) : nullptr;
}
// The device extensions the provider asks for, as one string.
std::string Requested(const OrderUpscaleProviderApi& api) {
    uint32_t count{};
    const char* const* names{};
    char error[128]{};
    Check(api.required_device_extensions(reinterpret_cast<VkInstance>(1), reinterpret_cast<VkPhysicalDevice>(1),
              &count, &names, error, sizeof(error)) == ORDER_UPSCALE_OK, "extension query failed");
    std::string all;
    for (uint32_t n = 0; n < count; ++n) all += std::string(names[n]) + ";";
    return all;
}
void ExtensionGuard(const OrderUpscaleProviderApi& api) {
    const std::string both = "VK_TEST_super_resolution;VK_TEST_generation;";
    const std::string alone = "VK_TEST_super_resolution;";
    order_ngx::Loader = LoaderFunction;
    SetEnvironmentVariableW(L"ORDER1886_LIVE_SETTINGS", nullptr);
    SetEnvironmentVariableW(L"ORDER1886_SETTINGS_MENU", nullptr);
    SetEnvironmentVariableW(L"ORDER1886_FG", nullptr);
    Check(Requested(api) == alone && !RequirementCalls, "generation asked for without ORDER1886_FG");
    SetEnvironmentVariableW(L"ORDER1886_FG", L"0");
    Check(Requested(api) == alone, "ORDER1886_FG=0 with nothing to switch it on asked for extensions");
    SetEnvironmentVariableW(L"ORDER1886_LIVE_SETTINGS", L"C:\\live.txt");
    Check(Requested(api) == both, "live settings can switch generation on: extensions missing");
    SetEnvironmentVariableW(L"ORDER1886_LIVE_SETTINGS", nullptr);
    SetEnvironmentVariableW(L"ORDER1886_SETTINGS_MENU", L"1");
    Check(Requested(api) == both, "the menu can switch generation on: extensions missing");
    SetEnvironmentVariableW(L"ORDER1886_SETTINGS_MENU", nullptr);
    SetEnvironmentVariableW(L"ORDER1886_FG", L"1");
    Check(Requested(api) == both, "supported generation left out");
    for (const int support : {int(NVSDK_NGX_FeatureSupportResult_AdapterUnsupported),
                              int(NVSDK_NGX_FeatureSupportResult_DriverVersionUnsupported)}) {
        Support = support;
        Check(Requested(api) == alone, "unsupported generation was still requested");
    }
    // Any other answer keeps the list as it was.
    Support = NVSDK_NGX_FeatureSupportResult_CheckNotPresent;
    Check(Requested(api) == both, "an unclear verdict dropped generation");
    Support = NVSDK_NGX_FeatureSupportResult_AdapterUnsupported;
    RequirementResult = NVSDK_NGX_Result_FAIL_PlatformError;
    Check(Requested(api) == both, "a failed requirement query dropped generation");
    RequirementResult = NVSDK_NGX_Result_Success;
    Support = 0;
    OfferOptional = false;
    Check(Requested(api) == alone, "an extension the device lacks was requested for an optional feature");
    OfferOptional = true;
    SetEnvironmentVariableW(L"ORDER1886_FG_PROVIDER", L"fsr");
    Check(Requested(api) == alone, "DLSS-G extensions requested although FSR generates");
    SetEnvironmentVariableW(L"ORDER1886_FG_PROVIDER", nullptr);
    SetEnvironmentVariableW(L"ORDER1886_FG", nullptr);
}
}

int main() {
    // A folder holding a file that is not a listed runtime; read once by the provider.
    wchar_t temp[MAX_PATH]{};
    Check(GetTempPathW(MAX_PATH, temp) != 0, "no temporary folder");
    const std::wstring folder = std::wstring(temp) + L"order-nr-" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(folder.c_str(), nullptr);
    const std::wstring fake = folder + L"\\nvngx_dlssnr.dll";
    const HANDLE file = CreateFileW(fake.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD written{};
    Check(file != INVALID_HANDLE_VALUE && WriteFile(file, "not NVIDIA", 10, &written, nullptr),
          "cannot write the fake runtime");
    CloseHandle(file);
    SetEnvironmentVariableW(L"ORDER1886_NR_DIR", folder.c_str());
    OrderUpscaleProviderApi api{};
    Check(order1886_dlss_get_api(ORDER1886_UPSCALE_ABI,&api) == ORDER_UPSCALE_OK, "missing ABI");
    OrderUpscaleDevice device{reinterpret_cast<VkInstance>(1),reinterpret_cast<VkPhysicalDevice>(1),
        reinterpret_cast<VkDevice>(1),InstanceFunction,DeviceFunction,reinterpret_cast<VkQueue>(1),0};
    OrderUpscaleConfig config{1920,1080,3840,2160,ORDER_UPSCALE_HDR};
    ExtensionGuard(api);
    auto frame = Frame(); char error[256]{};
    for (int scenario = 0; scenario < 2; ++scenario) {
        void* context{};
        Check(api.create(&device,&config,&context,error,sizeof(error)) == ORDER_UPSCALE_OK, "mock create failed");
        FailCreate = scenario == 0; FailEvaluate = scenario == 1;
        Check(api.dispatch(context,&frame,error,sizeof(error)) == ORDER_UPSCALE_BACKEND_ERROR, "injected failure ignored");
        FailCreate = FailEvaluate = false;
        const int creations = Creates, evaluations = Evaluations, barriers = Barriers;
        Check(api.dispatch(context,&frame,error,sizeof(error)) == ORDER_UPSCALE_BACKEND_ERROR,
              "context reused after its feature initialization recording was discarded");
        Check(Creates == creations && Evaluations == evaluations && Barriers == barriers,
              "poisoned context recorded more NGX/GPU work");
        api.destroy(context); context = nullptr;
        Check(api.create(&device,&config,&context,error,sizeof(error)) == ORDER_UPSCALE_OK, "mock recreation failed");
        Check(api.dispatch(context,&frame,error,sizeof(error)) == ORDER_UPSCALE_OK, "fresh context failed after recovery");
        Check(Creates == creations + 1 && Evaluations == evaluations + 1 && LastReset == 1,
              "recovery did not create a fresh feature and reset its history");
        api.destroy(context);
    }
    Check(Releases == 4 && Shutdowns == 4, "NGX recovery leaked a feature/context");
    void* prepared{};
    Check(api.create(&device,&config,&prepared,error,sizeof(error))==ORDER_UPSCALE_OK,"prepare context failed");
    const auto created_before=Creates,evaluated_before=Evaluations;
    Check(order1886_dlss_prepare(prepared,{},error,sizeof(error))==ORDER_UPSCALE_INVALID_ARGUMENT,
          "null creation command buffer accepted");
    Check(order1886_dlss_prepare(prepared,frame.command_buffer,error,sizeof(error))==ORDER_UPSCALE_OK && !error[0],
          "create-only preparation failed");
    Check(Creates==created_before+1 && Evaluations==evaluated_before,"preparation evaluated a fabricated frame");
    Check(order1886_dlss_prepare(prepared,frame.command_buffer,error,sizeof(error))==ORDER_UPSCALE_OK &&
          Creates==created_before+1,"idempotent prepare re-created feature");
    frame.reset_history=0;
    Check(api.dispatch(prepared,&frame,error,sizeof(error))==ORDER_UPSCALE_OK && LastReset==1,
          "preparation consumed first-real-frame history reset");
    Check(Creates==created_before+1 && Evaluations==evaluated_before+1,"first real frame re-created prepared feature");
    Check(api.dispatch(prepared,&frame,error,sizeof(error))==ORDER_UPSCALE_OK && LastReset==0,
          "second real frame did not retain ordinary temporal history");
    api.destroy(prepared);
    prepared=nullptr;
    Check(api.create(&device,&config,&prepared,error,sizeof(error))==ORDER_UPSCALE_OK,"failure prepare context failed");
    FailCreate=true;
    Check(order1886_dlss_prepare(prepared,frame.command_buffer,error,sizeof(error))==ORDER_UPSCALE_BACKEND_ERROR,
          "failed create-only recording was accepted");
    FailCreate=false;
    Check(api.dispatch(prepared,&frame,error,sizeof(error))==ORDER_UPSCALE_BACKEND_ERROR,
          "failed prepare context reused after discarded recording");
    api.destroy(prepared);
    // With an unaccepted file neural rendering is refused before NGX or Vulkan is touched.
    const auto shutdowns=Shutdowns; void* neural=reinterpret_cast<void*>(1); OrderNrCapability capability{};
    Check(order1886_nr_create(&device,3840,1600,&capability,&neural,error,sizeof(error))==ORDER_UPSCALE_UNSUPPORTED &&
          !neural && capability.available==-1 && Shutdowns==shutdowns &&
          std::string(error).find("not the tested") != std::string::npos,
          "neural rendering was offered with an unlisted file");
    DeleteFileW(fake.c_str());
    RemoveDirectoryW(folder.c_str());
    std::cout << "DLSS lifecycle passed: create/evaluate failures reject retry; recreation succeeds; fake NGX/Vulkan only\n";
}
