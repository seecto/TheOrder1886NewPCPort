// SPDX-License-Identifier: GPL-2.0-or-later
// CPU-only translation control for three verified packed fragment programs.
// A matching prepared metadata record supplies a descriptor snapshot after the
// walker and resource layout checks. Never execute a stored walker or accept a
// cross-program donor. Independently regenerate the module before comparison.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>
#include <fcntl.h>
#include <io.h>
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "video_core/renderer_vulkan/order_shader_meta_record.h"
#include "video_core/renderer_vulkan/order_shader_input.h"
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
    require(plan.flattened_bufsize_dw <= 326 &&
                plan.flattened_bufsize_dw == old.flattened_bufsize_dw &&
                plan.walker_func_size > 0 && plan.walker_func_size == old.walker_func_size &&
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
    require(argc == 4, "usage: profile meta reference-module < program");
    _setmode(_fileno(stdin), _O_BINARY);
    std::vector<u8> data(65536);
    data.resize(fread(data.data(), 1, data.size(), stdin));
    require(!ferror(stdin) && feof(stdin) && !data.empty() && data.size() % 4 == 0, "input length");
    const auto digest_src = hex(data);
    u64 target{};
    std::string_view metadata;
    if (digest_src == "afe682c5ee43f4dc600c21bf1cd01aed0774e1a29f2b310d35381f827d2ac68a") {
        target = 0x000000009d53bf0b;
        metadata = "7e04127cf07c02fc05b1ea667b7d7fff05bfdd454aea0fca16cd627d5acbc241";
    }
    if (digest_src == "e22e1bbeacb0dc368f413b6399063aaf9547a4a0b9f22c5873d0e179d5e9c006") {
        target = 0x000000003b5f358e;
        metadata = "5c6c5b601c456acf7d8510594f45ef11325b139f6e58b20033fba899b793b25f";
    }
    if (digest_src == "2b740cb5884500c1b662020540a1fae80b84b5775139ab9967fcd830ac258108") {
        target = 0x00000000e6392d96;
        metadata = "57426e9d463c9e09633c07b8a574004f6e3e360f3a34f1d64961fff8b36f84d8";
    }
    require(target != 0, "live source");
    std::vector<u32> code(data.size() / 4);
    std::memcpy(code.data(), data.data(), data.size());
    for (auto word : code)
        require((word & 0xff80ff00u) != 0xbe802100u, "possible fetch call");
    auto raw = read_record(argv[1], sizeof(Profile));
    require(raw.size() == sizeof(Profile) &&
                hex(raw) == "f159d36e38f2dc77bbd149b8449b8b8ba102556fc4aae6b1ec9a54372d801b1f",
            "profile");
    Profile profile{};
    std::memcpy(&profile, raw.data(), sizeof(profile));
    auto bytes = read_record(argv[2], 65536);
    require(hex(bytes) == metadata, "verified input");
    Vulkan::MetaInspection::Record a{bytes};
    require(a.Decode(bytes) && a.decoded_size + 8 == bytes.size() && a.SnapshotIndependentLayout(),
            "metadata");
    auto &info = a.original;
    require(info.pgm_hash == target && !info.has_fetch_shader && !a.spec.fetch_shader_data &&
                info.hw_stage == HwStage::Fragment && info.sw_stage == SwStage::Fragment &&
                info.buffers.size() == 5 && info.fmasks.empty() &&
                (info.images.size() == 20 || info.images.size() == 23) &&
                info.samplers.size() == 4 && info.flattened_ud_buf.size() <= 326 &&
                stage_contract(info, a.spec) == stage_contract(a.effective, a.spec),
            "shape");
    size_t index = info.buffers.size();
    auto words = info.flattened_ud_buf.size();
    for (const auto &buffer : info.buffers)
        require(!buffer.sharp_fetch.UnresolvedDword(words), "buffer");
    for (const auto &image : info.images) {
        require(a.spec.bitset.test(index++) && !image.is_r128 &&
                    image.declared_binding_count >= 1 &&
                    !image.sharp_fetch.UnresolvedDword(words) &&
                    !image.uniform_guard.count.UnresolvedDword(words),
                "image source");
        AmdGpu::Image img{};
        require(image.Fetch(info.flattened_ud_buf.data(), &img) && img.Valid() &&
                    img.Address() != 0,
                "bound image");
        mapped.insert(img.Address());
    }
    for (const auto &sampler : info.samplers)
        require(!sampler.sharp_fetch.UnresolvedDword(words) &&
                    (sampler.post_op != SharpFetchPostOp::DisableAnisoIfSingleLod ||
                     sampler.post_op_tsharp_dw3_off < words),
                "sampler");
    auto ud = std::span<const u32>{info.flattened_ud_buf}.first<16>();
    Info fresh{info.hw_stage, info.sw_stage, ShaderParams{ud, code, target}};
    source = &info;
    Pools pools;
    auto runtime = a.spec.runtime_info;
    auto binding = a.spec.start;
    auto ir = TranslateProgram(code, pools, fresh, runtime, profile);
    require(supplied && !fresh.has_fetch_shader && !fresh.translation_failed, "translation");
    auto result = Backend::SPIRV::EmitSPIRV(profile, runtime, ir, binding);
    StageSpecialization computed{fresh, runtime, profile, a.spec.start};
    require(stage_contract(fresh, computed) == stage_contract(info, a.spec),
            "typed specialization/layout");
    auto variant = Vulkan::ShaderVariant::Identity(computed, fresh.pgm_hash, result);
    require(variant == a.variant && !result.empty() && result.front() == 0x07230203, "variant");
    auto digest = hex({reinterpret_cast<const u8 *>(result.data()), result.size() * 4});
    const auto reference = read_record(argv[3], 1024 * 1024);
    require(reference.size() == result.size() * 4 &&
                !std::memcmp(reference.data(), result.data(), reference.size()),
            "reference SPIR-V");
    std::printf("OFFLINE bytes=%zu sha256=%s variant=%016llx\n", result.size() * 4, digest.c_str(),
                static_cast<unsigned long long>(variant));
}
