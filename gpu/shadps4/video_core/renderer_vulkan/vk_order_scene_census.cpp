// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_order_scene_census.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "core/memory.h"
#include "video_core/amdgpu/regs.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/order_vertex_model.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_order_scene.h"

namespace Vulkan {
namespace {

const char* CensusDirectory() {
    static const char* directory = std::getenv("ORDER1886_SCENE_CENSUS");
    return directory;
}

std::FILE* census = nullptr;
u32 census_draw = 0;

void PrintBuffer(const Shader::Info& info, u32 index) {
    if (index >= info.buffers.size()) {
        std::fprintf(census, ",,,");
        return;
    }
    const auto sharp = info.buffers[index].GetSharp(info);
    std::fprintf(census, ",%llx,%u,%u", static_cast<unsigned long long>(sharp.base_address),
                 u32(sharp.stride), sharp.num_records);
}

/// The first words of a buffer, and whether the GPU wrote them.
void PrintWords(const OrderSceneDraw& draw, const Shader::Info& info, u32 index, u32 count) {
    std::fputc(',', census);
    if (index >= info.buffers.size()) {
        return;
    }
    const auto sharp = info.buffers[index].GetSharp(info);
    const u32 bytes = std::min<u32>(count * 4, sharp.GetSize());
    if (bytes == 0) {
        return;
    }
    std::fputc(draw.buffers.IsRegionGpuModified(sharp.base_address, bytes) ? 'G' : 'C', census);
    std::vector<u32> words(bytes / 4);
    Core::Memory::Instance()->CopySparseMemory(sharp.base_address,
                                               reinterpret_cast<u8*>(words.data()),
                                               words.size() * 4);
    for (const u32 word : words) {
        std::fprintf(census, " %08x", word);
    }
}

void PrintMatrix(std::span<const u32> flat, u32 at) {
    std::fputc(',', census);
    if (at == OrderVertexModel::None || at + 16 > flat.size()) {
        return;
    }
    for (u32 i = 0; i < 16; ++i) {
        std::fprintf(census, i ? " %.9g" : "%.9g", double(std::bit_cast<float>(flat[at + i])));
    }
}

} // namespace

bool OrderSceneCensusEnabled() {
    return CensusDirectory() != nullptr;
}

void NoteOrderSceneDraw(const OrderSceneDraw& draw, const OrderVertexModel& model) {
    if (!census) {
        return;
    }
    const auto& regs = draw.regs;
    const auto& vs = draw.pipeline.GetStage(Shader::SwStage::Vertex);
    const auto* ps = draw.pipeline.GetStages()[u32(Shader::SwStage::Fragment)];
    const auto& viewport = regs.viewports[0];
    u32 targets = 0;
    for (u32 cb = 0; cb < 8; ++cb) {
        targets |= u32(regs.color_buffers[cb] && regs.color_target_mask.GetMask(cb) != 0) << cb;
    }
    std::fprintf(census, "%u,%llx,%llx,%x,%.0f,%.0f,%08llx,%08llx,%u,%s", census_draw++,
                 static_cast<unsigned long long>(
                     targets & 1 ? regs.color_buffers[0].Address() : 0),
                 static_cast<unsigned long long>(
                     regs.depth_buffer.DepthValid() ? regs.depth_buffer.DepthAddress() : 0),
                 targets, double(viewport.xscale) * 2, double(viewport.yscale) * 2,
                 static_cast<unsigned long long>(vs.pgm_hash),
                 static_cast<unsigned long long>(ps ? ps->pgm_hash : 0), u32(model.kind),
                 model.problem);
    std::fprintf(census, ",%u,%u,%u,%u,%u,%u,%u", u32(regs.primitive_type),
                 u32(regs.depth_control.depth_enable), u32(regs.depth_control.depth_write_enable),
                 u32(regs.depth_control.depth_func), u32(regs.blend_control[0].enable),
                 u32(ps && ps->has_discard) << 3 | regs.depth_shader_control.kill_enable |
                     regs.depth_shader_control.coverage_to_mask_enable << 1 |
                     regs.depth_shader_control.mask_export_enable << 2,
                 u32(regs.polygon_control.CullingMode()));
    std::fprintf(census, ",%llx,%u,%u,%u,%u,%u,%llx,%u",
                 static_cast<unsigned long long>(draw.indices),
                 regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? 2u : 4u,
                 regs.num_indices, regs.num_instances.NumInstances(), draw.first_vertex,
                 draw.first_instance, static_cast<unsigned long long>(draw.indirect),
                 draw.max_draws);
    PrintBuffer(vs, model.positions);
    PrintBuffer(vs, model.matrices);
    PrintBuffer(vs, model.records);
    PrintBuffer(vs, model.remap);
    const auto flat = vs.FlatUserData();
    std::fprintf(census, ",%d", model.record_index < flat.size() ? s32(flat[model.record_index]) : -1);
    PrintMatrix(flat, model.object);
    PrintMatrix(flat, model.view_projection);
    PrintWords(draw, vs, model.records, 16);
    PrintWords(draw, vs, model.remap, 16);
    PrintWords(draw, vs, model.matrices, 48);
    PrintWords(draw, vs, model.positions, 48);
    PrintBuffer(vs, model.weights[0]);
    PrintWords(draw, vs, model.weights[0], 48);
    PrintBuffer(vs, model.bones[0]);
    PrintWords(draw, vs, model.bones[0], 48);
    std::fputc(',', census);
    if (ps && !ps->FlatUserData().empty()) {
        for (const u32 word : ps->FlatUserData()) {
            std::fprintf(census, " %08x", word);
        }
    }
    std::fputc('\n', census);
}

void NoteOrderSceneFrame() {
    const char* directory = CensusDirectory();
    if (!directory) {
        return;
    }
    if (census) {
        std::fclose(census);
        census = nullptr;
    }
    static u32 frame = 0;
    ++frame;
    std::error_code error;
    const auto base = std::filesystem::path{directory};
    if (!std::filesystem::remove(base / "go", error)) {
        return;
    }
    census = std::fopen((base / ("frame-" + std::to_string(frame) + ".csv")).string().c_str(), "w");
    census_draw = 0;
    if (census) {
        std::fprintf(census,
                     "draw,color,depth,targets,width,height,vs,ps,kind,problem,primitive,depth_test,"
                     "depth_write,depth_func,blend,discard,cull,indices,index_size,num_indices,"
                     "instances,first_vertex,first_instance,indirect,max_draws,position,"
                     "position_stride,position_records,matrices,matrices_stride,matrices_records,"
                     "records,records_stride,records_records,remap,remap_stride,remap_records,"
                     "record_index,object,view_projection,record_words,remap_words,matrix_words,"
                     "position_words,weights,weights_stride,weights_records,weight_words,bones,"
                     "bones_stride,bones_records,bone_words,ps_words\n");
    }
}

std::string OrderSceneCheckFile(u32 frame, u32 width, u32 height) {
    const char* directory = CensusDirectory();
    std::error_code error;
    if (!directory || !std::filesystem::remove(std::filesystem::path{directory} / "check", error)) {
        return {};
    }
    return std::string{directory} + "/check-" + std::to_string(frame) + "_" + std::to_string(width) +
           "x" + std::to_string(height) + ".raw";
}

} // namespace Vulkan
