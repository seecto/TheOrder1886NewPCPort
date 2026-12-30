// SPDX-License-Identifier: GPL-2.0-or-later
// Synthetic platform control only: no guest pointers, geometry or descriptors.
// Synchronization follows https://docs.vulkan.org/guide/latest/extensions/ray_tracing.html
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string_view>

#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "ray_query_control_spv.h"
#include <vk_mem_alloc.h>

namespace {
constexpr VkDeviceSize MaxControlBuffer = 8 * 1024 * 1024;
constexpr uint64_t FenceTimeoutNs = 10'000'000'000;

void Check(VkResult result, const char* operation) {
    if (result != VK_SUCCESS) {
        std::fprintf(stderr, "%s failed: VkResult=%d\n", operation, int(result));
        throw std::runtime_error(operation);
    }
}

// A deliberately bounded ownership contract. Refuse before recording or publishing anything.
bool AdmitInput(uint32_t vertices, uint32_t instances, float translation) {
    return vertices == 3 && instances == 1 && std::isfinite(translation) &&
           (translation == 0.0f || translation == 4.0f);
}

VkDeviceAddress AlignScratch(VkDeviceAddress address, VkDeviceSize alignment) {
    if (!alignment || alignment > MaxControlBuffer || (alignment & (alignment - 1))) {
        throw std::runtime_error("invalid scratch alignment");
    }
    return (address + alignment - 1) & ~(alignment - 1);
}

class Buffer {
public:
    Buffer(const Vulkan::Instance& instance, VkDeviceSize size, VkBufferUsageFlags usage,
           bool host = false) : allocator(instance.GetAllocator()) {
        if (!size || size > MaxControlBuffer) {
            throw std::runtime_error("control buffer budget refused");
        }
        const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                     .size = size, .usage = usage};
        const VmaAllocationCreateInfo allocation_info{
            .flags = host ? VMA_ALLOCATION_CREATE_MAPPED_BIT |
                                VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT : 0u,
            .usage = VMA_MEMORY_USAGE_AUTO,
            .requiredFlags = host ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT : 0u,
        };
        Check(vmaCreateBuffer(allocator, &info, &allocation_info, &buffer, &allocation, &mapping),
              "vmaCreateBuffer");
    }
    ~Buffer() { vmaDestroyBuffer(allocator, buffer, allocation); }
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;
    void Write(const void* data, size_t size) {
        std::memcpy(mapping.pMappedData, data, size);
        Check(vmaFlushAllocation(allocator, allocation, 0, size), "vmaFlushAllocation");
    }
    VkDeviceAddress Address(VkDevice device, const vk::detail::DispatchLoaderDynamic& d) const {
        const VkBufferDeviceAddressInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
                                              .buffer = buffer};
        const auto address = d.vkGetBufferDeviceAddress(device, &info);
        if (!address) throw std::runtime_error("zero buffer address");
        return address;
    }
    VmaAllocator allocator;
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo mapping{};
};

void Barrier(VkCommandBuffer cmd, const vk::detail::DispatchLoaderDynamic& d,
             VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
             VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
    const VkMemoryBarrier2 barrier{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = src_stage, .srcAccessMask = src_access,
        .dstStageMask = dst_stage, .dstAccessMask = dst_access};
    const VkDependencyInfo info{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                .memoryBarrierCount = 1, .pMemoryBarriers = &barrier};
    d.vkCmdPipelineBarrier2(cmd, &info);
}

// All handles below stay private. Every submission completes its fence before readback,
// update, descriptor replacement, reset or destruction. Generic guest tracking is bypassed.
class Control {
public:
    Control(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
            const vk::detail::DispatchLoaderDynamic& dispatch)
        : instance(instance), scheduler(scheduler), d(dispatch), device(instance.GetDevice()) {}
    ~Control() {
        if (pipeline) d.vkDestroyPipeline(device, pipeline, nullptr);
        if (shader) d.vkDestroyShaderModule(device, shader, nullptr);
        if (pipeline_layout) d.vkDestroyPipelineLayout(device, pipeline_layout, nullptr);
        if (descriptor_pool) d.vkDestroyDescriptorPool(device, descriptor_pool, nullptr);
        if (descriptor_layout) d.vkDestroyDescriptorSetLayout(device, descriptor_layout, nullptr);
        if (tlas) d.vkDestroyAccelerationStructureKHR(device, tlas, nullptr);
        if (blas) d.vkDestroyAccelerationStructureKHR(device, blas, nullptr);
        if (fence) d.vkDestroyFence(device, fence, nullptr);
    }

    void Initialize() {
        if (!instance.IsRayQueryControlEnabled() || !d.vkCreateAccelerationStructureKHR ||
            !d.vkDestroyAccelerationStructureKHR || !d.vkCmdBuildAccelerationStructuresKHR ||
            !d.vkGetAccelerationStructureBuildSizesKHR ||
            !d.vkGetAccelerationStructureDeviceAddressKHR) {
            throw std::runtime_error("ray-query capability refused before resources");
        }
        const auto& props = instance.GetRayQueryProperties();
        if (!props.maxGeometryCount || !props.maxPrimitiveCount || !props.maxInstanceCount ||
            !props.maxDescriptorSetAccelerationStructures ||
            !props.maxPerStageDescriptorAccelerationStructures) {
            throw std::runtime_error("ray-query limits refused before resources");
        }
        alignment = props.minAccelerationStructureScratchOffsetAlignment;
        AlignScratch(0, alignment);
        VkFormatProperties format{};
        d.vkGetPhysicalDeviceFormatProperties(instance.GetPhysicalDevice(),
                                               VK_FORMAT_R32G32B32_SFLOAT, &format);
        if (!(format.bufferFeatures & VK_FORMAT_FEATURE_ACCELERATION_STRUCTURE_VERTEX_BUFFER_BIT_KHR)) {
            throw std::runtime_error("triangle format refused before resources");
        }

        // Query sizes with shape-only geometry; addresses are ignored by the size query.
        triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        triangles.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        triangles.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
        triangles.geometry.triangles = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
            .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT, .vertexStride = 3 * sizeof(float),
            .maxVertex = 2, .indexType = VK_INDEX_TYPE_NONE_KHR,
        };
        instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        instances.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        instances.geometry.instances.sType =
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
        blas_info = BuildInfo(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, &triangles);
        tlas_info = BuildInfo(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, &instances);
        tlas_info.flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
        const uint32_t count = 1;
        VkAccelerationStructureBuildSizesInfoKHR bs{
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        VkAccelerationStructureBuildSizesInfoKHR ts = bs;
        d.vkGetAccelerationStructureBuildSizesKHR(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                                  &blas_info, &count, &bs);
        d.vkGetAccelerationStructureBuildSizesKHR(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                                  &tlas_info, &count, &ts);
        const auto scratch_size = std::max({bs.buildScratchSize, ts.buildScratchSize, ts.updateScratchSize});
        if (!bs.accelerationStructureSize || !ts.accelerationStructureSize || !scratch_size ||
            bs.accelerationStructureSize > MaxControlBuffer ||
            ts.accelerationStructureSize > MaxControlBuffer ||
            scratch_size > MaxControlBuffer - alignment) {
            throw std::runtime_error("AS size budget refused before resources");
        }
        constexpr auto input_usage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        vertices = MakeBuffer(9 * sizeof(float), input_usage);
        instance_input = MakeBuffer(sizeof(VkAccelerationStructureInstanceKHR), input_usage);
        upload = MakeBuffer(256, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true);
        output = MakeBuffer(8, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        readback = MakeBuffer(8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
        constexpr auto as_usage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                                  VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        blas_storage = MakeBuffer(bs.accelerationStructureSize, as_usage);
        tlas_storage = MakeBuffer(ts.accelerationStructureSize, as_usage);
        scratch = MakeBuffer(scratch_size + alignment,
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
        CreateAs(*blas_storage, bs.accelerationStructureSize, blas_info.type, blas);
        CreateAs(*tlas_storage, ts.accelerationStructureSize, tlas_info.type, tlas);
        blas_info.dstAccelerationStructure = blas;
        tlas_info.dstAccelerationStructure = tlas;
        blas_info.scratchData.deviceAddress = tlas_info.scratchData.deviceAddress =
            AlignScratch(scratch->Address(device, d), alignment);
        triangles.geometry.triangles.vertexData.deviceAddress = vertices->Address(device, d);
        instances.geometry.instances.data.deviceAddress = instance_input->Address(device, d);
        CreateQueryPipeline();
        const VkFenceCreateInfo fi{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        Check(d.vkCreateFence(device, &fi, nullptr, &fence), "vkCreateFence");
        std::printf("AS bytes BLAS=%llu TLAS=%llu scratch=%llu alignment=%llu\n",
            static_cast<unsigned long long>(bs.accelerationStructureSize),
            static_cast<unsigned long long>(ts.accelerationStructureSize),
            static_cast<unsigned long long>(scratch_size), static_cast<unsigned long long>(alignment));
    }

    bool BuildOrUpdate(uint32_t vertex_count, uint32_t instance_count, float translation) {
        if (!AdmitInput(vertex_count, instance_count, translation)) return false;
        std::array<unsigned char, 256> payload{};
        constexpr std::array<float, 9> triangle{-1,-1,0, 1,-1,0, 0,1,0};
        std::memcpy(payload.data(), triangle.data(), sizeof(triangle));
        const VkAccelerationStructureDeviceAddressInfoKHR ai{
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
            .accelerationStructure = blas};
        VkAccelerationStructureInstanceKHR inst{};
        inst.transform.matrix[0][0] = inst.transform.matrix[1][1] = inst.transform.matrix[2][2] = 1;
        inst.transform.matrix[0][3] = translation;
        inst.mask = 0xff;
        inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        inst.accelerationStructureReference = d.vkGetAccelerationStructureDeviceAddressKHR(device, &ai);
        if (!inst.accelerationStructureReference) throw std::runtime_error("zero BLAS address");
        std::memcpy(payload.data() + 64, &inst, sizeof(inst));
        upload->Write(payload.data(), payload.size());
        const VkCommandBuffer cmd = scheduler.CommandBuffer();
        // Reuse follows completed prior work; also encode read->write execution dependencies
        // for AS, scratch, instance input and output across submissions on this same queue.
        Barrier(cmd, d, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                    VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
        Barrier(cmd, d, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        if (!built) {
            const VkBufferCopy copy{0, 0, sizeof(triangle)};
            d.vkCmdCopyBuffer(cmd, upload->buffer, vertices->buffer, 1, &copy);
        }
        const VkBufferCopy copy{64, 0, sizeof(inst)};
        d.vkCmdCopyBuffer(cmd, upload->buffer, instance_input->buffer, 1, &copy);
        // AS geometry input reads use SHADER_READ at AS_BUILD, per the KHR specification.
        Barrier(cmd, d, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_2_SHADER_READ_BIT);
        const VkAccelerationStructureBuildRangeInfoKHR range{.primitiveCount = 1};
        const auto* range_ptr = &range;
        if (!built) {
            d.vkCmdBuildAccelerationStructuresKHR(cmd, 1, &blas_info, &range_ptr);
            // BLAS visibility to TLAS + scratch read/write reuse between the two builds.
            Barrier(cmd, d, VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                    VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR,
                    VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                    VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
        }
        auto build = tlas_info;
        if (built) {
            build.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
            build.srcAccelerationStructure = tlas;
        }
        d.vkCmdBuildAccelerationStructuresKHR(cmd, 1, &build, &range_ptr);
        Barrier(cmd, d, VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
        QueryAndRead(cmd, translation == 0 ? std::array<uint32_t, 2>{1,0} : std::array<uint32_t, 2>{0,1});
        built = true;
        return true;
    }

    void VerifyPreservedAfterRefusal() {
        if (!built) throw std::runtime_error("query before publication");
        QueryAndRead(scheduler.CommandBuffer(), {1,0});
    }

private:
    std::unique_ptr<Buffer> MakeBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool host = false) {
        return std::make_unique<Buffer>(instance, size, usage, host);
    }
    static VkAccelerationStructureBuildGeometryInfoKHR BuildInfo(
        VkAccelerationStructureTypeKHR type, const VkAccelerationStructureGeometryKHR* geometry) {
        return {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
                .type = type, .flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR,
                .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
                .geometryCount = 1, .pGeometries = geometry};
    }
    void CreateAs(const Buffer& buffer, VkDeviceSize size, VkAccelerationStructureTypeKHR type,
                  VkAccelerationStructureKHR& as) {
        const VkAccelerationStructureCreateInfoKHR ci{
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
            .buffer = buffer.buffer, .size = size, .type = type};
        Check(d.vkCreateAccelerationStructureKHR(device, &ci, nullptr, &as), "vkCreateAccelerationStructureKHR");
    }
    void CreateQueryPipeline() {
        const std::array<VkDescriptorSetLayoutBinding, 2> bindings{{
            {0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}}};
        const VkDescriptorSetLayoutCreateInfo li{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = uint32_t(bindings.size()), .pBindings = bindings.data()};
        Check(d.vkCreateDescriptorSetLayout(device, &li, nullptr, &descriptor_layout), "vkCreateDescriptorSetLayout");
        const std::array<VkDescriptorPoolSize, 2> sizes{{
            {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}}};
        const VkDescriptorPoolCreateInfo pi{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = 1, .poolSizeCount = uint32_t(sizes.size()), .pPoolSizes = sizes.data()};
        Check(d.vkCreateDescriptorPool(device, &pi, nullptr, &descriptor_pool), "vkCreateDescriptorPool");
        const VkDescriptorSetAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = descriptor_pool, .descriptorSetCount = 1, .pSetLayouts = &descriptor_layout};
        Check(d.vkAllocateDescriptorSets(device, &ai, &descriptor_set), "vkAllocateDescriptorSets");
        const VkWriteDescriptorSetAccelerationStructureKHR as_write{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
            .accelerationStructureCount = 1, .pAccelerationStructures = &tlas};
        const VkDescriptorBufferInfo buffer_info{output->buffer, 0, 8};
        const std::array<VkWriteDescriptorSet, 2> writes{{
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .pNext = &as_write,
             .dstSet = descriptor_set, .dstBinding = 0, .descriptorCount = 1,
             .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = descriptor_set,
             .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
             .pBufferInfo = &buffer_info}}};
        d.vkUpdateDescriptorSets(device, uint32_t(writes.size()), writes.data(), 0, nullptr);
        const VkPipelineLayoutCreateInfo pl{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1, .pSetLayouts = &descriptor_layout};
        Check(d.vkCreatePipelineLayout(device, &pl, nullptr, &pipeline_layout), "vkCreatePipelineLayout");
        const VkShaderModuleCreateInfo sm{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(RAY_QUERY_CONTROL_SPV), .pCode = RAY_QUERY_CONTROL_SPV};
        Check(d.vkCreateShaderModule(device, &sm, nullptr, &shader), "vkCreateShaderModule");
        const VkComputePipelineCreateInfo cp{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader, .pName = "main"},
            .layout = pipeline_layout};
        Check(d.vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cp, nullptr, &pipeline), "vkCreateComputePipelines");
    }
    void QueryAndRead(VkCommandBuffer cmd, std::array<uint32_t, 2> expected) {
        Barrier(cmd, d, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        d.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        d.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout,
                                    0, 1, &descriptor_set, 0, nullptr);
        d.vkCmdDispatch(cmd, 1, 1, 1);
        Barrier(cmd, d, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        Barrier(cmd, d, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkBufferCopy copy{0, 0, 8};
        d.vkCmdCopyBuffer(cmd, output->buffer, readback->buffer, 1, &copy);
        Barrier(cmd, d, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
        Check(d.vkResetFences(device, 1, &fence), "vkResetFences");
        Vulkan::SubmitInfo submit{};
        submit.AddSignal(vk::Fence{fence});
        scheduler.Flush(submit);
        const VkResult wait = d.vkWaitForFences(device, 1, &fence, VK_TRUE, FenceTimeoutNs);
        if (wait != VK_SUCCESS) {
            // Do not free pending AS, scratch or descriptors on a timed-out queue.
            std::fprintf(stderr, "ray-query fence failed/timed out: %d; terminating control\n", int(wait));
            std::fflush(stderr);
            std::_Exit(2);
        }
        Check(vmaInvalidateAllocation(readback->allocator, readback->allocation, 0, 8), "vmaInvalidateAllocation");
        std::array<uint32_t, 2> observed{};
        std::memcpy(observed.data(), readback->mapping.pMappedData, 8);
        std::printf("query hit mask [%u,%u], expected [%u,%u]\n",
                    observed[0], observed[1], expected[0], expected[1]);
        if (observed != expected) throw std::runtime_error("ray-query hit mask mismatch");
    }
    const Vulkan::Instance& instance;
    Vulkan::Scheduler& scheduler;
    const vk::detail::DispatchLoaderDynamic& d;
    VkDevice device;
    VkDeviceSize alignment{};
    bool built{};
    std::unique_ptr<Buffer> vertices, instance_input, upload, output, readback;
    std::unique_ptr<Buffer> blas_storage, tlas_storage, scratch;
    VkAccelerationStructureKHR blas{}, tlas{};
    VkAccelerationStructureGeometryKHR triangles{}, instances{};
    VkAccelerationStructureBuildGeometryInfoKHR blas_info{}, tlas_info{};
    VkDescriptorSetLayout descriptor_layout{};
    VkDescriptorPool descriptor_pool{};
    VkDescriptorSet descriptor_set{};
    VkPipelineLayout pipeline_layout{};
    VkShaderModule shader{};
    VkPipeline pipeline{};
    VkFence fence{};
};
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--cpu") {
            if (!AdmitInput(3, 1, 0) || !AdmitInput(3, 1, 4) || AdmitInput(4, 1, 0) ||
                AdmitInput(3, 2, 0) || AdmitInput(3, 1, 1) || AlignScratch(257, 256) != 512) return 1;
            bool refused = false;
            try { AlignScratch(1, 3); } catch (const std::runtime_error&) { refused = true; }
            if (!refused) return 1;
            std::puts("ray-query-control: CPU refusal/alignment PASS (no Vulkan calls)");
            return 0;
        }
        if (argc > 2 || (argc == 2 && std::string_view(argv[1]) != "--validation")) {
            std::fputs("usage: ray-query-control [--cpu|--validation]\n", stderr);
            return 1;
        }
        const char* request = std::getenv("ORDER1886_RAY_QUERY_CONTROL");
        if (!request || std::string_view(request) != "1") {
            std::puts("ray-query-control: feature off; no Vulkan instance/resources created");
            return 0;
        }
        Vulkan::Instance instance{s32{-1}, argc == 2};
        if (!instance.IsRayQueryControlEnabled()) {
            std::puts("ray-query-control: optional capability unavailable; SKIP");
            return 77;
        }
        // Explicit dispatcher: shared-library builds may have a separate default dispatcher.
        vk::detail::DynamicLoader loader;
        vk::detail::DispatchLoaderDynamic dispatch;
        dispatch.init(loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr"));
        dispatch.init(instance.GetInstance());
        dispatch.init(instance.GetDevice());
        Vulkan::Scheduler scheduler{instance};
        for (unsigned generation = 0; generation < 2; ++generation) {
            Control control{instance, scheduler, dispatch};
            control.Initialize();
            if (!control.BuildOrUpdate(3, 1, 0) || !control.BuildOrUpdate(3, 1, 4) ||
                !control.BuildOrUpdate(3, 1, 0) || control.BuildOrUpdate(3, 2, 0)) return 1;
            control.VerifyPreservedAfterRefusal();
            std::printf("generation %u: build/update/reuse/refusal PASS; fence-retired reset\n", generation);
        }
        std::puts("ray-query-control: PASS (synthetic only; title geometry unqualified)");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "ray-query-control: FAIL: %s\n", e.what());
        return 1;
    }
}
