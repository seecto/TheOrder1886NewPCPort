// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_order_level_recipes.h"
#include "ps4_overlay.h"
#include "video_core/cache_storage.h"
#include "video_core/order_level_identity.h"
#include "video_core/order_level_recipe_options.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include <cstdio>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace Vulkan {
namespace {
OrderLevelIdentity::Probe probe;
uint64_t observed_hash{};
bool ReadGuest(uintptr_t address, void *destination, size_t bytes) {
#ifdef _WIN32
    SIZE_T copied{};
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void *>(address),
                             destination, bytes, &copied) &&
           copied == bytes;
#else
    iovec local{destination, bytes}, remote{reinterpret_cast<void *>(address), bytes};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == ssize_t(bytes);
#endif
}
} // namespace

void ConfigureOrderRecipeImage(const void *image, size_t size) {
    if (!Storage::LevelRecipesRequested())
        return;
    const bool supported =
        probe.Configure({static_cast<const uint8_t *>(image), size}, uintptr_t(image));
    std::printf("Level recipe: native identity layout %s\n",
                supported ? "validated" : "unsupported; explicit level only");
}

void PollOrderLevelRecipes(Rasterizer &rasterizer) {
    if (!Storage::LevelRecipesRequested() || !probe.Configured())
        return;
    const auto snapshot = probe.Read(ReadGuest);
    if (!snapshot || snapshot->hash == observed_hash)
        return;
    observed_hash = snapshot->hash;
    const auto name = OrderLevelIdentity::Name(snapshot->hash);
    auto &db = Storage::DataBase::Instance();
    if (!name.empty() && db.HasLevelRecipes() && db.LevelRecipeLevel() == name)
        return;
    rasterizer.DrainDrawPipe(DrawPipe::ReasonCommands);
    if (name.empty()) {
        rasterizer.GetPipelineCache().WarmUpLevel({}); // pause after publishing old work
        std::printf("Level recipe: unknown native hash=%016llx; recording paused\n",
                    (unsigned long long)snapshot->hash);
        return;
    }
    std::printf(
        "Level recipe: native identity level=%.*s hash=%016llx transition=%u checkpoint=%016llx\n",
        int(name.size()), name.data(), (unsigned long long)snapshot->hash, snapshot->transition,
        (unsigned long long)snapshot->checkpoint);
    // Only atomics are shared with the normal present thread. It keeps drawing
    // the last frame plus the loading overlay; no swapchain calls on this thread.
    Ps4Overlay::SetLoading(true, 0, 0);
    try {
        rasterizer.GetPipelineCache().WarmUpLevel(
            name, [](u32 done, u32 total) { Ps4Overlay::SetLoading(true, done, total); });
    } catch (const std::exception &error) {
        db.SelectLevelRecipes({});
        std::printf("Level recipe: native preload refused: %s\n", error.what());
    }
    Ps4Overlay::SetLoading(false, 0, 0);
}
} // namespace Vulkan
