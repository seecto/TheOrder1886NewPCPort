// The one NGX session of the process, shared by Super Resolution, frame generation, neural
// rendering and frame warp.
#pragma once
#include "../shim/order1886_upscale.h"
#include <windows.h>
#include <nvsdk_ngx_helpers_vk.h>
#include <mutex>
#include <string>

namespace order_ngx {

// Serialises NGX's global API. Held around every call below.
extern std::mutex Mutex;

// Lower-case SHA-256 of a file, empty when it cannot be read.
std::string FileHash(const std::wstring& path);
// The folder of the provider DLL.
bool PluginDirectory(wchar_t (&path)[MAX_PATH]) noexcept;

// ORDER1886_NR_DIR, only when its nvngx_dlssnr.dll is the pinned file; else null. The folder is
// read in place. Checked once.
const wchar_t* NrDirectory() noexcept;
// Why NrDirectory() is null.
const char* NrDirectoryProblem() noexcept;
// Why the folder's nvngx_latewarp.dll cannot be used, or null. Checked once.
const char* LatewarpProblem() noexcept;
// Feature search path: the plugin's own folder (or ORDER1886_DLSS_DIR) first, then
// ORDER1886_WARP_DIR when its file is the tested one, then NrDirectory(). Returns the count.
unsigned SearchPaths(const wchar_t* (&paths)[3], wchar_t (&plugin)[MAX_PATH]) noexcept;

// Initialises NGX for the first user. A second user must pass the same device.
NVSDK_NGX_Result Acquire(const OrderUpscaleDevice& device) noexcept;
// Shuts NGX down with the last user.
void Release() noexcept;

// What NGX says this GPU and driver can do with `feature`, before any session. Mutex held.
NVSDK_NGX_Result Requirements(VkInstance instance, VkPhysicalDevice physical,
                              NVSDK_NGX_Feature feature,
                              NVSDK_NGX_FeatureRequirement& requirement) noexcept;
// The Vulkan loader asked which extensions exist; null for the process's vulkan-1.dll. Tests
// supply their own.
extern PFN_vkGetInstanceProcAddr Loader;

} // namespace order_ngx
