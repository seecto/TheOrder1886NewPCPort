// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace VideoCore {

// Direct access only replaces the linear temporary. Keep both guest buffer
// operations even when source and destination descriptors have equal sizes.
struct HdrTileRange {
    std::uint32_t width, height, pitch, mip_height, mip_bytes, bytes;
    std::uint32_t levels, layers, samples, guest_samples, backing_samples;
    std::uint64_t offset, capacity, alignment, max_range;

    constexpr bool Complete() const {
        constexpr std::uint32_t Bytes = 3840u * 1600u * 8u;
        return width == 3840 && height == 1600 && pitch == width && mip_height == height &&
               mip_bytes == Bytes && bytes == Bytes && levels == 1 && layers == 1 &&
               samples == 1 && guest_samples == 1 && backing_samples == 1 && alignment &&
               offset % alignment == 0 && bytes <= max_range && offset <= capacity &&
               bytes <= capacity - offset;
    }
};

} // namespace VideoCore
