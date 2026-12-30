// SPDX-License-Identifier: GPL-2.0-or-later
// The Order's lighting shaders read a reflection probe once, as a cube array with an explicit
// level. With ORDER1886_REFLECTIONS=1 that lookup blends in reflections of the frame itself, which
// vk_order_reflections.cpp delivers beside the occlusion the same shaders fetch.

#pragma once

#include <cstdlib>
#include <cstring>

namespace Shader {

enum class OrderReflections { Off, On, Tint };

/// `tint` colours every pixel the probes reach, to see how much of a scene they carry.
inline OrderReflections OrderReflectionMode() {
    static const OrderReflections mode = [] {
        const char* env = std::getenv("ORDER1886_REFLECTIONS");
        if (!env || !env[0] || env[0] == '0') {
            return OrderReflections::Off;
        }
        return std::strcmp(env, "tint") == 0 ? OrderReflections::Tint : OrderReflections::On;
    }();
    return mode;
}

inline bool OrderReflectionCoverageEnabled() {
    static const bool wanted = [] {
        const char* value = std::getenv("ORDER1886_REFLECTION_COVERAGE");
        return value && std::strcmp(value, "1") == 0;
    }();
    return wanted && OrderReflectionMode() != OrderReflections::Off;
}

/// Shaders translated for another mode must not be taken from the cache.
inline const char* OrderReflectionCacheSuffix() {
    switch (OrderReflectionMode()) {
    case OrderReflections::On:
        return OrderReflectionCoverageEnabled() ? "-reflections-2-coverage2" : "-reflections-2";
    case OrderReflections::Tint:
        return OrderReflectionCoverageEnabled() ? "-reflections-tint-coverage2" : "-reflections-tint";
    default:
        return "";
    }
}

} // namespace Shader
