// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "video_core/renderer_vulkan/order_light_layout.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/types.h"
#include <memory>
#include <span>

namespace AmdGpu {
union Regs;
}
namespace Shader {
struct Info;
struct PushData;
} // namespace Shader
namespace Vulkan {
class Rasterizer;
class GraphicsPipeline;

struct OrderLightAnalysis {
    OrderLightLayout lights;
    u32 view_projection_word = ~0u;
};
bool OrderLightDumpEnabled();
// Runs only with the diagnostic enabled. The sidecar belongs to the exact
// module's effective Info, not merely its program hash (permutations can bind
// differently).
void ObserveOrderLightShader(Shader::Info& info, std::span<const u32> spirv);

class OrderLightDump {
  public:
    explicit OrderLightDump(Rasterizer& rasterizer);
    ~OrderLightDump();
    void Frame();
    void Dispatch(const Shader::Info& shader, std::span<const vk::WriteDescriptorSet> writes,
                  std::span<const VideoCore::ImageId> images, const Shader::PushData& push);
    void Draw(const GraphicsPipeline& pipeline, const AmdGpu::Regs& regs,
              std::span<const vk::WriteDescriptorSet> writes,
              std::span<const VideoCore::ImageId> images, const Shader::PushData& push,
              VideoCore::ImageId depth);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
} // namespace Vulkan
