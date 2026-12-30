// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace Vulkan::ProcessExit {
// Fence submitted work before _Exit by default. Only the exact opt-out restores
// the previous immediate exit; malformed/empty values must not disable safety.
inline bool DrainRequested(const char* value) {
    return !(value && value[0] == '0' && value[1] == '\0');
}

// Clock/pause injection keeps timeout admission testable without a device or sleeps.
template <typename TryLock, typename Clock, typename Pause, typename Deadline>
bool AcquireUntil(TryLock&& try_lock, Clock&& now, Pause&& pause, Deadline deadline) {
    while (now() < deadline) {
        if (try_lock())
            return true;
        pause();
    }
    return false;
}
} // namespace Vulkan::ProcessExit
