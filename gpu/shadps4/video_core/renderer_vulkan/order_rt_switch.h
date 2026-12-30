// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

/// Ray-traced ambient occlusion, switched while the game runs so its difference can be seen: F8.
/// ORDER1886_RT_AO gives the state at the start, on unless 0. The key acts only with
/// ORDER1886_RT_SWITCH=1.
namespace Vulkan::OrderRtSwitch {

/// What one lighting pass does.
struct Frame {
    bool ambient;         ///< ambient occlusion from rays
    bool scene_occlusion; ///< the port adds its full-resolution occlusion to the game's own
};

class State {
public:
    State(const char* live_setting, const char* ambient_setting)
        : live{live_setting && live_setting[0] == '1'}, on{On(ambient_setting) ? 1u : 0u} {}

    [[nodiscard]] bool Live() const {
        return live;
    }

    /// Any thread. False without live switching: nothing changes.
    bool Toggle() {
        if (!live) {
            return false;
        }
        on.fetch_xor(1u, std::memory_order_relaxed);
        return true;
    }

    /// For unattended tests (ORDER1886_RT_CONTROL); the same as F8 where the state differs.
    void Set(bool ambient) {
        if (live) {
            on.store(ambient ? 1u : 0u, std::memory_order_relaxed);
        }
    }

    /// One reading of the switch, so that a lighting pass cannot see half a change.
    /// Switched off, ambient occlusion goes back to the game's own (characters' capsules only).
    /// Without live switching, ORDER1886_RT_AO=0 keeps the screen-space occlusion as before.
    [[nodiscard]] Frame Resolve(bool occlusion_enabled) const {
        const bool ambient = on.load(std::memory_order_relaxed) != 0;
        return {.ambient = ambient, .scene_occlusion = occlusion_enabled && (ambient || !live)};
    }

    /// The line shown on screen and written to the log.
    int Describe(char* out, std::size_t size) const {
        return std::snprintf(out, size, "F8 ray-traced ambient occlusion: %s",
                             on.load(std::memory_order_relaxed) ? "ON" : "OFF");
    }

private:
    /// Unset or empty is on; otherwise any number but zero.
    static bool On(const char* setting) {
        return !setting || !setting[0] || std::strtof(setting, nullptr) != 0.0f;
    }

    const bool live;
    std::atomic<std::uint32_t> on;
};

inline State& Get() {
    static State state{std::getenv("ORDER1886_RT_SWITCH"), std::getenv("ORDER1886_RT_AO")};
    return state;
}

} // namespace Vulkan::OrderRtSwitch
