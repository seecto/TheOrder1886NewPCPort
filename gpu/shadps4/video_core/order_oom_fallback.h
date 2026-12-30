// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Where an allocation goes when video memory is full, apart from Vulkan so it can be tested.
// Nothing here changes an allocation that succeeds at the first try. The order (system memory
// first, then a reserve kept at start when asked for) follows Supermedo/bloodborne_pc 17b8264
// (buffer_cache.cpp, image.cpp). Sparse backing is never returned here, so their slab allocator
// is not taken: the reserve is handed out once, front to back.
#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

namespace VideoCore::OomFallback {

/// The memory types of `type_bits` that live outside `primary`'s heap. `heap_of(type)` names a
/// type's heap. Sparse buffers accept such a type on AMD and Intel, not on NVIDIA.
template <class HeapOf>
constexpr std::uint32_t OtherHeapTypes(std::uint32_t type_bits, std::uint32_t primary,
                                       HeapOf&& heap_of) {
    std::uint32_t types = 0;
    for (std::uint32_t type = 0; type < 32; ++type) {
        if (((type_bits >> type) & 1) && heap_of(type) != heap_of(primary)) {
            types |= 1u << type;
        }
    }
    return types;
}

/// Video memory to keep aside at start for sparse backing: none unless the player asks for some
/// (ORDER1886_VRAM_RESERVE_MB), and at most a quarter of the heap.
constexpr std::uint64_t ReserveSize(std::uint64_t asked_mib, std::uint64_t heap_size,
                                    std::uint64_t block_size) {
    const std::uint64_t size = std::min(std::min<std::uint64_t>(asked_mib, 1ull << 20) << 20,
                                        heap_size / 4);
    return size - size % block_size;
}

struct Reserve {
    std::uint64_t size = 0, used = 0;

    /// The offset of `bytes` more of the reserve, if they fit.
    constexpr std::optional<std::uint64_t> Take(std::uint64_t bytes) {
        if (bytes > size - used) {
            return std::nullopt;
        }
        const std::uint64_t offset = used;
        used += bytes;
        return offset;
    }
};

struct Placement {
    bool from_reserve;
    std::uint32_t type;   ///< the memory type allocated, when not from the reserve
    std::uint64_t offset; ///< into the reserve, when from it
};

/// `allocate(type)` allocates `bytes` of that type and returns false when its heap is full.
/// Tries `primary`, then `other_types`, then the reserve.
template <class Allocate>
std::optional<Placement> Place(std::uint64_t bytes, std::uint32_t primary,
                               std::uint32_t other_types, Reserve& reserve, Allocate&& allocate) {
    if (allocate(primary)) {
        return Placement{false, primary, 0};
    }
    for (std::uint32_t type = 0; type < 32; ++type) {
        if (((other_types >> type) & 1) && allocate(type)) {
            return Placement{false, type, 0};
        }
    }
    if (const auto offset = reserve.Take(bytes)) {
        return Placement{true, primary, *offset};
    }
    return std::nullopt;
}

/// An image: within the budget, then past it, then in system memory, moving on only when
/// `create(past_budget, system_memory)` returns `full`.
template <class Result, class Create>
Result CreateImage(Result full, Create&& create) {
    Result result = create(false, false);
    if (result == full) {
        result = create(true, false);
    }
    if (result == full) {
        result = create(true, true);
    }
    return result;
}

} // namespace VideoCore::OomFallback
