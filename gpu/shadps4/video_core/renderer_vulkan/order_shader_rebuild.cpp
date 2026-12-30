// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// "Build shaders": make the level recipe store from the player's own game files and a small
// table of the states the shaders were seen in, so a clean install prepares what a played one
// does. The table holds no program and no SPIR-V; scripts/order1886_build_shaders.py cuts the
// programs out of the game and drives the two modes here:
//
// export  (maintainer) reads a recorded store, retranslates each record from the cut programs
//         until the SPIR-V matches the recording, and writes the translation's inputs.
// build   translates those inputs with today's translator, writes .meta, .spv and .key under
//         their new hashes and reports old to new names for the level lists.
//
// Both resume from state.txt in the work folder, so a run may stop at any time.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "common/serdes.h"
#include "ps4_threads.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/specialization.h"
#include "video_core/cache_storage.h"
#include "video_core/order_cache_versions.h"
#include "video_core/order_level_recipes.h"
#include "video_core/renderer_vulkan/order_shader_meta_fields.h"
#include "video_core/renderer_vulkan/order_shader_variant.h"
#include "video_core/renderer_vulkan/order_warmup_options.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"

namespace Vulkan {

bool LoadShaderMeta(Serialization::Archive& ar, Shader::Info& info, Shader::Info& effective_info,
                    std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                    Shader::StageSpecialization& spec, size_t& perm_idx, u64* variant_hash);
std::vector<u8> EncodeShaderMeta(const Shader::Info& info, const Shader::Info& effective_info,
                                 const Shader::StageSpecialization& spec, u64 perm_hash,
                                 size_t perm_idx);

namespace {
namespace fs = std::filesystem;

constexpr std::string_view RecordsMagic = "ORDSHRC1";
/// Older translator behaviour a record was made with; only used to check an export.
constexpr u8 SunShadows = 1, LaneReads = 2;
constexpr std::array VertexFormats{AmdGpu::NumberFormat::Float, AmdGpu::NumberFormat::Uscaled,
                                   AmdGpu::NumberFormat::Sscaled};

struct Record {
    u64 old_hash{}, program{}, vs_copy{};
    u32 perm_idx{};
    u8 hw{}, sw{}, format{}, flags{};
    std::vector<u8> spec;
    std::vector<u32> flat;
};

std::vector<u8> ReadFile(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{file}, {}};
}

/// The programs cut from the game: u64 hash, u32 size, program followed by its OrbShdr.
struct Programs {
    struct Entry {
        std::vector<u32> words;
        size_t header{};
    };
    std::unordered_map<u64, Entry> entries;

    explicit Programs(const fs::path& path) {
        const auto bytes = ReadFile(path);
        for (size_t at = 0; at + 12 <= bytes.size();) {
            u64 hash{};
            u32 size{};
            std::memcpy(&hash, bytes.data() + at, 8);
            std::memcpy(&size, bytes.data() + at + 8, 4);
            if (size < 28 || size > bytes.size() - at - 12) {
                break;
            }
            auto& entry = entries[hash];
            entry.words.assign(size / 4 + 4, 0);
            std::memcpy(entry.words.data(), bytes.data() + at + 12, size);
            entry.header = size / 4 - 7;
            at += 12 + size;
        }
    }

    std::span<const u32> Find(u64 hash) const {
        const auto it = entries.find(hash);
        if (it == entries.end()) {
            return {};
        }
        const auto* words = it->second.words.data();
        const size_t header = it->second.header;
        // The third header word holds the program length in bytes above the low eight bits.
        return {words, std::min<size_t>((words[header + 2] >> 8) / 4, header)};
    }
};

struct Translation {
    std::optional<Shader::Info> info;
    std::vector<u32> spv;
    bool has_float_attribute{};
};

/// Translates one program as the renderer would have, from recorded state instead of guest memory.
Translation Translate(const Record& record, const Programs& programs,
                      const Shader::StageSpecialization& spec, u32 format, u8 flags,
                      Shader::Pools& pools, const Shader::Profile& profile) {
    Translation result;
    std::vector<u32> flat = record.flat;
    flat.resize(std::max<size_t>(flat.size(), Shader::ShaderParams::NumShaderUserData));
    const auto code = programs.Find(record.program);
    const Shader::ShaderParams params{
        .user_data = std::span<const u32, Shader::ShaderParams::NumShaderUserData>{
            flat.data(), Shader::ShaderParams::NumShaderUserData},
        .code = code,
        .hash = record.program,
    };
    auto& info = result.info.emplace(Shader::HwStage(record.hw), Shader::SwStage(record.sw), params);
    info.replay_flat = &flat;
    info.replay_sun_shadows = flags & SunShadows;
    info.replay_lane_reads = flags & LaneReads;
    Shader::RuntimeInfo runtime = spec.runtime_info;
    if (info.hw_stage == Shader::HwStage::Geometry) {
        runtime.hw.gs.vs_copy = programs.Find(record.vs_copy);
    }
    Shader::Gcn::FetchShaderSnapshot snapshot;
    snapshot.info = &info;
    snapshot.fetch = spec.fetch_shader_data;
    if (snapshot.fetch) {
        size_t index{};
        for (const auto& attribute : snapshot.fetch->attributes) {
            const auto attrib = index < spec.vs_attribs.size() ? spec.vs_attribs[index]
                                                               : Shader::VsAttribSpecialization{};
            ++index;
            auto number = VertexFormats.at(format);
            if (attrib.num_class == AmdGpu::NumberClass::Uint) {
                number = AmdGpu::NumberFormat::Uint;
            } else if (attrib.num_class == AmdGpu::NumberClass::Sint) {
                number = AmdGpu::NumberFormat::Sint;
            } else {
                result.has_float_attribute = true;
            }
            AmdGpu::Buffer buffer{};
            buffer.data_format = 14; // four 32-bit components
            buffer.num_format = u32(number);
            buffer.dst_sel_x = u32(attrib.dst_select.r);
            buffer.dst_sel_y = u32(attrib.dst_select.g);
            buffer.dst_sel_z = u32(attrib.dst_select.b);
            buffer.dst_sel_w = u32(attrib.dst_select.a);
            if (attribute.data_format) {
                buffer.data_format = attribute.data_format;
                buffer.num_format = attribute.num_format;
            }
            snapshot.buffers.push_back(buffer);
        }
    }
    Shader::Gcn::ScopedFetchShaderSnapshot scoped{snapshot};
    auto binding = spec.start;
    const auto ir = Shader::TranslateProgram(code, pools, info, runtime, profile);
    const auto spv = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime, ir, binding);
    result.spv.assign(spv.begin(), spv.end());
    info.RefreshFlatBuf(); // the metadata stores it at the size this translation reads
    info.replay_flat = nullptr;
    info.user_data = {};
    return result;
}

std::vector<u8> PersistentBytes(const Shader::Info& info) {
    Serialization::Archive ar;
    Shader::MetaFields::Persistent(ar, info);
    return ar.TakeOff();
}

/// state.txt of a work folder: "T name" marks an attempt, the other lines its result.
class State {
public:
    explicit State(const fs::path& path) {
        std::ifstream previous{path};
        for (std::string line; std::getline(previous, line);) {
            if (previous.eof()) {
                break; // cut off while written
            }
            const auto space = line.find(' ');
            if (space == std::string::npos) {
                continue;
            }
            const auto rest = line.substr(space + 1);
            const auto name = rest.substr(0, rest.find(' '));
            if (line[0] == 'T') {
                ++attempts[name];
            } else {
                results[name] = rest.size() > name.size() ? rest.substr(name.size() + 1) : "";
                kinds[name] = line[0];
            }
        }
        out.open(path, std::ios::app);
        out << '\n';
    }

    /// Finished, or it stopped the program twice already.
    bool Settled(const std::string& name) const {
        const auto it = attempts.find(name);
        return results.contains(name) || (it != attempts.end() && it->second >= 2);
    }

    void Line(char kind, const std::string& name, const std::string& rest = {}) {
        std::scoped_lock lock{mutex};
        out << kind << ' ' << name << (rest.empty() ? "" : " ") << rest << std::endl;
        if (kind != 'T') {
            results[name] = rest;
            kinds[name] = kind;
        }
    }

    std::unordered_map<std::string, std::string> results;
    std::unordered_map<std::string, char> kinds;

private:
    std::unordered_map<std::string, u32> attempts;
    std::ofstream out;
    std::mutex mutex;
};

/// Runs job(index, pools) on several threads until all are done or the time is up. The calling
/// thread only reports progress. Returns false when it stopped for the time.
bool Parallel(size_t count, std::chrono::steady_clock::time_point deadline,
              const std::function<void(size_t, Shader::Pools&)>& job,
              const std::function<void(u32, u32)>& progress) {
    const u32 workers = WarmupOptions::RebuildWorkers(std::getenv("ORDER1886_REBUILD_THREADS"),
                                                      Ps4Threads::Available());
    std::atomic<size_t> next{};
    std::atomic<u32> done{}, running{workers};
    std::atomic<bool> stopped{};
    std::vector<std::thread> threads;
    for (u32 i = 0; i < workers; ++i) {
        threads.emplace_back([&] {
            Shader::Pools pools;
            for (;;) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    stopped = stopped || next < count;
                    break;
                }
                const size_t index = next.fetch_add(1);
                if (index >= count) {
                    break;
                }
                job(index, pools);
                ++done;
            }
            --running;
        });
    }
    u32 printed{};
    while (running) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        const u32 now = done;
        progress(now, u32(count));
        if (now - printed >= 500) {
            std::printf("Shader build: %u/%zu\n", now, count);
            std::fflush(stdout);
            printed = now;
        }
    }
    for (auto& thread : threads) {
        thread.join();
    }
    return !stopped;
}

void Append(std::ofstream& file, const auto& value) {
    file.write(reinterpret_cast<const char*>(&value), sizeof(value));
}

/// Reads fixed values from a byte buffer; false at its end.
struct Cursor {
    std::span<const u8> bytes;
    bool Raw(void* out, size_t size) {
        if (size > bytes.size()) {
            return false;
        }
        std::memcpy(out, bytes.data(), size);
        bytes = bytes.subspan(size);
        return true;
    }
    template <typename T>
    bool Read(T& value) {
        return Raw(&value, sizeof(value));
    }
};

std::vector<Record> ReadRecords(const fs::path& path) {
    const auto bytes = ReadFile(path);
    Cursor at{bytes};
    std::array<char, 8> magic{};
    u32 meta_version{}, key_version{};
    if (!at.Read(magic) || std::string_view{magic.data(), magic.size()} != RecordsMagic ||
        !at.Read(meta_version) || !at.Read(key_version) ||
        meta_version != NativeCacheSchema::ShaderMeta ||
        key_version != NativeCacheSchema::PipelineKey) {
        throw std::runtime_error{"the shader table was made for another version of the renderer"};
    }
    std::vector<Record> records;
    for (;;) {
        Record r;
        u32 spec_size{}, flat_size{};
        if (!at.Read(r.old_hash)) {
            break;
        }
        if (!at.Read(r.program) || !at.Read(r.vs_copy) || !at.Read(r.perm_idx) || !at.Read(r.hw) ||
            !at.Read(r.sw) || !at.Read(r.format) || !at.Read(r.flags) || !at.Read(spec_size) ||
            spec_size > at.bytes.size() || r.format >= VertexFormats.size()) {
            throw std::runtime_error{"damaged shader table"};
        }
        r.spec.resize(spec_size);
        if (!at.Raw(r.spec.data(), spec_size) || !at.Read(flat_size) ||
            flat_size > at.bytes.size() / 4) {
            throw std::runtime_error{"damaged shader table"};
        }
        r.flat.resize(flat_size);
        at.Raw(r.flat.data(), flat_size * 4ULL);
        records.push_back(std::move(r));
    }
    return records;
}

/// The blobs of a recorded store carry a 24-byte header: magic, size, checksum.
std::vector<u8> ReadRecorded(const fs::path& path) {
    std::vector<u8> bytes;
    if (!Storage::LevelRecipes::ReadEnvelope(path, bytes)) {
        bytes.clear();
    }
    return bytes;
}

void Export(const fs::path& work, const fs::path& blobs, const Shader::Profile& profile,
            std::chrono::steady_clock::time_point deadline,
            const std::function<void(u32, u32)>& progress) {
    const Programs programs{work / "codes.bin"};
    State state{work / "state.txt"};
    std::vector<fs::path> todo;
    for (const auto& entry : fs::directory_iterator{blobs}) {
        if (entry.path().extension() == ".meta" && !state.Settled(entry.path().stem().string())) {
            todo.push_back(entry.path());
        }
    }
    const auto records_path = work / "records.bin";
    const bool fresh = !fs::exists(records_path) || !fs::file_size(records_path);
    std::ofstream records{records_path, std::ios::binary | std::ios::app};
    if (fresh) {
        records.write(RecordsMagic.data(), RecordsMagic.size());
        Append(records, NativeCacheSchema::ShaderMeta);
        Append(records, NativeCacheSchema::PipelineKey);
    }
    std::mutex records_mutex;
    const auto one = [&](size_t index, Shader::Pools& pools) {
        const auto& path = todo[index];
        const auto name = path.stem().string();
        state.Line('T', name);
        try {
            Serialization::Archive ar{ReadRecorded(path)};
            Shader::Info recorded, effective;
            std::optional<Shader::Gcn::FetchShaderData> fetch;
            Shader::StageSpecialization spec{};
            spec.info = &recorded;
            Record record;
            size_t ordinal{};
            if (!LoadShaderMeta(ar, recorded, effective, fetch, spec, ordinal, &record.old_hash)) {
                return state.Line('R', name, "record-refused");
            }
            if (recorded.sw_stage == Shader::SwStage::TessellationControl ||
                recorded.sw_stage == Shader::SwStage::TessellationEval) {
                return state.Line('R', name, "tessellation");
            }
            record.program = recorded.pgm_hash;
            record.hw = u8(recorded.hw_stage);
            record.sw = u8(recorded.sw_stage);
            record.perm_idx = u32(ordinal);
            if (recorded.hw_stage == Shader::HwStage::Geometry) {
                record.vs_copy = spec.runtime_info.hw.gs.vs_copy_hash;
            }
            record.flat.assign(recorded.flattened_ud_buf.begin(), recorded.flattened_ud_buf.end());
            Serialization::Archive spec_ar;
            spec.Serialize(spec_ar);
            record.spec = spec_ar.TakeOff();
            if (programs.Find(record.program).empty() ||
                (record.vs_copy && programs.Find(record.vs_copy).empty())) {
                return state.Line('R', name, "program-missing");
            }
            const auto spv = ReadRecorded(fs::path{path}.replace_extension(".spv"));
            std::vector<u32> expected(spv.size() / 4);
            std::memcpy(expected.data(), spv.data(), expected.size() * 4);

            // What an older translator did shows in the record itself.
            if (std::ranges::find(expected, 0x3b810204U) != expected.end()) { // 1/254
                record.flags |= SunShadows;
            }
            for (size_t at = 5; at < expected.size() && (expected[at] >> 16);
                 at += expected[at] >> 16) {
                const u32 op = expected[at] & 0xffff; // OpGroupNonUniformBroadcast(First)
                if (op == 337 || op == 338) {
                    record.flags |= LaneReads;
                }
            }
            // Vertex number formats are not all recorded, so try the float-class candidates.
            for (u32 format = 0; format < VertexFormats.size(); ++format) {
                const auto made =
                    Translate(record, programs, spec, format, record.flags, pools, profile);
                if (made.spv == expected) {
                    record.format = u8(format);
                    // Whether the base info differs from this variant's, and ours from theirs.
                    const std::string notes =
                        std::string{PersistentBytes(recorded) != PersistentBytes(effective)
                                        ? " base-differs"
                                        : ""} +
                        (PersistentBytes(*made.info) != PersistentBytes(effective) ? " info-differs"
                                                                                   : "");
                    {
                        std::scoped_lock lock{records_mutex};
                        Append(records, record.old_hash);
                        Append(records, record.program);
                        Append(records, record.vs_copy);
                        Append(records, record.perm_idx);
                        Append(records, record.hw);
                        Append(records, record.sw);
                        Append(records, record.format);
                        Append(records, record.flags);
                        Append(records, u32(record.spec.size()));
                        records.write(reinterpret_cast<const char*>(record.spec.data()),
                                      record.spec.size());
                        Append(records, u32(record.flat.size()));
                        records.write(reinterpret_cast<const char*>(record.flat.data()),
                                      record.flat.size() * 4);
                        records.flush();
                    }
                    return state.Line('R', name, "identical" + notes);
                }
                if (!made.has_float_attribute) {
                    break;
                }
            }
            state.Line('R', name, "different");
        } catch (const std::exception& error) {
            state.Line('R', name, std::string{"error "} + error.what());
        }
    };
    if (Parallel(todo.size(), deadline, one, progress)) {
        state.Line('E', "done");
    }
}

/// New names of the pipeline keys, after their stages' new hashes.
void BuildKeys(const fs::path& work, const std::vector<Record>& records, State& state,
               Storage::LevelRecipes& store) {
    std::unordered_map<u64, u64> renamed;
    for (const auto& record : records) {
        const auto name = fmt::format("{:#018x}", record.old_hash);
        if (const auto it = state.results.find(name);
            it != state.results.end() && state.kinds[name] == 'S') {
            renamed.emplace(record.old_hash, std::stoull(it->second, nullptr, 16));
        }
    }
    const auto bytes = ReadFile(work / "keys.bin");
    Cursor at{bytes};
    std::array<char, 24> label{};
    u32 size{};
    while (at.Read(label) && at.Read(size) && size <= at.bytes.size()) {
        const std::string name{label.data(), label.size()};
        std::vector<u8> payload(at.bytes.begin(), at.bytes.begin() + size);
        at.bytes = at.bytes.subspan(size);
        if (state.results.contains(name)) {
            continue;
        }
        u32 version{}, compute{};
        Cursor key_at{payload};
        if (!key_at.Read(version) || !key_at.Read(compute) ||
            version != NativeCacheSchema::PipelineKey || compute > 1) {
            state.Line('Y', name, "damaged");
            continue;
        }
        std::string new_name;
        if (compute) {
            u64 value{};
            if (!key_at.Read(value) || !renamed.contains(value)) {
                state.Line('Y', name, "shader-not-built");
                continue;
            }
            value = renamed.at(value);
            std::memcpy(payload.data() + 8, &value, sizeof(value));
            new_name = fmt::format("c_{:#018x}.key", value);
        } else {
            GraphicsPipelineKey key;
            if (!key_at.Raw(static_cast<void*>(&key), sizeof(key))) {
                state.Line('Y', name, "damaged");
                continue;
            }
            bool complete = true;
            for (auto& stage : key.stage_hashes) {
                if (!stage) {
                    continue;
                }
                const auto it = renamed.find(stage);
                complete = complete && it != renamed.end();
                if (it != renamed.end()) {
                    stage = it->second;
                }
            }
            if (!complete) {
                state.Line('Y', name, "shader-not-built");
                continue;
            }
            std::memcpy(payload.data() + 8, &key, sizeof(key));
            new_name = fmt::format("g_{:#018x}.key", std::hash<GraphicsPipelineKey>{}(key));
        }
        if (!store.StoreBlob(new_name, payload)) {
            throw std::runtime_error{"cannot write " + new_name};
        }
        state.Line('K', name, new_name);
    }
}

void Build(const fs::path& work, const Shader::Profile& profile,
           std::chrono::steady_clock::time_point deadline,
           const std::function<void(u32, u32)>& progress) {
    Storage::LevelRecipes store;
    const auto directory = Storage::DataBase::Instance().OpenRecipeStore(store);
    if (directory.empty()) {
        throw std::runtime_error{"cannot open the shader store: " + store.Reason()};
    }
    const Programs programs{work / "codes.bin"};
    const auto records = ReadRecords(work / "records.bin");
    State state{work / "state.txt"};
    const auto folder = directory.u8string();
    state.Line('D', "store", std::string{folder.begin(), folder.end()});

    std::vector<const Record*> todo;
    for (const auto& record : records) {
        if (!state.Settled(fmt::format("{:#018x}", record.old_hash))) {
            todo.push_back(&record);
        }
    }
    std::printf("Shader build: %zu of %zu shaders to do\n", todo.size(), records.size());
    const auto one = [&](size_t index, Shader::Pools& pools) {
        const auto& record = *todo[index];
        const auto name = fmt::format("{:#018x}", record.old_hash);
        state.Line('T', name);
        try {
            Serialization::Archive ar{std::vector<u8>(record.spec)};
            Shader::StageSpecialization spec{};
            spec.Deserialize(ar);
            if (programs.Find(record.program).empty() ||
                (record.vs_copy && programs.Find(record.vs_copy).empty())) {
                return state.Line('X', name, "program-missing");
            }
            const auto made = Translate(record, programs, spec, record.format, 0, pools, profile);
            const auto& info = *made.info;
            if (info.translation_failed || made.spv.empty()) {
                return state.Line('X', name, "translation-failed");
            }
            const u64 hash = ShaderVariant::Identity(spec, record.program, made.spv);
            const auto stem = fmt::format("{:#018x}", hash);
            const auto meta = EncodeShaderMeta(info, info, spec, hash, record.perm_idx);
            const std::span<const u8> spv{reinterpret_cast<const u8*>(made.spv.data()),
                                          made.spv.size() * 4};
            if (!store.StoreBlob(stem + ".spv", spv) || !store.StoreBlob(stem + ".meta", meta)) {
                return state.Line('X', name, "write-failed");
            }
            // A record from today's translator must keep its hash.
            const std::string note = hash == record.old_hash ? " same"
                                     : record.flags           ? " updated"
                                                              : " unexpected";
            state.Line('S', name, stem + note);
        } catch (const std::exception& error) {
            state.Line('X', name, std::string{"error "} + error.what());
        }
    };
    // The screen counts every shader, also those an earlier, stopped run already built.
    const u32 total = u32(records.size()), before = u32(records.size() - todo.size());
    if (!Parallel(todo.size(), deadline, one,
                  [&](u32 done, u32) { progress(before + done, total); })) {
        return;
    }
    BuildKeys(work, records, state, store);
    state.Line('E', "done");
}
} // namespace

void PipelineCache::RebuildShaders(const char* work, const char* export_blobs,
                                   const std::function<void(u32, u32)>& progress) {
    const auto utf8 = [](const char* text) {
        return fs::path{reinterpret_cast<const char8_t*>(text)};
    };
    const char* limit = std::getenv("ORDER1886_REBUILD_SECONDS");
    const int seconds = limit ? std::atoi(limit) : 0;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds{seconds > 0 ? seconds : 24 * 3600};
    try {
        // Opens the database and selects the folders a later preparation reads.
        CheckCacheProfile();
        if (export_blobs) {
            Export(utf8(work), utf8(export_blobs), profile, deadline, progress);
        } else {
            Build(utf8(work), profile, deadline, progress);
        }
    } catch (const std::exception& error) {
        std::printf("Shader build: stopped: %s\n", error.what());
    }
    std::fflush(stdout);
}

} // namespace Vulkan
