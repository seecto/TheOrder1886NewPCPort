// SPDX-License-Identifier: GPL-2.0-or-later
// ORDER1886_GPU_UUID=<32 hex digits of Vulkan deviceUUID> names the render adapter. Unlike an
// index it survives a change of device order. Unset or unusable keeps the usual selection.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace OrderGpu {

using Uuid = std::array<std::uint8_t, 16>;

inline std::optional<Uuid> ParseUuid(std::string_view text) noexcept {
    const auto digit = [](char c) {
        return c >= '0' && c <= '9'   ? c - '0'
               : c >= 'a' && c <= 'f' ? c - 'a' + 10
               : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                      : -1;
    };
    if (text.size() != 32) {
        return std::nullopt;
    }
    Uuid uuid{};
    for (std::size_t i = 0; i < uuid.size(); ++i) {
        const int high = digit(text[i * 2]), low = digit(text[i * 2 + 1]);
        if (high < 0 || low < 0) {
            return std::nullopt;
        }
        uuid[i] = static_cast<std::uint8_t>(high * 16 + low);
    }
    return uuid;
}

/// The index of `wanted` in `devices` (one UUID per device, in enumeration order), or -1.
inline int Find(std::span<const Uuid> devices, const Uuid& wanted) noexcept {
    for (std::size_t i = 0; i < devices.size(); ++i) {
        if (devices[i] == wanted) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

} // namespace OrderGpu
