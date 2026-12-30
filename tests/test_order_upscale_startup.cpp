// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/order_upscale_startup.h"
#include <cassert>
#include <cstdio>

int main() {
    using Vulkan::UpscaleStartup::Scene;
    assert((Scene("3840x1600") == std::array<unsigned, 2>{3840, 1600}));
    assert((Scene("1920x800") == std::array<unsigned, 2>{1920, 800}));
    assert((Scene("3840x2160") == std::array<unsigned, 2>{3840, 2160}));
    for (const char* text :
         {"", "3840", "3840x", "x1600", "0x0", "-3840x1600", "3840x1600junk", "3840x1600x4",
          "3840X1600", "3840 x1600", "16385x1600", "1x1", "9999999999999x1600"})
        assert(!Scene(text));
    std::puts("Upscaler startup extent: original/4K/aspect, missing/malformed/overflow refusal");
}
