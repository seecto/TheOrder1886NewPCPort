// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdlib>
#include <cstring>

namespace Storage {
inline bool LevelRecipesRequested() {
    const char* value = std::getenv("ORDER1886_LEVEL_RECIPES");
    return value && std::strcmp(value, "1") == 0;
}
} // namespace Storage
