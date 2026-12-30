// Which graphics card gets which optional runtime. Plain values only: no NGX, Vulkan or NvAPI
// here, so that a table of simulated cards can check every rule without the hardware.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace order_hw {

constexpr uint32_t Nvidia = 0x10de;
// NV_GPU_ARCHITECTURE_ID of the RTX generations (20, 30, 40, 50).
constexpr unsigned Turing = 0x160, Ampere = 0x170, Ada = 0x190, Blackwell = 0x1B0;
// The oldest driver the openNR route is offered on.
constexpr unsigned CommunityDriverMajor = 610, CommunityDriverMinor = 88;

struct Gpu {
    uint32_t vendor{}, device{};
    unsigned architecture{}; ///< 0 when it could not be read
    std::string name;
    unsigned driver_major{}, driver_minor{};
};

// GTX 16 cards share Turing's architecture but have no tensor cores; their names say GTX.
inline bool Rtx(const Gpu& gpu) noexcept {
    return gpu.vendor == Nvidia && gpu.name.find("RTX") != std::string::npos;
}
inline bool CommunityDriver(const Gpu& gpu) noexcept {
    return gpu.driver_major > CommunityDriverMajor ||
           (gpu.driver_major == CommunityDriverMajor && gpu.driver_minor >= CommunityDriverMinor);
}

enum class NrRoute { Signed, Community, Refused };
struct NrChoice {
    NrRoute route;
    const char* reason; ///< why Refused, else null
};

// Only asked when ORDER1886_NR_COMPAT_DIR is set. `compat_problem` is null when that folder holds
// the pinned openNR file; `signed_usable` when ORDER1886_NR_DIR holds NVIDIA's signed one.
// Signed stands for the route the port had before openNR, with its own messages.
inline NrChoice ChooseNr(const Gpu& gpu, const char* compat_problem, bool signed_usable,
                         bool force) noexcept {
    const bool older = Rtx(gpu) && gpu.architecture >= Turing && gpu.architecture < Blackwell;
    const bool forced = force && Rtx(gpu) && gpu.architecture >= Blackwell;
    if (!older && !forced) {
        if (signed_usable) return {NrRoute::Signed, nullptr};
        if (!Rtx(gpu))
            return {NrRoute::Refused, "openNR neural rendering needs a GeForce RTX 20, 30 or 40 card"};
        if (!gpu.architecture)
            return {NrRoute::Refused,
                    "openNR is not used: this GPU's architecture could not be read from the driver"};
        if (gpu.architecture < Turing)
            return {NrRoute::Refused, "openNR neural rendering needs a GeForce RTX 20, 30 or 40 card"};
        return {NrRoute::Refused,
                "openNR is for GeForce RTX 20, 30 and 40: this card needs NVIDIA's signed runtime in "
                "ORDER1886_NR_DIR"};
    }
    if (compat_problem) return {NrRoute::Refused, compat_problem};
    if (!CommunityDriver(gpu))
        return {NrRoute::Refused, "openNR neural rendering needs NVIDIA driver 610.88 or later"};
    return {NrRoute::Community, nullptr};
}

// Why the DLSS INT8 package is not loaded, or null. It hooks NGX for the whole process before any
// Vulkan device exists, so every NVIDIA card of the PC must be one it is for.
inline const char* Int8Problem(const std::vector<Gpu>& gpus, bool force) noexcept {
    bool any = false;
    for (const auto& gpu : gpus) {
        if (gpu.vendor != Nvidia) continue;
        any = true;
        if (!Rtx(gpu) || gpu.architecture < Turing || (gpu.architecture >= Ada && !force))
            return "DLSS INT8 is for GeForce RTX 20 and 30 cards";
    }
    return any ? nullptr : "DLSS INT8 needs a GeForce RTX 20 or 30 card; the driver reports none";
}

// Why the MFG Unlocker is not loaded, or null. It patches DLSS-G for the whole process, so every
// NVIDIA card of the PC must be an RTX 40.
inline const char* MfgProblem(const std::vector<Gpu>& gpus) noexcept {
    bool any = false;
    for (const auto& gpu : gpus) {
        if (gpu.vendor != Nvidia) continue;
        any = true;
        if (!Rtx(gpu) || gpu.architecture < Ada || gpu.architecture >= Blackwell)
            return "it is for GeForce RTX 40 cards";
    }
    return any ? nullptr : "it needs a GeForce RTX 40 card; the driver reports none";
}

// The most generated frames DLSS-G is said to offer: NGX's own answer. The unlocker patches from
// its own worker, so NGX can still answer 1 on a card where DLSS-G was patched; 3 is reported then,
// but only when `unlocked` is known (mfg.h), not merely because the library is loaded.
inline int FrameCountMax(int reported, bool unlocked) noexcept {
    return unlocked && reported == 1 ? 3 : reported;
}

// The NVIDIA cards with their architecture (NvAPI, gpu_query.cpp); empty when it cannot be asked.
// Tests replace it.
extern std::vector<Gpu> (*Gpus)();

} // namespace order_hw
