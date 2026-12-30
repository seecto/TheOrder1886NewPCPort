// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstddef>

namespace Vulkan {
class Rasterizer;
// Before the guest starts; byte-validated read-only R7Game layout.
void ConfigureOrderRecipeImage(const void *image, size_t size);
// GPU command thread only. No cache mutation from a guest/file IO thread.
void PollOrderLevelRecipes(Rasterizer &rasterizer);
} // namespace Vulkan
