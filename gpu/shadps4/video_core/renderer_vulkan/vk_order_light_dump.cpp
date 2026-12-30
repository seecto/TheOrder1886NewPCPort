// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_order_light_dump.h"
#include "common/scope_exit.h"
#include "shader_recompiler/info.h"
#include "video_core/host_shaders/order_light_depth_comp.h"
#include "video_core/host_shaders/order_light_depth_msaa_comp.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_order_ao.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <miniz.h>
#include <set>
#include <sstream>

namespace Vulkan {
bool OrderLightDumpEnabled() {
    static const bool enabled = [] {
        const char* e = std::getenv("ORDER1886_LIGHT_DUMP");
        return e && *e;
    }();
    return enabled;
}
void ObserveOrderLightShader(Shader::Info& info, std::span<const u32> spirv) {
    if (!OrderLightDumpEnabled())
        return;
    // A new permutation may copy Info from a recognised earlier permutation.
    // Unsupported current modules must never inherit its descriptor contract.
    info.order_light_analysis.reset();
    auto analysis = std::make_shared<OrderLightAnalysis>();
    if (info.sw_stage == Shader::SwStage::Fragment) {
        analysis->lights = OrderLightLayoutReader{spirv}.Read();
        if (!analysis->lights.Valid())
            return;
    } else if (info.sw_stage == Shader::SwStage::Vertex) {
        analysis->view_projection_word = ReadOrderVertexModel(spirv).view_projection;
        if (analysis->view_projection_word == ~0u)
            return;
    } else
        return;
    info.order_light_analysis = std::move(analysis);
}

namespace {
template <class T> u64 Handle(T handle) {
    const auto raw = static_cast<typename T::CType>(handle);
    if constexpr (std::is_pointer_v<decltype(raw)>)
        return reinterpret_cast<u64>(raw);
    else
        return u64(raw);
}
bool Contains(u64 begin, u64 size, u64 at, u64 length) {
    return at >= begin && length <= size && at - begin <= size - length;
}
const vk::WriteDescriptorSet* Find(std::span<const vk::WriteDescriptorSet> writes, u32 binding) {
    for (const auto& w : writes)
        if (w.dstBinding == binding && w.descriptorCount == 1)
            return &w;
    return nullptr;
}
struct NativeView {
    VideoCore::ImageId id{};
    VideoCore::ImageViewInfo view;
};
NativeView FindView(VideoCore::TextureCache& cache, std::span<const VideoCore::ImageId> images,
                    vk::ImageView wanted) {
    for (const auto id : images) {
        auto& image = cache.GetImage(id);
        if (!image.backing || !image.slot_image_views)
            continue;
        for (auto view_id : image.backing->image_view_ids) {
            const auto& view = (*image.slot_image_views)[view_id];
            if (*view.image_view == wanted)
                return {id, view.info};
        }
    }
    return {};
}
void Quote(std::ostream& out, std::string_view text) {
    out << '"';
    for (unsigned char c : text) {
        if (c == '"' || c == '\\')
            out << '\\' << char(c);
        else if (c < 32)
            out << fmt::format("\\u{:04x}", unsigned(c));
        else
            out << char(c);
    }
    out << '"';
}
struct Blob {
    std::string name;
    StagingBufferRef gpu;
    std::vector<u8> cpu;
    u64 bytes{}, source{}, offset{}, range{}, adjust{}, writer{}, writer_dispatch{};
    u32 binding = ~0u;
};
struct Bundle {
    std::filesystem::path directory;
    std::string metadata;
    std::vector<Blob> blobs;
};
void WriteBundle(Bundle& bundle, StagingBufferPool& pool) {
    std::ostringstream files;
    bool complete = true, first = true;
    for (auto& blob : bundle.blobs) {
        SCOPE_EXIT {
            if (blob.gpu.buffer)
                pool.FreeDeferred(blob.gpu);
        };
        if (blob.gpu.buffer)
            blob.gpu.Invalidate();
        const auto* data = blob.gpu.buffer ? blob.gpu.mapped : blob.cpu.data();
        std::ofstream file(bundle.directory / blob.name, std::ios::binary);
        file.write(reinterpret_cast<const char*>(data), std::streamsize(blob.bytes));
        file.flush();
        complete = complete && bool(file);
        const auto crc = mz_crc32(0, data, size_t(blob.bytes));
        if (!first)
            files << ',';
        first = false;
        files << "{\"name\":";
        Quote(files, blob.name);
        files << fmt::format(
            ",\"bytes\":{},\"crc32\":\"{:08x}\",\"binding\":{},"
            "\"source_buffer\":\"{:x}\",\"binding_offset\":{},\"binding_range\":{},"
            "\"byte_adjust\":{},\"writer_cs\":\"{:016x}\",\"writer_dispatch\":{}}}",
            blob.bytes, u32(crc), blob.binding, blob.source, blob.offset, blob.range, blob.adjust,
            blob.writer, blob.writer_dispatch);
    }
    std::ofstream manifest(bundle.directory / "manifest.json", std::ios::binary);
    manifest << bundle.metadata << ",\"complete\":" << (complete ? "true" : "false")
             << ",\"files\":[" << files.str() << "]}\n";
    manifest.flush();
    std::printf("Light dump: %s (%s)\n", bundle.directory.string().c_str(),
                complete && bool(manifest) ? "complete fenced snapshot" : "write failed");
}
} // namespace

struct OrderLightDump::Impl {
    Rasterizer& rasterizer;
    std::filesystem::path directory;
    bool armed = false, done = false;
    u64 frame = 0, dispatch = 0;
    struct BufferWriter {
        vk::Buffer buffer;
        u64 offset, size, shader, dispatch;
    };
    struct ImageWriter {
        vk::Image image;
        u64 shader, dispatch;
        VideoCore::SubresourceRange range;
    };
    std::vector<BufferWriter> buffer_writers;
    std::vector<ImageWriter> image_writers;
    std::set<std::string> reasons;
    vk::UniqueDescriptorSetLayout depth_set;
    vk::UniquePipelineLayout depth_layout;
    std::array<vk::UniquePipeline, 2> depth_pipelines;
    explicit Impl(Rasterizer& r) : rasterizer{r} {
        const char* requested = std::getenv("ORDER1886_LIGHT_DUMP");
        if (!requested || !*requested) {
            done = true;
            return;
        }
        directory = std::filesystem::path{requested}.lexically_normal();
        if (!directory.is_absolute()) {
            done = true;
            std::printf("Light dump: absolute folder required\n");
            return;
        }
        std::error_code error;
        directory = std::filesystem::weakly_canonical(directory, error);
#ifdef _WIN32
        const auto drive = directory.root_name().string();
        if (error || (drive != "B:" && drive != "b:")) {
            done = true;
            std::printf("Light dump: requires an absolute B: output folder\n");
            return;
        }
#else
        if (error || !directory.is_absolute()) {
            done = true;
            return;
        }
#endif
        std::filesystem::create_directories(directory, error);
        if (error) {
            done = true;
            std::printf("Light dump: cannot create output folder\n");
        } else
            std::printf("Light dump: waiting for %s\n", (directory / "go").string().c_str());
    }
    void Why(const char* text) {
        if (reasons.emplace(text).second)
            std::printf("Light dump: waiting: %s\n", text);
    }
    void CreateDepthPipeline() {
        if (depth_layout)
            return;
        const auto device = rasterizer.GetRuntime().GetInstance().GetDevice();
        const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{
            {{0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
             {1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute}}};
        depth_set = Check(device.createDescriptorSetLayoutUnique(
            {.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
             .bindingCount = 2,
             .pBindings = bindings.data()}));
        const vk::PushConstantRange push{vk::ShaderStageFlagBits::eCompute, 0, 8};
        depth_layout = Check(device.createPipelineLayoutUnique({.setLayoutCount = 1,
                                                                .pSetLayouts = &*depth_set,
                                                                .pushConstantRangeCount = 1,
                                                                .pPushConstantRanges = &push}));
        const auto create = [&](std::span<const u32> words, u32 index) {
            const auto module = CompileSPV(words, device);
            depth_pipelines[index] = Check(device.createComputePipelineUnique(
                {}, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                               .module = module,
                               .pName = "main"},
                     .layout = *depth_layout}));
            device.destroyShaderModule(module);
        };
        create(ORDER_LIGHT_DEPTH_COMP, 0);
        create(ORDER_LIGHT_DEPTH_MSAA_COMP, 1);
    }
    void CaptureDepth(VideoCore::Image& image, Blob& blob);
    void CaptureBuffer(const vk::DescriptorBufferInfo& view, Blob& blob);
    void Capture(const GraphicsPipeline&, const AmdGpu::Regs&,
                 std::span<const vk::WriteDescriptorSet>, std::span<const VideoCore::ImageId>,
                 const Shader::PushData&, VideoCore::ImageId);
};

OrderLightDump::OrderLightDump(Rasterizer& r) : impl{std::make_unique<Impl>(r)} {}
OrderLightDump::~OrderLightDump() = default;

void OrderLightDump::Impl::CaptureBuffer(const vk::DescriptorBufferInfo& view, Blob& blob) {
    auto& runtime = rasterizer.GetRuntime();
    auto& scheduler = runtime.GetScheduler();
    blob.source = Handle(view.buffer);
    blob.offset = view.offset;
    blob.range = view.range;
    blob.gpu =
        runtime.GetStagingPool().Request(blob.bytes, VideoCore::MemoryType::HostCached, 16, true);
    const auto destination = blob.gpu.buffer->Handle();
    const vk::BufferCopy region{view.offset, blob.gpu.offset, blob.bytes};
    scheduler.Record([source = view.buffer, destination, region](vk::CommandBuffer cmd) {
        cmd.copyBuffer(source, destination, region);
    });
    runtime.AccessBuffer(blob.gpu.buffer, blob.gpu.offset, blob.bytes,
                         vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
}
void OrderLightDump::Impl::CaptureDepth(VideoCore::Image& image, Blob& blob) {
    auto& runtime = rasterizer.GetRuntime();
    auto& scheduler = runtime.GetScheduler();
    const auto previous = image.backing->state;
    SCOPE_EXIT {
        runtime.Transit(&image, previous.layout, previous.pl_stage, previous.access_mask);
        runtime.FlushBarriers();
    };
    CreateDepthPipeline();
    blob.gpu =
        runtime.GetStagingPool().Request(blob.bytes, VideoCore::MemoryType::HostCached, 16, true);
    VideoCore::ImageViewInfo view;
    view.format = image.info.pixel_format;
    view.type = image.backing->num_samples > 1 ? AmdGpu::ImageType::Color2DMsaa
                                               : AmdGpu::ImageType::Color2D;
    const auto handle = *image.FindView(view, false).image_view;
    runtime.Transit(&image, vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderRead);
    runtime.FlushBarriers();
    const u32 width = image.info.size.width, height = image.info.size.height;
    const auto pipe = *depth_pipelines[image.backing->num_samples > 1];
    scheduler.Record([pipe, layout = *depth_layout, handle, width, height,
                      buffer = blob.gpu.buffer->Handle(), offset = blob.gpu.offset,
                      bytes = blob.bytes](vk::CommandBuffer cmd) {
        const vk::DescriptorImageInfo source{
            {}, handle, vk::ImageLayout::eDepthStencilReadOnlyOptimal};
        const vk::DescriptorBufferInfo target{buffer, offset, bytes};
        const std::array<vk::WriteDescriptorSet, 2> writes{
            {{.dstBinding = 0,
              .descriptorCount = 1,
              .descriptorType = vk::DescriptorType::eSampledImage,
              .pImageInfo = &source},
             {.dstBinding = 1,
              .descriptorCount = 1,
              .descriptorType = vk::DescriptorType::eStorageBuffer,
              .pBufferInfo = &target}}};
        const std::array<u32, 2> size{width, height};
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipe);
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
        cmd.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, 8, size.data());
        cmd.dispatch((width + 7) / 8, (height + 7) / 8, 1);
    });
    runtime.AccessBuffer(blob.gpu.buffer, blob.gpu.offset, blob.bytes,
                         vk::PipelineStageFlagBits2::eComputeShader,
                         vk::AccessFlagBits2::eShaderWrite);
}

void OrderLightDump::Impl::Capture(const GraphicsPipeline& pipeline, const AmdGpu::Regs& regs,
                                   std::span<const vk::WriteDescriptorSet> writes,
                                   std::span<const VideoCore::ImageId> images,
                                   const Shader::PushData& push, VideoCore::ImageId depth_id) {
    const auto* ps = pipeline.GetStages()[u32(Shader::SwStage::Fragment)];
    const auto* vs = pipeline.GetStages()[u32(Shader::SwStage::Vertex)];
    if (!ps || !vs || !ps->order_light_analysis || !ps->order_light_analysis->lights.Valid() ||
        !vs->order_light_analysis || !depth_id)
        return;
    const auto layout = ps->order_light_analysis->lights;
    const auto flat = ps->FlatUserData(), vertex_flat = vs->FlatUserData();
    const auto vp_word = vs->order_light_analysis->view_projection_word;
    if (layout.pitch_word >= flat.size() || layout.channel_word >= flat.size() ||
        vp_word > vertex_flat.size() || vertex_flat.size() - vp_word < 16)
        return;
    for (u32 i = 0; i < 16; ++i)
        if (!std::isfinite(std::bit_cast<float>(vertex_flat[vp_word + i])))
            return;
    const auto* tile_write = Find(writes, layout.tile);
    if (!tile_write || !tile_write->pImageInfo ||
        tile_write->descriptorType != vk::DescriptorType::eSampledImage)
        return;
    auto& cache = rasterizer.GetTextureCache();
    const auto native = FindView(cache, images, tile_write->pImageInfo->imageView);
    if (!native.id) {
        Why("tile view is not a current native backing");
        return;
    }
    auto& tile = cache.GetImage(native.id);
    auto& depth = cache.GetImage(depth_id);
    if (!depth.backing)
        return;
    if (native.view.range.base.level || native.view.range.base.layer ||
        native.view.range.extent.levels != 1 || native.view.range.extent.layers != 1 ||
        tile.info.resources.levels != 1 || tile.info.resources.layers != 1 ||
        tile.backing->num_samples != 1 || depth.info.resources.levels != 1 ||
        depth.info.resources.layers != 1 || !depth.info.props.is_depth ||
        depth.backing->state.layout == vk::ImageLayout::eUndefined)
        return;
    u32 tile_bytes = 0;
    if (native.view.format == vk::Format::eR8G8B8A8Uint)
        tile_bytes = 4;
    if (native.view.format == vk::Format::eR32G32B32A32Uint)
        tile_bytes = 16;
    if (!tile_bytes) {
        Why("unrecognized integer tile format");
        return;
    }
    if (tile.info.num_bits / 8 != tile_bytes) {
        Why("tile view reinterprets the backing pixel size");
        return;
    }
    const auto tile_producer =
        std::find_if(image_writers.rbegin(), image_writers.rend(), [&](const auto& p) {
            return p.image == tile.GetImage() && !p.range.base.level && !p.range.base.layer;
        });
    if (tile_producer == image_writers.rend()) {
        Why("no matching compute tile writer in this frame");
        return;
    }
    const u32 pitch = flat[layout.pitch_word] & 0xffffff;
    if (!pitch || !tile.info.size.width || !tile.info.size.height)
        return;
    const u32 width = depth.info.size.width, height = depth.info.size.height;
    if (!width || !height || width != u32(std::abs(regs.viewports[0].xscale) * 2) ||
        height != u32(std::abs(regs.viewports[0].yscale) * 2) ||
        std::abs(regs.viewports[0].xoffset - std::abs(regs.viewports[0].xscale)) > 0.01f ||
        std::abs(regs.viewports[0].yoffset - std::abs(regs.viewports[0].yscale)) > 0.01f)
        return;
    const auto used_axis = [](u32 size, u32 logical, u32 pushed, u32 image_size) {
        const float scale = float(logical) / float(pushed ? pushed : logical);
        const auto last = u32((float(size) - 0.5f) * scale) >> 4;
        return std::min(image_size, last + 1);
    };
    const u32 tile_width =
        used_axis(width, layout.logical_width, push.scene_size & 65535, tile.info.size.width);
    if (tile_width > pitch)
        return;
    u32 tile_height =
        used_axis(height, layout.logical_height, push.scene_size >> 16, tile.info.size.height);
    u64 list_bytes = u64(pitch) * tile_height * 128;
    const std::array<u32, 3> bindings{layout.indices, layout.records, layout.matrices};
    const std::array<u64, 3> limits{list_bytes, 256 * 48, (16 + u64(65536) * 16) * 4};
    std::array<vk::DescriptorBufferInfo, 4> views{};
    std::array<u64, 4> sizes{}, adjusts{};
    std::array<u32, 4> slots{bindings[0], bindings[1], bindings[2], ~0u};
    for (u32 i = 0; i < ps->buffers.size(); ++i)
        if (ps->buffers[i].buffer_type == Shader::BufferType::Flatbuf)
            slots[3] = i;
    for (u32 i = 0; i < 4; ++i) {
        if (slots[i] >= ps->buffers.size() || slots[i] >= push.buf_offsets.size())
            return;
        const auto* entry = Find(writes, slots[i]);
        if (!entry || entry->descriptorType != vk::DescriptorType::eStorageBuffer ||
            !entry->pBufferInfo)
            return;
        const auto view = *entry->pBufferInfo;
        const u64 adjust = i == 3 ? 0 : push.buf_offsets[slots[i]];
        if (!view.buffer || view.range == VK_WHOLE_SIZE || adjust >= view.range ||
            (view.offset & 3) || (adjust & 3))
            return;
        const auto available = (view.range - adjust) & ~u64(3);
        if (i == 0) {
            tile_height = std::min<u64>(tile_height, available / (u64(pitch) * 128));
            if (!tile_height)
                return;
            list_bytes = u64(pitch) * tile_height * 128;
        }
        const auto needed = i == 0  ? list_bytes
                            : i < 3 ? std::min(available, limits[i])
                                    : u64(flat.size_bytes());
        if (!needed || needed > available || (i == 0 && needed != list_bytes))
            return;
        views[i] = view;
        adjusts[i] = adjust;
        sizes[i] = needed + adjust;
    }
    const auto at = views[0].offset + adjusts[0];
    const auto list_producer =
        std::find_if(buffer_writers.rbegin(), buffer_writers.rend(), [&](const auto& p) {
            const bool overlap =
                p.size && list_bytes &&
                (at >= p.offset ? at - p.offset < p.size : p.offset - at < list_bytes);
            return p.buffer == views[0].buffer && overlap;
        });
    if (list_producer == buffer_writers.rend()) {
        Why("no matching compute index-list writer in this frame");
        return;
    }
    if (!Contains(list_producer->offset, list_producer->size, at, list_bytes)) {
        Why("latest declared index writer covers only part of the required list");
        return;
    }
    auto bundle = std::make_shared<Bundle>();
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    bundle->directory = directory / fmt::format("frame-{}-{}", frame, stamp);
    std::error_code error;
    if (!std::filesystem::create_directory(bundle->directory, error)) {
        Why("cannot create unique snapshot folder");
        return;
    }
    std::ostringstream metadata;
    metadata << fmt::format(
        "{{\"version\":1,\"frame\":{},\"gpu_tick\":{},\"ps\":\"{:016x}\",\"vs\":"
        "\"{:016x}\","
        "\"width\":{},\"height\":{},\"depth_samples\":{},\"depth_sample\":0,"
        "\"tile_width\":{},\"tile_height\":{},\"tile_pixel_bytes\":{},\"list_row_"
        "pitch\":{},"
        "\"logical_width\":{},\"logical_height\":{},\"push_width\":{},\"push_"
        "height\":{},"
        "\"object_channel_mask\":{},\"pitch_word\":{},\"channel_word\":{},\"view_"
        "projection_word\":{},"
        "\"tile_writer_cs\":\"{:016x}\",\"tile_writer_dispatch\":{},\"index_"
        "writer_cs\":\"{:016x}\","
        "\"index_writer_dispatch\":{}",
        frame, rasterizer.GetRuntime().GetScheduler().CurrentTick(), ps->pgm_hash, vs->pgm_hash,
        width, height, depth.backing->num_samples, tile_width, tile_height, tile_bytes, pitch,
        layout.logical_width, layout.logical_height, push.scene_size & 65535, push.scene_size >> 16,
        flat[layout.channel_word], layout.pitch_word, layout.channel_word, vp_word,
        tile_producer->shader, tile_producer->dispatch, list_producer->shader,
        list_producer->dispatch);
    metadata << ",\"tile_source_width\":" << tile.info.size.width
             << ",\"tile_source_height\":" << tile.info.size.height;
    metadata << ",\"tile_swizzle\":[" << u32(native.view.mapping.r) << ','
             << u32(native.view.mapping.g) << ',' << u32(native.view.mapping.b) << ','
             << u32(native.view.mapping.a) << ']';
    metadata << ",\"scope\":\"one representative material; shadow-enabled tile-list "
                "candidates, not occlusion or full per-pixel BRDF eligibility\"";
    metadata << ",\"producer_scope\":\"same-frame matching declared compute "
                "write views, not exact written-byte attribution\"";
    bundle->metadata = metadata.str();
    bundle->blobs.resize(8);
    const std::array<const char*, 4> names{"indices.bin", "lights.bin", "matrices.bin",
                                           "fs-bound-constants.bin"};
    for (u32 i = 0; i < 4; ++i) {
        auto& blob = bundle->blobs[i];
        blob.name = names[i];
        blob.bytes = sizes[i];
        blob.adjust = adjusts[i];
        blob.binding = slots[i];
    }
    bundle->blobs[0].writer = list_producer->shader;
    bundle->blobs[0].writer_dispatch = list_producer->dispatch;
    auto& tile_blob = bundle->blobs[4];
    tile_blob.name = "tile-metadata.bin";
    tile_blob.bytes = u64(tile_width) * tile_height * tile_bytes;
    tile_blob.binding = layout.tile;
    tile_blob.writer = tile_producer->shader;
    tile_blob.writer_dispatch = tile_producer->dispatch;
    auto& depth_blob = bundle->blobs[5];
    depth_blob.name = "depth-sample0.f32";
    depth_blob.bytes = u64(width) * height * 4;
    const auto cpu_blob = [&](u32 index, const char* name, std::span<const u32> words) {
        auto& blob = bundle->blobs[index];
        blob.name = name;
        blob.bytes = words.size_bytes();
        blob.cpu.resize(blob.bytes);
        std::memcpy(blob.cpu.data(), words.data(), blob.bytes);
    };
    cpu_blob(6, "fs-cpu-constants.bin", flat);
    cpu_blob(7, "vs-constants.bin", vertex_flat);
    auto& runtime = rasterizer.GetRuntime();
    auto& scheduler = runtime.GetScheduler();
    auto& pool = runtime.GetStagingPool();
    bool submitted = false;
    SCOPE_EXIT {
        if (!submitted)
            for (auto& b : bundle->blobs)
                if (b.gpu.buffer)
                    pool.FreeDeferred(b.gpu);
    };
    scheduler.EndRendering();
    runtime.FlushBarriers();
    scheduler.Record([](vk::CommandBuffer cmd) {
        const vk::MemoryBarrier2 barrier{
            .srcStageMask =
                vk::PipelineStageFlagBits2::eAllCommands | vk::PipelineStageFlagBits2::eHost,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eHostWrite,
            .dstStageMask =
                vk::PipelineStageFlagBits2::eCopy | vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead |
                             vk::AccessFlagBits2::eTransferWrite |
                             vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite};
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    });
    for (u32 i = 0; i < 4; ++i)
        CaptureBuffer(views[i], bundle->blobs[i]);
    const auto tile_state = tile.backing->state;
    {
        SCOPE_EXIT {
            runtime.Transit(&tile, tile_state.layout, tile_state.pl_stage, tile_state.access_mask);
            runtime.FlushBarriers();
        };
        tile_blob.gpu = pool.Request(tile_blob.bytes, VideoCore::MemoryType::HostCached, 16, true);
        const vk::BufferImageCopy copy{
            .bufferOffset = tile_blob.gpu.offset,
            .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .imageExtent = {tile_width, tile_height, 1}};
        runtime.DownloadImage(&tile, tile_blob.gpu.buffer, std::span{&copy, 1});
    }
    CaptureDepth(depth, depth_blob);
    scheduler.Record([](vk::CommandBuffer cmd) {
        const vk::MemoryBarrier2 barrier{
            .srcStageMask =
                vk::PipelineStageFlagBits2::eCopy | vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eTransferRead |
                             vk::AccessFlagBits2::eTransferWrite |
                             vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask =
                vk::PipelineStageFlagBits2::eAllCommands | vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite |
                             vk::AccessFlagBits2::eHostRead};
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    });
    scheduler.DeferOperation([bundle, pool = &pool] { WriteBundle(*bundle, *pool); });
    submitted = true;
    done = true;
    std::printf("Light dump: snapshot recorded; waiting for GPU tick %llu "
                "(diagnostic timings)\n",
                (unsigned long long)scheduler.CurrentTick());
}
void OrderLightDump::Frame() {
    auto& s = *impl;
    if (s.done)
        return;
    ++s.frame;
    s.dispatch = 0;
    s.buffer_writers.clear();
    s.image_writers.clear();
    std::error_code error;
    if (!s.armed && std::filesystem::is_regular_file(s.directory / "go", error)) {
        s.armed = true;
        std::printf("Light dump: armed at display boundary %llu\n", (unsigned long long)s.frame);
    }
}
void OrderLightDump::Dispatch(const Shader::Info& shader,
                              std::span<const vk::WriteDescriptorSet> writes,
                              std::span<const VideoCore::ImageId> images,
                              const Shader::PushData& push) {
    auto& s = *impl;
    if (!s.armed || s.done)
        return;
    ++s.dispatch;
    for (u32 i = 0; i < shader.buffers.size(); ++i) {
        if (i >= push.buf_offsets.size())
            break;
        if (!shader.buffers[i].is_written)
            continue;
        const auto* write = Find(writes, i);
        if (!write || !write->pBufferInfo)
            continue;
        const auto& view = *write->pBufferInfo;
        const u64 adjust = push.buf_offsets[i];
        if (!view.buffer || view.range == VK_WHOLE_SIZE || adjust > view.range ||
            view.offset > ~u64(0) - adjust)
            continue;
        s.buffer_writers.push_back(
            {view.buffer, view.offset + adjust, view.range - adjust, shader.pgm_hash, s.dispatch});
    }
    for (const auto& write : writes) {
        if (write.descriptorType != vk::DescriptorType::eStorageImage ||
            write.descriptorCount != 1 || !write.pImageInfo || !write.pImageInfo->imageView)
            continue;
        const auto native =
            FindView(s.rasterizer.GetTextureCache(), images, write.pImageInfo->imageView);
        if (native.id)
            s.image_writers.push_back(
                {s.rasterizer.GetTextureCache().GetImage(native.id).GetImage(), shader.pgm_hash,
                 s.dispatch, native.view.range});
    }
}
void OrderLightDump::Draw(const GraphicsPipeline& pipeline, const AmdGpu::Regs& regs,
                          std::span<const vk::WriteDescriptorSet> writes,
                          std::span<const VideoCore::ImageId> images, const Shader::PushData& push,
                          VideoCore::ImageId depth) {
    if (!impl->armed || impl->done)
        return;
    impl->Capture(pipeline, regs, writes, images, push, depth);
}
} // namespace Vulkan
