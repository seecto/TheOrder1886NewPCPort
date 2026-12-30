// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/assert.h"
#include "common/logging/log.h"
#include "video_core/renderer_vulkan/order_compute_limits.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan {

bool ValidateComputeSPV(std::span<const u32> code, const Instance& instance,
                        std::string_view source, u64 program, u64 variant) {
    const auto& limits = instance.GetLimits();
    const auto& max_size = limits.maxComputeWorkGroupSize;
    const auto check = ComputeLimits::CheckWorkgroup(code, {max_size[0], max_size[1], max_size[2]},
                                                      limits.maxComputeWorkGroupInvocations);
    if (!check) {
        LOG_ERROR(Render_Vulkan,
                  "Rejected {} compute shader program={:#018x} variant={:#018x} "
                  "LocalSize={}x{}x{} device max={}x{}x{}, invocations={}: {}",
                  source, program, variant, check.size[0], check.size[1], check.size[2],
                  max_size[0], max_size[1], max_size[2], limits.maxComputeWorkGroupInvocations,
                  check.reason);
    }
    return bool(check);
}

vk::ShaderModule CompileSPV(std::span<const u32> code, vk::Device device) {
    const vk::ShaderModuleCreateInfo shader_info = {
        .codeSize = code.size() * sizeof(u32),
        .pCode = code.data(),
    };

    auto [module_result, module] = device.createShaderModule(shader_info);
    ASSERT_MSG(module_result == vk::Result::eSuccess, "Failed to compile SPIR-V shader: {}",
               vk::to_string(module_result));
    return module;
}

} // namespace Vulkan
