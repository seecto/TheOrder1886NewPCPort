// The architecture of the NVIDIA cards, from the driver's own nvapi64.dll in System32. Vulkan
// reports no architecture. Reached only when an openNR or DLSS INT8 folder is named.
#include "hw_route.h"
#include <windows.h>

namespace order_hw {
namespace {

std::vector<Gpu> Query() {
    std::vector<Gpu> gpus;
    const HMODULE library = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!library) return gpus;
    // Interface numbers and layouts of NVIDIA's public NvAPI headers.
    using Interface = void*(__cdecl*)(unsigned);
    using Plain = int(__cdecl*)();
    using Enumerate = int(__cdecl*)(void* (&)[64], unsigned*);
    using Name = int(__cdecl*)(void*, char (&)[64]);
    using Identifiers = int(__cdecl*)(void*, unsigned*, unsigned*, unsigned*, unsigned*);
    struct ArchInfo {
        unsigned version, architecture, implementation, revision;
    };
    using Architecture = int(__cdecl*)(void*, ArchInfo*);
    const auto query = reinterpret_cast<Interface>(
        reinterpret_cast<void*>(GetProcAddress(library, "nvapi_QueryInterface")));
    if (query) {
        const auto initialize = reinterpret_cast<Plain>(query(0x0150E828u));
        const auto unload = reinterpret_cast<Plain>(query(0xD22BDD7Eu));
        const auto enumerate = reinterpret_cast<Enumerate>(query(0xE5AC921Fu));
        const auto full_name = reinterpret_cast<Name>(query(0xCEEE8E9Fu));
        const auto identifiers = reinterpret_cast<Identifiers>(query(0x2DDFB66Eu));
        const auto architecture = reinterpret_cast<Architecture>(query(0xD8265D24u));
        if (initialize && enumerate && full_name && identifiers && architecture && !initialize()) {
            void* handles[64]{};
            unsigned count = 0;
            if (!enumerate(handles, &count))
                for (unsigned n = 0; n < count && n < 64; ++n) {
                    char name[64]{};
                    unsigned device = 0, subsystem = 0, revision = 0, extended = 0;
                    ArchInfo info{unsigned(sizeof(ArchInfo)) | (2u << 16)};
                    if (identifiers(handles[n], &device, &subsystem, &revision, &extended)) continue;
                    full_name(handles[n], name);
                    name[63] = 0;
                    if (architecture(handles[n], &info)) info.architecture = 0;
                    Gpu gpu;
                    gpu.vendor = Nvidia;
                    gpu.device = device >> 16;
                    gpu.architecture = info.architecture;
                    gpu.name = name;
                    gpus.push_back(gpu);
                }
            if (unload) unload();
        }
    }
    FreeLibrary(library);
    return gpus;
}

} // namespace

std::vector<Gpu> (*Gpus)() = Query;

} // namespace order_hw
