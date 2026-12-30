// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_order_geometry_capture.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string_view>
#include <vector>
#include <vk_mem_alloc.h>
#include "core/emulator_settings.h"
#include "shader_recompiler/order_geometry_capture.h"
#include "video_core/amdgpu/regs.h"
#include "video_core/renderer_vulkan/order_geometry_packet.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {
namespace {
using namespace Shader::GeometryCapture;
constexpr u64 WaitNs = 5'000'000'000;
constexpr u64 TokenOffset = u64(MaxSlots) * 16;
constexpr u64 OutputBytes = u64(MaxSlots) * 20;
constexpr int FailureExitCode = 86;
struct Buffer {
    VkBuffer handle{};
    VmaAllocation allocation{};
    void* mapped{};
};
// Only fully qualified native draw state enables a header; hash is a candidate filter.
const char* Gate(const GraphicsPipeline& pipeline, const AmdGpu::Regs& regs, bool indexed) {
    using Shader::IR::Attribute;
    const auto stages = pipeline.GetStages();
    const auto* vs = stages[u32(Shader::SwStage::Vertex)];
    const auto* ps = stages[u32(Shader::SwStage::Fragment)];
    if (!vs || !ps || vs->pgm_hash != 0x1077f760 || ps->pgm_hash != 0xf97ea95d)
        return "candidate-shader-pair";
    if (!indexed) return "nonindexed";
    if (regs.index_buffer_type.swap_mode != AmdGpu::IndexSwapMode::None) return "index-swap";
    if (regs.primitive_type != AmdGpu::PrimitiveType::TriangleList ||
        (regs.enable_primitive_restart & 1)) return "topology-or-restart";
    if (regs.stage_enable.hs_en || regs.stage_enable.gs_en) return "gs-or-tessellation";
    if (regs.IsClipDisabled() || !regs.clipper_control.ZclipEnable() ||
        regs.clipper_control.user_clip_plane_enable || regs.clipper_control.dx_rasterization_kill ||
        regs.vs_output_control.clip_distance_enable || regs.vs_output_control.cull_distance_enable)
        return "unproven-clipping";
    if (vs->stores.GetAny(Attribute::ClipDistance) || vs->stores.GetAny(Attribute::CullDistance) ||
        vs->stores.GetAny(Attribute::ViewportIndex) || vs->stores.GetAny(Attribute::RenderTargetIndex))
        return "shader-clipping-or-multiview";
    if (EmulatorSettings.IsPatchShaders()) return "shader-patches-enabled";
    for (u32 component = 0; component != 4; ++component)
        if (!vs->stores.Get(Attribute::Position0, component)) return "incomplete-position-output";
    if (ps->has_discard || ps->stores.GetAny(Attribute::SampleMask) ||
        regs.depth_shader_control.kill_enable || regs.depth_shader_control.mask_export_enable ||
        regs.depth_shader_control.coverage_to_mask_enable) return "fragment-coverage";
    for (u32 cb = 0; cb < 8; ++cb)
        if (regs.color_buffers[cb] && regs.color_target_mask.GetMask(cb) &&
            regs.blend_control[cb].enable) return "blend-enabled";
    for (const auto* info : {vs, ps}) {
        if (!info->images.empty() || !info->samplers.empty() || info->uses_dma ||
            info->has_storage_images || info->uses_shader_clock || info->uses_lane_id ||
            info->uses_group_ballot || info->uses_group_quad || info->uses_group_shuffle ||
            info->shared_types != Shader::IR::Type::Void) return "unproven-shader-reads";
        for (const auto& desc : info->buffers)
            if (desc.is_written) return "shader-buffer-write";
    }
    if (vs->loads.GetAny(Attribute::SubgroupLtMask) || vs->loads.GetAny(Attribute::PrimitiveId) ||
        vs->loads.GetAny(Attribute::InvocationId)) return "invocation-dependent-vertex-input";
    if (!std::ranges::any_of(vs->buffers, [](const auto& desc) {
            return desc.buffer_type == Shader::BufferType::GeometryCapture;
        })) return "module-without-capture-header";
    if (!regs.num_indices || regs.num_indices % 3 || regs.num_indices > MaxIndices ||
        !regs.num_instances.NumInstances()) return "draw-budget";
    return nullptr;
}
void Barrier(vk::CommandBuffer cmd, vk::PipelineStageFlags2 src_stage,
             vk::AccessFlags2 src_access, vk::PipelineStageFlags2 dst_stage,
             vk::AccessFlags2 dst_access) {
    const vk::MemoryBarrier2 barrier{.srcStageMask = src_stage, .srcAccessMask = src_access,
                                   .dstStageMask = dst_stage, .dstAccessMask = dst_access};
    cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}
} // namespace

struct OrderGeometryCapture::State {
    const Instance& instance;
    Scheduler& scheduler;
    Buffer indices, index_readback, header, output, readback;
    std::filesystem::path directory, trigger, resolve_trigger;
    bool done{}, active{}, valid_paths{};
    u64 epoch{}, draw{}, attempt{}, pending_tick{}, producer_tick{}, snapshot_tick{};
    u64 source_buffer_identity{}, source_offset{};
    std::optional<OrderGeometry::DrawPacket> packet;
    std::array<std::string_view, 32> refusal_logged{};
    std::array<std::array<size_t, 2>, 8> diagnosed_shader_pairs{};
    size_t num_diagnosed_shader_pairs{};
    State(const Instance& i, Scheduler& s) : instance{i}, scheduler{s} {
        if (!Enabled()) return;
        const char* dir = std::getenv("ORDER1886_GEOMETRY_CAPTURE_DIR");
        const char* file = std::getenv("ORDER1886_GEOMETRY_CAPTURE_TRIGGER");
        // All title-derived data stays on B:. Never fall back to cwd or a user profile.
        const auto on_b = [](const char* value) {
            return value && (value[0] == 'B' || value[0] == 'b') && value[1] == ':' &&
                   (value[2] == '\\' || value[2] == '/');
        };
        valid_paths = on_b(dir) && on_b(file);
        if (const char* next = std::getenv("ORDER1886_GEOMETRY_CAPTURE_RESOLVE_TRIGGER"); on_b(next)) {
            resolve_trigger = next;
        }
        if (valid_paths) {
            directory = dir; trigger = file;
            std::error_code error;
            std::filesystem::create_directories(directory, error);
            valid_paths = !error;
        }
        epoch = u64(std::chrono::steady_clock::now().time_since_epoch().count());
        if (!epoch) epoch = 1;
        std::printf("Geometry capture v1: %s, diagnostic waits excluded from scores\n",
                    valid_paths && i.IsGeometryCaptureSupported() ? "armed; trigger pending" :
                    "refused: B-only paths or device features unavailable");
    }
    void Destroy(Buffer& buffer) {
        if (buffer.handle) vmaDestroyBuffer(instance.GetAllocator(), buffer.handle, buffer.allocation);
        buffer = {};
    }
    [[noreturn]] void FailStop(const char* reason, vk::Result result) {
        // A bounded diagnostic cannot safely unwind ownership while the queue may
        // still reference it. Match the existing synthetic AS control's fail-stop.
        try {
            if (valid_paths) {
                std::ofstream failure(directory / "geometry-failure.txt", std::ios::trunc);
                failure << "reason=" << reason << "\nvk_result=" << int(result)
                        << "\nexit_code=" << FailureExitCode << "\ncapture_epoch=" << epoch
                        << "\ncandidate_direct_draw_ordinal=" << draw
                        << "\npending_submission_tick=" << pending_tick
                        << "\npolicy=controlled_process_exit_before_pending_resource_unwind\n";
                failure.flush();
                failure.close();
            }
        } catch (...) { /* best-effort evidence must never cause pending-owner unwinding */ }
        std::fprintf(stderr, "Geometry capture failed: %s vk_result=%d tick=%llu; exit=%d\n",
                     reason, int(result), static_cast<unsigned long long>(pending_tick), FailureExitCode);
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(FailureExitCode);
    }
    void Release() {
        // Never lose the allocation owner or enter allocator teardown with pending work.
        if (pending_tick && !scheduler.IsFree(pending_tick)) {
            FailStop("release-before-native-completion", vk::Result::eNotReady);
        }
        Destroy(indices); Destroy(index_readback); Destroy(header); Destroy(output); Destroy(readback);
    }
    bool Allocate(Buffer& out, u64 size, VkBufferUsageFlags usage, bool mapped) {
        const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                    .size = size, .usage = usage};
        const VmaAllocationCreateInfo aci{
            .flags = mapped ? VMA_ALLOCATION_CREATE_MAPPED_BIT |
                              VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT : 0u,
            .usage = mapped ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(instance.GetAllocator(), &ci, &aci, &out.handle,
                            &out.allocation, &info) != VK_SUCCESS) return false;
        out.mapped = info.pMappedData;
        return !mapped || out.mapped;
    }
    bool Wait() {
        pending_tick = scheduler.CurrentTick();
        scheduler.Flush();
        const auto semaphore = scheduler.GetWorkSemaphore()->Handle();
        const vk::SemaphoreWaitInfo wait{.semaphoreCount = 1, .pSemaphores = &semaphore,
                                         .pValues = &pending_tick};
        const auto result = instance.GetDevice().waitSemaphores(&wait, WaitNs);
        if (result != vk::Result::eSuccess) FailStop("bounded-timeline-wait", result);
        scheduler.GetWorkSemaphore()->Refresh();
        return true;
    }
    void Refuse(const char* reason) {
        // Gate reasons are bounded strings; keep diagnostics useful without a per-draw flood.
        const std::string_view view{reason};
        if (std::ranges::find(refusal_logged, view) == refusal_logged.end()) {
            if (auto empty = std::ranges::find(refusal_logged, std::string_view{});
                empty != refusal_logged.end()) *empty = view;
            std::printf("Geometry capture pending: refusal=%s live_draw=%llu\n", reason,
                        static_cast<unsigned long long>(draw));
        }
    }
    void DiagnoseShaderReads(const GraphicsPipeline& pipeline) {
        const auto& key = pipeline.GetGraphicsKey();
        const std::array<size_t, 2> pair{key.stage_hashes[u32(Shader::SwStage::Vertex)],
                                        key.stage_hashes[u32(Shader::SwStage::Fragment)]};
        const auto end = diagnosed_shader_pairs.begin() + num_diagnosed_shader_pairs;
        if (std::find(diagnosed_shader_pairs.begin(), end, pair) != end ||
            num_diagnosed_shader_pairs == diagnosed_shader_pairs.size()) return;
        diagnosed_shader_pairs[num_diagnosed_shader_pairs++] = pair;
        const auto stages = pipeline.GetStages();
        for (const auto stage : {Shader::SwStage::Vertex, Shader::SwStage::Fragment}) {
            const auto& info = *stages[u32(stage)];
            const char* name = stage == Shader::SwStage::Vertex ? "VS" : "PS";
            std::printf("Geometry capture read-gate diagnostic: stage=%s shader=%016llx "
                        "module_key=%016llx candidate_draw=%llu images=%zu samplers=%zu "
                        "fmasks=%zu buffers=%zu dma=%u storage_images=%u clock=%u lane=%u "
                        "ballot=%u quad=%u shuffle=%u shared_types=%u discard=%u sample_mask=%u "
                        "buffer_int64_atomics=%u shared_int64_atomics=%u translation_failed=%u\n",
                        name, static_cast<unsigned long long>(info.pgm_hash),
                        static_cast<unsigned long long>(key.stage_hashes[u32(stage)]),
                        static_cast<unsigned long long>(draw), info.images.size(), info.samplers.size(),
                        info.fmasks.size(), info.buffers.size(), unsigned(info.uses_dma),
                        unsigned(info.has_storage_images), unsigned(info.uses_shader_clock),
                        unsigned(info.uses_lane_id), unsigned(info.uses_group_ballot),
                        unsigned(info.uses_group_quad), unsigned(info.uses_group_shuffle),
                        u32(info.shared_types), unsigned(info.has_discard),
                        unsigned(info.stores.GetAny(Shader::IR::Attribute::SampleMask)),
                        unsigned(info.uses_buffer_int64_atomics), unsigned(info.uses_shared_int64_atomics),
                        unsigned(info.translation_failed));
            for (size_t index = 0; index != info.buffers.size(); ++index) {
                const auto& buffer = info.buffers[index];
                std::printf("Geometry capture read-gate buffer: stage=%s index=%zu type=%u "
                            "special=%u written=%u formatted=%u used_types=%u\n", name, index,
                            u32(buffer.buffer_type), unsigned(buffer.IsSpecial()),
                            unsigned(buffer.is_written), unsigned(buffer.is_formatted),
                            u32(buffer.used_types));
            }
        }
        std::fflush(stdout);
    }
    template<class T> bool Save(const char* name, const T* bytes, size_t count) {
        std::ofstream file(directory / name, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(bytes), count * sizeof(T));
        return bool(file);
    }
};

OrderGeometryCapture::OrderGeometryCapture(const Instance& i, Scheduler& s)
    : state{std::make_unique<State>(i, s)} {}
OrderGeometryCapture::~OrderGeometryCapture() { state->Release(); }

bool OrderGeometryCapture::Prepare(const GraphicsPipeline& pipeline, const AmdGpu::Regs& regs,
    bool indexed, vk::Buffer source, u64 offset, vk::IndexType type, u32 bound_count,
    s32 base_vertex, u32 first_instance) {
    auto& s = *state;
    ++s.draw;
    if (!Enabled() || !s.valid_paths || s.done || !s.instance.IsGeometryCaptureSupported())
        return false;
    std::error_code error;
    if (!std::filesystem::exists(s.trigger, error) || error) return false;
    if (const char* reason = Gate(pipeline, regs, indexed)) {
        if (std::string_view{reason} == "unproven-shader-reads") s.DiagnoseShaderReads(pipeline);
        s.Refuse(reason);
        return false;
    }
    if ((type != vk::IndexType::eUint16 && type != vk::IndexType::eUint32) ||
        bound_count == ~0u || bound_count < regs.num_indices || !source) {
        s.Refuse("unproven-or-short-index-binding"); return false;
    }
    const u32 width = type == vk::IndexType::eUint16 ? 2 : 4;
    const u64 bytes = u64(regs.num_indices) * width;
    s.source_buffer_identity = std::bit_cast<u64>(VkBuffer(source));
    s.source_offset = offset;
    if (offset % width || offset > std::numeric_limits<u64>::max() - bytes) {
        s.Refuse("index-offset"); return false;
    }
    s.Release();
    constexpr auto Transfer = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (!s.Allocate(s.indices, bytes, Transfer | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, false) ||
        !s.Allocate(s.index_readback, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true) ||
        !s.Allocate(s.header, sizeof(Header), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true) ||
        !s.Allocate(s.output, OutputBytes, Transfer | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false) ||
        !s.Allocate(s.readback, OutputBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true)) {
        s.Refuse("allocation-budget"); s.Release(); return false;
    }
    s.scheduler.EndRendering();
    s.scheduler.Record([source, offset, bytes, owned = s.indices.handle,
                        read = s.index_readback.handle](vk::CommandBuffer cmd) {
        Barrier(cmd, vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eMemoryWrite,
                vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
        cmd.copyBuffer(source, owned, vk::BufferCopy{offset, 0, bytes});
        Barrier(cmd, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite,
                vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
        cmd.copyBuffer(owned, read, vk::BufferCopy{0, 0, bytes});
        Barrier(cmd, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite,
                vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eHostRead);
    });
    if (!s.Wait()) return false;
    s.snapshot_tick = s.pending_tick;
    vmaInvalidateAllocation(s.instance.GetAllocator(), s.index_readback.allocation, 0, VK_WHOLE_SIZE);
    const auto raw = std::span{static_cast<const std::byte*>(s.index_readback.mapped), size_t(bytes)};
    u64 min_vertex = std::numeric_limits<u64>::max(), max_vertex = 0;
    for (size_t at = 0; at < raw.size(); at += width) {
        u32 index = 0;
        for (u32 b = 0; b != width; ++b)
            index |= u32(std::to_integer<u8>(raw[at + b])) << (8 * b);
        const s64 effective = s64(index) + base_vertex;
        if (effective < 0 || effective > std::numeric_limits<s32>::max()) {
            s.Refuse("negative-or-overflow-effective-index"); s.Release(); return false;
        }
        min_vertex = std::min(min_vertex, u64(effective));
        max_vertex = std::max(max_vertex, u64(effective));
    }
    OrderGeometry::Draw draw{};
    draw.identity = {s.epoch, s.draw, ++s.attempt}; // frame field is explicitly a capture epoch
    // Each admitted snapshot is a distinct owned GPU allocation incarnation, scoped by
    // this capture epoch. That immutable allocation has exactly one content generation.
    draw.index_version = {s.attempt, 1};
    draw.topology = OrderGeometry::Topology::TriangleList;
    draw.index_type = width == 2 ? OrderGeometry::IndexType::Uint16 : OrderGeometry::IndexType::Uint32;
    draw.index_count = regs.num_indices; draw.base_vertex = base_vertex;
    draw.first_instance = first_instance; draw.instance_count = regs.num_instances.NumInstances();
    draw.capture_first_vertex = min_vertex; draw.capture_vertex_count = max_vertex - min_vertex + 1;
    draw.admission.opaque_coverage_proven = true;
    draw.admission.clipping_contract_proven = true;
    draw.admission.deterministic_vertex_position_proven = true;
    OrderGeometry::Refusal refusal;
    s.packet = OrderGeometry::DrawPacket::Snapshot(draw, raw, true,
        {u64(MaxIndices) * 4, MaxSlots}, refusal);
    if (!s.packet) { s.Refuse("cpu-snapshot-admission"); s.Release(); return false; }
    const vk::BufferDeviceAddressInfo bda{.buffer = s.output.handle};
    const u64 address = s.instance.GetDevice().getBufferAddress(bda);
    if (!address || address > std::numeric_limits<u64>::max() - OutputBytes) {
        s.Refuse("invalid-output-bda"); s.Release(); return false;
    }
    const Header header{address, address + TokenOffset, u32(min_vertex),
        u32(draw.capture_vertex_count), first_instance, u32(draw.instance_count), 1, Abi, 1,
        u32(s.packet->CaptureSlots())};
    std::memcpy(s.header.mapped, &header, sizeof(header));
    vmaFlushAllocation(s.instance.GetAllocator(), s.header.allocation, 0, VK_WHOLE_SIZE);
    s.active = true;
    return true;
}
void OrderGeometryCapture::Cancel() {
    auto& s = *state;
    s.active = false;
    s.packet.reset();
    s.Release(); // no native commands after the completed snapshot have escaped yet
}
void OrderGeometryCapture::Activate() {
    auto& s = *state;
    if (!s.active) return;
    s.pending_tick = s.scheduler.CurrentTick();
    s.scheduler.Record([out = s.output.handle](vk::CommandBuffer cmd) {
        cmd.fillBuffer(out, 0, OutputBytes, 0);
        Barrier(cmd, vk::PipelineStageFlagBits2::eTransfer | vk::PipelineStageFlagBits2::eHost,
                vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eHostWrite,
                vk::PipelineStageFlagBits2::eVertexShader | vk::PipelineStageFlagBits2::eIndexInput,
                vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite |
                    vk::AccessFlagBits2::eIndexRead);
    });
    s.done = true;
    // Trigger consumed only after ready shader, successful index snapshot and full reservation.
    std::error_code error;
    std::filesystem::remove(s.trigger, error);
    std::printf("Geometry capture admitted: epoch=%llu live_draw=%llu slots=%llu indices=%u\n",
        static_cast<unsigned long long>(s.epoch), static_cast<unsigned long long>(s.draw),
        static_cast<unsigned long long>(s.packet->CaptureSlots()), u32(s.packet->Description().index_count));
}
vk::Buffer OrderGeometryCapture::OwnedIndices() const { return state->indices.handle; }
vk::DescriptorBufferInfo OrderGeometryCapture::HeaderDescriptor() const {
    return {state->header.handle, 0, sizeof(Header)};
}
void OrderGeometryCapture::Complete(std::string draw_state) {
    auto& s = *state;
    if (!s.active) return;
    s.active = false;
    const u64 slots = s.packet->CaptureSlots();
    s.scheduler.EndRendering();
    s.scheduler.Record([out = s.output.handle, read = s.readback.handle, slots](vk::CommandBuffer cmd) {
        Barrier(cmd, vk::PipelineStageFlagBits2::eVertexShader, vk::AccessFlagBits2::eShaderWrite,
                vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
        const std::array<vk::BufferCopy, 2> copies{{{0, 0, slots * 16},
                                                  {TokenOffset, TokenOffset, slots * 4}}};
        cmd.copyBuffer(out, read, copies);
        Barrier(cmd, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite,
                vk::PipelineStageFlagBits2::eHost, vk::AccessFlagBits2::eHostRead);
    });
    s.producer_tick = s.scheduler.CurrentTick();
    const bool completed = s.Wait();
    std::ofstream metadata(s.directory / "geometry-metadata.txt", std::ios::trunc);
    const auto& draw = s.packet->Description();
    metadata << "abi=" << Abi << "\nsource_base=a0348d9; ownedGeometryPacket; geometry-v1\n"
             << "identity_kind=capture_epoch/candidate_direct_draw_ordinal/submission_tick\n"
             << "draw_ordinal_scope=direct_indexed_candidate_vs_only; not title frame or pass draw index\n"
             << "capture_epoch=" << s.epoch << "\nlive_draw=" << s.draw
             << "\nindex_snapshot_tick=" << s.snapshot_tick << "\nproducer_submission_tick="
             << s.producer_tick << "\nobserved_completed_tick="
             << s.scheduler.GetWorkSemaphore()->KnownGpuTick() << "\ncompleted=" << completed
             << "\nvs=1077f760\nps=f97ea95d\nindex_bytes=" << s.packet->IndexBytes().size()
             << "\nbase_vertex=" << draw.base_vertex << "\nfirst_instance=" << draw.first_instance
             << "\ninstances=" << draw.instance_count << "\nindex_count=" << draw.index_count
             << "\nfirst_effective_vertex=" << draw.capture_first_vertex << "\nvertex_range="
             << draw.capture_vertex_count << "\nslots=" << slots
             << "\nindex_version_incarnation=" << draw.index_version.incarnation
             << "\nindex_incarnation_scope=capture_epoch; owned immutable GPU allocation\n"
             << "\nindex_version_generation=" << draw.index_version.content_generation
             << "\nresolved_source_buffer_handle=" << s.source_buffer_identity
             << "\nresolved_source_buffer_offset=" << s.source_offset
             << "\nindex_width=" << s.packet->IndexBytes().size() / draw.index_count
             << "\ntopology=triangle_list\nrestart=0\nheader_token=1\nmax_slots=" << MaxSlots
             << "\nmax_indices=" << MaxIndices << "\nwait_timeout_ns=" << WaitNs
             << "\nwait_failure_exit_code=" << FailureExitCode
             << "\nspace=guest_final_vs_homogeneous_pre_host_depth_clip_conversion\n"
             << "index_authority=ordered_gpu_copy_then_same_owned_raster_ib\n"
             << "host_alpha_to_coverage=0 (native pipeline default)\nscore_excluded=1\n" << draw_state;
    const auto indices = s.packet->IndexBytes();
    bool saved = s.Save("geometry-indices.bin", indices.data(), indices.size());
    if (!completed) { metadata << "refusal=capture_timeout\n"; return; }
    vmaInvalidateAllocation(s.instance.GetAllocator(), s.readback.allocation, 0, VK_WHOLE_SIZE);
    const auto* positions = static_cast<const OrderGeometry::ClipPosition*>(s.readback.mapped);
    const auto* tokens = reinterpret_cast<const u32*>(
        static_cast<const std::byte*>(s.readback.mapped) + TokenOffset);
    saved &= s.Save("geometry-positions.f32", positions, slots);
    saved &= s.Save("geometry-tokens.u32", tokens, slots);
    std::vector<OrderGeometry::ClipEntry> entries(slots);
    u64 written = 0;
    for (size_t i = 0; i != slots; ++i) {
        entries[i] = {positions[i], tokens[i] == 1 ? draw.identity.capture_generation : 0};
        written += tokens[i] == 1;
    }
    OrderGeometry::Refusal refusal;
    const auto clip = OrderGeometry::ClipPacket::Complete(*s.packet, entries,
        {draw.identity, {s.epoch, s.producer_tick},
         {s.epoch, s.scheduler.GetWorkSemaphore()->KnownGpuTick()}}, refusal);
    metadata << "written_slots=" << written << "\nclip_packet_accepted=" << bool(clip)
             << "\nclip_refusal_enum=" << u32(refusal) << "\nartifact_writes_ok=" << saved << '\n';
    metadata.flush();
    saved &= bool(metadata);
    bool requested_resolve = false;
    if (saved && !s.resolve_trigger.empty()) {
        // Request the next ordered existing resolve diagnostic. This is not an exact-frame
        // association with a presenter screenshot or a claim of raster parity.
        std::error_code error;
        std::filesystem::create_directories(s.resolve_trigger.parent_path(), error);
        if (!error) {
            std::ofstream request(s.resolve_trigger, std::ios::trunc);
            request << "1\n";
            request.flush();
            requested_resolve = bool(request);
        }
    }
    metadata << "resolve_trigger_path=" << s.resolve_trigger.string()
             << "\nnext_ordered_resolve_requested=" << requested_resolve
             << "\nresolve_association=next_ordered_resolve_not_proven_same_title_frame\n";
    metadata.flush();
    saved &= bool(metadata);
    std::printf("Geometry capture complete: written=%llu/%llu clip_accepted=%u refusal=%u saved=%u\n",
        static_cast<unsigned long long>(written), static_cast<unsigned long long>(slots),
        unsigned(bool(clip)), unsigned(refusal), unsigned(saved));
    // Preserve backing through this actual draw fence; release only now or at teardown.
}
} // namespace Vulkan
