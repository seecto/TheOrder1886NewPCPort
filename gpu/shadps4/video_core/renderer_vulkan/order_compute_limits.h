// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

namespace Vulkan::ComputeLimits {

using Dimensions = std::array<std::uint32_t, 3>;

struct WorkgroupCheck {
    Dimensions size{};
    std::string_view reason{};
    explicit operator bool() const { return reason.empty(); }
};

/// Validate the literal LocalSize of the compute entry point used by the guest pipeline.
/// Specialization and WorkgroupSize can override LocalSize and need independent resolution.
/// Guest modules currently use one compute entry point and a literal execution mode.
inline WorkgroupCheck CheckWorkgroup(std::span<const std::uint32_t> code,
                                     Dimensions max_size, std::uint32_t max_invocations) {
    constexpr std::uint32_t Magic = 0x07230203;
    constexpr std::uint16_t OpEntryPoint = 15, OpExecutionMode = 16, OpDecorate = 71,
                            OpMemberDecorate = 72, OpExecutionModeId = 331;
    constexpr std::uint32_t GLCompute = 5, LocalSize = 17, LocalSizeId = 38, BuiltIn = 11,
                            WorkgroupSize = 25;
    if (code.size() < 5 || code[0] != Magic || !code[3] || code[4]) {
        return {{}, "invalid SPIR-V header"};
    }
    const auto id_bound = code[3];
    std::uint32_t entry{}, local_size_entry{};
    Dimensions size{};
    auto remaining = code.subspan(5);
    while (!remaining.empty()) {
        const auto length = remaining[0] >> 16;
        if (!length || length > remaining.size()) {
            return {{}, "invalid SPIR-V instruction length"};
        }
        const auto op = remaining.first(length);
        remaining = remaining.subspan(length);
        switch (op[0] & 0xffff) {
        case OpEntryPoint:
            // The four letters occupy one literal string word. The NUL is in the next word.
            if (length < 5 || op[1] != GLCompute || !op[2] || op[2] >= id_bound || entry ||
                op[3] != 0x6e69616d || op[4] != 0) {
                return {{}, "expected a single compute entry point named main"};
            }
            entry = op[2];
            break;
        case OpExecutionMode:
        case OpExecutionModeId:
            if (length < 3) {
                return {{}, "invalid SPIR-V execution mode"};
            }
            if (op[2] == LocalSizeId || ((op[0] & 0xffff) == OpExecutionModeId && op[2] == LocalSize)) {
                return {{}, "unresolved compute workgroup specialization"};
            }
            if (op[2] == LocalSize) {
                if (length != 6 || !op[1] || local_size_entry) {
                    return {{}, "invalid or duplicate LocalSize"};
                }
                local_size_entry = op[1];
                size = {op[3], op[4], op[5]};
            }
            break;
        case OpDecorate:
        case OpMemberDecorate: {
            const unsigned decoration = (op[0] & 0xffff) == OpDecorate ? 2 : 3;
            if (length <= decoration) {
                return {{}, "invalid SPIR-V decoration"};
            }
            if (op[decoration] == BuiltIn) {
                if (length != decoration + 2) {
                    return {{}, "invalid SPIR-V BuiltIn decoration"};
                }
                if (op[decoration + 1] == WorkgroupSize) {
                    return {{}, "unresolved WorkgroupSize override"};
                }
            }
            break;
        }
        default:
            break;
        }
    }
    if (!entry || local_size_entry != entry) {
        return {size, "missing LocalSize for compute entry point"};
    }

    std::uint32_t product = 1;
    for (unsigned axis = 0; axis < size.size(); ++axis) {
        if (!size[axis] || size[axis] > max_size[axis]) {
            return {size, "compute workgroup dimension exceeds device limits or is zero"};
        }
        if (product > max_invocations / size[axis]) {
            return {size, "compute workgroup invocation count exceeds device limit"};
        }
        product *= size[axis];
    }
    return {size};
}

// Vulkan allows a zero-sized dispatch. Local dimensions and grid dimensions have separate limits.
inline bool CheckGrid(Dimensions grid, Dimensions max_count) {
    for (unsigned axis = 0; axis < grid.size(); ++axis) {
        if (grid[axis] > max_count[axis]) {
            return false;
        }
    }
    return true;
}

} // namespace Vulkan::ComputeLimits
