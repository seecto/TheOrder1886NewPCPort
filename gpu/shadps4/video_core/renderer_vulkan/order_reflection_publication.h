// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>

namespace Vulkan {
// Current display interval only. Image IDs are accompanied by their allocation
// incarnations, so a recycled cache slot cannot authorize a different depth/view.
struct OrderReflectionPublication {
    std::uint64_t frame = 0, published_frame = ~std::uint64_t(0);
    std::uint64_t depth_address = 0, depth_uid = 0, source_uid = 0;
    std::uint32_t width = 0, height = 0;
    void NewFrame() {
        ++frame;
        published_frame = ~std::uint64_t(0);
    }
    void Publish(std::uint64_t address, std::uint64_t depth, std::uint64_t source, std::uint32_t w,
                 std::uint32_t h) {
        depth_address = address;
        depth_uid = depth;
        source_uid = source;
        width = w;
        height = h;
        published_frame = frame;
    }
    bool Matches(std::uint64_t address, std::uint64_t current_depth_uid,
                 std::uint64_t current_source_uid, std::uint32_t w, std::uint32_t h,
                 bool opaque_normal_pass) const {
        return opaque_normal_pass && published_frame == frame && address && depth_uid &&
               source_uid && width && height && address == depth_address &&
               current_depth_uid == depth_uid && current_source_uid == source_uid && w == width &&
               h == height;
    }
};
} // namespace Vulkan
