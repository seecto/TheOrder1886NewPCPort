// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 PC Port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted from saxons-kicks/theorder1886-port, 3f1c448be8415f1401f3e234b1c1c593d10c67f6.
#pragma once

#include <algorithm>
#include <limits>

#include "common/alignment.h"
#include "common/types.h"

namespace VideoCore {

// One u32 per 8x8-pixel tile, with both tile-grid dimensions padded to 64 tiles,
// times the array layers. Reject overflow rather than expanding an unrelated range.
[[nodiscard]] inline u64 HtileUncompressedSize(u32 width, u32 height, u32 layers) {
    const u64 tiles_x = Common::AlignUp((u64(width) + 7) / 8, u64{64});
    const u64 tiles_y = Common::AlignUp((u64(height) + 7) / 8, u64{64});
    const u64 count = std::max<u32>(layers, 1u);
    if (!tiles_x || !tiles_y || tiles_x > std::numeric_limits<u64>::max() / tiles_y / 4 / count) {
        return 0;
    }
    return tiles_x * tiles_y * 4 * count;
}

// Mode 2 changes the draw-time operation, not a post-process brightness slider.
// Fresh mode-0/1 launches remain the reference if a skipped metadata clear retains
// a previous phase's GPU words.
[[nodiscard]] inline bool HtileDrawExpandEnabled(u32 mode, u64 elapsed_ms) {
    return mode == 2 ? (elapsed_ms / 1000) % 2 != 0 : mode != 0;
}

} // namespace VideoCore
