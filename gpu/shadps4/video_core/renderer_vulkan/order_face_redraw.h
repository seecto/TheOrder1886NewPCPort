// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <cstdlib>
#include <string_view>

// Slope-bias method adapted from DivinusX51700dffee2584018b6db684a2e7e007080102c5,
// vk_rasterizer.cpp (GPL-2.0-or-later). Selection now uses recovered vertex
// behaviour: the donor's fixed program pairs miss other native skin variants.
namespace Vulkan::FaceRedraw {
enum class Mode { Off, Skinned, Broad };
constexpr Mode Parse(const char* value) {
    if (!value)
        return Mode::Skinned;
    const std::string_view text{value};
    return text == "1" ? Mode::Skinned : text == "2" ? Mode::Broad : Mode::Off;
}
inline bool NeedsVertexModels() {
    static const bool needed = Parse(std::getenv("ORDER1886_REDRAW_SLOPE_BIAS")) == Mode::Skinned;
    return needed;
}
// Existing constant redraw eligibility is checked by the caller. Never extend
// slope bias to reversed-depth light volumes, depth-writing or authored-bias draws.
constexpr float Factor(Mode mode, bool skinned, bool less_equal) {
    return less_equal && (mode == Mode::Broad || (mode == Mode::Skinned && skinned)) ? -1.f : 0.f;
}
} // namespace Vulkan::FaceRedraw
