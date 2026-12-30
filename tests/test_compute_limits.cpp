// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cassert>
#include <fstream>
#include <vector>

#include "video_core/renderer_vulkan/order_compute_limits.h"
#include "video_core/renderer_vulkan/order_vertex_inputs.h"

using Vulkan::ComputeLimits::CheckGrid;
using Vulkan::ComputeLimits::CheckWorkgroup;
using Vulkan::ComputeLimits::Dimensions;

// The guard inspects module declarations and framing. These fixtures are not submitted to Vulkan.
static std::vector<std::uint32_t> Module(Dimensions size) {
    return {
        0x07230203, 0x00010600, 0, 16, 0,
        (5u << 16) | 15u, 5, 3, 0x6e69616d, 0, // OpEntryPoint GLCompute %3 "main"
        (6u << 16) | 16u, 3, 17, size[0], size[1], size[2], // OpExecutionMode %3 LocalSize
    };
}

int main(int argc, char** argv) {
    // Vertex subgroup inputs may have been cached before the emitter correction.
    using Vulkan::VertexSubgroupPolicy::CacheCompatible;
    for (auto builtin : {41u, 4420u}) {
        auto vertex = Module({1, 1, 1});
        vertex.resize(10);
        vertex[6] = 0;
        vertex.insert(vertex.end(), {(4u << 16) | 71u, 7, 11, builtin});
        assert(CacheCompatible(vertex));
        vertex.insert(vertex.end(), {(3u << 16) | 71u, 8, 14});
        assert(CacheCompatible(vertex)); // unrelated target
        vertex[15] = 7;
        assert(!CacheCompatible(vertex));
        vertex[6] = 4; // fragment
        assert(CacheCompatible(vertex));
        vertex[6] = 0;
        vertex[13] = 42; // unrelated builtin
        assert(CacheCompatible(vertex));
        vertex[10] = 0;
        assert(!CacheCompatible(vertex));
    }
    constexpr Dimensions MaxSize{1024, 1024, 64};
    constexpr std::uint32_t MaxInvocations = 1024;
    const auto check = [&](std::span<const std::uint32_t> module) {
        return CheckWorkgroup(module, MaxSize, MaxInvocations);
    };
    assert(check(Module({1024, 1, 1})));
    assert(check(Module({8, 4, 32})));
    assert(!check(Module({2048, 1, 1})));
    assert(!check(Module({32, 33, 1})));
    assert(!check(Module({1, 1, 65})));
    assert(!check(Module({0, 1, 1})));
    assert(!CheckWorkgroup(Module({65536, 65536, 1}), {65536, 65536, 1}, 0xffffffff));

    auto malformed = Module({32, 1, 1});
    malformed.pop_back();
    assert(!check(malformed));
    malformed = Module({32, 1, 1});
    malformed[11] = 4; // mode belongs to a different entry point
    assert(!check(malformed));
    malformed[11] = 3;
    malformed.push_back(0); // zero-size instruction
    assert(!check(malformed));
    malformed = Module({32, 1, 1});
    malformed.insert(malformed.end(), {(6u << 16) | 16u, 3, 17, 16, 1, 1});
    assert(!check(malformed));
    malformed = Module({32, 1, 1});
    malformed[10] = (6u << 16) | 331u; // OpExecutionModeId
    malformed[12] = 38; // LocalSizeId
    assert(!check(malformed));
    malformed = Module({32, 1, 1});
    malformed.insert(malformed.end(), {(4u << 16) | 71u, 4, 11, 25}); // BuiltIn WorkgroupSize
    assert(!check(malformed));

    constexpr Dimensions MaxCount{2147483647, 65535, 65535};
    assert(CheckGrid({0, 0, 0}, MaxCount));
    assert(CheckGrid(MaxCount, MaxCount));
    assert(CheckGrid({4096, 1, 1}, MaxCount));
    assert(!CheckGrid({1, 65536, 1}, MaxCount));
    assert(!CheckGrid({0xffffffff, 1, 1}, MaxCount));

    // A local copy of the known bad shader can be supplied without publishing title data.
    if (argc > 1) {
        std::ifstream blob(argv[1], std::ios::binary);
        std::vector<std::uint32_t> module;
        std::uint32_t word{};
        while (blob.read(reinterpret_cast<char*>(&word), sizeof(word))) {
            module.push_back(word);
        }
        assert(blob.eof() && !blob.gcount());
        const auto rejected = check(module);
        assert(!rejected && (rejected.size == Dimensions{2048, 1, 1}));
        assert(CheckWorkgroup(module, {2048, 1024, 64}, 2048));
    }
}
