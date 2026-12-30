// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <type_traits>
#include "shader_recompiler/order_reflections.h"

namespace Shader::GeometryCapture {
inline bool Enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("ORDER1886_GEOMETRY_CAPTURE");
        return value && value[0] == '1' && value[1] == 0;
    }();
    return enabled;
}
inline std::string CacheSuffix() {
    return Enabled() ? std::string{OrderReflectionCacheSuffix()} + "-geometry-v1" : std::string{};
}
constexpr std::uint32_t Abi = 0x47430101;
constexpr std::uint32_t MaxIndices = 262144;
constexpr std::uint32_t MaxSlots = 262144;
// Descriptor-visible immutable header. All addresses/bounds are dynamic data, never SPIR-V.
struct alignas(16) Header {
    std::uint64_t positions;
    std::uint64_t tokens;
    std::uint32_t first_vertex;
    std::uint32_t vertex_count;
    std::uint32_t first_instance;
    std::uint32_t instance_count;
    std::uint32_t token;
    std::uint32_t abi;
    std::uint32_t enabled;
    std::uint32_t slots;
};
static_assert(sizeof(Header) == 48 && offsetof(Header, first_vertex) == 16 &&
              offsetof(Header, token) == 32 && std::is_trivially_copyable_v<Header>);
} // namespace Shader::GeometryCapture
