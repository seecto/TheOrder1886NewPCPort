// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/order_shader_meta_fields.h"
#include "common/serdes.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/specialization.h"
#include "video_core/order_cache_versions.h"
#include "video_core/renderer_vulkan/order_shader_variant.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <memory>

namespace Shader::MetaFields {
namespace {
// Do not memset a live nontrivial static_vector. Storage starts zero BEFORE
// normal typed construction; named fields/elements are then assigned normally.
template <class T> struct Zero {
    alignas(T) std::array<std::byte, sizeof(T)> bytes{};
    T *value{::new (static_cast<void *>(bytes.data())) T{}};
    ~Zero() { std::destroy_at(value); }
    T &Get() { return *value; }
};
template <class T> void Activate(T &value) { ::new (static_cast<void *>(&value)) T{}; }
#define C(field) d.field = s.field
template <class T> void Copy(SharpFetch<T> &d, const SharpFetch<T> &s) {
    C(immediates);
    C(offsets);
    C(load_mask);
}
void Copy(UniformResourceGuard &d, const UniformResourceGuard &s) {
    Copy(d.count, s.count);
    C(threshold);
    C(proven_uses);
    C(enabled);
}
void Copy(BufferResource &d, const BufferResource &s) {
    Copy(d.sharp_fetch, s.sharp_fetch);
    C(used_types);
    C(buffer_type);
    C(is_written);
    C(is_formatted);
    C(post_op);
    C(post_op_dw1_mask);
    C(readconst_size_bytes);
}
void Copy(ImageResource &d, const ImageResource &s) {
    Copy(d.sharp_fetch, s.sharp_fetch);
    Copy(d.uniform_guard, s.uniform_guard);
    C(is_depth);
    C(is_atomic);
    C(is_array);
    C(is_written);
    C(is_r128);
    C(needs_native);
    C(constant_mip_index);
    C(declared_binding_count);
    C(mip_fallback_mode);
    C(post_op);
}
void Copy(SamplerResource &d, const SamplerResource &s) {
    Copy(d.sharp_fetch, s.sharp_fetch);
    C(post_op);
    C(post_op_tsharp_dw3_off);
    C(is_depth);
}
void Copy(FMaskResource &d, const FMaskResource &s) { Copy(d.source, s.source); }
void Copy(ImageSpecialization &d, const ImageSpecialization &s) {
    C(type);
    C(is_integer);
    C(is_storage);
    C(is_cube);
    C(is_srgb);
    C(is_fmask);
    C(is_inactive);
    C(dst_select.array);
    C(num_conversion);
    C(num_bindings);
}
void Copy(VsAttribSpecialization &d, const VsAttribSpecialization &s) {
    C(divisor);
    C(num_class);
    C(dst_select.array);
}
void Copy(BufferSpecialization &d, const BufferSpecialization &s) {
    C(stride);
    C(is_formatted);
    C(swizzle_enable);
    if (s.is_formatted) {
        C(data_format);
        C(num_format);
        C(dst_select.array);
        C(num_conversion);
    }
    if (s.swizzle_enable) {
        C(index_stride);
        C(element_size);
    }
}
void Copy(FMaskSpecialization &d, const FMaskSpecialization &s) {
    C(width);
    C(height);
    Copy(d.translation, s.translation);
    C(mapping.array);
}
void Copy(SamplerSpecialization &d, const SamplerSpecialization &s) {
    C(force_unnormalized);
    C(force_degamma);
}
void Copy(AmdGpu::PsInput &d, const AmdGpu::PsInput &s) {
    C(persp_sample_ena);
    C(persp_center_ena);
    C(persp_centroid_ena);
    C(persp_pull_model_ena);
    C(linear_sample_ena);
    C(linear_center_ena);
    C(linear_centroid_ena);
    C(line_stipple_tex_ena);
    C(pos_x_float_ena);
    C(pos_y_float_ena);
    C(pos_z_float_ena);
    C(pos_w_float_ena);
    C(front_face_ena);
    C(ancillary_ena);
    C(sample_coverage_ena);
    C(pos_fixed_pt_ena);
}
void Copy(PsColorBuffer &d, const PsColorBuffer &s) {
    C(data_format);
    C(num_format);
    C(num_conversion);
    C(export_format);
    C(blend_self_scale);
    C(swizzle.array);
}
template <class T> void HostOutputs(T &d, const T &s) {
    // HDR replaces the legacy byte-sized motion bool with a u8 mode in its
    // separately qualified namespace. Preserve the complete byte on that base.
    if constexpr (requires { s.host_outputs; })
        d.host_outputs = s.host_outputs;
    else
        d.motion_vectors = s.motion_vectors;
}
template <class To, class From> void List(To &d, const From &s) {
    if (s.size() > s.capacity())
        throw Serialization::DecodeError{"invalid native resource count"};
    for (const auto &item : s)
        Copy(d.emplace_back(), item);
}
template <class V> void Elements(Serialization::Writer &writer, const V &values) {
    writer.Write(values.size());
    for (const auto &item : values) {
        Zero<typename V::value_type> d;
        Copy(d.Get(), item);
        writer.Write(d.Get());
    }
}
} // namespace

void Persistent(Serialization::Archive &ar, const InfoPersistent &s) {
    Zero<InfoPersistent> output;
    auto &d = output.Get();
    List(d.buffers, s.buffers);
    List(d.images, s.images);
    List(d.samplers, s.samplers);
    List(d.fmasks, s.fmasks);
    C(ud_mask.mask);
    C(fetch_shader_sgpr_base);
    C(shared_memory_scratch_size);
    C(pgm_hash);
    C(tess_consts_dword_offset);
    C(tess_consts_ptr_base);
    C(hw_stage);
    C(sw_stage);
    C(mrt_mask);
    C(has_fetch_shader);
    C(has_bitwise_xor);
    C(uses_dma);
    Serialization::Writer{ar}.Write(&d, sizeof(d));
}

void Runtime(Serialization::Archive &ar, const RuntimeInfo &s) {
    Zero<RuntimeInfo> output;
    auto &d = output.Get();
    C(hw_stage);
    C(sw_stage);
    C(props.fp_denorm_mode32);
    C(props.fp_denorm_mode16_64);
    C(props.fp_round_mode32);
    C(props.fp_round_mode16_64);
    C(props.num_user_data);
    C(props.num_input_vgprs);
    C(props.num_allocated_vgprs);
    switch (s.sw_stage) {
    case SwStage::Vertex:
        Activate(d.sw.vs);
        C(sw.vs.step_rate_0);
        C(sw.vs.step_rate_1);
        C(sw.vs.vertex_sgpr_offset);
        C(sw.vs.instance_sgpr_offset);
        C(sw.vs.tess_emulated_primitive);
        break;
    case SwStage::TessellationControl:
        Activate(d.sw.tcs);
        C(sw.tcs.hs_output_cp_stride);
        C(sw.tcs.num_input_control_points);
        C(sw.tcs.num_threads);
        C(sw.tcs.tess_type);
        C(sw.tcs.offchip_lds_enable);
        C(sw.tcs.ls_stride);
        C(sw.tcs.hs_output_base);
        break;
    case SwStage::TessellationEval:
        Activate(d.sw.tes);
        C(sw.tes.hs_output_cp_stride);
        C(sw.tes.tess_type);
        C(sw.tes.tess_topology);
        C(sw.tes.tess_partitioning);
        break;
    case SwStage::Fragment:
    case SwStage::Geometry:
    case SwStage::Compute:
        break;
    default:
        throw Serialization::DecodeError{"invalid software stage"};
    }
    switch (s.hw_stage) {
    case HwStage::Local:
        Activate(d.hw.ls);
        C(hw.ls.ls_stride);
        break;
    case HwStage::Export:
        Activate(d.hw.es);
        C(hw.es.vertex_data_size);
        break;
    case HwStage::Vertex:
        Activate(d.hw.vs);
        C(hw.vs.num_outputs);
        C(hw.vs.outputs);
        C(hw.vs.emulate_depth_negative_one_to_one);
        C(hw.vs.clip_disable);
        C(hw.vs.user_clip_plane_mask);
        C(hw.vs.motion_vectors);
        C(hw.vs.geometry_capture);
        break;
    case HwStage::Geometry:
        Activate(d.hw.gs);
        C(hw.gs.num_outputs);
        C(hw.gs.outputs);
        C(hw.gs.num_invocations);
        C(hw.gs.output_vertices);
        C(hw.gs.in_vertex_data_size);
        C(hw.gs.out_vertex_data_size);
        C(hw.gs.in_primitive);
        C(hw.gs.out_primitive);
        C(hw.gs.mode);
        C(hw.gs.vs_copy_hash);
        // Cached warmup consumes saved SPIR-V; the copy shader span belongs to
        // the compiling process. Live QueueShader receives a fresh register span.
        d.hw.gs.vs_copy = {};
        break;
    case HwStage::Fragment:
        Activate(d.hw.fs);
        Copy(d.hw.fs.en_flags, s.hw.fs.en_flags);
        Copy(d.hw.fs.addr_flags, s.hw.fs.addr_flags);
        C(hw.fs.num_inputs);
        if (s.hw.fs.num_inputs > s.hw.fs.inputs.size())
            throw Serialization::DecodeError{"invalid PS inputs"};
        for (size_t i = 0; i < s.hw.fs.num_inputs; ++i) {
            d.hw.fs.inputs[i].param_index = s.hw.fs.inputs[i].param_index;
            d.hw.fs.inputs[i].is_default = s.hw.fs.inputs[i].is_default;
            d.hw.fs.inputs[i].is_flat = s.hw.fs.inputs[i].is_flat;
            d.hw.fs.inputs[i].default_value = s.hw.fs.inputs[i].default_value;
        }
        for (size_t i = 0; i < s.hw.fs.color_buffers.size(); ++i) {
            Copy(d.hw.fs.color_buffers[i], s.hw.fs.color_buffers[i]);
        }
        C(hw.fs.z_export_format);
        C(hw.fs.num_samples);
        C(hw.fs.mrtz_mask);
        C(hw.fs.front_face_all_bits);
        C(hw.fs.dual_source_blending);
        C(hw.fs.clip_distance_emulation);
        HostOutputs(d.hw.fs, s.hw.fs);
        break;
    case HwStage::Compute:
        Activate(d.hw.cs);
        C(hw.cs.shared_memory_size);
        C(hw.cs.workgroup_size);
        C(hw.cs.tgid_enable);
        break;
    case HwStage::Hull:
        break;
    default:
        throw Serialization::DecodeError{"invalid hardware stage"};
    }
    Serialization::Writer{ar}.Write(d);
}

void Resources(Serialization::Archive &ar, const StageSpecialization &s) {
    Serialization::Writer writer{ar};
    Elements(writer, s.vs_attribs);
    Elements(writer, s.buffers);
    Elements(writer, s.images);
    Elements(writer, s.fmasks);
    Elements(writer, s.samplers);
}
void Walker(Serialization::Archive &ar, const PersistentSrtInfo &s) {
    Zero<PersistentSrtInfo> output;
    auto &d = output.Get();
    d.walker_func = nullptr;
    C(walker_func_size);
    C(flattened_bufsize_dw);
    Serialization::Writer writer{ar};
    writer.Write(d);
    if (s.walker_func_size) {
        if (!s.walker_func)
            throw Serialization::DecodeError{"missing walker bytes"};
        writer.Write(reinterpret_cast<const u8 *>(s.walker_func), s.walker_func_size);
    }
}
void InfoData(Serialization::Archive &ar, const Info &value) {
    Persistent(ar, value);
    Serialization::Writer{ar}.Write(value.flattened_ud_buf);
    Walker(ar, value.srt_info);
}
void Specialization(Serialization::Archive &ar, const StageSpecialization &value) {
    Serialization::Writer writer{ar};
    writer.Write(value.start);
    Runtime(ar, value.runtime_info);
    writer.Write(value.bitset.to_string());
    if (value.fetch_shader_data) {
        const auto &fetch = *value.fetch_shader_data;
        writer.Write(sizeof(fetch));
        // Match the native preallocation and field order. Attributes have9u8
        // fields, so there is no host pointer or padding in this array.
        static_assert(sizeof(Gcn::VertexAttribute) == 9);
        ar.Grow(6 + fetch.attributes.size() * sizeof(Gcn::VertexAttribute));
        writer.Write(fetch.size);
        writer.Write(fetch.vertex_offset_sgpr);
        writer.Write(fetch.instance_offset_sgpr);
        writer.Write(fetch.attributes);
    } else
        writer.Write(size_t{0});
    Resources(ar, value);
}
bool ReadSpecialization(Serialization::Archive &ar, StageSpecialization &value) {
    Serialization::Reader reader{ar};
    reader.Read(value.start);
    reader.Read(value.runtime_info);
    std::string bits;
    reader.Read(bits);
    value.bitset = std::bitset<StageSpecialization::MaxStageResources>{bits};
    u64 fetch_size{};
    reader.Read(fetch_size);
    if (fetch_size) {
        Gcn::FetchShaderData fetch;
        reader.Read(fetch.size);
        reader.Read(fetch.vertex_offset_sgpr);
        reader.Read(fetch.instance_offset_sgpr);
        reader.Read(fetch.attributes);
        value.fetch_shader_data = std::move(fetch);
    }
    reader.Read(value.vs_attribs);
    reader.Read(value.buffers);
    reader.Read(value.images);
    reader.Read(value.fmasks);
    reader.Read(value.samplers);
    return true;
}
#undef C
} // namespace Shader::MetaFields
