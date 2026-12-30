// How many frames DLSS-G is asked for between two real ones: what the player chose, within what
// the capability offers. Plain values only, so a test can drive it with a provider of its own.
#pragma once
#include <algorithm>
#include <cstdint>

struct OrderFgLimit {
    static constexpr uint32_t MaxGenerated = 3; ///< 4x
    uint32_t most = MaxGenerated;               ///< the capability's multi_frame_max, once known
    bool stepped_down = false;                  ///< more than one has failed: 2x only
    bool raised = false;                        ///< `most` is an unlocker's, not the provider's own
    bool failed_once = false;                   ///< the last attempt at more than one failed

    void Offered(int32_t multi_frame_max, bool by_unlocker = false) {
        raised = by_unlocker;
        most = stepped_down ? 1u : uint32_t(std::max(multi_frame_max, 1));
    }
    uint32_t Wanted(int chosen) const {
        return std::clamp<uint32_t>(chosen > 0 ? uint32_t(chosen) : 1u, 1u,
                                    std::min(most, MaxGenerated));
    }
    /// Every frame asked for was dispatched.
    void Dispatched() {
        failed_once = false;
    }
    /// A dispatch asking for `count` frames failed. True when it goes down to one, which is not a
    /// failure of frame generation: at once with an unlocker's maximum, otherwise when the attempt
    /// before it failed too. False when it counts as a failure and the same count is tried again.
    bool StepDown(uint32_t count) {
        if (count <= 1) {
            return false;
        }
        if (!raised && !failed_once) {
            failed_once = true;
            return false;
        }
        stepped_down = true;
        most = 1;
        return true;
    }
};
