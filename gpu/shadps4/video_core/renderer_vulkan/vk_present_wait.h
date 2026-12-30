// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <chrono>
#include <source_location>
#include "video_core/renderer_vulkan/vk_wait_watchdog.h"

namespace Vulkan::WaitWatchdog {
// A timeout reports lack of progress. Only success releases a presentation resource.
template<class Device>
inline void WaitFence(Device device, vk::Fence fence, vk::Queue queue,
                      const char* operation,
                      std::source_location caller = std::source_location::current()) {
    for (;;) {
        const auto start = std::chrono::steady_clock::now();
        const auto result = Observe(
            {.operation = operation, .queue = queue, .object = HandleValue(fence),
             .target = 1, .caller = caller},
            [&] { return device.waitForFences(fence, true, SliceNs); });
        const bool ready = result == vk::Result::eSuccess;
        if (ready && std::chrono::steady_clock::now() - start < std::chrono::nanoseconds(SliceNs))
            return;
        const auto handle = HandleValue(fence);
        if (!ready && result != vk::Result::eTimeout) {
            Fail({.operation = operation, .result = result, .queue = queue, .object = handle,
                  .target = 1, .caller = caller});
        }
        Report({.operation = operation, .result = result, .queue = queue, .object = handle,
                .target = 1, .observed = ready ? 1u : 0u, .caller = caller});
        if (ready) return;
    }
}
} // namespace Vulkan::WaitWatchdog
