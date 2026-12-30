// SPDX-License-Identifier: GPL-2.0-or-later
// Diagnostics of the ray-tracing scene, see ORDER1886_SCENE_CENSUS in vk_order_scene.h.
#pragma once

#include <string>
#include "common/types.h"

namespace Vulkan {

struct OrderSceneDraw;
struct OrderVertexModel;

[[nodiscard]] bool OrderSceneCensusEnabled();
void NoteOrderSceneDraw(const OrderSceneDraw& draw, const OrderVertexModel& model);
void NoteOrderSceneFrame();

/// Where to write the check of this frame if one was asked for, else empty.
std::string OrderSceneCheckFile(u32 frame, u32 width, u32 height);

} // namespace Vulkan
