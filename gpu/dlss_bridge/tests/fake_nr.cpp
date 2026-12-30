// A stand-in for the openNR library, our own code. It exports the five Vulkan calls the helper
// resolves, answers only a caller whose module path contains "nvngx.dll" (the check read from the
// real file), and records what it was called with. FAKE_NR_FAIL=init|create|evaluate makes that
// call fail.
#include <windows.h>
#include <intrin.h>
#include <vulkan/vulkan.h>
#include <nvsdk_ngx_vk.h>
#include <cstdio>
#include <cwchar>
#include <string>

#pragma intrinsic(_ReturnAddress)

namespace {
std::string Log;
int Handle;

bool Gate(void* caller) {
    HMODULE module{};
    wchar_t path[MAX_PATH]{};
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                  GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              static_cast<LPCWSTR>(caller), &module) &&
           GetModuleFileNameW(module, path, MAX_PATH) && std::wcsstr(path, L"nvngx.dll");
}
bool Fails(const wchar_t* call) {
    wchar_t value[16]{};
    return GetEnvironmentVariableW(L"FAKE_NR_FAIL", value, 16) && !std::wcscmp(value, call);
}
#define GATE() \
    if (!Gate(_ReturnAddress())) { Log += "refused;"; return NVSDK_NGX_Result_FAIL_PlatformError; }
} // namespace

extern "C" {

__declspec(dllexport) const char* fake_nr_log() { return Log.c_str(); }
__declspec(dllexport) void fake_nr_clear() { Log.clear(); }

NVSDK_NGX_Result FakeInit(unsigned long long application, const wchar_t* data, VkInstance instance,
                          VkPhysicalDevice physical, VkDevice device, PFN_vkGetInstanceProcAddr gipa,
                          PFN_vkGetDeviceProcAddr gdpa, NVSDK_NGX_Version version,
                          const NVSDK_NGX_Parameter* parameters) {
    GATE();
    char text[160];
    std::snprintf(text, sizeof(text), "init(%llx,%d,%u,%u,%u,%d,%d,%x,%d);", application,
                  data && data[0] != 0, unsigned(reinterpret_cast<uintptr_t>(instance)),
                  unsigned(reinterpret_cast<uintptr_t>(physical)),
                  unsigned(reinterpret_cast<uintptr_t>(device)), gipa != nullptr, gdpa != nullptr,
                  unsigned(version), parameters != nullptr);
    Log += text;
    return Fails(L"init") ? NVSDK_NGX_Result_FAIL_PlatformError : NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result FakeCreate(VkDevice device, VkCommandBuffer commands, NVSDK_NGX_Feature feature,
                            NVSDK_NGX_Parameter* parameters, NVSDK_NGX_Handle** handle) {
    GATE();
    char text[80];
    std::snprintf(text, sizeof(text), "create(%d,%d,%d,%d);", device != nullptr, commands != nullptr,
                  int(feature), parameters != nullptr);
    Log += text;
    if (Fails(L"create") || !handle) return NVSDK_NGX_Result_FAIL_PlatformError;
    *handle = reinterpret_cast<NVSDK_NGX_Handle*>(&Handle);
    return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result FakeEvaluate(VkCommandBuffer commands, const NVSDK_NGX_Handle* handle,
                              const NVSDK_NGX_Parameter* parameters, void* progress) {
    Log += commands && handle == reinterpret_cast<NVSDK_NGX_Handle*>(&Handle) && parameters && !progress
               ? "evaluate;" : "evaluate(bad);";
    return Fails(L"evaluate") ? NVSDK_NGX_Result_FAIL_PlatformError : NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result FakeRelease(NVSDK_NGX_Handle* handle) {
    GATE();
    Log += handle == reinterpret_cast<NVSDK_NGX_Handle*>(&Handle) ? "release;" : "release(bad);";
    return NVSDK_NGX_Result_Success;
}
NVSDK_NGX_Result FakeShutdown(VkDevice device) {
    GATE();
    Log += device ? "shutdown;" : "shutdown(bad);";
    return NVSDK_NGX_Result_Success;
}

} // extern "C"

#pragma comment(linker, "/export:NVSDK_NGX_VULKAN_Init_Ext2=FakeInit")
#pragma comment(linker, "/export:NVSDK_NGX_VULKAN_CreateFeature1=FakeCreate")
#pragma comment(linker, "/export:NVSDK_NGX_VULKAN_EvaluateFeature=FakeEvaluate")
#pragma comment(linker, "/export:NVSDK_NGX_VULKAN_ReleaseFeature=FakeRelease")
#pragma comment(linker, "/export:NVSDK_NGX_VULKAN_Shutdown1=FakeShutdown")
