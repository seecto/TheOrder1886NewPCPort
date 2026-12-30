// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <string_view>
namespace Vulkan::AoDenoise {
constexpr unsigned SharedBytes=16*16*(4+1)*sizeof(float);
constexpr bool Requested(std::string_view text) { return text=="1"; }
constexpr bool Eligible(bool denoise, bool available, unsigned read, unsigned write, unsigned stride) {
    return denoise && available && read<=1 && write<=1 && (stride==1 || stride==2);
}
} // namespace Vulkan::AoDenoise
