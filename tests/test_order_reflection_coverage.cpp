// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the production IR rewrite and persistent resource codec, without a GPU.
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/program.h"
#include "shader_recompiler/order_reflections.h"
#include "video_core/renderer_vulkan/order_reflection_publication.h"
#include "video_core/renderer_vulkan/order_shader_variant.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#undef NDEBUG // renderer/SDK headers above retain the linked library ABI
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include "common/serdes.h"
#include <string_view>

namespace {
using namespace Shader;
namespace IR = Shader::IR;

void Env(const char* key, const char* value) {
#ifdef _WIN32
    assert(_putenv_s(key, value) == 0);
#else
    assert(setenv(key, value, 1) == 0);
#endif
}

struct Fixture {
    Common::ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    Info info{};
    IR::Program program{info};
    IR::IREmitter ir{block};
    std::array<IR::Inst*, 3> texels{}, products{}, outputs{};
    std::array<IR::Value, 3> original{}, first_factor{};
    IR::Inst* sample{};

    Fixture(bool normals = true, bool summed = false, bool affine = true, bool fma = false,
            bool tinted = true, bool native_ao = false) {
        info.hw_stage = HwStage::Fragment;
        info.sw_stage = SwStage::Fragment;
        info.pgm_hash = 0x1886;
        program.blocks.push_back(&block);
        AmdGpu::Image cube = AmdGpu::Image::Null(false);
        cube.type = u64(AmdGpu::ImageType::Cube);
        auto& image = info.images.emplace_back();
        std::memcpy(image.sharp_fetch.immediates.data(), &cube, sizeof(cube));
        if (native_ao) {
            auto ao = AmdGpu::Image::Null(false);
            ao.data_format = u64(AmdGpu::DataFormat::Format8_8);
            auto& resource = info.images.emplace_back();
            std::memcpy(resource.sharp_fetch.immediates.data(), &ao, sizeof(ao));
        }
        const auto roughness = ir.GetAttribute(IR::Attribute::Param0, 0);
        const IR::F32 scaled =
            fma ? IR::F32{ir.FPFma(ir.Imm32(10.0f), roughness, ir.Imm32(-1.0f))}
                : IR::F32{ir.FPAdd(ir.FPMul(ir.Imm32(10.0f), roughness), ir.Imm32(-1.0f))};
        const IR::F32 lod = affine ? IR::F32{ir.FPMax(ir.Imm32(0.0f), scaled)} : ir.Imm32(2.0f);
        const auto coords =
            ir.CompositeConstruct(ir.Imm32(0.1f), ir.Imm32(0.2f), ir.Imm32(0.3f), ir.Imm32(0.0f));
        const auto sampled = ir.ImageSampleExplicitLod(ir.Imm32(0U), coords, lod, {}, {});
        sample = sampled.Inst();
        for (u32 c = 0; c < 3; ++c) {
            const IR::F32 texel{ir.CompositeExtract(sampled, c)};
            texels[c] = texel.Inst();
            const auto uniform =
                ir.BitCast<IR::F32>(ir.ReadConstBuffer(ir.Imm32(0U), ir.Imm32(c + 32), {}));
            const IR::F32 factor = tinted && !summed ? uniform : ir.Imm32(0.3f);
            first_factor[c] = factor;
            const IR::F32 product{ir.FPMul(texel, factor)};
            products[c] = product.Inst();
            IR::F32 result = product;
            if (summed) {
                const IR::F32 sum{ir.FPAdd(product, ir.Imm32(0.125f))};
                result = IR::F32{ir.FPMul(sum, tinted ? uniform : ir.Imm32(0.25f))};
                original[c] = sum;
                outputs[c] = result.Inst(); // tinting multiplier to inspect later
            } else {
                original[c] = product;
            }
            ir.SetAttribute(IR::Attribute::RenderTarget0, result, c);
            if (!summed)
                outputs[c] = &block.back();
            if (normals)
                ir.SetAttribute(IR::Attribute::RenderTarget1, ir.Imm32(0.5f), c);
        }
    }

    void Patch(bool dual = false) { Shader::Optimization::OrderReflectionPass(program, dual); }
    bool Carrier() const {
        return info.images.back().post_op == SharpFetchPostOp::OrderReflectionCarrier;
    }
    void CheckFallback(bool summed) const {
        for (u32 c = 0; c < 3; ++c) {
            // A null/stale binding selects the original SSA value, not a
            // re-associated recomputation of the probe's multiplication chain.
            const auto replacement = outputs[c]->Arg(summed ? 0 : 1).Inst();
            assert(replacement->GetOpcode() == IR::Opcode::SelectF32);
            assert(replacement->Arg(2) == original[c]);
            assert(products[c]->Arg(0).TryInst() == texels[c]);
            assert(products[c]->Arg(1) == first_factor[c]);
        }
    }
};

void Publication() {
    Vulkan::OrderReflectionPublication p;
    assert(!p.Matches(0x1000, 1, 2, 1920, 1080, true));
    p.Publish(0x1000, 1, 2, 1920, 1080);
    assert(p.Matches(0x1000, 1, 2, 1920, 1080, true));
    assert(!p.Matches(0x2000, 1, 2, 1920, 1080, true));
    assert(!p.Matches(0x1000, 3, 2, 1920, 1080, true));
    assert(!p.Matches(0x1000, 1, 3, 1920, 1080, true));
    assert(!p.Matches(0x1000, 1, 2, 3840, 2160, true));
    assert(!p.Matches(0x1000, 1, 2, 1920, 1080, false));
    p.NewFrame();
    assert(!p.Matches(0x1000, 1, 2, 1920, 1080, true));
    p.Publish(0x1000, 0, 2, 1920, 1080);
    assert(!p.Matches(0x1000, 0, 2, 1920, 1080, true));
}

void Metadata(Fixture& f) {
    const auto& resource = f.info.images.back();
    assert(resource.needs_native && resource.declared_binding_count == 1 && !resource.is_written);
    // Even deliberately unresolved guest fields cannot be read by this role.
    auto carrier = resource;
    carrier.sharp_fetch.load_mask = 255;
    carrier.sharp_fetch.offsets.fill(UNKNOWN_LOCATION);
    assert(carrier.GetSharp(f.info).GetViewType(false) == AmdGpu::ImageType::Color2D);
    auto bytes = Vulkan::EncodeShaderMeta(f.info, f.info, StageSpecialization{}, 123, 0);
    Serialization::Archive archive{std::move(bytes)};
    Info decoded{}, effective{};
    StageSpecialization spec{};
    std::optional<Gcn::FetchShaderData> fetch;
    size_t ordinal{};
    u64 variant{};
    assert(Vulkan::LoadShaderMeta(archive, decoded, effective, fetch, spec, ordinal, &variant));
    assert(decoded.images.back().post_op == SharpFetchPostOp::OrderReflectionCarrier);
    assert(effective.images.back().post_op == SharpFetchPostOp::OrderReflectionCarrier);
    assert(decoded.images.back().NumBindings(decoded) == 1);
}

std::vector<u8> Read(const char* path, size_t limit) {
    const auto size = std::filesystem::file_size(path);
    if (!size || size > limit)
        throw std::runtime_error("invalid fixture size");
    std::vector<u8> bytes(size);
    std::ifstream input(path, std::ios::binary);
    input.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    if (!input)
        throw std::runtime_error("fixture read failed");
    return bytes;
}

// Read-only inspection of recorded proprietary fixtures. Nothing from the
// files is executed, and no guest mapping/sharp fetch or Vulkan device is used.
int Inspect(const char* metadata, const char* binary) {
    Serialization::Archive archive{Read(metadata, 16 * 1024 * 1024)};
    auto bytes = Read(binary, 64 * 1024 * 1024);
    if (bytes.size() % sizeof(u32))
        return 2;
    std::vector<u32> code(bytes.size() / sizeof(u32));
    std::memcpy(code.data(), bytes.data(), bytes.size());
    Info info{}, effective{};
    StageSpecialization spec{};
    spec.info = &info;
    std::optional<Gcn::FetchShaderData> fetch;
    size_t ordinal{};
    u64 stored{};
    if (!Vulkan::LoadShaderMeta(archive, info, effective, fetch, spec, ordinal, &stored))
        return 2;
    const auto computed = Vulkan::ShaderVariant::Identity(spec, info.pgm_hash, code);
    std::printf("pgm=%016llx effective=%016llx stored=%016llx computed=%016llx images=%zu\n",
                static_cast<unsigned long long>(info.pgm_hash),
                static_cast<unsigned long long>(effective.pgm_hash),
                static_cast<unsigned long long>(stored), static_cast<unsigned long long>(computed),
                effective.images.size());
    // Output/discard flags are derived, not persisted by this metadata codec.
    // Inspect those from the validated SPIR-V instead of printing default zeros.
    std::printf("metadata-guards: dual=%u cubes=",
                unsigned(spec.runtime_info.hw.fs.dual_source_blending));
    for (u32 i = 0; i < spec.images.size(); ++i)
        if (spec.images[i].is_cube) std::printf("%u,", i);
    std::printf("\n");
    return computed == stored && info.pgm_hash == effective.pgm_hash ? 0 : 2;
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 4 && std::string_view(argv[1]) == "--inspect")
        return Inspect(argv[2], argv[3]);
    const std::string_view mode = argc > 1 ? argv[1] : "on";
    Env("ORDER1886_REFLECTIONS", mode == "off" ? "0" : mode == "tint" ? "tint" : "1");
    Env("ORDER1886_REFLECTION_COVERAGE", mode == "legacy" ? "0" : "1");
    Publication();
    const bool active = mode == "on" || mode == "tint";
    {
        Fixture dual;
        const auto count = dual.block.size();
        dual.Patch(true);
        assert(!dual.Carrier() && dual.block.size() == count && dual.info.images.size() == 1);
    }
    for (const bool fused : {false, true}) {
        for (const bool correct_offset : {false, true}) {
            Fixture f;
            IR::IREmitter before{f.block, IR::Block::InstructionList::s_iterator_to(*f.sample)};
            const auto r = before.GetAttribute(IR::Attribute::Param0, 0);
            const IR::F32 negative{before.FPNeg(r)};
            const IR::F32 complement = fused
                ? IR::F32{before.FPFma(before.Imm32(10.0f), negative, before.Imm32(10.0f))}
                : IR::F32{before.FPAdd(before.FPMul(before.Imm32(10.0f), negative), before.Imm32(10.0f))};
            const IR::F32 lod{before.FPMax(before.Imm32(0.0f),
                before.FPSub(before.Imm32(correct_offset ? 9.0f : 8.0f), complement))};
            f.sample->SetArg(2, lod);
            const auto count = f.block.size();
            f.Patch();
            assert(f.Carrier() == (active && correct_offset));
            assert(f.sample->Arg(2) == lod); // admission must not reassociate LOD arithmetic
            if (active && correct_offset) f.CheckFallback(false);
            else assert(f.block.size() == count && f.info.images.size() == 1);
        }
    }
    for (const bool summed : {false, true}) {
        for (const bool fma : {false, true}) {
            Fixture f{true, summed, true, fma};
            const auto count = f.block.size();
            f.Patch();
            assert(f.Carrier() == active);
            if (active) {
                f.CheckFallback(summed);
                Metadata(f);
            } else
                assert(f.block.size() == count && f.info.images.size() == 1);
        }
    }
    // Exact-shape refusals: forward-only outputs, unrelated LOD, discard,
    // depth export, duplicate texel extraction, and a full resource table.
    for (u32 refusal = 0; refusal < 7; ++refusal) {
        Fixture f{refusal != 0, false, refusal != 1, false, refusal != 6};
        if (refusal == 2)
            f.ir.Discard(f.ir.Imm1(false));
        if (refusal == 3)
            f.ir.SetAttribute(IR::Attribute::Depth, f.ir.Imm32(0.4f));
        if (refusal == 4) {
            const IR::F32 second{f.ir.CompositeExtract(IR::Value{f.sample}, 0)};
            f.ir.SetAttribute(IR::Attribute::RenderTarget0, second, 3);
        }
        if (refusal == 5)
            while (f.info.images.size() < NUM_IMAGES)
                f.info.images.emplace_back();
        const auto count = f.block.size(), images = f.info.images.size();
        f.Patch();
        assert(!f.Carrier() && f.block.size() == count && f.info.images.size() == images);
    }
    // Preserve the established native-AO path even for a fixed LOD.
    Fixture native{true, false, false, false, true, true};
    const auto before = native.block.size();
    native.Patch();
    assert(native.info.images.size() == 2 && !native.Carrier());
    assert((native.block.size() > before) == (mode != "off"));
    std::printf("Reflection coverage IR, native fallback, publication and metadata: %.*s passed\n",
                static_cast<int>(mode.size()), mode.data());
}
