// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <string_view>
namespace Vulkan::NativeCacheSchema {
inline constexpr std::string_view Abi = "native-ps4-v1";
inline constexpr uint32_t ShaderBinary = 18; // GCN MADAK has separate rounding
inline constexpr uint32_t ShaderMeta = 12;
inline constexpr uint32_t PipelineKey = 10;
} // namespace Vulkan::NativeCacheSchema
