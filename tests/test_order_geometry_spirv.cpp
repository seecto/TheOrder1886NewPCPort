// SPDX-License-Identifier: GPL-2.0-or-later
// CPU-only real-backend fixture: descriptor-fed capture, no Vulkan instance/device.
#include <cassert>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>
#include "shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "shader_recompiler/order_geometry_capture.h"
#include "shader_recompiler/specialization.h"

using namespace Shader;
using namespace Shader::Backend::SPIRV;

int main(int argc, char** argv) {
    static_assert(sizeof(PushData) == 128);
    static_assert(u32(BufferType::ReadConst) == 7 && u32(BufferType::GeometryCapture) == 8);
    static_assert(sizeof(GeometryCapture::Header) == 48);
    Info info{};
    info.hw_stage = HwStage::Vertex;
    info.sw_stage = SwStage::Vertex;
    for (u32 i = 0; i != 4; ++i) info.stores.Set(IR::Attribute::Position0, i);
    info.buffers.push_back({.used_types = IR::Type::U32,
                           .buffer_type = BufferType::GeometryCapture});
    RuntimeInfo runtime{};
    runtime.Initialize(HwStage::Vertex, SwStage::Vertex);
    runtime.hw.vs.geometry_capture = true;
    runtime.hw.vs.emulate_depth_negative_one_to_one = true;
    Profile profile{};
    profile.supported_spirv = 0x00010600;
    profile.support_int64 = true;
    Backend::Bindings bindings{};
    EmitContext ctx{profile, runtime, info, bindings};
    ctx.AddCapability(spv::Capability::Int8);
    ctx.AddCapability(spv::Capability::Int16);
    ctx.AddCapability(spv::Capability::Int64);
    ctx.AddCapability(spv::Capability::PhysicalStorageBufferAddresses);
    ctx.AddExtension("SPV_KHR_physical_storage_buffer");
    const auto main = ctx.OpFunction(ctx.void_id, spv::FunctionControlMask::MaskNone,
                                     ctx.TypeFunction(ctx.void_id));
    ctx.AddEntryPoint(spv::ExecutionModel::Vertex, main, "main", ctx.interfaces);
    ctx.AddLabel();
    ctx.OpStore(ctx.output_position, ctx.ConstantComposite(ctx.F32[4],
        ctx.ConstF32(1.0f), ctx.ConstF32(2.0f), ctx.ConstF32(3.0f), ctx.ConstF32(1.0f)));
    EmitEpilogue(ctx);
    ctx.OpReturn(); ctx.OpFunctionEnd();
    const auto code = ctx.Assemble();
    unsigned atomics = 0, conditional = 0, physical_converts = 0, u64_constants = 0;
    size_t last_atomic = 0, last_output_store = 0;
    for (size_t at = 5; at < code.size();) {
        const auto count = code[at] >> 16;
        assert(count && at + count <= code.size());
        const auto op = static_cast<spv::Op>(code[at] & 0xffff);
        if (op == spv::Op::OpAtomicExchange) { ++atomics; last_atomic = at; }
        if (op == spv::Op::OpBranchConditional) ++conditional;
        if (op == spv::Op::OpConvertUToPtr) ++physical_converts;
        if (op == spv::Op::OpStore && code[at + 1] == ctx.output_position.value)
            last_output_store = at;
        if (op == spv::Op::OpConstant && code[at + 1] == ctx.U64.value) {
            // Only element sizes/offsets are constants; no session output address may appear.
            assert(count == 5 && code[at + 4] == 0 && code[at + 3] <= 16);
            ++u64_constants;
        }
        at += count;
    }
    assert(atomics == 5 && conditional == 1 && physical_converts == 5 && u64_constants);
    assert(last_atomic < last_output_store); // host depth conversion follows capture
    assert(!Sirit::ValidId(ctx.motion_out_cur) && !Sirit::ValidId(ctx.motion_out_prev));
    StageSpecialization a{}, b{};
    a.info = b.info = &info;
    a.runtime_info = b.runtime_info = runtime;
    a.start.unified = 1; b.start.unified = 2;
    assert(!(a == b)); // native header cannot use resource-free start shortcut
    a.runtime_info.hw.vs.geometry_capture = b.runtime_info.hw.vs.geometry_capture = false;
    assert(a == b); // preserve ordinary no-resource behavior
    if (argc > 1) {
        std::ofstream file(argv[1], std::ios::binary);
        file.write(reinterpret_cast<const char*>(code.data()), code.size() * sizeof(u32));
        assert(file);
    }
    std::puts("Geometry capture SPIR-V ABI, descriptor specialization and epilogue ordering passed");
}
