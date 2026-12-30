// Neural rendering on GeForce RTX 20, 30 and 40 with the community openNR file that the player
// put in ORDER1886_NR_COMPAT_DIR: a modified, unsigned copy of NVIDIA's library. The NGX core does
// not load it, so its own exports are called through order1886_nvngx.dll; NGX's parameter maps
// still come from the core. The folder is never added to NGX's search paths.
#pragma once
#include "hw_route.h"
#include "ngx_session.h"
#include "nvngx_helper.h"
#include <string>

namespace order_compat {

// The SHA-256 the file must have. Tests substitute their fake library's.
extern const char* Pin;

bool Requested() noexcept; ///< ORDER1886_NR_COMPAT_DIR is set
// The route for this card (hw_route.h), from the folders, the driver and ORDER1886_NR_COMPAT_FORCE.
order_hw::NrChoice Choose(const VkPhysicalDeviceProperties& properties);
order_hw::Gpu Identify(const VkPhysicalDeviceProperties& properties);

// Mutex (order_ngx) held for all below. Loads and initialises the library for the first user; the
// NGX core session must already be held. `message` is filled on failure.
NVSDK_NGX_Result Open(const OrderUpscaleDevice& device, std::string& message);
const OrderNvngxApi& Api() noexcept; ///< valid between Open and the matching Close
// With the last user: shuts the library down and unloads it. Call before order_ngx::Release().
void Close() noexcept;

} // namespace order_compat
