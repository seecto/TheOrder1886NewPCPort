// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// ORDER1886_SSBO_BARRIER=1: a device memory barrier after a shader stores to a buffer it also
// loads from. GCN forwards the store to the load; NVIDIA is not required to. Opt-in, off by
// default: what it changes on screen and what it costs have not been measured.
#pragma once

#include <cstdlib>

namespace Shader {

constexpr bool OrderSsboBarrierRequested(const char* text) {
    return text && text[0] == '1' && text[1] == '\0';
}

inline bool OrderSsboBarrier() {
    static const bool on = OrderSsboBarrierRequested(std::getenv("ORDER1886_SSBO_BARRIER"));
    return on;
}

/// Shaders translated with the barrier must not share a store with those without: the suffix of
/// the store's folder name, empty while the switch is off.
inline const char* OrderSsboBarrierSuffix() {
    return OrderSsboBarrier() ? "-ssbo-barrier" : "";
}

} // namespace Shader
