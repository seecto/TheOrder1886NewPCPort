// SPDX-License-Identifier: GPL-2.0-or-later
// CPU proof for one pinned live fragment. No runtime lookup, publication or
// guest memory.
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/recompiler.h"
#include "video_core/renderer_vulkan/order_shader_input.h"
#include "video_core/renderer_vulkan/order_shader_meta_record.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>
using namespace Shader;
static void require(bool good, const char *label) {
    if (!good) {
        std::fprintf(stderr, "REFUSED %s\n", label);
        std::exit(2);
    }
}
static const Info *source{};
static bool supplied{};
static std::set<u64> mapped;
extern "C" uint64_t runtime_memory_clamp(uintptr_t address, uint64_t bytes) {
    require(bytes == 1 && mapped.contains(address), "unrecognised image query");
    return 1;
}
namespace Shader::Optimization {
void VerifyAndSupplyFlatSnapshot(Info &fresh) {
    require(source && !supplied, "no snapshot or reused");
    const auto &old = source->srt_info;
    const auto &plan = fresh.srt_info;
    require(plan.flattened_bufsize_dw == 44 &&
                plan.flattened_bufsize_dw == old.flattened_bufsize_dw &&
                plan.walker_func_size == 278 && plan.walker_func_size == old.walker_func_size &&
                plan.walker_func && old.walker_func &&
                !std::memcmp(reinterpret_cast<const u8 *>(plan.walker_func),
                             reinterpret_cast<const u8 *>(old.walker_func), plan.walker_func_size),
            "walker plan");
    fresh.flattened_ud_buf = source->flattened_ud_buf;
    supplied = true;
}
} // namespace Shader::Optimization
static std::vector<u8> read_record(const char *name, size_t maximum) {
    std::ifstream f(name, std::ios::binary | std::ios::ate);
    auto n = f.tellg();
    require(n > 0 && static_cast<size_t>(n) <= maximum, "input bounds");
    std::vector<u8> bytes(static_cast<size_t>(n));
    f.seekg(0);
    require(bool(f.read(reinterpret_cast<char *>(bytes.data()), n)), "input read");
    return bytes;
}
static std::string hex(std::span<const u8> data) {
    char buf[65]{};
    require(Vulkan::CompileDiagnostics::InputDigest(std::as_bytes(data), buf), "digest");
    return buf;
}
static std::vector<u8> stage_contract(const Info &info, const StageSpecialization &spec) {
    Serialization::Archive ar;
    MetaFields::Specialization(ar, spec);
    MetaFields::Persistent(ar, info);
    return ar.TakeOff();
}
int main(int argc, char **argv) {
    require(argc == 5 || argc == 8,
            "usage: loose-program profile donor-meta donor-key [reference-meta "
            "reference-spv reference-key]");
    auto container = read_record(argv[1], 65536);
    require(container.size() >= 2532, "short program");
    auto data = std::span<const u8>{container}.subspan(120, 2412);
    require(hex(data) == "51ab504521df4710acc4541aff07ce98e71b25fa3b77d42200ca732058b5d93e",
            "live input");
    std::vector<u32> code(data.size() / 4);
    std::memcpy(code.data(), data.data(), data.size());
    for (auto word : code)
        require((word & 0xff80ff00u) != 0xbe802100u, "possible fetch call");
    auto raw = read_record(argv[2], sizeof(Profile));
    require(raw.size() == sizeof(Profile) &&
                hex(raw) == "f159d36e38f2dc77bbd149b8449b8b8ba102556fc4aae6b1ec9a"
                            "54372d801b1f",
            "profile");
    Profile profile{};
    std::memcpy(&profile, raw.data(), sizeof(profile));
    auto bytes = read_record(argv[3], 65536);
    const auto fingerprint = hex(bytes);
    u64 donor{};
    // Only the nine independent inputs from the verified union with this
    // exact stage contract may enter the native decoder. No target metadata.
    if (fingerprint == "804a04c88be792bed427a2b8db48883e80e0f64b036780b1bb8779961c49d226")
        donor = 0x24928d76;
    if (fingerprint == "42c49ca274f3364ccf22b3e7a921efba26ba60ca14aefed295dc29e15383126c")
        donor = 0xe06578f1;
    if (fingerprint == "388fd8f958df3a65b65d68da817a178f3efb1de407ee75f1763aec67c43e4a2c")
        donor = 0xec56aa26;
    if (fingerprint == "2abdcd8d6b17b5e86616f009b5d545fbffe0ee8e07f637de121d64025646cf06")
        donor = 0x4c267141;
    if (fingerprint == "5512d02ca6e72f4541161d0e6f455e014f2c16948039e7573cdac302bbe2514b")
        donor = 0xc8fa0aab;
    if (fingerprint == "b77ae7ee809cdc1265f2a12087bc47c5dd1ed2f118667e0cd994e913f2f84427")
        donor = 0x7f6645bb;
    if (fingerprint == "91dd95d8648947fdc7884e28d99dda4c23e90288602cf26b6cee053a3f5a18c7")
        donor = 0x5c52902a;
    if (fingerprint == "31e9a799f88db0013793067be0124107c57eaabfc497acad7d717c2c759c0917")
        donor = 0xf3830d11;
    if (fingerprint == "482209e5b48340b2ac1ac0a6f0bd5273a9a8135635f200a62b63eebc933d0282")
        donor = 0x949c713;
    require(donor != 0 && donor != 0x9786f233, "known independent source");
    Vulkan::MetaInspection::Record a{bytes};
    require(a.Decode(bytes) && a.decoded_size + 8 == bytes.size() && a.SnapshotIndependentLayout(),
            "metadata");
    auto &info = a.original;
    require(info.pgm_hash == donor && !info.has_fetch_shader && !a.spec.fetch_shader_data &&
                info.hw_stage == HwStage::Fragment && info.sw_stage == SwStage::Fragment &&
                info.buffers.empty() && info.fmasks.empty() && info.images.size() == 3 &&
                info.samplers.size() == 1 && info.flattened_ud_buf.size() == 44 &&
                stage_contract(info, a.spec) == stage_contract(a.effective, a.spec),
            "shape");
    size_t index = 0;
    for (const auto &image : info.images) {
        require(a.spec.bitset.test(index++) && !image.is_r128 && !image.is_depth &&
                    image.post_op == SharpFetchPostOp::None && image.declared_binding_count == 1 &&
                    !image.sharp_fetch.UnresolvedDword(44) &&
                    !image.uniform_guard.count.UnresolvedDword(44),
                "image source");
        AmdGpu::Image img{};
        require(image.Fetch(info.flattened_ud_buf.data(), &img) && img.Valid() &&
                    img.Address() != 0,
                "bound image");
        mapped.insert(img.Address());
    }
    const auto &sampler = info.samplers.front();
    require(!sampler.sharp_fetch.UnresolvedDword(44) &&
                (sampler.post_op != SharpFetchPostOp::DisableAnisoIfSingleLod ||
                 sampler.post_op_tsharp_dw3_off < 44),
            "sampler");
    auto ud = std::span<const u32>{info.flattened_ud_buf}.first<16>();
    Info fresh{info.hw_stage, info.sw_stage, ShaderParams{ud, code, 0x9786f233}};
    source = &info;
    Pools pools;
    auto runtime = a.spec.runtime_info;
    auto binding = a.spec.start;
    auto ir = TranslateProgram(code, pools, fresh, runtime, profile);
    require(supplied && !fresh.has_fetch_shader && !fresh.translation_failed, "translation");
    auto result = Backend::SPIRV::EmitSPIRV(profile, runtime, ir, binding);
    StageSpecialization computed{fresh, runtime, profile, a.spec.start};
    // Compare the typed contract, ignoring only the donor program identifier.
    Info expected = info;
    expected.pgm_hash = fresh.pgm_hash;
    require(stage_contract(fresh, computed) == stage_contract(expected, a.spec),
            "typed specialization/layout");
    auto variant = Vulkan::ShaderVariant::Identity(computed, fresh.pgm_hash, result);
    auto digest = hex({reinterpret_cast<const u8 *>(result.data()), result.size() * 4});
    // Check the complete native key. Exclude auxiliary vector capacity and
    // other serialized storage that is outside GraphicsPipelineKey.
    auto raw_key = read_record(argv[4], 1600);
    static_assert(sizeof(Vulkan::GraphicsPipelineKey) == 352);
    require(raw_key.size() == 1600 &&
                hex(std::span<const u8>{raw_key}.subspan(16, 344)) ==
                    "87c7201e518a5bb9d5690cbccca9e3ab69a421104bd892242bee5ebdfc20"
                    "d189",
            "render state");
    u64 prefix{};
    std::memcpy(&prefix, raw_key.data(), 8);
    Vulkan::GraphicsPipelineKey key{};
    Serialization::Archive key_record{std::vector<u8>(raw_key.begin() + 8, raw_key.end())};
    require(key.Deserialize(key_record), "native key decode");
    require(prefix == Vulkan::NativeCacheSchema::PipelineKey && key.stage_hashes[0] == a.variant &&
                key.stage_hashes[3] == 0x8c53a76255a48dfbULL,
            "template key");
    key.stage_hashes[0] = variant;
    const auto hash = std::hash<Vulkan::GraphicsPipelineKey>{}(key);
    require(hash == 0xd348b3e90916ae95ULL, "native hash");
    Serialization::Archive predicted;
    key.Serialize(predicted);
    require(predicted.SizeBytes() == sizeof(key), "native key extent");
    std::printf("KEY %016llx\n", static_cast<unsigned long long>(hash));
    std::printf("OFFLINE bytes=%zu sha256=%s variant=%016llx\n", result.size() * 4, digest.c_str(),
                static_cast<unsigned long long>(variant));
    require(variant == 0xf7acc736305ad3bdULL &&
                digest == "b51c035fb53c6c3c75070a229e7d52156209ae7b6aae4a22037bd5"
                          "a416057d93",
            "live equality");
    if (argc == 8) {
        // Only after generating the complete result, compare independent live data.
        const auto meta = read_record(argv[5], 65536);
        const auto spv = read_record(argv[6], 65536);
        const auto recorded = read_record(argv[7], 1600);
        require(spv.size() == result.size() * 4 &&
                    !std::memcmp(result.data(), spv.data(), spv.size()),
                "reference SPIR-V");
        require(recorded.size() == raw_key.size() &&
                    !std::memcmp(raw_key.data(), recorded.data(), 8) &&
                    !std::memcmp(predicted.View().data(), recorded.data() + 8, sizeof(key)),
                "reference key");
        Serialization::Archive temp;
        Serialization::Writer output{temp};
        output.Write(a.meta_version);
        output.Write(a.binary_version);
        output.Write(variant);
        output.Write(size_t{0});
        MetaFields::Specialization(temp, computed);
        MetaFields::InfoData(temp, fresh);
        MetaFields::InfoData(temp, fresh);
        auto encoded = temp.TakeOff();
        const u64 checksum = XXH3_64bits(encoded.data(), encoded.size());
        const auto *tail = reinterpret_cast<const u8 *>(&checksum);
        encoded.insert(encoded.end(), tail, tail + sizeof(checksum));
        require(Vulkan::EquivalentShaderMeta(encoded, meta, result, variant), "reference metadata");
        std::puts("REFERENCE identical key, module and equivalent metadata");
    }
}
