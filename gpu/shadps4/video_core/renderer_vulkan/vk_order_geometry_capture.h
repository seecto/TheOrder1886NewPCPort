// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <memory>
#include <string>
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
namespace AmdGpu { union Regs; }
namespace Vulkan {
class Instance;
class Scheduler;
class GraphicsPipeline;
// One bounded, intrusive proof capture per process. Never used for performance scoring.
class OrderGeometryCapture {
public:
    OrderGeometryCapture(const Instance&, Scheduler&);
    ~OrderGeometryCapture();
    bool Prepare(const GraphicsPipeline&, const AmdGpu::Regs&, bool indexed,
                 vk::Buffer source, u64 offset, vk::IndexType, u32 bound_count,
                 s32 base_vertex, u32 first_instance);
    vk::Buffer OwnedIndices() const;
    vk::DescriptorBufferInfo HeaderDescriptor() const;
    void Activate();
    void Cancel();
    void Complete(std::string draw_state);
private:
    struct State;
    std::unique_ptr<State> state;
};
} // namespace Vulkan
