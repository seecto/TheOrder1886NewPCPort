// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <charconv>
#include <optional>
#include <string_view>

namespace Vulkan::UpscaleStartup {
// No window/output-size guessing: the launcher supplies the scene of its native
// resolution recipe. Unknown legacy launchers retain first-use initialization.
inline std::optional<std::array<unsigned, 2>> Scene(std::string_view text) {
    const auto split = text.find('x');
    if (split == std::string_view::npos)
        return {};
    std::array<unsigned, 2> size{};
    const std::array<std::string_view, 2> parts{text.substr(0, split), text.substr(split + 1)};
    for (unsigned i = 0; i < 2; ++i) {
        if (parts[i].empty())
            return {};
        const auto result =
            std::from_chars(parts[i].data(), parts[i].data() + parts[i].size(), size[i]);
        if (result.ec != std::errc{} || result.ptr != parts[i].data() + parts[i].size() ||
            size[i] < 16 || size[i] > 16384)
            return {};
    }
    return size;
}
} // namespace Vulkan::UpscaleStartup
