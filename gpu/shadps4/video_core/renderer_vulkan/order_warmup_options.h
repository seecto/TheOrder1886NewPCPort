// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <cstdlib>
#include <string_view>
#include "video_core/order_level_recipe_options.h"

namespace Vulkan::WarmupOptions {
inline bool Blocking() {
    static const bool enabled = [] {
        if (Storage::LevelRecipesRequested()) return true;
        const char* e = std::getenv("ORDER1886_PREPARE_SHADERS");
        return !e || std::string_view(e) != "0";
    }();
    return enabled;
}
inline unsigned ThreadCount(const char* text, unsigned cores) {
    unsigned count = 6;
    if (text && *text) {
        char* end{};
        const auto parsed = std::strtol(text, &end, 10);
        if (end != text && !*end && parsed >= 0 && parsed <= 6) count = unsigned(parsed);
    }
    return std::min(count, std::max(cores, 1u));
}
/// Shader build workers: ORDER1886_REBUILD_THREADS (1 to 8), else half the threads, at most 8.
inline unsigned RebuildWorkers(const char* text, unsigned cores) {
    if (text && *text) {
        char* end{};
        const auto parsed = std::strtol(text, &end, 10);
        if (end != text && !*end && parsed >= 1 && parsed <= 8) return unsigned(parsed);
    }
    return std::clamp(cores / 2, 1U, 8U);
}
} // namespace Vulkan::WarmupOptions
