// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace Shader::Backend::SPIRV {

// This menu kernel copies two blocks of 2048 vec4s, separated by a workgroup
// barrier between the reads and writes. Keep the original group index, loop
// stride, bounds and dynamic buffer offsets. Each lane also handles lane+1024.
// The extra scalar values stay in SSA across the same workgroup barrier.
inline bool LowerOrderMenuCopy(std::uint64_t program, std::vector<std::uint32_t>& words) {
    using Word = std::uint32_t;
    if (program != 0x0cecc7fe9561286bULL || words.size() != 1615) {
        return false;
    }
    // Pin the entire audited emission, including types, constants and def-use
    // order. Never assume a different permutation has the same copy semantics.
    std::uint64_t signature = 14695981039346656037ULL;
    for (const Word word : words) {
        signature = (signature ^ word) * 1099511628211ULL;
    }
    if (signature != 0x428268dc9ad694a4ULL) {
        return false; // The device admission check rejects unsupported sizes.
    }
    constexpr Word OpExecutionMode = 16, OpConstant = 43, OpLoad = 61, OpStore = 62;
    constexpr Word OpAccessChain = 65, OpDecorate = 71, OpIAdd = 128, OpControlBarrier = 224;
    constexpr Word float_type = 8, uint_type = 10, float_ptr = 58;
    constexpr Word src = 59, dst = 71, stride_in_words = 204;
    std::vector<Word> out(words.begin(), words.begin() + 5);
    Word next = words[3];
    std::array<Word, 8> extra{};
    unsigned reads = 0, writes = 0;
    bool barrier = false, resized = false, ordered = false;
    for (std::size_t i = 5; i < words.size();) {
        const auto* p = words.data() + i;
        const Word count = *p >> 16, op = *p & 0xffff;
        if (!count || count > words.size() - i) {
            return false;
        }
        const auto start = out.size();
        out.insert(out.end(), p, p + count);
        if (op == OpExecutionMode && count == 6 && p[2] == 17 && p[3] == 2048) {
            out[start + 3] = 1024;
            resized = true;
        } else if (op == OpConstant && count == 4 && p[2] == 163 && p[3] == 0x108) {
            out[start + 3] |= 0x40; // UniformMemory covers SSBO aliasing.
            ordered = true;
        } else if (op == OpDecorate && count == 3 && p[1] == src && p[2] == 24) {
            // Both descriptor views may point into the same storage. A read-only
            // view can be hoisted or sunk across the SSBO barrier by the driver.
            out[start + 2] = 23; // Coherent, matching the destination.
        } else if (op == OpControlBarrier) {
            if (barrier || reads != extra.size()) {
                return false;
            }
            barrier = true;
        } else if (op == OpAccessChain && count == 6 && p[1] == float_ptr) {
            if (p[3] != (barrier ? dst : src) || (barrier ? writes : reads) >= extra.size()) {
                return false;
            }
            const Word index = next++, ptr = next++;
            out.insert(out.end(), {(5u << 16) | OpIAdd, uint_type, index, p[5], stride_in_words,
                                   (6u << 16) | OpAccessChain, float_ptr, ptr, p[3], p[4], index});
            if (!barrier) {
                const Word value = next++;
                extra[reads++] = value;
                out.insert(out.end(), {(4u << 16) | OpLoad, float_type, value, ptr});
            } else {
                out.insert(out.end(), {(3u << 16) | OpStore, ptr, extra[writes++]});
            }
        }
        i += count;
    }
    if (!resized || !ordered || !barrier || writes != extra.size()) {
        return false;
    }
    out[3] = next;
    words.swap(out);
    return true;
}

} // namespace Shader::Backend::SPIRV
