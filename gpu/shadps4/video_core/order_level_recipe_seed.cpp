// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/order_level_recipe_seed.h"
#include "video_core/renderer_vulkan/order_shader_meta_fields.h"
#include "shader_recompiler/profile.h"
#include "video_core/order_cache_versions.h"
#include "video_core/order_level_identity.h"
#include "video_core/order_level_recipes.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>

namespace Storage {
namespace {
namespace fs = std::filesystem;
using Bytes = std::vector<u8>;
using Fingerprints = std::map<std::string, std::pair<size_t, u64>>;
void Require(bool value, const std::string &reason) {
    if (!value)
        throw std::runtime_error(reason);
}
template <class T> T At(const Bytes &bytes, size_t at) {
    Require(at <= bytes.size() && sizeof(T) <= bytes.size() - at, "truncated native record");
    T value{};
    std::memcpy(static_cast<void *>(&value), bytes.data() + at, sizeof(T));
    return value;
}
Bytes Envelope(const fs::path &path) {
    Bytes bytes;
    Require(LevelRecipes::ReadEnvelope(path, bytes),
            "corrupt/missing/redirected blob: " + path.filename().string());
    return bytes;
}
std::string Stem(u64 hash) {
    char value[19];
    std::snprintf(value, sizeof(value), "0x%016llx", (unsigned long long)hash);
    return value;
}
bool Descendant(const fs::path &child, const fs::path &parent) {
    for (auto at = child; !at.empty();) {
        std::error_code error;
        if (fs::equivalent(at, parent, error) && !error)
            return true;
        const auto next = at.parent_path();
        if (next == at)
            break;
        at = next;
    }
    return false;
}
std::vector<std::string> Index(const fs::path &path, size_t *rows = nullptr) {
    Require(LevelRecipes::SafePath(path), "redirected index");
    Require(fs::file_size(path) <= 4 * 1024 * 1024, "oversized index");
    std::ifstream file{path, std::ios::binary};
    std::string line;
    Require(bool(std::getline(file, line)) && line == "ORDER1886_LEVEL_RECIPE_1",
            "invalid index header");
    std::vector<std::string> keys;
    std::set<std::string> seen;
    size_t count = 0;
    while (std::getline(file, line)) {
        Require(!file.eof(), "incomplete index append (preserved)");
        Require(++count <= 65536 && LevelRecipes::ValidKey(line), "invalid key in index");
        if (seen.insert(line).second)
            keys.push_back(line);
    }
    Require(file.eof(), "index read failed");
    if (rows)
        *rows = count;
    return keys;
}

template <class Element>
bool EmptyVertexSnapshot(const Bytes &a, const Bytes &b, size_t &at) {
    using Vector = Vulkan::VertexInputs<Element>;
    alignas(Vector) std::array<u8, sizeof(Vector)> storage{};
    auto *empty = std::construct_at(reinterpret_cast<Vector *>(storage.data()));
    const auto first = reinterpret_cast<const u8 *>(empty->data()) - storage.data();
    const auto last = first + empty->capacity() * sizeof(Element);
    const bool layout = first >= 0 && size_t(last) <= storage.size() &&
                        at <= a.size() && storage.size() <= a.size() - at &&
                        at <= b.size() && storage.size() <= b.size() - at;
    bool same = layout;
    if (layout)
        for (size_t i = 0; i < storage.size(); ++i)
            if (i < size_t(first) || i >= size_t(last))
                same &= a[at + i] == storage[i] && b[at + i] == storage[i];
    std::destroy_at(empty);
    at += storage.size();
    return same;
}

bool EquivalentEmptyGraphicsSnapshot(const Bytes &a, const Bytes &b) {
    // Pipeline identity includes every byte of GraphicsPipelineKey. Only ignore
    // inactive CAPACITY of empty vertex vectors in the following capture snapshot.
    // Never load untrusted bytes into a vector or dereference persisted pointers.
    size_t at = 8 + sizeof(Vulkan::GraphicsPipelineKey);
    constexpr size_t Tail = sizeof(vk::PipelineMultisampleStateCreateInfo) + 2 * sizeof(size_t);
    constexpr size_t Extent = 8 + sizeof(Vulkan::GraphicsPipelineKey) +
                              sizeof(Vulkan::VertexInputs<vk::VertexInputAttributeDescription>) +
                              sizeof(Vulkan::VertexInputs<vk::VertexInputBindingDescription>) +
                              sizeof(Vulkan::VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT>) +
                              Tail;
    if (a.size() < Extent || b.size() != a.size() ||
        !std::equal(a.begin(), a.begin() + at, b.begin()) ||
        !EmptyVertexSnapshot<vk::VertexInputAttributeDescription>(a, b, at) ||
        !EmptyVertexSnapshot<vk::VertexInputBindingDescription>(a, b, at) ||
        !EmptyVertexSnapshot<vk::VertexInputBindingDivisorDescriptionEXT>(a, b, at))
        return false;
    const auto x = At<vk::PipelineMultisampleStateCreateInfo>(a, at);
    const auto y = At<vk::PipelineMultisampleStateCreateInfo>(b, at);
    const size_t auxiliary_at = at + sizeof(x);
    if (!std::equal(a.begin() + auxiliary_at, a.end(), b.begin() + auxiliary_at))
        return false; // auxiliary shader CODE is meaningful and must match exactly
    size_t cursor = auxiliary_at;
    for (int module = 0; module < 2; ++module) {
        if (cursor > a.size() || sizeof(size_t) > a.size() - cursor)
            return false;
        const auto words = At<size_t>(a, cursor);
        cursor += sizeof(size_t);
        if (words > (a.size() - cursor) / sizeof(u32) ||
            (words && (words < 5 || At<u32>(a, cursor) != 0x07230203)))
            return false;
        cursor += words * sizeof(u32);
    }
    if (cursor != a.size())
        return false;
    // Native padding after sType is uninitialized in older snapshots. Every
    // declared field must match; never inspect or dereference stored pointers.
    return !x.pNext && !y.pNext && !x.pSampleMask && !y.pSampleMask &&
           x.sType == vk::StructureType::ePipelineMultisampleStateCreateInfo &&
           x.sType == y.sType && x.flags == y.flags &&
           x.rasterizationSamples == y.rasterizationSamples &&
           x.sampleShadingEnable == y.sampleShadingEnable &&
           std::bit_cast<u32>(x.minSampleShading) == std::bit_cast<u32>(y.minSampleShading) &&
           x.alphaToCoverageEnable == y.alphaToCoverageEnable &&
           x.alphaToOneEnable == y.alphaToOneEnable;
}

void ValidateKey(const fs::path &blobs, std::string_view name, u32 binary_version,
                 const Shader::Profile &profile, std::set<std::string> &referenced,
                 Fingerprints &fingerprints) {
    // Level recipes overlap heavily. Validate each immutable blob once per
    // locked store, without retaining shader payloads in memory.
    if (referenced.contains(std::string{name}))
        return;
    const auto read = [&](const std::string &blob) {
        auto bytes = Envelope(blobs / blob);
        fingerprints.emplace(blob,
                             std::pair{bytes.size(), XXH3_64bits(bytes.data(), bytes.size())});
        return bytes;
    };
    const auto bytes = read(std::string{name});
    Require(At<u32>(bytes, 0) == Vulkan::NativeCacheSchema::PipelineKey, "incompatible key schema");
    const auto compute = At<u32>(bytes, 4);
    Require(compute <= 1 && bool(compute) == name.starts_with("c_"), "key type mismatch");
    std::vector<u64> stages;
    u64 hash{};
    static_assert(sizeof(size_t) == 8);
    if (compute) {
        const auto key = At<Vulkan::ComputePipelineKey>(bytes, 8);
        hash = key.value;
        stages.push_back(key.value);
    } else {
        const auto key = At<Vulkan::GraphicsPipelineKey>(bytes, 8);
        hash = std::hash<Vulkan::GraphicsPipelineKey>{}(key);
        for (auto stage : key.stage_hashes)
            if (stage)
                stages.push_back(stage);
    }
    Require(!stages.empty() && name == std::string(compute ? "c_" : "g_") + Stem(hash) + ".key",
            "key identity mismatch");
    referenced.insert(std::string{name});
    for (auto stage : stages) {
        const auto stem = Stem(stage);
        if (referenced.contains(stem + ".meta") && referenced.contains(stem + ".spv"))
            continue;
        const auto meta = read(stem + ".meta");
        Require(meta.size() >= 32 && At<u32>(meta, 0) == Vulkan::NativeCacheSchema::ShaderMeta &&
                    At<u32>(meta, 4) == binary_version && At<u64>(meta, 8) == stage,
                "incompatible stage metadata");
        Require(XXH3_64bits(meta.data(), meta.size() - 8) == At<u64>(meta, meta.size() - 8),
                "native metadata checksum mismatch");
        const auto spv = read(stem + ".spv");
        Require(spv.size() >= 20 && spv.size() % 4 == 0 && At<u32>(spv, 0) == 0x07230203 &&
                    At<u32>(spv, 4) <= profile.supported_spirv,
                "invalid/unsupported SPIR-V header");
        referenced.insert(stem + ".meta");
        referenced.insert(stem + ".spv");
    }
}
} // namespace

RecipeSeedResult SeedLevelRecipes(const RecipeSeedRequest &request) {
    using namespace Vulkan::NativeCacheSchema;
    Require(LevelRecipes::ValidComponent(request.abi) &&
                LevelRecipes::ValidComponent(request.feature) &&
                LevelRecipes::ValidComponent(request.compatibility),
            "invalid namespace components");
    Require(request.abi == Abi, "unsupported native cache ABI");
    u32 binary_version{};
    for (u32 binary : {ShaderBinary, ShaderBinary + 32}) {
        const auto expected = "sb" + std::to_string(binary) + "-sm" + std::to_string(ShaderMeta) +
                              "-pk" + std::to_string(PipelineKey);
        if (request.compatibility == expected)
            binary_version = binary;
    }
    Require(binary_version != 0, "incompatible native schema directory");
    const bool merge = !request.merge_level.empty();
    Require(merge || request.visits.empty(), "extra visits require a merge level");
    if (merge)
        Require(LevelRecipes::ValidComponent(request.merge_level), "invalid merge level");
    const auto target = fs::absolute(request.player_state).lexically_normal();
    std::vector<fs::path> sources{request.source_state};
    sources.insert(sources.end(), request.visits.begin(), request.visits.end());
    for (size_t i = 0; i < sources.size(); ++i) {
        auto &source = sources[i];
        source = fs::absolute(source).lexically_normal();
        Require(LevelRecipes::SafePath(source) && LevelRecipes::SafePath(target) &&
                    !Descendant(source, target) && !Descendant(target, source),
                "overlapping or redirected states");
        for (size_t j = 0; j < i; ++j)
            Require(!Descendant(source, sources[j]) && !Descendant(sources[j], source),
                    "duplicate or nested visits");
    }
    std::sort(sources.begin(), sources.end());
    const auto target_root = target / "level-recipes" / request.abi;
    const auto target_dir = target_root / request.feature / request.compatibility;
    const auto native_profile =
        target / "gpu" / request.abi / "cache" / request.feature / "profile.bin";
    Require(LevelRecipes::SafePath(target_dir) && LevelRecipes::SafePath(native_profile),
            "redirected namespace/profile");
    Require(fs::exists(native_profile) && fs::file_size(native_profile) == sizeof(Shader::Profile),
            "player native profile absent/incompatible; initialize this mode at the menu, exit, "
            "then seed");
    Shader::Profile profile{};
    std::ifstream profile_file{native_profile, std::ios::binary};
    Require(bool(profile_file.read(reinterpret_cast<char *>(&profile), sizeof(profile))),
            "profile read failed");
    const auto matches = [&](std::span<const u8> bytes) {
        if (bytes.size() != sizeof(Shader::Profile))
            return false;
        Shader::Profile other{};
        std::memcpy(&other, bytes.data(), sizeof(other));
        return other == profile;
    };
    if (fs::exists(target_dir / "blobs/profile.bin"))
        Require(matches(Envelope(target_dir / "blobs/profile.bin")),
                "target GPU/profile mismatch (preserved)");
    RecipeSeedResult result{.applied = request.apply};
    std::map<std::string, std::vector<std::string>> levels;
    struct Input {
        fs::path directory;
        Fingerprints::mapped_type fingerprint;
    };
    std::map<std::string, Input> inputs;
    for (const auto &source : sources) {
        const auto source_dir =
            source / "level-recipes" / request.abi / request.feature / request.compatibility;
        Require(LevelRecipes::SafePath(source_dir) && fs::is_directory(source_dir),
                "source namespace absent or redirected");
        Require(matches(Envelope(source_dir / "blobs/profile.bin")), "source GPU/profile mismatch");
        std::set<std::string> referenced;
        Fingerprints fingerprints;
        // A visit is authoritative only for the hot keys recorded in its own
        // .recipe. The background worker can compile unrelated levels.
        for (const auto &entry : fs::directory_iterator(source_dir)) {
            if (entry.path().extension() != ".recipe")
                continue;
            const auto level = entry.path().stem().string();
            if (merge && level != request.merge_level)
                continue;
            Require(std::any_of(std::begin(Vulkan::OrderLevelIdentity::Levels),
                                std::end(Vulkan::OrderLevelIdentity::Levels),
                                [&](const auto &item) { return item.name == level; }),
                    "unknown level index");
            const auto keys = Index(entry.path());
            for (const auto &key : keys) {
                ValidateKey(source_dir / "blobs", key, binary_version, profile, referenced,
                            fingerprints);
                levels[level].push_back(key);
            }
        }
        Require(!referenced.empty(), "no complete recorded levels in source namespace");
        for (const auto &[name, fingerprint] : fingerprints) {
            auto [it, first] = inputs.try_emplace(name, Input{source_dir / "blobs", fingerprint});
            const auto other = first ? target_dir / "blobs" : it->second.directory;
            if (!fs::exists(other / name)) {
                Require(first, "previous visit changed during preflight");
                continue;
            }
            const auto bytes = Envelope(source_dir / "blobs" / name);
            Require(bytes.size() == fingerprint.first &&
                        XXH3_64bits(bytes.data(), bytes.size()) == fingerprint.second,
                    "source changed during preflight");
            const auto old = Envelope(other / name);
            if (old == bytes)
                continue;
            bool equivalent = false;
            if (name.ends_with(".meta")) {
                auto spv_name = name;
                spv_name.replace(spv_name.size() - 5, 5, ".spv");
                const auto code = Envelope(source_dir / "blobs" / spv_name);
                const auto &expected = fingerprints.at(spv_name);
                Require(code.size() == expected.first &&
                            XXH3_64bits(code.data(), code.size()) == expected.second,
                        "source SPIR-V changed during preflight");
                if (!fs::exists(other / spv_name) || Envelope(other / spv_name) == code) {
                    Require(code.size() % 4 == 0, "unaligned source SPIR-V");
                    std::vector<u32> words(code.size() / 4);
                    std::memcpy(words.data(), code.data(), code.size());
                    equivalent = Vulkan::EquivalentShaderMeta(bytes, old, words,
                                                              At<u64>(bytes, 8));
                }
                if (equivalent)
                    ++result.equivalent_meta_blobs;
            } else if (name.starts_with("g_") && name.ends_with(".key")) {
                equivalent = EquivalentEmptyGraphicsSnapshot(bytes, old);
                if (equivalent)
                    ++result.equivalent_key_blobs;
            }
            Require(equivalent, "conflicting recorded or target blob (preserved): " + name);
        }
    }
    // Keep the original index prefix intact. New keys use stable order even
    // if the caller supplies the same compatible visits in reverse order.
    if (merge) {
        auto &keys = levels.at(request.merge_level);
        std::sort(keys.begin(), keys.end());
        keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    }
    result.levels = levels.size();
    result.blobs = inputs.size();
    std::map<std::string, std::set<std::string>> published_keys;
    std::map<std::string, size_t> rows;
    if (fs::exists(target_dir)) {
        std::set<std::string> unused;
        Fingerprints target_fingerprints;
        for (const auto &entry : fs::directory_iterator(target_dir)) {
            if (entry.path().extension() != ".recipe")
                continue;
            const auto name = entry.path().stem().string();
            const auto keys = Index(entry.path(), &rows[name]);
            for (const auto &key : keys) {
                ValidateKey(target_dir / "blobs", key, binary_version, profile, unused,
                            target_fingerprints);
                if (levels.contains(name))
                    published_keys[name].insert(key);
            }
        }
    }
    for (const auto &[level, keys] : levels) {
        const auto &existing = published_keys[level];
        const size_t additions = std::count_if(
            keys.begin(), keys.end(), [&](const auto &key) { return !existing.contains(key); });
        Require(rows[level] + additions <= 65536, "merged index exceeds parser bound");
        Require(!merge || existing.empty() || additions <= existing.size(),
                "recorded union exceeds twice the existing level size: " + level);
        result.keys += keys.size();
        result.existing_keys += existing.size();
        result.added_keys += additions;
    }
    if (!request.apply)
        return result;
    LevelRecipes writer;
    const auto profile_bytes = std::span{reinterpret_cast<const u8 *>(&profile), sizeof(profile)};
    Require(writer.Configure(target_root, request.feature, request.compatibility,
                             levels.begin()->first, profile_bytes, matches),
            "target store refused: " + writer.Reason());
    for (const auto &[name, input] : inputs) {
        const auto &fingerprint = input.fingerprint;
        auto bytes = Envelope(input.directory / name);
        Require(bytes.size() == fingerprint.first &&
                    XXH3_64bits(bytes.data(), bytes.size()) == fingerprint.second,
                "source changed during seeding");
        if (!fs::exists(target_dir / "blobs" / name)) {
            Require(writer.StoreBlob(name, bytes), "blob copy failed");
            ++result.copied_blobs;
            if (result.copied_blobs % 2048 == 0)
                std::fprintf(stderr, "Recipe seed: copied %zu/%zu blobs\n", result.copied_blobs,
                             inputs.size());
        }
    }
    // Index entries only become visible after every referenced blob is valid.
    size_t published{};
    for (const auto &[level, keys] : levels) {
        LevelRecipes store;
        Require(store.Configure(target_root, request.feature, request.compatibility, level,
                                profile_bytes, matches),
                "target level refused: " + store.Reason());
        for (const auto &key : keys)
            if (!published_keys[level].contains(key))
                Require(store.CommitKey(key), "index publication failed");
        if (++published % 16 == 0)
            std::fprintf(stderr, "Recipe seed: published %zu/%zu levels\n", published,
                         levels.size());
    }
    return result;
}
} // namespace Storage
