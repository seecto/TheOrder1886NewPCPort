// SPDX-License-Identifier: GPL-2.0-or-later
// FrameCapture::AuditThumb, apart from vk_frame_capture.cpp so that its test needs no allocator.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

#include <vk_mem_alloc.h>

namespace Vulkan {

void FrameCapture::AuditThumb(const Instance& instance, Scheduler& scheduler,
                              vk::CommandBuffer cmdbuf, vk::Image image, vk::ImageLayout layout,
                              u32 width, u32 height, vk::Format format, const char* stage) {
    static constexpr u32 W = 160, H = 90;
    if (width < W || height < H) {
        return;
    }
    const u32 texel = format == vk::Format::eR16G16B16A16Sfloat ? 8 : 4;
    const VkDeviceSize row = VkDeviceSize(width) * texel;
    const VkBufferCreateInfo buffer_ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size = row * H,
                                       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    const VmaAllocationCreateInfo alloc_ci{
        .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(instance.GetAllocator(), &buffer_ci, &alloc_ci, &buffer, &allocation,
                        &info) != VK_SUCCESS) {
        return;
    }
    // H full rows spread over the image; the columns are picked on the CPU.
    std::array<vk::BufferImageCopy, H> regions;
    for (u32 y = 0; y < H; ++y) {
        regions[y] = vk::BufferImageCopy{
            .bufferOffset = row * y,
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .imageOffset = {0, s32((2 * y + 1) * height / (2 * H)), 0},
            .imageExtent = {width, 1, 1}};
    }
    const vk::MemoryBarrier2 before{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                    .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                                    .dstAccessMask = vk::AccessFlagBits2::eTransferRead};
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    cmdbuf.copyImageToBuffer(image, layout, buffer, regions);
    scheduler.DeferPriorityOperation([allocator = instance.GetAllocator(), buffer, allocation,
                                      info, width, texel, format, number = AuditNumber(),
                                      stage = std::string{stage}] {
        vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
        std::vector<u8> rgb(W * H * 3);
        const auto* bytes = static_cast<const u8*>(info.pMappedData);
        for (u32 y = 0; y < H; ++y) {
            for (u32 x = 0; x < W; ++x) {
                const u8* p = bytes + (size_t(y) * width + (2 * x + 1) * width / (2 * W)) * texel;
                u8* out = &rgb[(size_t(y) * W + x) * 3];
                if (texel == 8) { // linear HDR half floats: a plain tonemap, black stays black
                    u16 half[3];
                    std::memcpy(half, p, sizeof(half));
                    for (u32 i = 0; i < 3; ++i) {
                        const int exponent = (half[i] >> 10) & 31, mantissa = half[i] & 1023;
                        const float magnitude =
                            exponent == 31   ? 65504.0f
                            : exponent == 0  ? std::ldexp(float(mantissa), -24)
                                             : std::ldexp(float(mantissa + 1024), exponent - 25);
                        const float v = half[i] & 0x8000 ? 0.0f : magnitude;
                        out[i] = u8(std::pow(v / (1.0f + v), 1.0f / 2.2f) * 255.0f + 0.5f);
                    }
                    continue;
                }
                u32 value;
                std::memcpy(&value, p, sizeof(value));
                if (format == vk::Format::eA2B10G10R10UnormPack32 ||
                    format == vk::Format::eA2R10G10B10UnormPack32) {
                    const bool red_low = format == vk::Format::eA2B10G10R10UnormPack32;
                    out[red_low ? 0 : 2] = u8((value >> 2) & 255);
                    out[1] = u8((value >> 12) & 255);
                    out[red_low ? 2 : 0] = u8((value >> 22) & 255);
                } else {
                    const bool red_low = format == vk::Format::eR8G8B8A8Unorm ||
                                         format == vk::Format::eR8G8B8A8Srgb;
                    out[0] = p[red_low ? 0 : 2];
                    out[1] = p[1];
                    out[2] = p[red_low ? 2 : 0];
                }
            }
        }
        vmaDestroyBuffer(allocator, buffer, allocation);
        static std::mutex file_mutex;
        std::scoped_lock lock{file_mutex};
        static FILE* thumbs =
            std::fopen((std::filesystem::path(AuditDir()) / "thumbs.bin").string().c_str(), "wb");
        if (!thumbs) {
            return;
        }
        struct {
            char stage[8];
            u64 frame;
        } header{};
        std::memcpy(header.stage, stage.data(), std::min<size_t>(stage.size(), 8));
        header.frame = number;
        std::fwrite(&header, sizeof(header), 1, thumbs);
        std::fwrite(rgb.data(), 1, rgb.size(), thumbs);
        std::fflush(thumbs);
    });
}

} // namespace Vulkan
