// order1886_nvngx.dll (nvngx_helper.h). Each call's result is kept in a volatile before it is
// returned: a tail call would become a jump, and the openNR library, which names its caller by the
// return address, would then see the provider DLL and refuse.
#include "nvngx_helper.h"

namespace {

using Init = decltype(OrderNvngxApi::init);
using Create = decltype(OrderNvngxApi::create);
using Evaluate = NVSDK_NGX_Result (*)(VkCommandBuffer, const NVSDK_NGX_Handle*,
                                      const NVSDK_NGX_Parameter*, void* progress);
using ReleaseFeature = decltype(OrderNvngxApi::release);
using Shutdown = decltype(OrderNvngxApi::shutdown);

HMODULE Library{};
Init init{};
Create create{};
Evaluate evaluate{};
ReleaseFeature release{};
Shutdown shutdown{};

NVSDK_NGX_Result CallInit(unsigned long long application, const wchar_t* data_path,
                          VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                          PFN_vkGetInstanceProcAddr instance_proc, PFN_vkGetDeviceProcAddr device_proc,
                          NVSDK_NGX_Version version, const NVSDK_NGX_Parameter* parameters) {
    volatile NVSDK_NGX_Result result = init(application, data_path, instance, physical, device,
                                            instance_proc, device_proc, version, parameters);
    return result;
}
NVSDK_NGX_Result CallCreate(VkDevice device, VkCommandBuffer commands, NVSDK_NGX_Feature feature,
                            NVSDK_NGX_Parameter* parameters, NVSDK_NGX_Handle** handle) {
    volatile NVSDK_NGX_Result result = create(device, commands, feature, parameters, handle);
    return result;
}
NVSDK_NGX_Result CallEvaluate(VkCommandBuffer commands, const NVSDK_NGX_Handle* handle,
                              const NVSDK_NGX_Parameter* parameters) {
    volatile NVSDK_NGX_Result result = evaluate(commands, handle, parameters, nullptr);
    return result;
}
NVSDK_NGX_Result CallRelease(NVSDK_NGX_Handle* handle) {
    volatile NVSDK_NGX_Result result = release(handle);
    return result;
}
NVSDK_NGX_Result CallShutdown(VkDevice device) {
    volatile NVSDK_NGX_Result result = shutdown(device);
    return result;
}

template <typename Function> bool Resolve(Function& function, const char* name) {
    function = reinterpret_cast<Function>(reinterpret_cast<void*>(GetProcAddress(Library, name)));
    return function != nullptr;
}

} // namespace

extern "C" __declspec(dllexport) void order1886_nvngx_close() {
    if (Library) FreeLibrary(Library);
    Library = nullptr;
}

extern "C" __declspec(dllexport) DWORD order1886_nvngx_open(const wchar_t* library, OrderNvngxApi* api) {
    if (!library || !api) return ERROR_INVALID_PARAMETER;
    if (Library) return ERROR_ALREADY_INITIALIZED;
    Library = LoadLibraryExW(library, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!Library) return GetLastError() ? GetLastError() : ERROR_MOD_NOT_FOUND;
    if (!Resolve(init, "NVSDK_NGX_VULKAN_Init_Ext2") ||
        !Resolve(create, "NVSDK_NGX_VULKAN_CreateFeature1") ||
        !Resolve(evaluate, "NVSDK_NGX_VULKAN_EvaluateFeature") ||
        !Resolve(release, "NVSDK_NGX_VULKAN_ReleaseFeature") ||
        !Resolve(shutdown, "NVSDK_NGX_VULKAN_Shutdown1")) {
        order1886_nvngx_close();
        return ERROR_PROC_NOT_FOUND;
    }
    *api = {CallInit, CallCreate, CallEvaluate, CallRelease, CallShutdown};
    return ERROR_SUCCESS;
}
