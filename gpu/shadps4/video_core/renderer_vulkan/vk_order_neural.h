// SPDX-License-Identifier: GPL-2.0-or-later
// DLSS 5 neural rendering (shim/order1886_nr.h) over The Order's film pass: the display-encoded
// picture after tonemapping, before the edge filter and the HUD. It takes the depth and motion the
// frame's temporal resolve gave DLSS, so it runs only with DLSS selected. Off (the default) it
// makes nothing and logs nothing.
#pragma once

#include "common/types.h"
#include "video_core/texture_cache/types.h"

namespace Vulkan {

class Rasterizer;

/// The film pass: tonemap and its fade variant (docs/order1886-frame-map.md).
[[nodiscard]] constexpr bool IsOrderFilmPass(u64 ps_hash) noexcept {
    return ps_hash == 0x1a6ae939 || ps_hash == 0x4403da37;
}

/// After a film draw is recorded, `film` being its colour target: runs neural rendering over that
/// target when the setting is on.
void RunOrderNeural(Rasterizer& rasterizer, VideoCore::ImageId film);

} // namespace Vulkan
