// The neural rendering runtimes this port accepts, and the one reason it gives when there is none.
// Runtimes lists NVIDIA's signed files only, which reach NGX from ORDER1886_NR_DIR: a future
// signed runtime is one more row. The one community file has its own folder and its own route
// (nr_compat.h). No NGX or Vulkan here, so that the rules can be checked without either.
#pragma once
#include <cstdio>
#include <string>
#include <string_view>

namespace order_nr {

struct Runtime {
    const char* version;
    const char* sha256; ///< of nvngx_dlssnr.dll
    unsigned min_architecture; ///< NV_GPU_ARCHITECTURE_ID floor the signed DLL declares
    const char* min_driver;
};
inline constexpr Runtime Runtimes[] = {
    {"310.9.16.0", "2bc19bc09a7b89dd44f73e2ac0108fcc586e2154bdd0830f242f4f040e28789f", 0x1B0,
     "615.0"},
};
// openNR's rebuild of NVIDIA's DLL: unsigned, with the architecture check changed. Accepted only
// from ORDER1886_NR_COMPAT_DIR, for the cards of hw_route.h.
inline constexpr char CommunityHash[] =
    "cdfa6c1ec784867182164c7836f324f087b5c9f374d0c9fe46f54999feabf3ed";

inline const Runtime* Find(std::string_view sha256) noexcept {
    for (const auto& runtime : Runtimes)
        if (sha256 == runtime.sha256) return &runtime;
    return nullptr;
}

// Why the file with this hash is not used, or null when it is one of Runtimes. An empty hash is a
// file that could not be read.
inline const char* FileProblem(std::string_view sha256) noexcept {
    if (sha256.empty()) return "no readable nvngx_dlssnr.dll in ORDER1886_NR_DIR";
    if (sha256 == CommunityHash)
        return "nvngx_dlssnr.dll in ORDER1886_NR_DIR is a modified community file (openNR), not used "
               "from there: it belongs in ORDER1886_NR_COMPAT_DIR";
    return Find(sha256) ? nullptr
                        : "nvngx_dlssnr.dll in ORDER1886_NR_DIR is not the tested 310.9.16.0 file";
}

// Why ORDER1886_NR_COMPAT_DIR's file is not used, or null when it has the hash `pin`.
inline const char* CommunityFileProblem(std::string_view sha256, std::string_view pin) noexcept {
    if (sha256.empty()) return "no readable nvngx_dlssnr.dll in ORDER1886_NR_COMPAT_DIR";
    return sha256 == pin ? nullptr
                         : "nvngx_dlssnr.dll in ORDER1886_NR_COMPAT_DIR is not the pinned openNR file";
}

// Why NGX does not offer the feature with an accepted file. The GPU comes first: a driver update
// cannot change it.
inline std::string Unavailable(bool gpu_unsupported, bool driver_too_old, int available,
                               int feature_init_result) {
    const Runtime& runtime = Runtimes[0];
    char text[200];
    if (gpu_unsupported)
        std::snprintf(text, sizeof(text),
                      "Neural rendering: this GPU is not supported by NVIDIA's %s runtime "
                      "(needs GeForce RTX 50)", runtime.version);
    else if (driver_too_old)
        std::snprintf(text, sizeof(text), "Neural rendering needs NVIDIA driver %s or later",
                      runtime.min_driver);
    else
        std::snprintf(text, sizeof(text),
                      "Neural rendering is not available (NGX available=%d, init result %#x)",
                      available, static_cast<unsigned>(feature_init_result));
    return text;
}

} // namespace order_nr
