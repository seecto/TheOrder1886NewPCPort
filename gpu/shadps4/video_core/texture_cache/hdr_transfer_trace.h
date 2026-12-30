// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include "ps4_toggles.h"
#include "video_core/texture_cache/image.h"

namespace VideoCore::HdrTransferTrace {

inline bool Enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("ORDER1886_HDR_ROUND_TRIP_TRACE");
        return value && value[0] == '1' && value[1] == 0;
    }();
    return enabled;
}

// CPU recording time only. Keep the display frame, submission and guest range separate.
inline void Record(const char* event, u64 tick, u64 addr, u64 bytes, u64 related,
                   const Image* image = nullptr) {
    using Clock = std::chrono::steady_clock;
    static const auto start = Clock::now();
    static std::atomic_uint count{};
    const auto frame = Ps4Stats::gpu_frames.load(std::memory_order_relaxed);
    if (frame > 4096 || count.load(std::memory_order_relaxed) >= 65536) {
        return;
    }
    const auto seq = count.fetch_add(1, std::memory_order_relaxed);
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start);
    std::printf("HDR_TRANSFER seq=%u us=%lld frame=%llu tick=%llu event=%s addr=%llx "
                "bytes=%llu related=%llx uid=%llu flags=%x pitch=%u tile=%u tiled=%u "
                "samples=%u mips=%u layers=%u\n",
                seq, static_cast<long long>(us.count()), frame, tick, event, addr, bytes, related,
                image ? image->image_uid : 0, image ? u32(image->flags) : 0,
                image ? image->info.pitch : 0, image ? u32(image->info.tile_mode) : 0,
                image ? u32(image->info.props.is_tiled) : 0, image ? image->info.guest_samples : 0,
                image ? image->info.resources.levels : 0, image ? image->info.resources.layers : 0);
}

inline void Target(const char* event, u64 tick, const Image& image, u64 related = 0) {
    const auto& i = image.info;
    if (Enabled() && i.size.width == 3840 && i.size.height == 1600 &&
        i.pixel_format == vk::Format::eR16G16B16A16Sfloat) {
        Record(event, tick, i.guest_address, i.guest_size, related, &image);
    }
}

} // namespace VideoCore::HdrTransferTrace
