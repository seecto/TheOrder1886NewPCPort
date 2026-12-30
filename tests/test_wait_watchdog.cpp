// SPDX-License-Identifier: GPL-2.0-or-later
// CPU-only, no Vulkan instance. Exercise real wait decisions and fatal exit paths.
#include "video_core/renderer_vulkan/vk_present_wait.h"
#include <cassert>
#include <string_view>
struct Simulated {
    unsigned& calls;
    bool lost;
    vk::Result waitForFences(vk::Fence, bool all, u64 ns) const {
        assert(all && ns == 2'000'000'000);
        assert(calls < 3);
        if (++calls < 3) return vk::Result::eTimeout;
        return lost ? vk::Result::eErrorDeviceLost : vk::Result::eSuccess;
    }
};
int main(int argc, char** argv) {
    using namespace Vulkan::WaitWatchdog;
    const std::string_view mode = argc == 2 ? argv[1] : "retry";
    if (mode == "pending") {
        const auto value = Observe(
            {.operation = "blocked wait", .object = 123, .target = 456, .observed = 455},
            [] {
                std::this_thread::sleep_for(std::chrono::seconds(5));
                std::fputs("call returned\n", stderr);
                return vk::Result::eSuccess;
            });
        assert(value == vk::Result::eSuccess);
        return 0;
    }
    if (mode == "blocked") {
        Fail({.operation="simulated blocked fault", .result=vk::Result::eErrorDeviceLost},
             [] { std::this_thread::sleep_for(std::chrono::seconds(30)); });
    }
    unsigned calls = 0;
    WaitFence(Simulated{calls, mode == "fatal"}, {}, {}, "simulated fence");
    assert(calls == 3 && mode == "retry");
}
