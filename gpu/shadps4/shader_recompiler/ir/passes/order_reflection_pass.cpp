// SPDX-License-Identifier: GPL-2.0-or-later
// Reflections of the frame in the probe lookup of The Order's lighting shaders.
//
// Each lighting shader samples one cube array of reflection probes with an explicit level, and
// multiplies the texel by the baked specular visibility (a clamped lobe of the specular
// lightmap), the specular intensity, the occlusion image, the probe tint and Fresnel. This pass
// keeps that product and replaces only the texel where vk_order_reflections.cpp found a hit:
//
//   texel' = mix(texel, reflection / (probe tint * baked visibility), confidence)
//
// so roughness, Fresnel and colour stay the game's. The reflection arrives in the image these
// shaders already fetch their occlusion from, see Pack() in host_shaders/order_reflections.comp.

#include <cstdio>
#include <optional>
#include <mutex>
#include <unordered_set>

#include <boost/container/small_vector.hpp>

#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/order_reflections.h"

namespace Shader::Optimization {

namespace {

/// Spherical-harmonics factor of the specular lightmap's lobe, in no other clamped factor.
constexpr f32 VisibilityFactor = -0.6909885406494140625f;

bool Contains(const IR::Value& value, f32 constant, u32 depth) {
    if (value.Type() == IR::Type::F32 && value.IsImmediate()) {
        return value.F32() == constant;
    }
    const IR::Inst* inst = value.TryInst();
    if (!inst || depth == 0 || inst->GetOpcode() == IR::Opcode::Phi) {
        return false;
    }
    for (size_t i = 0; i < inst->NumArgs(); ++i) {
        if (Contains(inst->Arg(i), constant, depth - 1)) {
            return true;
        }
    }
    return false;
}

bool IsConstantLoad(const IR::Value& value) {
    const IR::Inst* inst = value.TryInst();
    if (inst && inst->GetOpcode() == IR::Opcode::BitCastF32U32) {
        inst = inst->Arg(0).TryInst();
    }
    return inst && (inst->GetOpcode() == IR::Opcode::ReadConst ||
                    inst->GetOpcode() == IR::Opcode::ReadConstBuffer);
}

/// The product one channel of the probe texel runs through. Some materials tint the sum of the
/// probe term and another highlight instead: (texel * factors + highlight) * tint.
struct Term {
    IR::Inst* texel{};
    IR::Inst* end{}; ///< the last multiplication
    boost::container::small_vector<IR::Value, 12> factors;
    IR::Inst* tinting{}; ///< the multiplication of the sum, where there is one
    u32 sum_operand{};
    IR::Value tint;
    IR::Value visibility;

    void Classify(const IR::Value& factor, u32 depth) {
        if (IsConstantLoad(factor)) {
            tint = factor;
            return;
        }
        const IR::Inst* inst = factor.TryInst();
        if (!inst) {
            return;
        }
        if (inst->GetOpcode() == IR::Opcode::FPMul32 && depth) {
            Classify(inst->Arg(0), depth - 1);
            Classify(inst->Arg(1), depth - 1);
        } else if ((inst->GetOpcode() == IR::Opcode::FPSaturate32 ||
                    inst->GetOpcode() == IR::Opcode::FPClamp32) &&
                   Contains(inst->Arg(0), VisibilityFactor, 5)) {
            visibility = factor;
        }
    }

    bool Follow() {
        IR::Inst* at = texel;
        for (u32 i = 0; i < 12 && at->UseCount() == 1; ++i) {
            const IR::Use use = at->Uses().front();
            if (use.user->GetOpcode() != IR::Opcode::FPMul32) {
                break;
            }
            factors.push_back(use.user->Arg(1 - use.operand));
            Classify(factors.back(), 3);
            at = end = use.user;
        }
        if (!end || !tint.IsEmpty()) {
            return end != nullptr;
        }
        for (u32 i = 0; i < 4 && at->UseCount() == 1; ++i) {
            const IR::Use use = at->Uses().front();
            if (use.user->GetOpcode() == IR::Opcode::FPMul32 && i) {
                const IR::Value found = visibility;
                Classify(use.user->Arg(1 - use.operand), 3);
                visibility = found;
                tinting = use.user;
                sum_operand = use.operand;
                break;
            }
            if (use.user->GetOpcode() != IR::Opcode::FPAdd32) {
                break;
            }
            at = use.user;
        }
        return tinting && !tint.IsEmpty();
    }
};

std::optional<u32> OcclusionImage(const IR::Program& program) {
    for (u32 i = 0; i < program.info.images.size(); ++i) {
        const auto& resource = program.info.images[i];
        const auto image = resource.GetSharp(program.info);
        if (image.GetDataFmt() == AmdGpu::DataFormat::Format8_8 && image.NumLevels() == 1 &&
            !resource.is_written &&
            image.GetViewType(resource.is_array) == AmdGpu::ImageType::Color2D) {
            return i;
        }
    }
    return std::nullopt;
}

bool Constant(const IR::Value& value, f32 number) {
    return value.Type() == IR::Type::F32 && value.IsImmediate() && value.F32() == number;
}

// The recovered opaque-material LOD, not an arbitrary cube sample. Keep other
// probe uses (including fixed-LOD/environment/forward passes) native.
bool MaterialLod(const IR::Value& value) {
    const auto* maximum = value.TryInst();
    if (!maximum || maximum->GetOpcode() != IR::Opcode::FPMax32) return false;
    const auto inner = Constant(maximum->Arg(0), 0.0f) ? maximum->Arg(1)
                     : Constant(maximum->Arg(1), 0.0f) ? maximum->Arg(0) : IR::Value{};
    const auto* affine = inner.TryInst();
    if (!affine) return false;
    // Recorded493fdd71 exports exactly this unfused spelling of 10*r-1:
    // 9 - (10*(-r) + 10). Recognize the shape without rewriting its rounding.
    if (affine->GetOpcode() == IR::Opcode::FPSub32 && Constant(affine->Arg(0), 9.0f)) {
        const auto* complement = affine->Arg(1).TryInst();
        if (!complement) return false;
        IR::Value negative;
        if (complement->GetOpcode() == IR::Opcode::FPFma32 &&
            Constant(complement->Arg(2), 10.0f)) {
            negative = Constant(complement->Arg(0), 10.0f) ? complement->Arg(1)
                       : Constant(complement->Arg(1), 10.0f) ? complement->Arg(0) : IR::Value{};
        } else if (complement->GetOpcode() == IR::Opcode::FPAdd32) {
            const auto product = Constant(complement->Arg(0), 10.0f) ? complement->Arg(1)
                               : Constant(complement->Arg(1), 10.0f) ? complement->Arg(0) : IR::Value{};
            const auto* multiply = product.TryInst();
            if (multiply && multiply->GetOpcode() == IR::Opcode::FPMul32)
                negative = Constant(multiply->Arg(0), 10.0f) ? multiply->Arg(1)
                           : Constant(multiply->Arg(1), 10.0f) ? multiply->Arg(0) : IR::Value{};
        }
        const auto* negate = negative.TryInst();
        return negate && negate->GetOpcode() == IR::Opcode::FPNeg32;
    }
    if (affine->GetOpcode() == IR::Opcode::FPFma32) {
        return (Constant(affine->Arg(0), 10.0f) || Constant(affine->Arg(1), 10.0f)) &&
               Constant(affine->Arg(2), -1.0f);
    }
    if (affine->GetOpcode() != IR::Opcode::FPAdd32) return false;
    const auto product = Constant(affine->Arg(0), -1.0f) ? affine->Arg(1)
                       : Constant(affine->Arg(1), -1.0f) ? affine->Arg(0) : IR::Value{};
    const auto* multiply = product.TryInst();
    return multiply && multiply->GetOpcode() == IR::Opcode::FPMul32 &&
           (Constant(multiply->Arg(0), 10.0f) || Constant(multiply->Arg(1), 10.0f));
}

const char* ExtraOutputFailure(const IR::Program& program) {
    std::array<u32, 2> channels{};
    for (const auto* block : program.blocks) {
        for (const auto& inst : block->Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::Discard ||
                inst.GetOpcode() == IR::Opcode::DiscardCond) return "coverage:discard";
            if (inst.GetOpcode() != IR::Opcode::SetAttribute) continue;
            const auto attribute = inst.Arg(0).Attribute();
            if (attribute == IR::Attribute::Depth) return "coverage:depth-export";
            if (IR::IsMrt(attribute) && attribute > IR::Attribute::RenderTarget1)
                return "coverage:additional-mrt";
            if (attribute == IR::Attribute::RenderTarget0 ||
                attribute == IR::Attribute::RenderTarget1) {
                channels[static_cast<u32>(attribute)] |= 1U << inst.Arg(2).U32();
            }
        }
    }
    if ((channels[0] & 7) != 7) return "coverage:mrt0-rgb-missing";
    if ((channels[1] & 7) != 7) return "coverage:mrt1-rgb-missing";
    return nullptr;
}

struct Colour {
    std::array<IR::F32, 3> channel;
};

/// Pack() in order_reflections.comp: three 10-bit logarithmic channels.
Colour Unpack(IR::IREmitter& ir, const IR::F32& packed) {
    const IR::U32 bits = ir.BitCast<IR::U32>(packed);
    const IR::U32 top = ir.ShiftLeftLogical(ir.ShiftRightLogical(bits, ir.Imm32(31U)), ir.Imm32(29U));
    const IR::U32 all{ir.BitwiseOr(ir.BitwiseAnd(bits, ir.Imm32(0x1FFFFFFFU)), top)};
    Colour colour;
    for (u32 c = 0; c < 3; ++c) {
        const IR::U32 code = ir.BitFieldExtract(all, ir.Imm32(c * 10), ir.Imm32(10U));
        const IR::F32 stops{ir.FPMul(IR::F32{ir.ConvertUToF(32, 32, code)}, ir.Imm32(20.0f / 1023.0f))};
        colour.channel[c] = ir.FPExp2(IR::F32{ir.FPAdd(stops, ir.Imm32(-12.0f))});
    }
    return colour;
}

IR::F32 Confidence(IR::IREmitter& ir, const IR::F32& carrier) {
    const IR::U32 code{ir.BitwiseAnd(ir.BitCast<IR::U32>(carrier), ir.Imm32(0xFFU))};
    return IR::F32{ir.FPMul(IR::F32{ir.ConvertUToF(32, 32, code)}, ir.Imm32(1.0f / 255.0f))};
}

IR::F32 Mix(IR::IREmitter& ir, const IR::F32& a, const IR::F32& b, const IR::F32& t) {
    return IR::F32{ir.FPAdd(ir.FPMul(a, IR::F32{ir.FPSub(ir.Imm32(1.0f), t)}), ir.FPMul(b, t))};
}

const char* Patch(IR::Program& program, IR::Inst& sample, bool dual_source_blending) {
    auto occlusion = OcclusionImage(program);
    const bool extra = !occlusion && OrderReflectionCoverageEnabled();
    if (!occlusion && !extra) {
        return "no occlusion image";
    }
    if (extra) {
        if (dual_source_blending) return "coverage:dual-source-blending";
        if (const char* failure = ExtraOutputFailure(program)) return failure;
        if (!MaterialLod(sample.Arg(2))) return "coverage:lod-material-curve-missing";
    }
    std::array<Term, 3> terms;
    for (const IR::Use& use : sample.Uses()) {
        if (use.user->GetOpcode() != IR::Opcode::CompositeExtractF32x4) {
            return "texel used whole";
        }
        const u32 channel = use.user->Arg(1).U32();
        if (channel < 3) {
            if (terms[channel].texel) {
                return "channel extracted twice";
            }
            terms[channel].texel = use.user;
        }
    }
    for (Term& term : terms) {
        if (!term.texel || !term.Follow()) {
            return "product not recognised";
        }
    }
    if (extra) {
        if (program.info.images.size() == program.info.images.capacity()) {
            return "no room for reflection carrier";
        }
        // A host-owned descriptor, never a fabricated guest T# or another
        // material texture guessed from its format. Binding revalidates the pass.
        occlusion = static_cast<u32>(program.info.images.size());
        auto& carrier = program.info.images.emplace_back();
        carrier.post_op = SharpFetchPostOp::OrderReflectionCarrier;
        carrier.needs_native = true;
        carrier.declared_binding_count = 1;
    }

    IR::IREmitter ir{*sample.GetParent(), IR::Block::InstructionList::s_iterator_to(sample)};
    const IR::F32 lod{sample.Arg(2)};
    const IR::Value pixel = ir.CompositeConstruct(
        IR::U32{ir.ConvertFToU(32, ir.GetAttribute(IR::Attribute::FragCoord, 0))},
        IR::U32{ir.ConvertFToU(32, ir.GetAttribute(IR::Attribute::FragCoord, 1))});
    const IR::Value fetched =
        ir.ImageRead(ir.Imm32(*occlusion), pixel, ir.Imm32(0U), IR::U32{}, IR::TextureInstInfo{});
    const auto part = [&](u32 i) { return IR::F32{ir.CompositeExtract(fetched, i)}; };
    const Colour sharp = Unpack(ir, part(2)), rough = Unpack(ir, part(3));
    // level = 10 * roughness - 1
    const IR::F32 blend{ir.FPSaturate(IR::F32{ir.FPMul(lod, ir.Imm32(0.25f))})};
    const IR::F32 glossy{ir.FPSaturate(
        IR::F32{ir.FPMul(IR::F32{ir.FPSub(ir.Imm32(7.0f), lod)}, ir.Imm32(0.5f))})};
    // The game's own image reads 0 or 1 here; packed colours are 2 or more in magnitude.
    const IR::F32 present{ir.FPSaturate(
        IR::F32{ir.FPSub(IR::F32{ir.FPAbs(part(2))}, ir.Imm32(1.0f))})};
    const IR::F32 confidence{
        ir.FPMul(IR::F32{ir.FPMul(Mix(ir, Confidence(ir, part(1)), Confidence(ir, part(0)), blend),
                                  glossy)},
                 present)};
    std::array<IR::F32, 3> reflection;
    for (u32 c = 0; c < 3; ++c) {
        reflection[c] = Mix(ir, sharp.channel[c], rough.channel[c], blend);
    }

    const bool tint_debug = OrderReflectionMode() == OrderReflections::Tint;
    IR::F32 weight = confidence;
    if (tint_debug) {
        weight = ir.Imm32(1.0f);
        if (extra) {
            // The guarded tint binding is native RG8 (implicit alpha 1).
            // A null descriptor load returns all-zero, including alpha.
            weight = IR::F32{ir.FPSaturate(part(3))};
        }
    }
    for (u32 c = 0; c < 3; ++c) {
        Term& term = terms[c];
        const IR::Use first = term.texel->Uses().front();
        IR::IREmitter at{*(term.tinting ? term.tinting : term.end)->GetParent(),
                         term.tinting ? IR::Block::InstructionList::s_iterator_to(*term.tinting)
                                      : ++IR::Block::InstructionList::s_iterator_to(*term.end)};
        const auto uses = term.end->Uses();
        IR::F32 scale = term.tint.Type() == IR::Type::F32 ? IR::F32{term.tint} : at.Imm32(1.0f);
        if (!term.visibility.IsEmpty()) {
            scale = IR::F32{at.FPMul(scale, IR::F32{at.FPMax(IR::F32{term.visibility},
                                                             at.Imm32(0.02f))})};
        }
        const IR::F32 wanted{at.FPMul(tint_debug ? at.Imm32(c == 1 ? 0.0f : 4.0f) : reflection[c],
                                      at.FPRecip(IR::F32{at.FPMax(scale, at.Imm32(1e-4f))}))};
        const IR::F32 texel = Mix(at, IR::F32{IR::Value{term.texel}}, wanted, weight);
        if (extra) {
            // Null/stale/ineligible bindings must retain the exact native DAG,
            // including multiplication order and the independently added highlight.
            IR::F32 change{at.FPSub(texel, IR::F32{IR::Value{term.texel}})};
            for (const auto& factor : term.factors) {
                change = IR::F32{at.FPMul(change, IR::F32{factor})};
            }
            const IR::F32 native{term.tinting ? term.tinting->Arg(term.sum_operand)
                                            : IR::Value{term.end}};
            const auto replacement = at.Select(at.FPGreaterThan(weight, at.Imm32(0.0f)),
                                               at.FPAdd(native, change), native);
            if (term.tinting) {
                term.tinting->SetArg(term.sum_operand, replacement);
            } else {
                for (const auto& use : uses) use.user->SetArg(use.operand, replacement);
            }
            continue;
        }
        if (term.tinting) {
            // The highlight in the sum stays: add only what the new texel changes.
            IR::F32 change{at.FPSub(texel, IR::F32{IR::Value{term.texel}})};
            for (const IR::Value& factor : term.factors) {
                change = IR::F32{at.FPMul(change, IR::F32{factor})};
            }
            const IR::F32 sum{term.tinting->Arg(term.sum_operand)};
            term.tinting->SetArg(term.sum_operand, at.FPAdd(sum, change));
            continue;
        }
        // The product without the texel, then the new one: every factor is defined by now.
        first.user->SetArg(first.operand, at.Imm32(1.0f));
        const IR::F32 product{at.FPMul(IR::F32{IR::Value{term.end}}, texel)};
        for (const IR::Use& use : uses) {
            use.user->SetArg(use.operand, product);
        }
    }
    static u32 without = 0;
    if (terms[0].visibility.IsEmpty() && without++ < 8) {
        std::printf("Reflections: no baked visibility in %016llx\n",
                    static_cast<unsigned long long>(program.info.pgm_hash));
    }
    if (extra) {
        std::printf("Reflections: %016llx extra opaque carrier (binding remains guarded)\n",
                    static_cast<unsigned long long>(program.info.pgm_hash));
    }
    return nullptr;
}

const IR::Inst* Is(const IR::Value& value, IR::Opcode opcode) {
    const IR::Inst* inst = value.TryInst();
    return inst && inst->GetOpcode() == opcode ? inst : nullptr;
}

/// Whether `value` is the exponential shadow test of these shaders: both bounds, the lesser one.
bool IsShadowTest(const IR::Value& value) {
    const IR::Inst* inst = value.TryInst();
    if (!inst || (inst->GetOpcode() != IR::Opcode::FPSaturate32 &&
                  inst->GetOpcode() != IR::Opcode::FPClamp32)) {
        return false;
    }
    return Is(inst->Arg(0), IR::Opcode::FPMin32) && Contains(inst->Arg(0), -1.0f / 3.0f, 6);
}

/// The sun's shadow fades out with the distance: `value` is test + fade - test * fade. The test,
/// or null.
IR::Inst* FadedSunShadow(const IR::Inst& value) {
    for (u32 i = 0; i < 2; ++i) {
        const IR::Inst* product = Is(value.Arg(i), IR::Opcode::FPMul32);
        const IR::Inst* sum = Is(value.Arg(1 - i), IR::Opcode::FPAdd32);
        if (!product || !sum) {
            continue;
        }
        for (u32 j = 0; j < 2; ++j) {
            if (!IsShadowTest(sum->Arg(j))) {
                continue;
            }
            IR::Inst* const test = sum->Arg(j).TryInst();
            for (u32 k = 0; k < 2; ++k) {
                const IR::Inst* negated = Is(product->Arg(k), IR::Opcode::FPNeg32);
                if (product->Arg(k).TryInst() == test ||
                    (negated && negated->Arg(0).TryInst() == test)) {
                    return test;
                }
            }
        }
    }
    return nullptr;
}

/// Puts the traced visibility of the sun in place of its shadow maps. Pack() in
/// order_reflections.comp: bits 8 to 15 of G are 0 without one, those of R tell the depth it was
/// traced for, as hair and glass are drawn over it later.
void PatchSun(IR::Program& program, IR::Inst& shadow, u32 occlusion) {
    const auto uses = shadow.Uses();
    IR::IREmitter ir{*shadow.GetParent(), ++IR::Block::InstructionList::s_iterator_to(shadow)};
    const IR::Value pixel = ir.CompositeConstruct(
        IR::U32{ir.ConvertFToU(32, ir.GetAttribute(IR::Attribute::FragCoord, 0))},
        IR::U32{ir.ConvertFToU(32, ir.GetAttribute(IR::Attribute::FragCoord, 1))});
    const IR::Value fetched =
        ir.ImageRead(ir.Imm32(occlusion), pixel, ir.Imm32(0U), IR::U32{}, IR::TextureInstInfo{});
    const auto code = [&](u32 channel) {
        const IR::U32 bits = ir.BitCast<IR::U32>(IR::F32{ir.CompositeExtract(fetched, channel)});
        return IR::U32{ir.BitFieldExtract(bits, ir.Imm32(8U), ir.Imm32(8U))};
    };
    const IR::U32 visible = code(1);
    const IR::F32 steps{ir.FPAdd(
        IR::F32{ir.FPMul(ir.FPLog2(ir.GetAttribute(IR::Attribute::FragCoord, 3)), ir.Imm32(-24.0f))},
        ir.Imm32(64.0f))};
    const IR::F32 off{ir.FPAbs(
        IR::F32{ir.FPSub(steps, IR::F32{ir.ConvertUToF(32, 32, code(0))})})};
    const IR::F32 packed{ir.FPAbs(IR::F32{ir.CompositeExtract(fetched, 2)})};
    const IR::U1 traced = ir.LogicalAnd(
        ir.LogicalAnd(ir.INotEqual(visible, ir.Imm32(0U)), ir.FPLessThan(off, ir.Imm32(2.0f))),
        ir.FPGreaterThan(packed, ir.Imm32(1.0f)));
    const IR::F32 value{ir.FPMul(
        IR::F32{ir.FPSub(IR::F32{ir.ConvertUToF(32, 32, visible)}, ir.Imm32(1.0f))},
        ir.Imm32(1.0f / 254.0f))};
    const IR::Value result = ir.Select(traced, value, IR::F32{IR::Value{&shadow}});
    for (const IR::Use& use : uses) {
        use.user->SetArg(use.operand, result);
    }
}

void PatchSunShadows(IR::Program& program) {
    const auto occlusion = OcclusionImage(program);
    if (!occlusion) {
        return;
    }
    boost::container::small_vector<IR::Inst*, 2> found;
    for (IR::Block* const block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::FPAdd32) {
                if (IR::Inst* const test = FadedSunShadow(inst)) {
                    found.push_back(test);
                }
            }
        }
    }
    for (IR::Inst* const shadow : found) {
        PatchSun(program, *shadow, *occlusion);
    }
}

} // namespace

void OrderReflectionPass(IR::Program& program, bool dual_source_blending) {
    if (OrderReflectionMode() == OrderReflections::Off ||
        program.info.sw_stage != SwStage::Fragment) {
        return;
    }
    if (program.info.replay_sun_shadows) {
        PatchSunShadows(program);
    }
    for (IR::Block* const block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::ImageSampleExplicitLod ||
                !program.info.images[inst.Arg(0).U32() & 0xFFFF].GetSharp(program.info).IsCube()) {
                continue;
            }
            const char* problem = Patch(program, inst, dual_source_blending);
            static u32 logged = 0;
            bool report = false;
            if (problem && OrderReflectionCoverageEnabled()) {
                static std::mutex mutex;
                static std::unordered_set<u64> hashes;
                std::scoped_lock lock{mutex};
                report = hashes.insert(program.info.pgm_hash).second;
            } else if (problem) {
                report = logged++ < 64;
            }
            if (report) {
                std::printf("Reflections: %016llx keeps its probes (%s)\n",
                            static_cast<unsigned long long>(program.info.pgm_hash), problem);
                std::fflush(stdout);
            }
            return;
        }
    }
}

} // namespace Shader::Optimization
