// SPDX-License-Identifier: GPL-2.0-or-later
// Feed the same two-block IR to the real SRT pass and SPIR-V emitter with opposite
// block addresses. Only the walker generated here runs, on an owned five-word table.
#include <array>
#include <cstring>
#include <fstream>
#include <string_view>
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/ir_passes.h"

int main(int argc, char** argv) {
    using namespace Shader;
    if (argc != 3 || (std::string_view(argv[1]) != "forward" &&
                      std::string_view(argv[1]) != "reverse")) {
        return 2;
    }
    const unsigned first = std::string_view(argv[1]) == "reverse";
    const std::array<u32, 5> table{21, 34, 55, 89, 144};
    const auto address = reinterpret_cast<uintptr_t>(table.data());
    std::array<u32, 16> ud{};
    std::memcpy(ud.data(), &address, sizeof(address));
    for (u32 i = 0; i < table.size(); ++i) {
        ud[i + 2] = i;
    }
    Info info{};
    info.hw_stage = HwStage::Fragment;
    info.sw_stage = SwStage::Fragment;
    info.user_data = ud;
    RuntimeInfo runtime{};
    runtime.Initialize(info.hw_stage, info.sw_stage);
    runtime.props.num_user_data = ud.size();
    runtime.hw.fs.color_buffers[0].num_format = AmdGpu::NumberFormat::Float;
    Profile profile{};
    profile.supported_spirv = 0x00010600;
    profile.support_int64 = true;
    Common::ObjectPool<IR::Inst> pool;
    IR::Block blocks[]{IR::Block{pool}, IR::Block{pool}};
    IR::Program program{info};
    program.blocks = {&blocks[first], &blocks[1 - first]};
    program.post_order_blocks = {program.blocks.back(), program.blocks.front()};
    std::array<IR::Inst*, 5> reads{};
    for (unsigned group = 0; group < 2; ++group) {
        auto* block = program.blocks[group];
        IR::IREmitter ir(*block);
        const auto low = ir.GetUserData(IR::ScalarReg(0));
        const auto high = ir.GetUserData(IR::ScalarReg(1));
        const auto base = ir.CompositeConstruct(low, high);
        for (unsigned i = group ? 3 : 0; i < (group ? 5 : 3); ++i) {
            const auto offset = ir.GetUserData(IR::ScalarReg(i + 2));
            const auto value = ir.ReadConst(base, offset);
            reads[i] = value.Inst();
            ir.SetAttribute(IR::Attribute::RenderTarget0, ir.BitCast<IR::F32>(value), i % 4);
        }
        if (group) {
            ir.Epilogue();
        }
        program.syntax_list.push_back({.data = {.block = block},
                                       .type = IR::AbstractSyntaxNode::Type::Block});
    }
    program.syntax_list.push_back({.type = IR::AbstractSyntaxNode::Type::Return});
    Optimization::FlattenExtendedUserdataPass(program);
    const auto flat = info.FlatUserData();
    if (flat.size() != ud.size() + table.size()) {
        return 3;
    }
    for (unsigned i = 0; i < reads.size(); ++i) {
        const auto slot = reads[i]->Flags<u32>();
        if (slot < ud.size() || slot >= flat.size() || flat[slot] != table[i]) {
            return 4;
        }
    }
    Optimization::CollectShaderInfoPass(program, profile);
    Backend::Bindings bindings{};
    const auto words = Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
    if (words.empty() || words.front() != 0x07230203) {
        return 5;
    }
    std::ofstream out(argv[2], std::ios::binary);
    out.write(reinterpret_cast<const char*>(words.data()), words.size() * sizeof(u32));
    out.close();
    return out ? 0 : 6;
}
