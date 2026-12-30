// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 PC Port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted from saxons-kicks/theorder1886-port, 3f1c448be8415f1401f3e234b1c1c593d10c67f6.
#include <cassert>
#include <cstdio>
#include <limits>

#include "video_core/renderer_vulkan/htile_expand.h"

int main() {
    using VideoCore::HtileUncompressedSize;
    // Original 1024x1024x2 cascades, and the doubled 2048x2048x2 cascades.
    assert(HtileUncompressedSize(1024, 1024, 2) == 131072);
    assert(HtileUncompressedSize(2048, 2048, 2) == 524288);
    assert(HtileUncompressedSize(1024, 1024, 1) == 65536);
    assert(HtileUncompressedSize(1920, 800, 1) == 131072);
    assert(HtileUncompressedSize(960, 400, 1) == 32768);
    assert(HtileUncompressedSize(8, 8, 1) == 64 * 64 * 4);
    assert(HtileUncompressedSize(1, 1, 1) == 64 * 64 * 4);
    assert(HtileUncompressedSize(1024, 1024, 0) == 65536);
    assert(HtileUncompressedSize(0, 1024, 1) == 0);
    assert(HtileUncompressedSize(1024, 0, 1) == 0);
    const auto largest = std::numeric_limits<u32>::max();
    assert(HtileUncompressedSize(largest, largest, 1) == (u64{1} << 60));
    assert(HtileUncompressedSize(largest, largest, largest) == 0);

    using VideoCore::HtileDrawExpandEnabled;
    for (const u64 tick : {0ull, 999ull, 1000ull, 1999ull, 2000ull, 3000ull}) {
        assert(!HtileDrawExpandEnabled(0, tick));
        assert(HtileDrawExpandEnabled(1, tick));
    }
    assert(!HtileDrawExpandEnabled(2, 0));
    assert(!HtileDrawExpandEnabled(2, 999));
    assert(HtileDrawExpandEnabled(2, 1000));
    assert(HtileDrawExpandEnabled(2, 1999));
    assert(!HtileDrawExpandEnabled(2, 2000));
    assert(HtileDrawExpandEnabled(2, 3000));
    std::puts("htile-expand ok (CPU range and mode checks)");
}
