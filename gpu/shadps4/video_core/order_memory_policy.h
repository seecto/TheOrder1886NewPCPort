// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Video memory rules, apart from Vulkan so they can be tested. The smaller-card rules apply to a
// discrete GPU with under 13 GiB of device-local memory; the start-up budget sets the thresholds.
#pragma once

#include <algorithm>
#include <cstdint>

namespace VideoCore::MemoryPolicy {

constexpr std::uint64_t MiB = 1ull << 20;
/// Between the 12 and 16 GiB cards. A 12 GiB card reports up to 12288 MiB, plus about 246 MiB as a
/// second device-local heap without Resizable BAR.
constexpr std::uint64_t LowVramSize = 13312 * MiB;

/// `device_local_size` is the summed size of the device-local heaps. The card's size decides, not
/// a budget: the driver (Windows) grants less while other programs hold video memory.
constexpr bool LowVram(bool integrated, std::uint64_t device_local_size) {
    return !integrated && device_local_size != 0 && device_local_size < LowVramSize;
}

struct GcThresholds {
    std::uint64_t trigger, pressure, critical; ///< bytes of use
};

/// The image collector's thresholds from the start-up budget.
constexpr GcThresholds StartThresholds(std::int64_t budget) {
    using std::int64_t;
    constexpr int64_t default_pressure = 1536 * int64_t(MiB), default_critical = 3072 * int64_t(MiB),
                      target = 8192 * int64_t(MiB), mib = int64_t(MiB);
    const int64_t min_spacing_expected = budget - 1024 * mib;
    const int64_t min_spacing_critical = budget - 512 * mib;
    const int64_t mem_threshold = std::min(budget, target);
    const int64_t min_vacancy_expected = (6 * mem_threshold) / 10;
    const int64_t min_vacancy_critical = (2 * mem_threshold) / 10;
    // Taken from upstream shadPS4: the floor has to follow the device. With fixed defaults a
    // sub-6 GB budget got a critical threshold above the whole budget, so the critical pass could
    // never fire and the pressure pass started later than the driver allows.
    const int64_t min_pressure_floor = std::clamp(budget / 4, 256 * mib, default_pressure);
    const int64_t min_critical_floor = std::clamp(budget / 2, 512 * mib, default_critical);
    return {
        static_cast<std::uint64_t>((budget - mem_threshold) / 2),
        static_cast<std::uint64_t>(std::max(
            std::min(budget - min_vacancy_expected, min_spacing_expected), min_pressure_floor)),
        static_cast<std::uint64_t>(std::max(
            std::min(budget - min_vacancy_critical, min_spacing_critical), min_critical_floor)),
    };
}

/// 70/85/95 % of the budget the driver grants now: integrated GPUs, smaller cards, and
/// ORDER1886_GC_BUDGET_MB. On those the start-up thresholds would evict while memory is free.
constexpr GcThresholds ShareThresholds(std::uint64_t budget) {
    return {budget / 10 * 7, budget / 100 * 85, budget / 100 * 95};
}

/// Idle blocks of the device-local staging ring to keep: at most 128 MiB on a smaller card.
constexpr std::uint64_t DeviceRingKeepBlocks(std::uint64_t keep_blocks, bool low_vram,
                                             std::uint64_t block_size) {
    return low_vram ? std::min(keep_blocks, 128 * MiB / block_size) : keep_blocks;
}

/// What DLSS Frame Generation should find free before it is created: 651 MiB was measured at 2x
/// and 683 MiB at 3x (3840x2160), with room to spare.
constexpr std::uint64_t FrameGenNeeded(std::uint32_t multiplier) {
    return (900 + 32ull * (std::max(multiplier, 2u) - 2)) * MiB;
}

} // namespace VideoCore::MemoryPolicy
