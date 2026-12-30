// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <xxhash.h>
#include "shader_recompiler/specialization.h"

namespace Vulkan::ShaderVariant {
inline constexpr const char* CacheSuffix = "-variants-v3";

// Explicit scalar fields avoid host pointers, structure padding, inactive union
// bytes and encounter ordinals. Including emitted code also separates changes in
// resource analysis or compiler output not described by specialization alone.
class Key {
public:
    template <typename T> void Add(T value) {
        const u64 v = static_cast<u64>(value);
        for (unsigned i = 0; i < 8; ++i) bytes.push_back(u8(v >> (i * 8)));
    }
    void Mapping(const AmdGpu::CompMapping& m) { for (auto c : m.array) Add(c); }
    void Inputs(const AmdGpu::PsInput& p) {
        Add(p.persp_sample_ena); Add(p.persp_center_ena); Add(p.persp_centroid_ena);
        Add(p.persp_pull_model_ena); Add(p.linear_sample_ena); Add(p.linear_center_ena);
        Add(p.linear_centroid_ena); Add(p.line_stipple_tex_ena); Add(p.pos_x_float_ena);
        Add(p.pos_y_float_ena); Add(p.pos_z_float_ena); Add(p.pos_w_float_ena);
        Add(p.front_face_ena); Add(p.ancillary_ena); Add(p.sample_coverage_ena);
        Add(p.pos_fixed_pt_ena);
    }
    void Image(const Shader::ImageSpecialization& x) {
        Add(x.type); Add(x.is_integer); Add(x.is_storage); Add(x.is_cube);
        Add(x.is_srgb); Add(x.is_fmask); Add(x.is_inactive); Mapping(x.dst_select);
        Add(x.num_conversion); Add(x.num_bindings);
    }
    void Runtime(const Shader::RuntimeInfo& r) {
        using namespace Shader;
        Add(r.hw_stage); Add(r.sw_stage);
        Add(r.props.fp_denorm_mode32); Add(r.props.fp_denorm_mode16_64);
        Add(r.props.fp_round_mode32); Add(r.props.fp_round_mode16_64);
        Add(r.props.num_user_data); Add(r.props.num_input_vgprs); Add(r.props.num_allocated_vgprs);
        switch (r.sw_stage) {
        case SwStage::Vertex:
            Add(r.sw.vs.step_rate_0); Add(r.sw.vs.step_rate_1);
            Add(r.sw.vs.vertex_sgpr_offset); Add(r.sw.vs.instance_sgpr_offset);
            Add(r.sw.vs.tess_emulated_primitive); break;
        case SwStage::TessellationControl: {
            const auto& x = r.sw.tcs;
            Add(x.hs_output_cp_stride); Add(x.num_input_control_points); Add(x.num_threads);
            Add(x.tess_type); Add(x.offchip_lds_enable); Add(x.ls_stride); Add(x.hs_output_base);
            break;
        }
        case SwStage::TessellationEval:
            Add(r.sw.tes.hs_output_cp_stride); Add(r.sw.tes.tess_type);
            Add(r.sw.tes.tess_topology); Add(r.sw.tes.tess_partitioning); break;
        default: break;
        }
        switch (r.hw_stage) {
        case HwStage::Local: Add(r.hw.ls.ls_stride); break;
        case HwStage::Export: Add(r.hw.es.vertex_data_size); break;
        case HwStage::Vertex: {
            const auto& x = r.hw.vs;
            Add(x.num_outputs);
            for (const auto& row : x.outputs) for (auto v : row) Add(v);
            Add(x.emulate_depth_negative_one_to_one); Add(x.clip_disable);
            Add(x.user_clip_plane_mask); Add(x.motion_vectors); Add(x.geometry_capture);
            break;
        }
        case HwStage::Geometry: {
            const auto& x = r.hw.gs;
            Add(x.num_outputs);
            for (const auto& row : x.outputs) for (auto v : row) Add(v);
            Add(x.num_invocations); Add(x.output_vertices); Add(x.in_vertex_data_size);
            Add(x.out_vertex_data_size); Add(x.in_primitive); Add(x.mode);
            for (auto v : x.out_primitive) Add(v);
            Add(x.vs_copy_hash); // never the span's process-local address
            break;
        }
        case HwStage::Fragment: {
            const auto& x = r.hw.fs;
            Inputs(x.en_flags); Inputs(x.addr_flags); Add(x.num_inputs);
            for (u32 i = 0; i < std::min(x.num_inputs, u32(x.inputs.size())); ++i) {
                const auto& a = x.inputs[i];
                Add(a.param_index); Add(a.is_default); Add(a.is_flat); Add(a.default_value);
            }
            for (const auto& c : x.color_buffers) {
                Add(c.data_format); Add(c.num_format); Add(c.num_conversion);
                Add(c.export_format); Add(c.blend_self_scale); Mapping(c.swizzle);
            }
            Add(x.z_export_format); Add(x.num_samples); Add(x.mrtz_mask);
            Add(x.front_face_all_bits); Add(x.dual_source_blending);
            Add(x.clip_distance_emulation); Add(x.motion_vectors); break;
        }
        case HwStage::Compute:
            Add(r.hw.cs.shared_memory_size);
            for (auto v : r.hw.cs.workgroup_size) Add(v);
            for (auto v : r.hw.cs.tgid_enable) Add(v);
            break;
        default: break;
        }
    }
    u64 Finish() const { return XXH3_64bits(bytes.data(), bytes.size()); }
private:
    std::vector<u8> bytes;
};

inline u64 Identity(const Shader::StageSpecialization& s, u64 program,
                    std::span<const u32> spirv) {
    Key key;
    key.Add(2); key.Add(program); key.Runtime(s.runtime_info);
    key.Add(s.start.unified); key.Add(s.start.buffer); key.Add(s.start.user_data);
    for (size_t i = 0; i < s.bitset.size(); ++i) key.Add(s.bitset[i]);
    key.Add(bool(s.fetch_shader_data));
    if (s.fetch_shader_data) {
        const auto& f = *s.fetch_shader_data;
        key.Add(f.size); key.Add(f.vertex_offset_sgpr); key.Add(f.instance_offset_sgpr);
        key.Add(f.attributes.size());
        for (const auto& a : f.attributes) {
            key.Add(a.semantic); key.Add(a.dest_vgpr); key.Add(a.num_elements);
            key.Add(a.sgpr_base); key.Add(a.dword_offset); key.Add(a.instance_data);
            key.Add(a.inst_offset); key.Add(a.data_format); key.Add(a.num_format);
        }
    }
    key.Add(s.vs_attribs.size());
    for (const auto& a : s.vs_attribs) {
        key.Add(a.divisor); key.Add(a.num_class); key.Mapping(a.dst_select);
    }
    key.Add(s.buffers.size());
    for (const auto& b : s.buffers) {
        key.Add(b.stride); key.Add(b.is_formatted); key.Add(b.swizzle_enable);
        if (b.is_formatted) {
            key.Add(b.data_format); key.Add(b.num_format); key.Mapping(b.dst_select);
            key.Add(b.num_conversion);
        }
        if (b.swizzle_enable) { key.Add(b.index_stride); key.Add(b.element_size); }
    }
    key.Add(s.images.size());
    for (const auto& i : s.images) key.Image(i);
    key.Add(s.fmasks.size());
    for (const auto& f : s.fmasks) {
        key.Add(f.width); key.Add(f.height); key.Image(f.translation); key.Mapping(f.mapping);
    }
    key.Add(s.samplers.size());
    for (const auto& a : s.samplers) { key.Add(a.force_unnormalized); key.Add(a.force_degamma); }
    key.Add(spirv.size()); key.Add(XXH3_64bits(spirv.data(), spirv.size_bytes()));
    const auto hash = key.Finish();
    return hash ? hash : 1; // zero means absent stage in pipeline recipes
}
} // namespace Vulkan::ShaderVariant
