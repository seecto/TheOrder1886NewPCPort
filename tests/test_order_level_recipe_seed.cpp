// SPDX-License-Identifier: GPL-2.0-or-later
#include "shader_recompiler/profile.h"
#include "video_core/order_cache_versions.h"
#include "video_core/order_level_recipe_seed.h"
#include "video_core/order_level_recipes.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "common/serdes.h"
#include "video_core/renderer_vulkan/order_shader_variant.h"
#include "video_core/renderer_vulkan/order_shader_meta_fields.h"
#include <cassert>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>

namespace fs = std::filesystem;
using Storage::LevelRecipes;
using Bytes = std::vector<u8>;
const std::array<u32, 5> SyntheticCode{0x07230203, 0x10000, 0, 1, 0};
Shader::StageSpecialization SyntheticSpec() {
    Shader::StageSpecialization spec{};
    spec.runtime_info.Initialize(Shader::HwStage::Compute, Shader::SwStage::Compute);
    spec.runtime_info.hw.cs.workgroup_size = {8, 8, 1};
    return spec;
}
u64 SyntheticVariant() {
    return Vulkan::ShaderVariant::Identity(SyntheticSpec(), 0x1886, SyntheticCode);
}
Bytes NativeMetadata(size_t ordinal, u32 snapshot, u8 mrt_mask = 0) {
    Shader::Info info{};
    info.hw_stage = Shader::HwStage::Compute;
    info.sw_stage = Shader::SwStage::Compute;
    info.pgm_hash = 0x1886;
    info.mrt_mask = mrt_mask;
    info.flattened_ud_buf.assign(16, 0);
    info.flattened_ud_buf[7] = snapshot;
    Serialization::Archive ar;
    Serialization::Writer w{ar};
    w.Write(Vulkan::NativeCacheSchema::ShaderMeta);
    w.Write(Vulkan::NativeCacheSchema::ShaderBinary);
    w.Write(SyntheticVariant());
    w.Write(ordinal);
    Shader::MetaFields::Specialization(ar, SyntheticSpec());
    Shader::MetaFields::InfoData(ar, info);
    Shader::MetaFields::InfoData(ar, info);
    auto data = ar.TakeOff();
    const auto crc = XXH3_64bits(data.data(), data.size());
    const auto *p = reinterpret_cast<const u8 *>(&crc);
    data.insert(data.end(), p, p + 8);
    return data;
}
template <class T> void Append(Bytes &out, const T &value) {
    const auto *at = reinterpret_cast<const u8 *>(&value);
    out.insert(out.end(), at, at + sizeof(value));
}
template <class Element> void EmptySnapshot(Bytes &out) {
    using Vector = Vulkan::VertexInputs<Element>;
    alignas(Vector) std::array<u8, sizeof(Vector)> storage;
    storage.fill(0xa5);
    auto *empty = std::construct_at(reinterpret_cast<Vector *>(storage.data()));
    Append(out, *empty);
    std::destroy_at(empty);
}
template <class Element> void PoisonUnused(Bytes &bytes, size_t &at) {
    Vulkan::VertexInputs<Element> empty;
    const auto data = reinterpret_cast<const u8 *>(empty.data()) -
                      reinterpret_cast<const u8 *>(&empty);
    std::fill(bytes.begin() + at + data,
              bytes.begin() + at + data + empty.capacity() * sizeof(Element), 0x5a);
    at += sizeof(empty);
}
std::string Stem(u64 hash) {
    char value[19];
    std::snprintf(value, sizeof(value), "0x%016llx", (unsigned long long)hash);
    return value;
}

struct Fixture {
    fs::path root, source, player, directory, target;
    Shader::Profile profile{};
    Storage::RecipeSeedRequest request;
    Fixture(const fs::path &base, std::string name, bool complete = true, bool mismatch = false,
            u32 binary = 18, bool native_meta = false, bool empty_snapshot = false,
            u64 variant = 0x0102030405060708) {
        root = base / name;
        source = root / "tour";
        player = root / "player";
        request = {source,           player,
                   "native-ps4-v1",  "CUSA00076-reflections-2-coverage2-variant1",
                   "sb18-sm12-pk10", false};
        directory =
            source / "level-recipes" / request.abi / request.feature / request.compatibility;
        target = player / "level-recipes" / request.abi / request.feature / request.compatibility;
        profile.max_viewport_width = 3840;
        profile.max_viewport_height = 2160;
        const auto native =
            player / "gpu" / request.abi / "cache" / request.feature / "profile.bin";
        fs::create_directories(native.parent_path());
        {
            std::ofstream f{native, std::ios::binary};
            f.write(reinterpret_cast<const char *>(&profile), sizeof(profile));
        }
        auto source_profile = profile;
        if (mismatch)
            source_profile.max_viewport_width = 1280;
        const auto bytes =
            std::span{reinterpret_cast<const u8 *>(&source_profile), sizeof(source_profile)};
        const auto match = [&](std::span<const u8> b) {
            return b.size() == bytes.size() && std::memcmp(b.data(), bytes.data(), b.size()) == 0;
        };
        LevelRecipes store;
        assert(store.Configure(source / "level-recipes" / request.abi, request.feature,
                               request.compatibility, "pro_020_westminster", bytes, match));
        const u64 shader = native_meta ? SyntheticVariant() : variant;
        const auto stem = Stem(shader);
        if (complete) {
            // Synthetic schema/graph fixtures, not executable game shaders. Native
            // runtime metadata/SPIR-V semantic admission remains authoritative.
            Bytes meta;
            Append(meta, u32{Vulkan::NativeCacheSchema::ShaderMeta});
            Append(meta, binary);
            Append(meta, shader);
            Append(meta, u64{0});
            Append(meta, u64{0});
            const auto crc = XXH3_64bits(meta.data(), meta.size());
            Append(meta, crc);
            if (native_meta)
                meta = NativeMetadata(0, 0);
            Bytes spv;
            for (u32 word : {0x07230203u, 0x00010000u, 0u, 1u, 0u})
                Append(spv, word);
            assert(store.StoreBlob(stem + ".meta", meta) && store.StoreBlob(stem + ".spv", spv));
        }
        Bytes compute;
        Append(compute, u32{Vulkan::NativeCacheSchema::PipelineKey});
        Append(compute, u32{1});
        Append(compute, shader);
        const auto c = "c_" + stem + ".key";
        assert(store.StoreBlob(c, compute) && store.CommitKey(c));
        Vulkan::GraphicsPipelineKey key;
        key.stage_hashes[0] = shader;
        Bytes graphics;
        Append(graphics, u32{Vulkan::NativeCacheSchema::PipelineKey});
        Append(graphics, u32{0});
        Append(graphics, key);
        if (empty_snapshot) {
            EmptySnapshot<vk::VertexInputAttributeDescription>(graphics);
            EmptySnapshot<vk::VertexInputBindingDescription>(graphics);
            EmptySnapshot<vk::VertexInputBindingDivisorDescriptionEXT>(graphics);
            Append(graphics, vk::PipelineMultisampleStateCreateInfo{});
            Append(graphics, size_t{0});
            Append(graphics, size_t{0});
        }
        const auto g = "g_" + Stem(std::hash<Vulkan::GraphicsPipelineKey>{}(key)) + ".key";
        assert(store.StoreBlob(g, graphics) && store.CommitKey(g));
        LevelRecipes second;
        assert(second.Configure(source / "level-recipes" / request.abi, request.feature,
                                request.compatibility, "may_020_plaza", bytes, match) &&
               second.CommitKey(c));
    }
};

void Refused(const Storage::RecipeSeedRequest &request) {
    bool caught = false;
    try {
        Storage::SeedLevelRecipes(request);
    } catch (const std::exception &) {
        caught = true;
    }
    assert(caught);
}

static void VisitMerge(const fs::path &base) {
    Fixture first{base, "visit-a"};
    Fixture next{base, "visit-b", true, false, 18, false, false, 0x101};
    Fixture third{base, "visit-c", true, false, 18, false, false, 0x102};
    Fixture bad{base, "visit-incomplete", false};
    const auto read = [](const fs::path &index) {
        std::ifstream f{index, std::ios::binary};
        assert(f);
        return std::string(std::istreambuf_iterator<char>{f}, {});
    };
    auto request = first.request;
    request.merge_level = "may_020_plaza";
    request.apply = true;
    const auto index = first.target / "may_020_plaza.recipe";
    assert(Storage::SeedLevelRecipes(request).added_keys == 1);
    const auto prefix = read(index);
    assert(!fs::exists(first.target / "pro_020_westminster.recipe"));
    request.visits = {next.source, third.source};
    Refused(request); // 3 > twice the one recorded target key.
    request.visits = {next.source, bad.source};
    Refused(request); // An incomplete visit cannot publish a partial union.
    request.visits = {first.source};
    Refused(request);
    assert(read(index) == prefix);
    assert(!fs::exists(first.target / "blobs/c_0x0000000000000101.key"));
    request.visits = {next.source};
    request.apply = false;
    auto plan = Storage::SeedLevelRecipes(request);
    assert(plan.levels == 1 && plan.existing_keys == 1 && plan.added_keys == 1 && plan.keys == 2);
    assert(read(index) == prefix);
    request.apply = true;
    assert(Storage::SeedLevelRecipes(request).copied_blobs == 3);
    const auto merged = read(index);
    assert(merged == prefix + "c_0x0000000000000101.key\n");
    std::swap(request.source_state, request.visits.front());
    const auto repeat = Storage::SeedLevelRecipes(request);
    assert(repeat.added_keys == 0 && repeat.copied_blobs == 0 && read(index) == merged);
    // A new target has no prefix. Reversing the source order yields the same sorted union.
    request.player_state = next.player;
    assert(Storage::SeedLevelRecipes(request).added_keys == 2);
    request.player_state = third.player;
    std::swap(request.source_state, request.visits.front());
    assert(Storage::SeedLevelRecipes(request).added_keys == 2);
    assert(read(next.target / index.filename()) == read(third.target / index.filename()));
    request.merge_level = "no_such_level";
    Refused(request);
    request.merge_level.clear();
    Refused(request);
}

int main() {
    const auto base =
        fs::absolute("out/recipe-seed-test-" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    VisitMerge(base);
    Fixture good{base, "good"};
    auto dry = Storage::SeedLevelRecipes(good.request);
    assert(!dry.applied && dry.levels == 2 && dry.keys == 3 && dry.blobs == 4 &&
           !fs::exists(good.target));
    good.request.apply = true;
    auto applied = Storage::SeedLevelRecipes(good.request);
    assert(applied.applied && applied.copied_blobs == 4);
    auto again = Storage::SeedLevelRecipes(good.request);
    assert(again.copied_blobs == 0);
    Bytes original, copy;
    assert(LevelRecipes::ReadEnvelope(good.directory / "blobs/0x0102030405060708.spv", original));
    assert(LevelRecipes::ReadEnvelope(good.target / "blobs/0x0102030405060708.spv", copy) &&
           copy == original);
    for (const auto name : {"pro_020_westminster.recipe", "may_020_plaza.recipe"}) {
        std::ifstream a{good.directory / name, std::ios::binary},
            b{good.target / name, std::ios::binary};
        assert(std::string(std::istreambuf_iterator<char>{a}, {}) ==
               std::string(std::istreambuf_iterator<char>{b}, {}));
    }
    Fixture missing{base, "missing", false};
    missing.request.apply = true;
    Refused(missing.request);
    assert(!fs::exists(missing.target));
    Fixture profile{base, "profile", true, true};
    profile.request.apply = true;
    Refused(profile.request);
    assert(!fs::exists(profile.target));
    Fixture version{base, "stage-version", true, false, 17};
    version.request.apply = true;
    Refused(version.request);
    assert(!fs::exists(version.target));
    auto abi = good.request;
    abi.abi = "native-ps4-v2";
    Refused(abi);
    auto schema = good.request;
    schema.compatibility = "sb17-sm12-pk10";
    Refused(schema);
    auto overlap = good.request;
    overlap.player_state = overlap.source_state;
    Refused(overlap);
    Fixture corrupt{base, "corrupt"};
    {
        std::fstream f{corrupt.directory / "blobs/0x0102030405060708.meta",
                       std::ios::in | std::ios::out | std::ios::binary};
        f.seekp(-1, std::ios::end);
        f.put('x');
    }
    corrupt.request.apply = true;
    Refused(corrupt.request);
    assert(!fs::exists(corrupt.target));
    Fixture partial{base, "partial"};
    {
        std::ofstream f{partial.directory / "pro_020_westminster.recipe", std::ios::app};
        f << "c_0x0000000000000001.key";
    }
    partial.request.apply = true;
    Refused(partial.request);
    assert(!fs::exists(partial.target));
    Fixture conflict{base, "conflict"};
    LevelRecipes target;
    const auto raw =
        std::span{reinterpret_cast<const u8 *>(&conflict.profile), sizeof(conflict.profile)};
    assert(target.Configure(
        conflict.player / "level-recipes" / conflict.request.abi, conflict.request.feature,
        conflict.request.compatibility, "pro_020_westminster", raw, [&](std::span<const u8> b) {
            return b.size() == raw.size() && std::memcmp(b.data(), raw.data(), b.size()) == 0;
        }));
    const Bytes existing{1, 2, 3, 4};
    assert(target.StoreBlob("0x0102030405060708.spv", existing));
    conflict.request.apply = true;
    Refused(conflict.request);
    assert(target.LoadBlob("0x0102030405060708.spv", copy) && copy == existing);
    assert(!fs::exists(conflict.target / "pro_020_westminster.recipe"));
    Fixture equivalent{base, "equivalent-meta", true, false, 18, true};
    LevelRecipes own;
    const auto equivalent_profile =
        std::span{reinterpret_cast<const u8 *>(&equivalent.profile), sizeof(equivalent.profile)};
    assert(own.Configure(equivalent.player / "level-recipes" / equivalent.request.abi,
                         equivalent.request.feature, equivalent.request.compatibility,
                         "pro_020_westminster", equivalent_profile, [&](std::span<const u8> b) {
                             return b.size() == equivalent_profile.size() &&
                                    std::memcmp(b.data(), equivalent_profile.data(), b.size()) == 0;
                         }));
    const auto semantic_stem = Stem(SyntheticVariant());
    const auto retained = NativeMetadata(991, 0x12345678);
    assert(own.StoreBlob(semantic_stem + ".meta", retained));
    Bytes code;
    assert(LevelRecipes::ReadEnvelope(equivalent.directory / "blobs" / (semantic_stem + ".spv"),
                                      code));
    assert(own.StoreBlob(semantic_stem + ".spv", code));
    const auto preflight = Storage::SeedLevelRecipes(equivalent.request);
    assert(preflight.equivalent_meta_blobs == 1 && !preflight.applied);
    equivalent.request.apply = true;
    const auto seeded = Storage::SeedLevelRecipes(equivalent.request);
    assert(seeded.equivalent_meta_blobs == 1 && seeded.copied_blobs == 2);
    assert(own.LoadBlob(semantic_stem + ".meta", copy) && copy == retained);
    Fixture pipeline{base, "empty-pipeline-snapshot", true, false, 18, true, true};
    std::string graphics_name;
    for (const auto &entry : fs::directory_iterator(pipeline.directory / "blobs"))
        if (entry.path().filename().string().starts_with("g_"))
            graphics_name = entry.path().filename().string();
    Bytes snapshot;
    assert(LevelRecipes::ReadEnvelope(pipeline.directory / "blobs" / graphics_name, snapshot));
    auto relocated = snapshot;
    size_t at = 8 + sizeof(Vulkan::GraphicsPipelineKey);
    PoisonUnused<vk::VertexInputAttributeDescription>(relocated, at);
    PoisonUnused<vk::VertexInputBindingDescription>(relocated, at);
    PoisonUnused<vk::VertexInputBindingDivisorDescriptionEXT>(relocated, at);
    // An older native struct can also contain padding between sType and pNext.
    static_assert(offsetof(vk::PipelineMultisampleStateCreateInfo, pNext) == 8);
    std::fill(relocated.begin() + at + 4, relocated.begin() + at + 8, 0x5a);
    assert(relocated != snapshot);
    LevelRecipes pipeline_own;
    const auto pp = std::span{reinterpret_cast<const u8 *>(&pipeline.profile), sizeof(pipeline.profile)};
    assert(pipeline_own.Configure(pipeline.player / "level-recipes" / pipeline.request.abi,
                                  pipeline.request.feature, pipeline.request.compatibility,
                                  "pro_020_westminster", pp, [&](std::span<const u8> b) {
                                      return b.size() == pp.size() &&
                                             std::memcmp(b.data(), pp.data(), b.size()) == 0;
                                  }));
    assert(pipeline_own.StoreBlob(graphics_name, relocated));
    assert(Storage::SeedLevelRecipes(pipeline.request).equivalent_key_blobs == 1);
    pipeline.request.apply = true;
    assert(Storage::SeedLevelRecipes(pipeline.request).equivalent_key_blobs == 1);
    assert(pipeline_own.LoadBlob(graphics_name, copy) && copy == relocated);
    auto changed_samples = relocated;
    changed_samples[at + offsetof(vk::PipelineMultisampleStateCreateInfo, rasterizationSamples)] ^= 2;
    assert(pipeline_own.StoreBlob(graphics_name, changed_samples));
    Refused(pipeline.request);
    auto nonempty = relocated;
    Vulkan::VertexInputs<vk::VertexInputAttributeDescription> active;
    active.emplace_back();
    std::memcpy(nonempty.data() + 8 + sizeof(Vulkan::GraphicsPipelineKey), &active, sizeof(active));
    assert(pipeline_own.StoreBlob(graphics_name, nonempty));
    Refused(pipeline.request);
    auto extra_aux = relocated;
    extra_aux.back() = 1;
    assert(pipeline_own.StoreBlob(graphics_name, extra_aux));
    Refused(pipeline.request);
    auto aux_source = snapshot;
    aux_source.resize(aux_source.size() - 16);
    Append(aux_source, SyntheticCode.size());
    for (auto word : SyntheticCode)
        Append(aux_source, word);
    Append(aux_source, size_t{0});
    auto aux_target = aux_source;
    at = 8 + sizeof(Vulkan::GraphicsPipelineKey);
    PoisonUnused<vk::VertexInputAttributeDescription>(aux_target, at);
    PoisonUnused<vk::VertexInputBindingDescription>(aux_target, at);
    PoisonUnused<vk::VertexInputBindingDivisorDescriptionEXT>(aux_target, at);
    LevelRecipes source_store;
    assert(source_store.Configure(pipeline.source / "level-recipes" / pipeline.request.abi,
                                   pipeline.request.feature, pipeline.request.compatibility,
                                   "pro_020_westminster", pp, [&](std::span<const u8> b) {
                                       return b.size() == pp.size() &&
                                              std::memcmp(b.data(), pp.data(), b.size()) == 0;
                                   }));
    assert(source_store.StoreBlob(graphics_name, aux_source));
    assert(pipeline_own.StoreBlob(graphics_name, aux_target));
    assert(Storage::SeedLevelRecipes(pipeline.request).equivalent_key_blobs == 1);
    assert(pipeline_own.LoadBlob(graphics_name, copy) && copy == aux_target);
    aux_target[at + sizeof(vk::PipelineMultisampleStateCreateInfo) + 8 + 8] ^= 1;
    assert(pipeline_own.StoreBlob(graphics_name, aux_target));
    Refused(pipeline.request);
    const auto different = NativeMetadata(991, 0x12345678, 1);
    assert(own.StoreBlob(semantic_stem + ".meta", different));
    Refused(equivalent.request);
    assert(own.LoadBlob(semantic_stem + ".meta", copy) && copy == different);
    assert(own.StoreBlob(semantic_stem + ".meta", retained));
    code[8] ^= 1;
    assert(own.StoreBlob(semantic_stem + ".spv", code));
    Refused(equivalent.request);
    assert(own.LoadBlob(semantic_stem + ".meta", copy) && copy == retained);
    std::printf("Recipe seed CPU checks passed; fixtures=%s; GPU_execution=0\n",
                base.string().c_str());
}
