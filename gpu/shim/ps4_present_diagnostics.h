// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <string_view>

namespace Ps4PresentDiagnostics {
inline constexpr uint32_t MaxExperimentImages = 8;
// No signs, whitespace, trailing data, wraparound, or unbounded allocation requests.
inline bool ImageCount(std::string_view text, uint32_t minimum, uint32_t maximum,
                       uint32_t& result) {
    if (text.empty() || minimum > MaxExperimentImages ||
        (maximum && maximum < minimum)) return false;
    uint32_t value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
        value == 0 || value > MaxExperimentImages) return false;
    result = std::clamp(value, minimum, maximum ? std::min(maximum, MaxExperimentImages)
                                              : MaxExperimentImages);
    return true;
}
} // namespace Ps4PresentDiagnostics
