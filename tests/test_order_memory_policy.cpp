// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// The video memory rules (order_memory_policy.h): the collector's thresholds per start-up budget,
// and the smaller-card gate on the card's size, which the reference PC (16303 MiB) must not pass.
#include <cassert>
#include <cstdio>
#include "video_core/order_memory_policy.h"

using namespace VideoCore::MemoryPolicy;

int main() {
    // Budget, then trigger, pressure and critical in MiB (VRAM-SCALABILITY.md).
    constexpr std::uint64_t rows[][4] = {
        {3344, 0, 1338, 2675},        {5016, 0, 2006, 4013},        {6684, 0, 2674, 5348},
        {8530, 169, 3615, 6892},      {10435, 1122, 5520, 8797},    {14187, 2997, 9271, 12548},
        {18075, 4941, 13159, 16436},  {21894, 6851, 16979, 20256},  {29398, 10603, 24483, 27760},
    };
    const auto near = [](std::uint64_t bytes, std::uint64_t mib) {
        const std::uint64_t got = bytes / MiB; // the table is rounded
        return got + 1 >= mib && got <= mib + 1;
    };
    for (const auto& row : rows) {
        const auto t = StartThresholds(static_cast<std::int64_t>(row[0] * MiB));
        assert(near(t.trigger, row[1]) && near(t.pressure, row[2]) && near(t.critical, row[3]));
    }

    // The gate takes the device-local heap size. The reference card keeps the start-up
    // thresholds, the full ring and no new check.
    assert(!LowVram(false, 16303 * MiB));
    assert(DeviceRingKeepBlocks(32, false, 16 * MiB) == 32);
    assert(!LowVram(false, 13312 * MiB) && LowVram(false, 13312 * MiB - 1));
    // 12 GB cards with Resizable BAR and without it (the second heap added), and 8 GB.
    assert(LowVram(false, 12288 * MiB) && LowVram(false, 12534 * MiB));
    assert(LowVram(false, 12043 * MiB) && LowVram(false, 8188 * MiB));
    assert(!LowVram(true, 8188 * MiB) && !LowVram(false, 0));
    // A 16 GB card whose budget another program has shrunk is still no smaller card; only its
    // thresholds follow that budget.
    constexpr std::uint64_t card = 16303 * MiB, busy_budget = 6684 * MiB;
    static_assert(!LowVram(false, card));
    assert(StartThresholds(busy_budget).pressure < StartThresholds(14187 * MiB).pressure);

    const auto share = ShareThresholds(7639 * MiB);
    assert(near(share.trigger, 5348) && near(share.pressure, 6493) && near(share.critical, 7257));
    assert(share.trigger < share.pressure && share.pressure < share.critical);

    assert(DeviceRingKeepBlocks(32, true, 16 * MiB) == 8);
    assert(DeviceRingKeepBlocks(4, true, 16 * MiB) == 4); // never more than asked for

    assert(FrameGenNeeded(2) == 900 * MiB && FrameGenNeeded(3) == 932 * MiB);
    assert(FrameGenNeeded(1) == FrameGenNeeded(2));
    std::puts("Memory policy: reference card unchanged; smaller cards follow the live budget");
}
