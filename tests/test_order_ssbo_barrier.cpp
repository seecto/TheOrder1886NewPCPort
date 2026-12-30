// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Where the opt-in store-then-load barrier pass (ORDER1886_SSBO_BARRIER) puts its barriers, on
// hand-built IR. It does not run a shader on a GPU.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "common/logging/log.h"
#include "common/object_pool.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/order_ssbo_barrier.h"

void assert_fail_impl() {
    std::abort();
}
[[noreturn]] void unreachable_impl() {
    std::abort();
}
namespace Common::Log {
bool ShouldLog(Level) {
    return false;
}
void Write(std::string_view, Level, const char*, int, const char*, std::string&&) {}
} // namespace Common::Log

namespace {

using Shader::IR::Opcode;

enum class Access { Store, Load, Atomic };
struct Use {
    Access access;
    unsigned binding;
};

/// The opcodes of one block after the pass, reduced to the accesses and 'B' for a barrier.
std::string Run(const std::vector<Use>& uses) {
    Common::ObjectPool<Shader::IR::Inst> pool;
    Shader::IR::Block block{pool};
    Shader::Info info{};
    Shader::IR::Program program{info};
    Shader::IR::IREmitter ir(block);
    for (const Use& use : uses) {
        const auto handle = ir.Imm32(use.binding);
        const auto address = ir.Imm32(0);
        switch (use.access) {
        case Access::Store:
            ir.StoreBufferU32(1, handle, address, ir.Imm32(1u), {});
            break;
        case Access::Load:
            (void)ir.LoadBufferU32(1, handle, address, {});
            break;
        case Access::Atomic:
            (void)ir.BufferAtomicIAdd(handle, address, ir.Imm32(1u), {});
            break;
        }
    }
    program.blocks.push_back(&block);
    Shader::Optimization::InsertSsboStoreLoadBarrier(program);
    std::string out;
    for (const auto& inst : block.Instructions()) {
        switch (inst.GetOpcode()) {
        case Opcode::StoreBufferU32: out += 'S'; break;
        case Opcode::LoadBufferU32: out += 'L'; break;
        case Opcode::BufferAtomicIAdd32: out += 'A'; break;
        case Opcode::DeviceMemoryBarrier: out += 'B'; break;
        default: break;
        }
    }
    return out;
}

} // namespace

int main() {
    // Off unless asked for by name.
    static_assert(!Shader::OrderSsboBarrierRequested(nullptr));
    static_assert(!Shader::OrderSsboBarrierRequested("0"));
    static_assert(!Shader::OrderSsboBarrierRequested("10"));
    static_assert(Shader::OrderSsboBarrierRequested("1"));

    using enum Access;
    assert(Run({{Store, 0}, {Load, 0}}) == "SBL");
    assert(Run({{Load, 0}, {Store, 0}}) == "LSB");
    assert(Run({{Store, 0}, {Load, 1}}) == "SL");
    assert(Run({{Store, 0}}) == "S");
    assert(Run({{Load, 0}}) == "L");
    assert(Run({{Atomic, 0}, {Atomic, 0}}) == "AA");
    assert(Run({{Atomic, 0}, {Load, 0}}) == "ABL");
    assert(Run({{Store, 1}, {Store, 0}, {Load, 1}}) == "SBSL");
    std::puts("ssbo barrier: ok");
}
