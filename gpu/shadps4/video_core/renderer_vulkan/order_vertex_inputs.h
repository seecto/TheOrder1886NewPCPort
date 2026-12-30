// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace Vulkan::VertexSubgroupPolicy {

// Our emitter writes direct OpDecorate records. A legacy vertex shader can still
// reproduce its own content hash. Reject it before module creation (VUID 06202).
// Keep fragment interpolation, vertex outputs and unrelated decorations intact.
inline bool CacheCompatible(std::span<const std::uint32_t> words) {
    if (words.size() < 5 || words[0] != 0x07230203u) {
        return false;
    }
    constexpr unsigned EntryPoint = 15, Decorate = 71, Function = 54;
    constexpr unsigned Vertex = 0, BuiltIn = 11, Flat = 14;
    constexpr unsigned SubgroupLocalInvocationId = 41, SubgroupLtMask = 4420;
    std::vector<std::uint32_t> subgroup, flat;
    bool vertex = false;
    for (std::size_t pos = 5; pos < words.size();) {
        const auto count = words[pos] >> 16;
        const auto op = words[pos] & 0xffffu;
        if (!count || count > words.size() - pos) {
            return false;
        }
        if (op == Function) {
            break;
        }
        if (op == EntryPoint && count >= 4) {
            vertex |= words[pos + 1] == Vertex;
        }
        // SPIR-V logical layout places entry points before annotations.
        if (op == Decorate && vertex) {
            if (count == 3 && words[pos + 2] == Flat) {
                flat.push_back(words[pos + 1]);
            }
            if (count == 4 && words[pos + 2] == BuiltIn &&
                (words[pos + 3] == SubgroupLocalInvocationId || words[pos + 3] == SubgroupLtMask)) {
                subgroup.push_back(words[pos + 1]);
            }
        }
        pos += count;
    }
    for (const auto id : subgroup) {
        for (const auto target : flat) {
            if (id == target) {
                return false;
            }
        }
    }
    return true;
}

} // namespace Vulkan::VertexSubgroupPolicy
