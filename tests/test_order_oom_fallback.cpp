// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// The out-of-video-memory rules (order_oom_fallback.h) on simulated memory layouts. It tests the
// rules, not BufferCache or UniqueImage, and no real allocation fails here.
#include <cassert>
#include <cstdio>
#include <vector>
#include "video_core/order_oom_fallback.h"

using namespace VideoCore;
using namespace VideoCore::OomFallback;

int main() {
    constexpr std::uint64_t MiB = 1ull << 20, Block = 64 << 10;
    // Heap 0 is video memory, heap 1 system memory. Types: 0 system, 1 video.
    const auto heap_of = [](std::uint32_t type) { return type == 1 ? 0u : 1u; };

    // NVIDIA: sparse buffers accept video memory only. AMD and Intel accept system memory too.
    assert(OtherHeapTypes(0b10, 1, heap_of) == 0);
    assert(OtherHeapTypes(0b11, 1, heap_of) == 0b01);

    // The reserve: none unless asked for, whatever the card; never more than a quarter of it.
    for (const std::uint64_t card_mib : {2048, 8192, 12288, 16303}) {
        assert(ReserveSize(0, card_mib * MiB, Block) == 0);
    }
    assert(ReserveSize(512, 8192 * MiB, Block) == 512 * MiB);
    assert(ReserveSize(4096, 8192 * MiB, Block) == 2048 * MiB);
    assert(ReserveSize(~0ull, 8192 * MiB, Block) == 2048 * MiB);
    assert(ReserveSize(512, 1000 * MiB, Block) % Block == 0);

    std::vector<std::uint32_t> asked;
    std::uint32_t full = 0; // the types whose heap is full
    const auto allocate = [&](std::uint32_t type) {
        asked.push_back(type);
        return ((full >> type) & 1) == 0;
    };

    // Room in video memory: one allocation of the primary type, the reserve untouched.
    Reserve reserve{.size = 512 * MiB};
    auto placed = Place(100 * MiB, 1, 0b01, reserve, allocate);
    assert(placed && !placed->from_reserve && placed->type == 1 && reserve.used == 0);
    assert(asked == std::vector<std::uint32_t>{1});

    // Full NVIDIA card: the reserve, front to back, until it is used up.
    full = 0b10;
    placed = Place(200 * MiB, 1, 0, reserve, allocate);
    assert(placed && placed->from_reserve && placed->offset == 0);
    placed = Place(300 * MiB, 1, 0, reserve, allocate);
    assert(placed && placed->from_reserve && placed->offset == 200 * MiB);
    assert(!Place(13 * MiB, 1, 0, reserve, allocate));
    placed = Place(12 * MiB, 1, 0, reserve, allocate);
    assert(placed && placed->offset == 500 * MiB && reserve.used == reserve.size);

    // Full AMD card: system memory.
    Reserve none;
    asked.clear();
    placed = Place(100 * MiB, 1, 0b01, none, allocate);
    assert(placed && !placed->from_reserve && placed->type == 0);
    assert((asked == std::vector<std::uint32_t>{1, 0}));
    full = 0b11;
    assert(!Place(100 * MiB, 1, 0b01, none, allocate));

    // Images: within budget, past it, in system memory; other errors stop at once.
    constexpr int Ok = 0, Full = -2, Lost = -4;
    const auto image = [&](std::vector<int> results) {
        std::vector<std::pair<bool, bool>> tries;
        const int result = CreateImage(Full, [&](bool past_budget, bool system_memory) {
            tries.emplace_back(past_budget, system_memory);
            return results.at(tries.size() - 1);
        });
        return std::pair{result, tries};
    };
    using Tries = std::vector<std::pair<bool, bool>>;
    assert((image({Ok}) == std::pair{Ok, Tries{{false, false}}}));
    assert((image({Full, Ok}) == std::pair{Ok, Tries{{false, false}, {true, false}}}));
    assert((image({Full, Full, Ok}) ==
            std::pair{Ok, Tries{{false, false}, {true, false}, {true, true}}}));
    assert(image({Full, Full, Full}).first == Full);
    assert((image({Lost}) == std::pair{Lost, Tries{{false, false}}}));

    std::puts("out of video memory: ok");
}
