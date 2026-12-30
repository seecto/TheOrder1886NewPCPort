// The calls order1886_nvngx.dll makes into the openNR library. That library answers only a
// caller whose module path contains "nvngx.dll", which is why the helper has that name and every
// call into the library comes from its code. No parameter or import is changed.
#pragma once
#include <windows.h>
#include <vulkan/vulkan.h> // the NGX header needs the Vulkan types first
#include <nvsdk_ngx_vk.h>

struct OrderNvngxApi {
    // NVSDK_NGX_VULKAN_Init_Ext2
    NVSDK_NGX_Result (*init)(unsigned long long application, const wchar_t* data_path, VkInstance,
                             VkPhysicalDevice, VkDevice, PFN_vkGetInstanceProcAddr,
                             PFN_vkGetDeviceProcAddr, NVSDK_NGX_Version,
                             const NVSDK_NGX_Parameter*);
    // NVSDK_NGX_VULKAN_CreateFeature1
    NVSDK_NGX_Result (*create)(VkDevice, VkCommandBuffer, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
                               NVSDK_NGX_Handle**);
    // NVSDK_NGX_VULKAN_EvaluateFeature, without a progress callback
    NVSDK_NGX_Result (*evaluate)(VkCommandBuffer, const NVSDK_NGX_Handle*,
                                 const NVSDK_NGX_Parameter*);
    // NVSDK_NGX_VULKAN_ReleaseFeature
    NVSDK_NGX_Result (*release)(NVSDK_NGX_Handle*);
    // NVSDK_NGX_VULKAN_Shutdown1
    NVSDK_NGX_Result (*shutdown)(VkDevice);
};

// The helper's two exports. Open loads `library` (a full path; its imports are searched for in
// System32 only) and fills `api`; it returns a Win32 error code, 0 on success. Close frees the
// library; call it after shutdown.
typedef DWORD (*OrderNvngxOpen)(const wchar_t* library, OrderNvngxApi* api);
typedef void (*OrderNvngxClose)();
