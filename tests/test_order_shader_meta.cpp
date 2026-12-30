// SPDX-License-Identifier: GPL-2.0-or-later
// Metadata is data: this CPU control never invokes a stored walker or Vulkan.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include "common/serdes.h"
#include "video_core/order_level_recipes.h"
#include "video_core/renderer_vulkan/order_shader_variant.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "video_core/renderer_vulkan/order_shader_meta_fields.h"

namespace {
using namespace Shader;
struct PoisonedInfo {
    alignas(Info) std::array<std::byte, sizeof(Info)> storage;
    Info *info;
    explicit PoisonedInfo(u8 pattern) {
        std::memset(storage.data(), pattern, storage.size());
        static const std::array<u32, 16> user_data{};
        info = std::construct_at(reinterpret_cast<Info *>(storage.data()), HwStage::Compute,
                                 SwStage::Compute, ShaderParams{user_data, {}, 0x1886});
        info->buffers.emplace_back();
        info->buffers.back().sharp_fetch.load_mask = 1;
        info->buffers.back().sharp_fetch.offsets[0] = 0;
        info->flattened_ud_buf.assign(16, 0);
    }
    ~PoisonedInfo() { std::destroy_at(info); }
};

std::vector<u8> Read(const std::filesystem::path &path) {
    std::ifstream file{path, std::ios::binary | std::ios::ate};
    const auto size = file.tellg();
    if (!file || size <= 0 || size > 64 * 1024 * 1024)
        throw std::runtime_error("input size");
    std::vector<u8> bytes(static_cast<size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char *>(bytes.data()), bytes.size()))
        throw std::runtime_error("input read");
    if (bytes.size() >= 8 && std::memcmp(bytes.data(), "ORDLRC01", 8) == 0) {
        if (!Storage::LevelRecipes::ReadEnvelope(path, bytes))
            throw std::runtime_error("bad envelope");
    }
    return bytes;
}
int Inspect(const std::filesystem::path &path) {
    auto bytes = Read(path);
    Serialization::Archive archive{std::vector<u8>(bytes)};
    Info info{}, effective{};
    StageSpecialization spec{};
    spec.info = &info;
    std::optional<Gcn::FetchShaderData> fetch;
    size_t ordinal{};
    u64 variant{};
    if (!Vulkan::LoadShaderMeta(archive, info, effective, fetch, spec, ordinal, &variant))
        throw std::runtime_error("native meta refused");
    Serialization::Archive prefix;
    spec.Serialize(prefix);
    const size_t original_at = 24 + prefix.SizeBytes();
    Serialization::Archive original;
    info.Serialize(original);
    auto shader = path;
    shader.replace_extension(".spv");
    const auto spvbytes = Read(shader);
    std::vector<u32> spv(spvbytes.size() / 4);
    std::memcpy(spv.data(), spvbytes.data(), spv.size() * 4);
    const auto key = Vulkan::ShaderVariant::Identity(spec, info.pgm_hash, spv);
    const auto encoded = Vulkan::EncodeShaderMeta(info, effective, spec, variant, ordinal);
    auto snapshotless_info = info, snapshotless_effective = effective;
    std::fill(snapshotless_info.flattened_ud_buf.begin(), snapshotless_info.flattened_ud_buf.end(),
              0);
    std::fill(snapshotless_effective.flattened_ud_buf.begin(),
              snapshotless_effective.flattened_ud_buf.end(), 0);
    const auto snapshotless =
        Vulkan::EncodeShaderMeta(snapshotless_info, snapshotless_effective, spec, variant, 0);
    std::printf("snapshotless_contract_hash=%016llx BufferResource_size=%zu SharpFetch_size=%zu\n",
                (unsigned long long)XXH3_64bits(snapshotless.data(), snapshotless.size()),
                sizeof(BufferResource), sizeof(SharpFetch<AmdGpu::Buffer>));
    std::printf("meta=%s bytes=%zu variant=%016llx ordinal=%zu recomputed_variant=%016llx "
                "spec_bytes=%zu info_at=%zu effective_at=%zu persistent_bytes=%zu "
                "reencoded_hash=%016llx source_hash=%016llx\n",
                path.string().c_str(), bytes.size(), (unsigned long long)variant, ordinal,
                (unsigned long long)key, prefix.SizeBytes(), original_at,
                original_at + original.SizeBytes(), sizeof(InfoPersistent),
                (unsigned long long)XXH3_64bits(encoded.data(), encoded.size()),
                (unsigned long long)XXH3_64bits(bytes.data(), bytes.size()));
    for (const auto *item : {&info, &effective}) {
        std::printf("info: buffers=%zu images=%zu samplers=%zu fmasks=%zu flat_words=%zu "
                    "flat_hash=%016llx walker_bytes=%zu walker_hash=%016llx walker_address=%p "
                    "buffers_at=%zu images_at=%zu samplers_at=%zu fmasks_at=%zu\n",
                    item->buffers.size(), item->images.size(), item->samplers.size(),
                    item->fmasks.size(), item->flattened_ud_buf.size(),
                    (unsigned long long)XXH3_64bits(item->flattened_ud_buf.data(),
                                                    item->flattened_ud_buf.size() * 4),
                    item->srt_info.walker_func_size,
                    (unsigned long long)XXH3_64bits(
                        reinterpret_cast<const void *>(item->srt_info.walker_func),
                        item->srt_info.walker_func_size),
                    reinterpret_cast<void *>(item->srt_info.walker_func),
                    size_t(reinterpret_cast<const u8 *>(&item->buffers) -
                           reinterpret_cast<const u8 *>(item)),
                    size_t(reinterpret_cast<const u8 *>(&item->images) -
                           reinterpret_cast<const u8 *>(item)),
                    size_t(reinterpret_cast<const u8 *>(&item->samplers) -
                           reinterpret_cast<const u8 *>(item)),
                    size_t(reinterpret_cast<const u8 *>(&item->fmasks) -
                           reinterpret_cast<const u8 *>(item)));
    }
    return 0;
}
int CompareFiles(const std::filesystem::path &a, const std::filesystem::path &b) {
    const auto first = Read(a), second = Read(b);
    auto a_spv = a, b_spv = b;
    a_spv.replace_extension(".spv");
    b_spv.replace_extension(".spv");
    const auto code = Read(a_spv);
    if (code != Read(b_spv) || code.size() % 4 || first.size() < 24)
        return 1;
    u64 variant{};
    std::memcpy(&variant, first.data() + 8, 8);
    std::vector<u32> words(code.size() / 4);
    std::memcpy(words.data(), code.data(), code.size());
    const bool equal = Vulkan::EquivalentShaderMeta(first, second, words, variant);
    std::printf("Recorded metadata equivalent=%u same full SPIR-V; target unchanged; no "
                "walker/Vulkan execution\n",
                unsigned(equal));
    return equal ? 0 : 1;
}
void SemanticTests(Info &a, Info &b, StageSpecialization spec) {
    const std::array<u32, 5> code{0x07230203, 0x10000, 0, 1, 0};
    spec.info = &a;
    const auto variant = Vulkan::ShaderVariant::Identity(spec, a.pgm_hash, code);
    const auto encode = [&](const Info &info, size_t ordinal = 0) {
        auto current = spec;
        current.info = &info;
        return Vulkan::EncodeShaderMeta(info, info, current, variant, ordinal);
    };
    const auto source = encode(a);
    b.flattened_ud_buf[7] = 0x12345678;
    auto target = encode(b, 991);
    assert(source != target && Vulkan::EquivalentShaderMeta(source, target, code, variant));
    const auto unchanged = target;
    assert(Vulkan::EquivalentShaderMeta(source, target, code, variant) && target == unchanged);
    b.buffers[0].sharp_fetch.offsets[0]++;
    assert(!Vulkan::EquivalentShaderMeta(source, encode(b), code, variant));
    b.buffers[0].sharp_fetch.offsets[0]--;
    b.mrt_mask = 1;
    assert(!Vulkan::EquivalentShaderMeta(source, encode(b), code, variant));
    b.mrt_mask = 0;
    b.flattened_ud_buf.push_back(0);
    assert(!Vulkan::EquivalentShaderMeta(source, encode(b), code, variant));
    b.flattened_ud_buf.pop_back();
    auto corrupt = target;
    corrupt.back() ^= 1;
    assert(!Vulkan::EquivalentShaderMeta(source, corrupt, code, variant));
    auto changed = code;
    changed[2]++;
    assert(!Vulkan::EquivalentShaderMeta(source, target, changed, variant));
    assert(!Vulkan::EquivalentShaderMeta(source, target, code, variant + 1));
    const auto reseal = [](auto &bytes) {
        const auto crc = XXH3_64bits(bytes.data(), bytes.size() - 8);
        std::memcpy(bytes.data() + bytes.size() - 8, &crc, 8);
    };
    auto extra_tail = source;
    extra_tail.insert(extra_tail.end() - 8, 0);
    reseal(extra_tail);
    assert(!Vulkan::EquivalentShaderMeta(extra_tail, target, code, variant));
    bool saw_native_spare = false;
    const auto original_spec = spec;
    for (size_t count = 0; count <= 8; ++count) {
        Gcn::FetchShaderData fetch{};
        fetch.attributes.resize(count);
        spec.fetch_shader_data = fetch;
        // Recompute this identity: fetch attributes are meaningful key fields.
        auto fetch_spec = spec;
        fetch_spec.info = &a;
        const auto fetch_variant = Vulkan::ShaderVariant::Identity(fetch_spec, a.pgm_hash, code);
        const auto encode_fetch = [&](const Info &info, size_t ordinal) {
            auto current = spec;
            current.info = &info;
            return Vulkan::EncodeShaderMeta(info, info, current, fetch_variant, ordinal);
        };
        const auto first_fetch = encode_fetch(a, 0), second_fetch = encode_fetch(b, 991);
        assert(Vulkan::EquivalentShaderMeta(first_fetch, second_fetch, code, fetch_variant));
        Serialization::Archive read{std::vector<u8>(first_fetch)};
        Info decoded{}, effective{};
        StageSpecialization restored{};
        restored.info = &decoded;
        std::optional<Gcn::FetchShaderData> loaded_fetch;
        size_t ordinal{};
        assert(Vulkan::LoadShaderMeta(read, decoded, effective, loaded_fetch, restored, ordinal,
                                      nullptr));
        if (read.Remaining() > 8) {
            saw_native_spare = true;
            auto nonzero_spare = first_fetch;
            nonzero_spare[first_fetch.size() - read.Remaining()] = 1;
            reseal(nonzero_spare);
            assert(!Vulkan::EquivalentShaderMeta(nonzero_spare, second_fetch, code, fetch_variant));
        }
    }
    assert(saw_native_spare);
    spec = original_spec;
    auto wrong_version = target;
    wrong_version[0]++;
    reseal(wrong_version);
    assert(!Vulkan::EquivalentShaderMeta(source, wrong_version, code, variant));
    auto stale_pointer = source;
    Serialization::Archive spec_bytes;
    spec.Serialize(spec_bytes);
    const size_t walker_header =
        24 + spec_bytes.SizeBytes() + sizeof(InfoPersistent) + 8 + a.flattened_ud_buf.size() * 4;
    const u64 invalid_pointer = 0x12345678;
    std::memcpy(stale_pointer.data() + walker_header, &invalid_pointer, 8);
    reseal(stale_pointer);
    assert(!Vulkan::EquivalentShaderMeta(source, stale_pointer, code, variant));
    std::array<u8, 2> walker_a{0xc3, 0x90}, walker_b{0xc3, 0x90};
    a.srt_info.walker_func = reinterpret_cast<PFN_SrtWalker>(walker_a.data());
    b.srt_info.walker_func = reinterpret_cast<PFN_SrtWalker>(walker_b.data());
    a.srt_info.walker_func_size = b.srt_info.walker_func_size = 2;
    const auto wa = encode(a), wb = encode(b);
    assert(wa != wb &&
           Vulkan::EquivalentShaderMeta(wa, wb, code, variant)); // snapshots still differ
    walker_b[1] ^= 1;
    assert(!Vulkan::EquivalentShaderMeta(wa, encode(b), code, variant));
    walker_b[1] ^= 1;
    a.images.emplace_back();
    b.images.emplace_back();
    // Missing captured binding counts cannot ignore snapshots during preloading.
    assert(!Vulkan::EquivalentShaderMeta(encode(a), encode(b), code, variant));
    a.images.back().declared_binding_count = b.images.back().declared_binding_count = 1;
    assert(Vulkan::EquivalentShaderMeta(encode(a), encode(b), code, variant));
    b.images.back().needs_native = true;
    assert(!Vulkan::EquivalentShaderMeta(encode(a), encode(b), code, variant));
    b.images.back().needs_native = false;
    a.images.clear();
    b.images.clear();
    a.srt_info.walker_func = b.srt_info.walker_func = nullptr;
    a.srt_info.walker_func_size = b.srt_info.walker_func_size = 0;
    std::puts("Metadata semantic checks: exact contract/SPIR-V, old ordinal, mutable snapshot, "
              "walker relocation, "
              "resource/layout/code/checksum/refusal; no executable mapping or execution");
}
void StageTests() {
    const std::array<u32, 5> code{0x07230203, 0x10000, 0, 1, 0};
    const std::vector<u32> other_code(code.begin(), code.end());
    assert(other_code.data() != code.data());
    const std::array<std::pair<HwStage, SwStage>, 8> stages{
        {{HwStage::Fragment, SwStage::Fragment},
         {HwStage::Vertex, SwStage::Vertex},
         {HwStage::Geometry, SwStage::Geometry},
         {HwStage::Export, SwStage::Vertex},
         {HwStage::Hull, SwStage::TessellationControl},
         {HwStage::Local, SwStage::Vertex},
         {HwStage::Compute, SwStage::Compute},
         {HwStage::Vertex, SwStage::TessellationEval}}};
    for (const auto [hw, sw] : stages) {
        PoisonedInfo a{0xa5}, b{0x5a};
        a.info->hw_stage = b.info->hw_stage = hw;
        a.info->sw_stage = b.info->sw_stage = sw;
        StageSpecialization x{}, y{};
        x.info = a.info;
        x.runtime_info.Initialize(hw, sw);
        x.runtime_info.props.num_user_data = 16;
        if (sw == SwStage::TessellationControl)
            x.runtime_info.sw.tcs.hs_output_cp_stride = 32;
        if (sw == SwStage::TessellationEval)
            x.runtime_info.sw.tes.hs_output_cp_stride = 48;
        if (sw == SwStage::Vertex)
            x.runtime_info.sw.vs.step_rate_0 = 2;
        if (hw == HwStage::Local)
            x.runtime_info.hw.ls.ls_stride = 32;
        if (hw == HwStage::Export)
            x.runtime_info.hw.es.vertex_data_size = 64;
        if (hw == HwStage::Vertex)
            x.runtime_info.hw.vs.num_outputs = 2;
        if (hw == HwStage::Compute)
            x.runtime_info.hw.cs.workgroup_size = {8, 4, 2};
        if (hw == HwStage::Fragment) {
            x.runtime_info.hw.fs.num_inputs = 1;
            x.runtime_info.hw.fs.inputs[0].param_index = 3;
            x.runtime_info.hw.fs.num_samples = 2;
        }
        if (hw == HwStage::Geometry) {
            x.runtime_info.hw.gs.vs_copy = code;
            x.runtime_info.hw.gs.vs_copy_hash = 0x998;
            x.runtime_info.hw.gs.num_invocations = 1;
        }
        y = x;
        y.info = b.info;
        if (hw == HwStage::Geometry)
            y.runtime_info.hw.gs.vs_copy = other_code;
        x.samplers.emplace_back();
        y.samplers.emplace_back();
        auto *xs = reinterpret_cast<u8 *>(&x.samplers.back());
        auto *ys = reinterpret_cast<u8 *>(&y.samplers.back());
        *xs = 0xa4;
        *ys = 0x58; // preserve two named zero bits, poison six reserved bits
        if (hw == HwStage::Fragment) {
            u32 xp = 0xa5a50000, yp = 0x5a5a0000;
            std::memcpy(&x.runtime_info.hw.fs.en_flags, &xp, 4);
            std::memcpy(&y.runtime_info.hw.fs.en_flags, &yp, 4);
        }
        const auto identity = Vulkan::ShaderVariant::Identity(x, a.info->pgm_hash, code);
        assert(identity == Vulkan::ShaderVariant::Identity(y, b.info->pgm_hash, code));
        const auto first = Vulkan::EncodeShaderMeta(*a.info, *a.info, x, identity, 0);
        const auto second = Vulkan::EncodeShaderMeta(*b.info, *b.info, y, identity, 0);
        assert(first == second);
        Serialization::Archive read{std::vector<u8>(first)};
        Info decoded{}, effective{};
        StageSpecialization restored{};
        restored.info = &decoded;
        std::optional<Gcn::FetchShaderData> fetch;
        size_t ordinal{};
        u64 stored{};
        assert(Vulkan::LoadShaderMeta(read, decoded, effective, fetch, restored, ordinal, &stored));
        assert(stored == identity &&
               Vulkan::ShaderVariant::Identity(restored, decoded.pgm_hash, code) == identity);
    }
    std::puts("Metadata stage controls: seven hardware stages, reserved bits, GS span relocation, "
              "native roundtrip/stable identity");
}
} // namespace

int main(int argc, char **argv) try {
    if (argc == 3 && std::strcmp(argv[1], "--inspect") == 0)
        return Inspect(argv[2]);
    if (argc == 4 && std::strcmp(argv[1], "--compare") == 0)
        return CompareFiles(argv[2], argv[3]);
    PoisonedInfo a{0xa5}, b{0x5a};
    StageSpecialization spec{};
    spec.info = a.info;
    spec.runtime_info.Initialize(HwStage::Compute, SwStage::Compute);
    spec.runtime_info.hw.cs.workgroup_size = {8, 8, 1};
    const auto first = Vulkan::EncodeShaderMeta(*a.info, *a.info, spec, 0x123, 0);
    spec.info = b.info;
    const auto second = Vulkan::EncodeShaderMeta(*b.info, *b.info, spec, 0x123, 0);
    const bool equal = first == second;
    size_t differences{};
    for (size_t i = 0; i < std::min(first.size(), second.size()); ++i)
        differences += first[i] != second[i];
    std::printf("Shader metadata: equal=%u same logical info after distinct allocation poison; "
                "sizes=%zu,%zu differing_bytes=%zu; no Vulkan/walker execution\n",
                unsigned(equal), first.size(), second.size(), differences);
    if (equal) {
        SemanticTests(*a.info, *b.info, spec);
        StageTests();
    }
    return equal ? 0 : 1;
} catch (const std::exception &e) {
    std::fprintf(stderr, "Shader metadata CPU: %s\n", e.what());
    return 2;
}
