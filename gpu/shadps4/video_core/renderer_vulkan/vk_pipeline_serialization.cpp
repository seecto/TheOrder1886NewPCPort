// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <fstream>
#include <map>
#ifdef _WIN32
#include <windows.h>
#endif
#include "common/serdes.h"
#include "common/scope_exit.h"
#include "video_core/renderer_vulkan/order_vertex_inputs.h"
#include "video_core/renderer_vulkan/vk_order_scene.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "common/thread.h"
#include "ps4_overlay.h"
#include "ps4_threads.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/order_geometry_capture.h"
#include "video_core/cache_storage.h"
#include "video_core/order_level_identity.h"
#include "video_core/order_level_recipes.h"
#include "video_core/order_pipeline_store.h"
#include "video_core/renderer_vulkan/order_recipe_background.h"
#include "video_core/renderer_vulkan/vk_amd_paths.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_order_light_dump.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/vk_warmup_inbox.h"
#include "video_core/renderer_vulkan/order_compile_diagnostics.h"
#include "video_core/renderer_vulkan/order_shader_variant.h"
#include "video_core/renderer_vulkan/order_warmup_options.h"
#include "video_core/order_cache_versions.h"
#include "video_core/renderer_vulkan/order_shader_meta_fields.h"

namespace Serialization {
/* You should increment versions below once corresponding serialization scheme is changed. */
static constexpr u32 ShaderBinaryVersion = Vulkan::NativeCacheSchema::ShaderBinary;
static constexpr u32 ShaderMetaVersion = Vulkan::NativeCacheSchema::ShaderMeta;
static constexpr u32 PipelineKeyVersion = Vulkan::NativeCacheSchema::PipelineKey;
} // namespace Serialization

namespace Vulkan {

extern std::atomic<u64> g_ps4_pipeline_driver_ns;

namespace {
// Shader extension selection changes emitted SPIR-V.
u32 CurrentShaderBinaryVersion() {
    return Serialization::ShaderBinaryVersion +
           (AmdPathsOff::Current().shaderext ? 32u : 0u);
}
} // namespace

namespace PipelineBinaryCache {
bool ValidKey(const Key& key) {
    return !key.empty() && key.size() <= VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR;
}
std::vector<u8> Encode(const Key& global, const Key& pipeline, u64 graphics_hash,
                       const std::vector<Binary>& binaries) {
    if (!ValidKey(global) || !ValidKey(pipeline) || binaries.empty() ||
        binaries.size() > MaxBinaries) {
        return {};
    }
    std::vector<u8> bytes;
    const auto append = [&](const auto& value) {
        const auto* p = reinterpret_cast<const u8*>(&value);
        bytes.insert(bytes.end(), p, p + sizeof(value));
    };
    const auto blob = [&](const auto& data) {
        append(u32(data.size()));
        bytes.insert(bytes.end(), data.begin(), data.end());
    };
    append(u32{0x31425047}); // GPB1, little-endian Windows/Linux cache format.
    append(u32{1});
    append(graphics_hash);
    blob(global);
    blob(pipeline);
    append(u32(binaries.size()));
    for (const auto& binary : binaries) {
        if (!ValidKey(binary.key) || binary.data.empty() || binary.data.size() > MaxFileSize ||
            bytes.size() + binary.key.size() + binary.data.size() + 16 > MaxFileSize) {
            return {};
        }
        blob(binary.key);
        blob(binary.data);
    }
    append(u64{XXH3_64bits(bytes.data(), bytes.size())});
    return bytes;
}
std::optional<std::vector<Binary>> Decode(std::span<const u8> bytes, const Key& global,
                                          const Key& pipeline, u64 graphics_hash) {
    if (bytes.size() < 8 || bytes.size() > MaxFileSize || !ValidKey(global) ||
        !ValidKey(pipeline)) {
        return std::nullopt;
    }
    u64 checksum;
    std::memcpy(&checksum, bytes.data() + bytes.size() - 8, 8);
    bytes = bytes.first(bytes.size() - 8);
    if (checksum != XXH3_64bits(bytes.data(), bytes.size())) {
        return std::nullopt;
    }
    size_t offset = 0;
    const auto read = [&](auto& value) {
        if (sizeof(value) > bytes.size() - offset) {
            return false;
        }
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        offset += sizeof(value);
        return true;
    };
    const auto blob = [&](auto& data, size_t limit) {
        u32 size;
        if (!read(size) || !size || size > limit || size > bytes.size() - offset) {
            return false;
        }
        data.assign(bytes.begin() + offset, bytes.begin() + offset + size);
        offset += size;
        return true;
    };
    u32 magic, version, count;
    u64 stored_hash;
    Key stored_global, stored_pipeline;
    if (!read(magic) || magic != 0x31425047 || !read(version) || version != 1 ||
        !read(stored_hash) || stored_hash != graphics_hash || !blob(stored_global, 32) ||
        stored_global != global || !blob(stored_pipeline, 32) || stored_pipeline != pipeline ||
        !read(count) || !count || count > MaxBinaries) {
        return std::nullopt;
    }
    std::vector<Binary> binaries(count);
    for (auto& binary : binaries) {
        if (!blob(binary.key, 32) || !blob(binary.data, MaxFileSize)) {
            return std::nullopt;
        }
    }
    return offset == bytes.size() ? std::optional{std::move(binaries)} : std::nullopt;
}
bool Save(const std::filesystem::path& file, std::span<const u8> bytes) {
    if (bytes.empty() || bytes.size() > MaxFileSize) {
        return false;
    }
    std::error_code error;
    std::filesystem::create_directories(file.parent_path(), error);
    if (error) {
        return false;
    }
    // Unique siblings avoid concurrent writers truncating one another's temporary data.
    static std::atomic<u64> sequence{0};
    auto temp = file;
    temp += "." + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
            "." + std::to_string(sequence++) + ".tmp";
    bool written = false;
    {
        std::ofstream stream(temp, std::ios::binary | std::ios::trunc);
        if (stream) {
            stream.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            stream.flush();
            written = bool(stream);
            stream.close();
            written = written && !stream.fail();
        }
    }
    bool renamed = false;
    if (written) {
#ifdef _WIN32
        renamed = MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
        std::filesystem::rename(temp, file, error);
        renamed = !error;
#endif
    }
    if (!renamed) {
        std::filesystem::remove(temp, error);
    }
    return renamed;
}
std::optional<std::vector<Binary>> Load(const std::filesystem::path& file, const Key& global,
                                        const Key& pipeline, u64 graphics_hash) {
    std::ifstream stream(file, std::ios::binary | std::ios::ate);
    if (!stream) {
        return std::nullopt;
    }
    const auto size = stream.tellg();
    if (size <= 0 || size > std::streamoff(MaxFileSize)) {
        return std::nullopt;
    }
    std::vector<u8> bytes(static_cast<size_t>(size));
    stream.seekg(0);
    if (!stream.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) {
        return std::nullopt;
    }
    return Decode(bytes, global, pipeline, graphics_hash);
}
} // namespace PipelineBinaryCache

namespace {
std::atomic<u64> binary_hits{}, binary_misses{}, binary_rejected{}, binary_saved{}, binary_errors{};
std::atomic<u64> binary_restore_ns{}, binary_compile_ns{};
std::atomic<u64> binary_restore_calls{}, binary_compile_calls{};
std::atomic<u64> binary_key_ns{}, binary_load_ns{}, binary_handles_ns{};
u64 ElapsedNs(std::chrono::steady_clock::time_point started) {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now() - started).count());
}
PipelineBinaryCache::Key BinaryKey(const vk::PipelineBinaryKeyKHR& key) {
    if (!key.keySize || key.keySize > VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR) {
        return {};
    }
    return {key.key.begin(), key.key.begin() + key.keySize};
}

std::optional<std::vector<PipelineBinaryCache::Binary>> LoadLegacyBinary(
    const std::filesystem::path& directory, const std::string& name,
    const PipelineBinaryCache::Key& global, const PipelineBinaryCache::Key& pipeline) {
    using Index = std::unordered_multimap<std::string, std::pair<std::filesystem::path, u64>>;
    static std::mutex mutex;
    static std::map<std::filesystem::path, Index> indexes;
    std::vector<std::pair<std::filesystem::path, u64>> candidates;
    {
        std::scoped_lock lock{mutex};
        auto [it, inserted] = indexes.try_emplace(directory);
        if (inserted) {
            std::error_code error;
            for (std::filesystem::directory_iterator files(directory, error), end;
                 !error && files != end; files.increment(error)) {
                const auto stem = files->path().stem().string();
                if (files->path().extension() != ".bin" || stem.size() < 18 || stem[16] != '_') {
                    continue;
                }
                try {
                    size_t used = 0;
                    const auto hash = std::stoull(stem.substr(0, 16), &used, 16);
                    if (used == 16) {
                        it->second.emplace(stem.substr(17), std::pair{files->path(), hash});
                    }
                } catch (const std::exception&) {
                }
            }
        }
        const auto [first, last] = it->second.equal_range(name);
        for (auto entry = first; entry != last; ++entry) {
            candidates.push_back(entry->second);
        }
    }
    for (const auto& [file, hash] : candidates) {
        if (auto binaries = PipelineBinaryCache::Load(file, global, pipeline, hash)) {
            return binaries;
        }
    }
    return std::nullopt;
}
} // namespace

void ReportPipelineBinaryCache() {
    const auto hits = binary_hits.load();
    const auto misses = binary_misses.load();
    std::printf("Pipeline binary cache: %llu hits, %llu compiled, %llu rejected, %llu saved, "
                "%llu cache errors (restore %.3f ms, compile %.3f ms each)\n",
                static_cast<unsigned long long>(hits), static_cast<unsigned long long>(misses),
                static_cast<unsigned long long>(binary_rejected.load()),
                static_cast<unsigned long long>(binary_saved.load()),
                static_cast<unsigned long long>(binary_errors.load()),
                binary_restore_ns.load() / 1e6 / std::max(u64{1}, binary_restore_calls.load()),
                binary_compile_ns.load() / 1e6 / std::max(u64{1}, binary_compile_calls.load()));
}

// Shared graphics/compute binary path adapted from theorder1886-port 6108e95.
namespace {
template <typename PipelineCreateInfo, typename KeyType, typename Creator>
vk::ResultValue<vk::UniquePipeline> CreateCachedPipelineImpl(
    vk::Device device, vk::PipelineCache cache, const PipelineCreateInfo& info,
    const KeyType& key, const vk::PipelineBinaryKeyKHR& global_key,
    const std::filesystem::path& directory, Creator&& creator) {
    using namespace PipelineBinaryCache;
    CompileDiagnostics::Event event{"pipeline",
        std::is_same_v<KeyType, ComputePipelineKey> ? "compute" : "graphics",
        std::hash<KeyType>{}(key), "not_prepared"};
    const auto& dispatch = VULKAN_HPP_DEFAULT_DISPATCHER;
    const bool enabled = global_key.keySize && EmulatorSettings.IsPipelineCacheEnabled();
    const auto create = [&](vk::PipelineCache used_cache, const auto& used_info, bool restored) {
        const auto started = std::chrono::steady_clock::now();
        auto result = creator(used_cache, used_info);
        const auto ns = u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count());
        g_ps4_pipeline_driver_ns += ns;
        CompileDiagnostics::RecordDriver(ns);
        if (enabled) {
            (restored ? binary_restore_ns : binary_compile_ns) += ns;
            ++(restored ? binary_restore_calls : binary_compile_calls);
        }
        return result;
    };
    if (!enabled) {
        return create(cache, info, false);
    }
    SCOPE_EXIT {
        const auto count = binary_hits.load() + binary_misses.load();
        if (count && count % 256 == 0) {
            ReportPipelineBinaryCache();
        }
    };
    const auto global = BinaryKey(global_key);
    vk::PipelineCreateFlags2CreateInfoKHR flags{
        .pNext = info.pNext,
        .flags = vk::PipelineCreateFlags2{static_cast<VkPipelineCreateFlags>(info.flags)} |
                 vk::PipelineCreateFlagBits2::eCaptureDataKHR,
    };
    auto captured_info = info;
    captured_info.pNext = &flags;
    vk::PipelineCreateInfoKHR key_info{.pNext = &captured_info};
    vk::PipelineBinaryKeyKHR pipeline_key;
    const auto key_started = std::chrono::steady_clock::now();
    const auto key_result = device.getPipelineKeyKHR(&key_info, &pipeline_key);
    binary_key_ns += ElapsedNs(key_started);
    if (key_result != vk::Result::eSuccess ||
        !ValidKey(global) || !ValidKey(BinaryKey(pipeline_key))) {
        ++binary_errors;
        ++binary_misses;
        return create(cache, info, false);
    }
    const auto pipeline_id = BinaryKey(pipeline_key);
    std::string name;
    for (const auto byte : pipeline_id) {
        name += fmt::format("{:02x}", byte);
    }
    // The driver key identifies the pipeline independently of emulator draw-state keys.
    const auto file = directory / (name + ".bin");
    std::vector<VkPipelineBinaryKHR> handles;
    const auto destroy = [&] {
        for (auto handle : handles) {
            if (handle) {
                dispatch.vkDestroyPipelineBinaryKHR(device, handle, nullptr);
            }
        }
        handles.clear();
    };
    SCOPE_EXIT { destroy(); };
    try {
        const auto load_started = std::chrono::steady_clock::now();
        auto binaries = Load(file, global, pipeline_id, 0);
        if (!binaries) {
            binaries = LoadLegacyBinary(directory, name, global, pipeline_id);
            if (binaries) {
                Save(file, Encode(global, pipeline_id, 0, *binaries));
            }
        }
        binary_load_ns += ElapsedNs(load_started);
        if (binaries) {
            std::vector<VkPipelineBinaryKeyKHR> keys(binaries->size());
            std::vector<VkPipelineBinaryDataKHR> data(binaries->size());
            for (size_t i = 0; i < binaries->size(); ++i) {
                keys[i].sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR;
                keys[i].keySize = u32((*binaries)[i].key.size());
                std::ranges::copy((*binaries)[i].key, keys[i].key);
                data[i] = {(*binaries)[i].data.size(), (*binaries)[i].data.data()};
            }
            VkPipelineBinaryKeysAndDataKHR stored{u32(keys.size()), keys.data(), data.data()};
            VkPipelineBinaryCreateInfoKHR binary_info{
                VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR};
            binary_info.pKeysAndDataInfo = &stored;
            handles.resize(keys.size());
            VkPipelineBinaryHandlesInfoKHR output{
                VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR};
            output.pipelineBinaryCount = u32(handles.size());
            output.pPipelineBinaries = handles.data();
            const auto handles_started = std::chrono::steady_clock::now();
            const auto handles_result =
                dispatch.vkCreatePipelineBinariesKHR(device, &binary_info, nullptr, &output);
            binary_handles_ns += ElapsedNs(handles_started);
            if (handles_result == VK_SUCCESS) {
                VkPipelineBinaryInfoKHR restored{VK_STRUCTURE_TYPE_PIPELINE_BINARY_INFO_KHR};
                restored.pNext = &flags;
                restored.binaryCount = u32(handles.size());
                restored.pPipelineBinaries = handles.data();
                // CAPTURE_DATA is only for compilation, never for binary-backed creation.
                flags.flags =
                    vk::PipelineCreateFlags2{static_cast<VkPipelineCreateFlags>(info.flags)};
                auto restored_info = info;
                restored_info.pNext = &restored;
                auto result = create(nullptr, restored_info, true);
                if (result.result == vk::Result::eSuccess) {
                    ++binary_hits;
                    return result;
                }
            }
            ++binary_rejected;
            destroy();
        }
    } catch (const std::exception&) {
        ++binary_errors;
        destroy();
    }
    ++binary_misses;
    flags.flags = vk::PipelineCreateFlags2{static_cast<VkPipelineCreateFlags>(info.flags)} |
                  vk::PipelineCreateFlagBits2::eCaptureDataKHR;
    auto result = create(nullptr, captured_info, false);
    if (result.result != vk::Result::eSuccess) {
        ++binary_errors;
        return create(cache, info, false);
    }
    VkReleaseCapturedPipelineDataInfoKHR release{
        VK_STRUCTURE_TYPE_RELEASE_CAPTURED_PIPELINE_DATA_INFO_KHR};
    release.pipeline = *result.value;
    SCOPE_EXIT {
        if (dispatch.vkReleaseCapturedPipelineDataKHR(device, &release, nullptr) != VK_SUCCESS) {
            ++binary_errors;
        }
    };
    try {
        VkPipelineBinaryCreateInfoKHR binary_info{
            VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR};
        binary_info.pipeline = *result.value;
        VkPipelineBinaryHandlesInfoKHR output{VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR};
        if (dispatch.vkCreatePipelineBinariesKHR(device, &binary_info, nullptr, &output) !=
                VK_SUCCESS ||
            !output.pipelineBinaryCount || output.pipelineBinaryCount > MaxBinaries) {
            ++binary_errors;
            return result;
        }
        handles.resize(output.pipelineBinaryCount);
        output.pPipelineBinaries = handles.data();
        if (dispatch.vkCreatePipelineBinariesKHR(device, &binary_info, nullptr, &output) !=
            VK_SUCCESS) {
            ++binary_errors;
            return result;
        }
        std::vector<Binary> binaries;
        size_t total_size = 0;
        for (const auto handle : handles) {
            VkPipelineBinaryDataInfoKHR data_info{VK_STRUCTURE_TYPE_PIPELINE_BINARY_DATA_INFO_KHR};
            data_info.pipelineBinary = handle;
            vk::PipelineBinaryKeyKHR binary_key;
            size_t size = 0;
            auto* raw_key = reinterpret_cast<VkPipelineBinaryKeyKHR*>(&binary_key);
            if (dispatch.vkGetPipelineBinaryDataKHR(device, &data_info, raw_key, &size, nullptr) !=
                    VK_SUCCESS ||
                !size || size > MaxFileSize || total_size + size > MaxFileSize ||
                !ValidKey(BinaryKey(binary_key))) {
                ++binary_errors;
                return result;
            }
            total_size += size;
            Binary binary{BinaryKey(binary_key), std::vector<u8>(size)};
            if (dispatch.vkGetPipelineBinaryDataKHR(device, &data_info, raw_key, &size,
                                                    binary.data.data()) != VK_SUCCESS ||
                size > binary.data.size()) {
                ++binary_errors;
                return result;
            }
            binary.key = BinaryKey(binary_key);
            binary.data.resize(size);
            binaries.push_back(std::move(binary));
        }
        const auto encoded = Encode(global, pipeline_id, 0, binaries);
        if (Save(file, encoded)) {
            ++binary_saved;
        } else {
            ++binary_errors;
        }
    } catch (const std::exception&) {
        ++binary_errors;
    }
    return result;
}

} // namespace

vk::ResultValue<vk::UniquePipeline> CreateCachedGraphicsPipeline(
    vk::Device device, vk::PipelineCache cache, const vk::GraphicsPipelineCreateInfo& info,
    const GraphicsPipelineKey& key, const vk::PipelineBinaryKeyKHR& global_key,
    const std::filesystem::path& directory) {
    return CreateCachedPipelineImpl(device, cache, info, key, global_key, directory,
        [&](vk::PipelineCache c, const vk::GraphicsPipelineCreateInfo& i) {
            return device.createGraphicsPipelineUnique(c, i);
        });
}

vk::ResultValue<vk::UniquePipeline> CreateCachedComputePipeline(
    vk::Device device, vk::PipelineCache cache, const vk::ComputePipelineCreateInfo& info,
    const ComputePipelineKey& key, const vk::PipelineBinaryKeyKHR& global_key,
    const std::filesystem::path& directory) {
    return CreateCachedPipelineImpl(device, cache, info, key, global_key, directory,
        [&](vk::PipelineCache c, const vk::ComputePipelineCreateInfo& i) {
            return device.createComputePipelineUnique(c, i);
        });
}

// ORDER1886_PARALLEL_WARMUP=1. The cache store is still read and the shader modules created in
// order on the calling thread (program_cache and its permutation checks are not thread-safe);
// only the pipeline objects, the slow part, are built here. The runtime compiler builds
// pipelines on worker threads the same way (vk_pipeline_cache.cpp).
struct PipelineCache::WarmupPool {
    explicit WarmupPool(u32 count, bool low_priority = false, vk::Device device = {}) {
        if (device) {
            for (u32 i = 0; i < count; ++i) {
                auto [result, cache] = device.createPipelineCacheUnique({});
                ASSERT_MSG(result == vk::Result::eSuccess, "Cannot create warm-up pipeline cache");
                caches.push_back(std::move(cache));
            }
        }
        for (u32 i = 0; i < count; ++i) {
            threads.emplace_back([this, low_priority, i] {
                worker_index = i;
                if (low_priority) {
                    Common::SetCurrentThreadName("PS4:ShaderWarmup");
                    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
                }
                Run();
            });
        }
    }
    ~WarmupPool() {
        {
            std::scoped_lock lock{mutex};
            jobs.clear(); // only the running ones finish
            closing = true;
        }
        cv.notify_all();
        for (auto& thread : threads) {
            thread.join();
        }
    }
    void Push(std::function<bool()> job, bool legacy_draw = false) {
        {
            std::unique_lock lock{mutex};
            const auto room = [&] { return jobs.size() < threads.size() * 2 || closing; };
            if (legacy_draw) {
                OrderStalls::MeasureWait<OrderStalls::LegacyQueue>([&](bool& pending) {
                    pending = !room();
                    idle.wait(lock, room);
                });
            } else {
                idle.wait(lock, room);
            }
            if (closing) return;
            jobs.push_back(std::move(job));
        }
        cv.notify_one();
    }
    // GPU-thread admission must never wait for a free worker queue slot.
    bool HasRoom() {
        std::scoped_lock lock{mutex};
        return !closing && jobs.size() < threads.size() * 2;
    }
    bool TryPush(std::function<bool()> job) {
        {
            std::scoped_lock lock{mutex};
            if (closing || !RecipeBackground::TryAppend(jobs, std::move(job), threads.size() * 2))
                return false;
        }
        cv.notify_one();
        return true;
    }
    /// Waits for every job; `tick` runs on this thread meanwhile (the loading screen).
    void Wait(const std::function<void()>& tick) {
        std::unique_lock lock{mutex};
        while (!jobs.empty() || running) {
            idle.wait_for(lock, std::chrono::milliseconds(50));
            lock.unlock();
            tick();
            lock.lock();
        }
    }
    /// Drops the queued jobs and waits for the running ones; the threads stay parked.
    void Drain() {
        std::unique_lock lock{mutex};
        jobs.clear();
        idle.wait(lock, [this] { return running == 0; });
    }
    bool Idle() {
        std::scoped_lock lock{mutex};
        return jobs.empty() && !running;
    }
    static u32 Threads() {
        return WarmupOptions::ThreadCount(std::getenv("ORDER1886_WARMUP_THREADS"),
                                           Ps4Threads::Available());
    }
    vk::PipelineCache Cache(vk::PipelineCache fallback) const {
        return caches.empty() ? fallback : *caches[worker_index];
    }
    void Merge(vk::Device device, vk::PipelineCache destination) {
        std::vector<vk::PipelineCache> source;
        for (const auto& cache : caches) source.push_back(*cache);
        if (!source.empty()) {
            const auto result = device.mergePipelineCaches(destination, source);
            if (result != vk::Result::eSuccess)
                LOG_WARNING(Render, "Warm-up driver cache merge failed: {}", vk::to_string(result));
        }
    }

    std::atomic<u32> built{0};
    std::atomic<u32> failed{0};

private:
    void Run() {
        std::unique_lock lock{mutex};
        while (true) {
            cv.wait(lock, [this] { return closing || !jobs.empty(); });
            if (jobs.empty()) {
                return;
            }
            auto job = std::move(jobs.front());
            jobs.pop_front();
            ++running;
            lock.unlock();
            bool ok = false;
            try {
                ok = job();
            } catch (const std::exception& e) {
                LOG_ERROR(Render_Vulkan, "ps4: warm-up pipeline failed: {}", e.what());
            } catch (...) {
                LOG_ERROR(Render_Vulkan, "ps4: warm-up pipeline failed");
            }
            (ok ? built : failed).fetch_add(1, std::memory_order_relaxed);
            lock.lock();
            --running;
            idle.notify_all();
        }
    }

    static inline thread_local u32 worker_index{};
    std::vector<vk::UniquePipelineCache> caches;
    std::mutex mutex;
    std::condition_variable cv, idle;
    std::deque<std::function<bool()>> jobs;
    std::vector<std::thread> threads;
    u32 running = 0;
    bool closing = false;
};

void NoteLevelPipeline(const GraphicsPipelineKey& key) {
    auto& db = Storage::DataBase::Instance();
    if (db.IsRecordingLevelRecipes())
        db.RecordLevelPipeline(fmt::format("g_{:#018x}.key", std::hash<GraphicsPipelineKey>{}(key)),
                               key.stage_hashes);
}

void NoteLevelPipeline(const ComputePipelineKey& key) {
    auto& db = Storage::DataBase::Instance();
    if (db.IsRecordingLevelRecipes())
        db.RecordLevelPipeline(fmt::format("c_{:#018x}.key", key.value), std::span{&key.value, 1});
}

void RegisterPipelineData(const ComputePipelineKey& key,
                          ComputePipeline::SerializationSupport& sdata) {
    CompileDiagnostics::live_keys.Publish('c', key.value);
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{1}); // compute

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("c_{:#018x}", key.value), ar.TakeOff());
    NoteLevelPipeline(key);
}

void RegisterPipelineData(const GraphicsPipelineKey& key, u64 hash,
                          GraphicsPipeline::SerializationSupport& sdata) {
    CompileDiagnostics::live_keys.Publish('g', hash);
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Serialization::Archive ar{};
    Serialization::Writer pldata{ar};

    pldata.Write(Serialization::PipelineKeyVersion);
    pldata.Write(u32{0}); // graphics

    key.Serialize(ar);
    sdata.Serialize(ar);

    Storage::DataBase::Instance().Save(Storage::BlobType::PipelineKey,
                                       fmt::format("g_{:#018x}", hash), ar.TakeOff());
    NoteLevelPipeline(key);
}

std::vector<u8> EncodeShaderMeta(const Shader::Info& info, const Shader::Info& effective_info,
                                 const Shader::StageSpecialization& spec, u64 perm_hash, size_t perm_idx) {
    Serialization::Archive ar;
    Serialization::Writer meta{ar};

    meta.Write(Serialization::ShaderMetaVersion);
    meta.Write(CurrentShaderBinaryVersion());

    meta.Write(perm_hash);
    meta.Write(perm_idx);

    spec.Serialize(ar);
    info.Serialize(ar);
    effective_info.Serialize(ar);

    auto bytes = ar.TakeOff();
    const u64 checksum = XXH3_64bits(bytes.data(), bytes.size());
    const auto* tail = reinterpret_cast<const u8*>(&checksum);
    bytes.insert(bytes.end(), tail, tail + sizeof(checksum));
    return bytes;
}

void RegisterShaderMeta(const Shader::Info& info, const Shader::Info& effective_info,
                        const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                        const Shader::StageSpecialization& spec, size_t perm_hash,
                        size_t perm_idx) {
    if (!Storage::DataBase::Instance().IsOpened()) return;
    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderMeta,
        fmt::format("{:#018x}", perm_hash),
        EncodeShaderMeta(info, effective_info, spec, perm_hash, perm_idx));
}

void RegisterShaderBinary(std::vector<u32>&& spv, u64 pgm_hash, u64 variant_hash) {
    LearnOrderShader(pgm_hash, spv, variant_hash);
    if (!Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    Storage::DataBase::Instance().Save(Storage::BlobType::ShaderBinary,
                                       fmt::format("{:#018x}", variant_hash),
                                       std::move(spv));
}

bool LoadShaderMeta(Serialization::Archive& ar, Shader::Info& info, Shader::Info& effective_info,
                    std::optional<Shader::Gcn::FetchShaderData>& fetch_shader_data,
                    Shader::StageSpecialization& spec, size_t& perm_idx, u64* variant_hash = nullptr) try {
    Serialization::Reader meta{ar};

    u32 meta_version{};
    meta.Read(meta_version);
    if (meta_version != Serialization::ShaderMetaVersion) {
        return CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::MetaVersion);
    }

    const auto bytes = ar.View();
    if (bytes.size() < 16) return CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::MetaCorrupt);
    u64 checksum{};
    std::memcpy(&checksum, bytes.data() + bytes.size() - sizeof(checksum), sizeof(checksum));
    if (checksum != XXH3_64bits(bytes.data(), bytes.size() - sizeof(checksum)))
        return CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::MetaCorrupt);
    u32 binary_version{};
    meta.Read(binary_version);
    if (binary_version != CurrentShaderBinaryVersion()) {
        return CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::BinaryVersion);
    }

    u64 perm_hash_ar{};
    meta.Read(perm_hash_ar);
    meta.Read(perm_idx);
    if (variant_hash) *variant_hash = perm_hash_ar;

    if (!spec.Deserialize(ar) || !info.Deserialize(ar) || !effective_info.Deserialize(ar)) {
        return CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::MetaCorrupt);
    }
    // InfoPersistent omits stores/loads and discard/clock/lane analysis. Retranslate the
    // candidate stages every capture session so missing cached flags cannot authorize a draw.
    if (Shader::GeometryCapture::Enabled() &&
        (info.pgm_hash == 0x1077f760 || info.pgm_hash == 0xf97ea95d)) {
        return CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::CaptureVertex, info.pgm_hash);
    }

    // Motion vertex shaders embed session-local buffer device addresses. They must be
    // recompiled for the current allocation, never loaded from a previous process.
    if (info.hw_stage == Shader::HwStage::Vertex && spec.runtime_info.hw.vs.motion_vectors) {
        return CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::MotionVertex, info.pgm_hash);
    }

    fetch_shader_data = spec.fetch_shader_data;
    return true;
} catch (const Serialization::DecodeError&) {
    return CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::MetaCorrupt);
} catch (const std::invalid_argument&) {
    return CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::MetaCorrupt);
}

void ComputePipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};
    key.Write(value);
}

bool ComputePipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};
    key.Read(value);
    return true;
}

void ComputePipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    // Nothing here yet
    return;
}

bool ComputePipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    // Nothing here yet
    return true;
}

bool PipelineCache::LoadComputePipeline(Serialization::Archive& ar) {
    compute_key.Deserialize(ar);
    if (const auto it = compute_pipelines.find(compute_key);
        it != compute_pipelines.end() && it->second) return true;

    ComputePipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    std::vector<u8> meta_blob;
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                       fmt::format("{:#018x}", compute_key.value), meta_blob);
    if (meta_blob.empty()) {
        return CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::MetaMissing);
    }

    Serialization::Archive meta_ar{std::move(meta_blob)};

    if (!LoadPipelineStage(meta_ar, 0, compute_key.value, true)) {
        return false;
    }

    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    ASSERT(is_new);

    if (warmup_pool) {
        // The slot stays null until WarmUp moves the built pipeline in (the map may rehash).
        auto snapshot = std::make_shared<Shader::Info>(*sel.infos[0]);
        warmup_pool->Push([this, key = compute_key, info = sel.infos[0], snapshot,
                           module = sel.modules[0],
                           sdata]() mutable {
            auto pipeline = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap,
                                                              profile, warmup_pool->Cache(*pipeline_cache), key, *snapshot,
                                                              module, sdata, true);
            pipeline->PublishInfo(info);
            std::scoped_lock lock{warmup_results_mutex};
            warmup_compute.emplace_back(key, std::move(pipeline));
            return true;
        });
    } else {
        it.value() = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                       *pipeline_cache, compute_key,
                                                       *sel.infos[0], sel.modules[0], sdata, true);
    }

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);

    return true;
}

void GraphicsPipelineKey::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer key{ar};

    key.Write(this, sizeof(*this));
}

bool GraphicsPipelineKey::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader key{ar};

    key.Read(this, sizeof(*this));
    return true;
}

void GraphicsPipeline::SerializationSupport::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer sdata{ar};

    sdata.Write(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Write(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Write(&divisors, sizeof(divisors));
    sdata.Write(multisampling);
    sdata.Write(tcs);
    sdata.Write(tes);
}

bool GraphicsPipeline::SerializationSupport::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader sdata{ar};

    sdata.Read(&vertex_attributes, sizeof(vertex_attributes));
    sdata.Read(&vertex_bindings, sizeof(vertex_bindings));
    sdata.Read(&divisors, sizeof(divisors));
    sdata.Read(multisampling);
    sdata.Read(tcs);
    sdata.Read(tes);
    return true;
}

bool PipelineCache::LoadGraphicsPipeline(Serialization::Archive& ar) {
    sel.graphics_key.Deserialize(ar);
    if (const auto it = graphics_pipelines.find(sel.graphics_key);
        it != graphics_pipelines.end() && it->second) return true;

    GraphicsPipeline::SerializationSupport sdata{};
    sdata.Deserialize(ar);

    for (int stage_idx = 0; stage_idx < MaxShaderStages; ++stage_idx) {
        const auto& hash = sel.graphics_key.stage_hashes[stage_idx];
        if (!hash) {
            continue;
        }

        std::vector<u8> meta_blob;
        Storage::DataBase::Instance().Load(Storage::BlobType::ShaderMeta,
                                           fmt::format("{:#018x}", hash), meta_blob);
        if (meta_blob.empty()) {
            return CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::MetaMissing);
        }

        Serialization::Archive meta_ar{std::move(meta_blob)};

        if (!LoadPipelineStage(meta_ar, stage_idx, hash)) {
            return false;
        }
    }

    const auto [it, is_new] = graphics_pipelines.try_emplace(sel.graphics_key);
    ASSERT(is_new);

    if (warmup_pool) {
        std::array<std::shared_ptr<Shader::Info>, MaxShaderStages> snapshots{};
        for (u32 i = 0; i < MaxShaderStages; ++i) {
            if (sel.infos[i]) snapshots[i] = std::make_shared<Shader::Info>(*sel.infos[i]);
        }
        warmup_pool->Push([this, key = sel.graphics_key, live_infos = sel.infos, snapshots,
                           runtime_infos = sel.runtime_infos, fetch = sel.fetch_shader,
                           modules = sel.modules, sdata]() mutable {
            std::array<const Shader::Info*, MaxShaderStages> infos{};
            for (u32 i = 0; i < MaxShaderStages; ++i) infos[i] = snapshots[i].get();
            auto pipeline = std::make_unique<GraphicsPipeline>(
                instance, scheduler, desc_heap, profile, key, warmup_pool->Cache(*pipeline_cache), infos,
                runtime_infos, fetch, modules, sdata, true);
            pipeline->PublishStages(live_infos);
            std::scoped_lock lock{warmup_results_mutex};
            warmup_graphics.emplace_back(key, std::move(pipeline));
            return true;
        });
    } else {
        it.value() = std::make_unique<GraphicsPipeline>(
            instance, scheduler, desc_heap, profile, sel.graphics_key, *pipeline_cache, sel.infos,
            sel.runtime_infos, sel.fetch_shader, sel.modules, sdata, true);
    }

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);
    sel.fetch_shader.reset();

    return true;
}

static bool MatchesPipelineKind(const Shader::Info& info, bool compute) {
    return (info.hw_stage == Shader::HwStage::Compute) == compute &&
           (info.sw_stage == Shader::SwStage::Compute) == compute;
}

bool PipelineCache::LoadPipelineStage(Serialization::Archive& ar, size_t stage, u64 expected_hash,
                                      bool compute) {
    auto program = std::make_unique<Program>();
    auto effective_info = std::make_unique<Shader::Info>();
    Shader::StageSpecialization spec{};
    spec.info = &program->info;
    size_t old_ordinal{}; // metadata only, never selects a slot
    u64 variant_hash{};
    if (!LoadShaderMeta(ar, program->info, *effective_info, sel.fetch_shader, spec,
                        old_ordinal, &variant_hash)) return false;
    if (!MatchesPipelineKind(program->info, compute) ||
        !MatchesPipelineKind(*effective_info, compute)) {
        return CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::MetaCorrupt,
                                           program->info.pgm_hash);
    }
    std::vector<u32> spv;
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderBinary,
                                      fmt::format("{:#018x}", variant_hash), spv);
    if (spv.empty()) return CompileDiagnostics::Refuse(
        CompileDiagnostics::Refusal::SpvMissing, program->info.pgm_hash);
    if (variant_hash != expected_hash || !VertexSubgroupPolicy::CacheCompatible(spv) ||
        ShaderVariant::Identity(spec, program->info.pgm_hash, spv) != variant_hash)
        return CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::IdentityMismatch,
                                           program->info.pgm_hash);
    // Refuse the stale entry before merging it into the program cache. A live compile can
    // publish a corrected module under its new binary identity, without deleting user files.
    if (compute &&
        !ValidateComputeSPV(spv, instance, "cached", program->info.pgm_hash, variant_hash)) {
        return CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::ComputeWorkgroup,
                                           program->info.pgm_hash);
    }
    LearnOrderShader(program->info.pgm_hash, spv, variant_hash);
    if (OrderLightDumpEnabled()) ObserveOrderLightShader(*effective_info, spv);
    auto [it, fresh] = program_cache.try_emplace(program->info.pgm_hash);
    if (fresh) it.value() = std::move(program);
    auto& target = *it.value();
    auto found = std::ranges::find(target.modules, variant_hash, &Program::Module::variant_hash);
    if (found != target.modules.end()) {
        if (!(found->spec == spec)) return CompileDiagnostics::Refuse(
            CompileDiagnostics::Refusal::IdentityMismatch, target.info.pgm_hash);
        sel.infos[stage] = found->info.get();
        sel.modules[stage] = found->module;
        return true;
    }
    const auto module = CompileSPV(spv, instance.GetDevice());
    spec.info = &target.info;
    target.AddPermut(module, std::move(spec), std::move(effective_info), variant_hash);
    sel.infos[stage] = target.modules.back().info.get();
    sel.modules[stage] = module;
    return true;
}

bool PipelineCache::CheckCacheProfile() {
    if (!EmulatorSettings.IsPipelineCacheEnabled()) {
        return false;
    }

    const std::span profile_bytes{reinterpret_cast<const u8*>(&profile), sizeof(profile)};
    const auto matches = [this](std::span<const u8> bytes) {
        if (bytes.size() != sizeof(Shader::Profile)) return false;
        Shader::Profile stored{};
        std::memcpy(&stored, bytes.data(), sizeof(stored));
        return stored == profile; // compare semantic fields, not structure padding
    };
    Storage::DataBase::Instance().Open(Storage::ProfileFields(profile), matches);

    const auto compatibility = fmt::format("sb{}-sm{}-pk{}", CurrentShaderBinaryVersion(),
        Serialization::ShaderMetaVersion, Serialization::PipelineKeyVersion);
    Storage::DataBase::Instance().ConfigureLevelRecipes(compatibility, profile_bytes, matches);

    // Check if cache is compatible
    std::vector<u8> profile_data{};
    Storage::DataBase::Instance().Load(Storage::BlobType::ShaderProfile, "profile", profile_data);
    if (profile_data.empty()) {
        Storage::DataBase::Instance().FinishPreload();

        profile_data.resize(sizeof(profile));
        std::memcpy(profile_data.data(), &profile, sizeof(profile));
        Storage::DataBase::Instance().Save(Storage::BlobType::ShaderProfile, "profile",
                                           std::move(profile_data));
        return false;
    }
    if (profile_data.size() != sizeof(Shader::Profile)) {
        LOG_WARNING(Render, "Pipeline cache profile has unexpected size ({} != {})",
                    profile_data.size(), sizeof(Shader::Profile));
    }
    Shader::Profile cached_profile{};
    if (profile_data.size() == sizeof(Shader::Profile)) {
        std::memcpy(&cached_profile, profile_data.data(), sizeof(cached_profile));
    }
    if (profile_data.size() != sizeof(Shader::Profile) || cached_profile != profile) {
        // Keep incompatible evidence intact. This session compiles complete pipelines
        // synchronously without overwriting a store from another GPU/profile.
        CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::ProfileMismatch);
        LOG_WARNING(Render, "Preserving incompatible pipeline cache; persistence disabled for this session");
        Storage::DataBase::Instance().Close();
        return false;
    }
    return true;
}

bool PipelineCache::WarmUpLevel(std::string_view level, const std::function<void(u32, u32)>& progress) {
    auto& db = Storage::DataBase::Instance();
    if (db.LevelRecipeLevel() == level && db.HasLevelRecipes()) return false;
    // The background reader accesses the selected store. Park it before changing
    // that store, then publish accepted previous-level work with its old owner.
    const auto transition = std::chrono::steady_clock::now();
    StopWarmUp();
    // Closing can refuse StopWarmUp admission. Never replace the store
    // while its reader still owns the previous selection.
    if (background || (recipe_exit && recipe_exit->Closing())) return false;
    const auto drained = ElapsedNs(transition);
    // FinishCompilations() is exit-only: it permanently stops both compiler
    // pools. Waiting for accepted jobs leaves them usable in later gameplay.
    PublishShaders(true);
    PublishGraphics(true);
    const auto published = ElapsedNs(transition);
    // Drained the previous reader and published its work. Check complete native
    // keys on this thread before handing only names to the storage writer.
    const auto resident = [&](const std::string& name, std::vector<u8>&& bytes) {
        try {
            Serialization::Archive ar{std::move(bytes)};
            Serialization::Reader reader{ar};
            u32 version{}, compute{};
            reader.Read(version);
            reader.Read(compute);
            if (version != Serialization::PipelineKeyVersion || compute > 1) return false;
            if (compute) {
                ComputePipelineKey key{};
                key.Deserialize(ar);
                const auto it = compute_pipelines.find(key);
                return it != compute_pipelines.end() && it->second &&
                       name == fmt::format("c_{:#018x}.key", key.value);
            }
            GraphicsPipelineKey key{};
            key.Deserialize(ar);
            const auto it = graphics_pipelines.find(key);
            return it != graphics_pipelines.end() && it->second &&
                   name == fmt::format("g_{:#018x}.key", std::hash<GraphicsPipelineKey>{}(key));
        } catch (const Serialization::DecodeError&) {
            return false;
        }
    };
    if (!db.SelectLevelRecipes(level, resident)) return false;
    const auto configured = ElapsedNs(transition);
    std::printf("Recipe transition: level=%.*s drain_ms=%.3f publish_ms=%.3f select_ms=%.3f\n",
                int(level.size()), level.data(), drained / 1e6, (published - drained) / 1e6,
                (configured - published) / 1e6);
    if (!db.LevelRecipeSize()) {
        db.BeginLevelRecipeRecording();
        StartRecipeBackgroundWarmUp();
        std::printf("Level recipe: native level=%.*s empty; recording without preload\n", int(level.size()), level.data());
        return true;
    }
    // Preparation workers read program metadata under a shared lock. Keep
    // transition-time warm-up's metadata insertions exclusive to this thread.
    std::unique_lock programs_lock{programs_mutex};
    auto previous_selection = std::move(sel);
    const auto previous_compute = compute_key;
    SCOPE_EXIT { sel = std::move(previous_selection); compute_key = previous_compute; };
    // The immutable device/profile was validated at startup. A transition must
    // not reopen persistence if the window-close thread has already closed it.
    WarmUpImpl(progress, false);
    return true;
}

void PipelineCache::WarmUp(const std::function<void(u32, u32)>& progress) {
    WarmUpImpl(progress, true);
}

void PipelineCache::WarmUpImpl(const std::function<void(u32, u32)>& progress, bool verify_profile) {
    CompileDiagnostics::preloading = true;
    CompileDiagnostics::preload_off = false;
    SCOPE_EXIT {
        CompileDiagnostics::Summary();
        CompileDiagnostics::preloading = false;
        Storage::DataBase::Instance().BeginLevelRecipeRecording();
        StartRecipeBackgroundWarmUp();
    };
    if ((verify_profile && !CheckCacheProfile()) || !Storage::DataBase::Instance().IsOpened()) {
        return;
    }

    const auto reused = u32(Storage::DataBase::Instance().ResidentRecipeCount());
    if (reused) std::printf("Recipe transition: resident exact keys=%u\n", reused);
    u32 num_pipelines{reused};
    u32 num_total_pipelines{reused};
    const auto valid_count = [&] {
        return std::count_if(graphics_pipelines.begin(), graphics_pipelines.end(),
                            [](const auto& p) { return bool(p.second); }) +
               std::count_if(compute_pipelines.begin(), compute_pipelines.end(),
                            [](const auto& p) { return bool(p.second); });
    };
    const auto cached_before = valid_count();
    const auto recipe_size = Storage::DataBase::Instance().LevelRecipeSize();
    const u32 expected =
        u32(Storage::DataBase::Instance().CountBlobs(Storage::BlobType::PipelineKey));
    const auto started = std::chrono::steady_clock::now();
    const u32 warmup_threads = WarmupPool::Threads();
    std::unique_ptr<WarmupPool> pool;
    if (warmup_threads) {
        pool = std::make_unique<WarmupPool>(warmup_threads, false, instance.GetDevice());
        warmup_pool = pool.get();
    }
    // In parallel mode the screen follows the pipelines built, not the ones read.
    const auto report = [&] {
        if (progress) {
            const u32 done = pool ? reused + pool->built + pool->failed : num_total_pipelines;
            progress(done, std::max(expected, num_total_pipelines));
        }
    };

    if (reused) report();
    Storage::DataBase::Instance().ForEachBlob(
        Storage::BlobType::PipelineKey, [&](std::vector<u8>&& data) {
            ++num_total_pipelines;
            report();

            try {
            SCOPE_EXIT { sel.infos.fill(nullptr); sel.modules.fill(nullptr); sel.fetch_shader.reset(); };
            Serialization::Archive ar{std::move(data)};
            Serialization::Reader pldata{ar};

            u32 version{};
            pldata.Read(version);
            if (version != Serialization::PipelineKeyVersion) {
                CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::KeyVersion);
                return;
            }

            u32 is_compute{};
            pldata.Read(is_compute);

            CompileDiagnostics::last_refusal.reset();
            bool result{};
            if (is_compute) {
                result = LoadComputePipeline(ar);
            } else {
                result = LoadGraphicsPipeline(ar);
            }

            if (result) {
                ++num_pipelines;
            } else if (CompileDiagnostics::last_refusal) {
                const auto pipeline_hash = is_compute ? std::hash<ComputePipelineKey>{}(compute_key)
                    : std::hash<GraphicsPipelineKey>{}(sel.graphics_key);
                CompileDiagnostics::Remember(pipeline_hash, *CompileDiagnostics::last_refusal);
            }
            } catch (const Serialization::DecodeError&) {
                CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::MetaCorrupt);
            } catch (const std::exception& e) {
                CompileDiagnostics::Refuse(CompileDiagnostics::Refusal::BuildFailure);
                LOG_WARNING(Render, "Refused warm-up recipe: {}", e.what());
            }
        }, [] { return !Storage::DataBase::Instance().IsOpened(); });

    if (pool) {
        pool->Wait(report);
        pool->Merge(instance.GetDevice(), *pipeline_cache);
        warmup_pool = nullptr;
        // Every slot was reserved by the loaders; the ones whose build failed stay out.
        for (auto& [key, pipeline] : warmup_graphics) {
            graphics_pipelines[key] = std::move(pipeline);
        }
        for (auto& [key, pipeline] : warmup_compute) {
            compute_pipelines[key] = std::move(pipeline);
        }
        for (auto it = graphics_pipelines.begin(); it != graphics_pipelines.end();) {
            it = it->second ? std::next(it) : graphics_pipelines.erase(it);
        }
        for (auto it = compute_pipelines.begin(); it != compute_pipelines.end();) {
            it = it->second ? std::next(it) : compute_pipelines.erase(it);
        }
        num_pipelines -= pool->failed;
        warmup_graphics.clear();
        warmup_compute.clear();
        pool.reset();
    }
    std::printf("Pipeline warm-up: %u of %u pipelines in %.2f s (%u threads)\n", num_pipelines,
                num_total_pipelines,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(),
                warmup_threads);
    LOG_INFO(Render, "Preloaded {} pipelines", num_pipelines);
    ReportPipelineBinaryCache();
    if (Storage::DataBase::Instance().HasLevelRecipes()) {
        const auto compiled = recipe_size ? std::max<std::ptrdiff_t>(0, valid_count() - cached_before) : 0;
        const auto already_cached = recipe_size && num_pipelines >= compiled ? num_pipelines - compiled : 0;
        std::printf("Level recipe: level=%s size=%zu compiled=%zu already_cached=%zu refused=%zu ms=%.3f workers=%u\n",
            Storage::DataBase::Instance().LevelRecipeLevel().c_str(), recipe_size,
            size_t(compiled), size_t(already_cached), recipe_size - std::min<size_t>(recipe_size, num_pipelines),
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count(),
            warmup_threads);
    }
    if (num_total_pipelines > num_pipelines) {
        LOG_WARNING(Render, "{} stale pipelines were found. Consider re-generating the cache",
                    num_total_pipelines - num_pipelines);
    }

    Storage::DataBase::Instance().FinishPreload();
}

void PipelineCache::StartOnDemand() {
    CompileDiagnostics::preload_off = true;
    CompileDiagnostics::Summary();
    CheckCacheProfile();
    Storage::DataBase::Instance().FinishPreload();
    std::printf("Pipeline startup: on demand, no bulk warm-up\n");
}

// one cached shader stage read by the background warm-up, shared by every cached
// pipeline that uses it. A pool thread fills it; the GPU thread merges it into program_cache
// once (MergeWarmStage).
struct PipelineCache::WarmStage {
    vk::Device device;
    std::unique_ptr<Program> program;
    std::unique_ptr<Shader::Info> effective_info;
    Shader::StageSpecialization spec{};
    std::optional<Shader::Gcn::FetchShaderData> fetch;
    size_t perm_idx{};
    u64 variant_hash{};
    vk::ShaderModule module{};
    bool compute = false;
    // GPU thread, from the merge on.
    bool merged = false;
    bool module_kept = false;           ///< the module now belongs to a Program
    const Shader::Info* info = nullptr; ///< null: not usable (read failed or conflict)
    vk::ShaderModule result{};

    ~WarmStage() {
        if (module && !module_kept) {
            device.destroyShaderModule(module);
        }
    }
};

// StartBackgroundWarmUp. The pool reads the store and builds the pipelines at low
// priority; the GPU thread merges the stages and publishes the pipelines a few at a time.
struct PipelineCache::BackgroundWarmup {
    struct Entry {
        std::chrono::steady_clock::time_point queued;
        bool compute = false;
        GraphicsPipelineKey graphics_key{};
        ComputePipelineKey compute_key{};
        GraphicsPipeline::SerializationSupport sdata{};
        std::array<std::shared_ptr<WarmStage>, MaxShaderStages> stages{};
    };
    struct Built {
        GraphicsPipelineKey graphics_key{};
        ComputePipelineKey compute_key{};
        std::unique_ptr<GraphicsPipeline> graphics;
        std::unique_ptr<ComputePipeline> compute;
    };

    std::unordered_map<u64, std::shared_ptr<WarmStage>> stages; ///< read job only
    /// Pipelines already built when this owner started. Filled on the GPU thread before
    /// the read job exists and only read afterwards.
    std::unordered_set<GraphicsPipelineKey> resident_graphics;
    std::unordered_set<ComputePipelineKey> resident_compute;
    std::atomic<u32> resident_skipped{0};
    WarmupInbox<Entry> read;
    WarmupInbox<Built> built;
    std::atomic<u32> total{0}, done{0};
    std::atomic<bool> reading{true}, stopping{false};
    std::atomic<u64> reader_ns{0}, entry_ns{0}, shader_io_ns{0}, module_ns{0};
    std::atomic<u64> read_queue_ns{0}, build_queue_ns{0}, build_ns{0};
    std::atomic<u32> entries{0}, modules{0}, submitted{0}, completed{0};
    u64 pump_ns = 0, pump_max_ns = 0, pump_gap_max_ns = 0;
    u32 batches = 0;
    bool finished = false;
    u32 loaded = 0, threads = 0;
    std::chrono::steady_clock::time_point started, last_batch;
    std::chrono::steady_clock::time_point last_pump{}, last_report{};
    bool recipe = false;
    std::string level;
    std::unordered_map<std::string, std::shared_ptr<RecipeBackground::Ticket>> tickets;
    std::unordered_set<std::string> published;
    std::atomic<u64> avoided_compiles{0}, synchronous_hits{0}, joined_jobs{0};
    std::atomic<bool> summary_reported{false};
    std::atomic<u32> built_pipelines{0}, published_pipelines{0}, refused_entries{0}, chapter_levels{0};
    std::atomic<u32> cancelled_jobs{0}, stopped_before_build{0};
    std::atomic<bool> inventory_complete{false};
    std::unique_ptr<WarmupPool> pool; ///< last: its jobs use the members above
    void Report() {
        if (summary_reported.exchange(true)) return;
        const auto done_count = std::min(total.load(), done.load() + pool->failed.load());
        std::printf("Recipe background: level=%s built=%u pending_known=%u inventory_complete=%u "
                    "avoided_compiles=%llu joined_jobs=%llu synchronous_hits=%llu workers=%u "
                    "published=%u refused_entries=%u failed_jobs=%u cancelled_jobs=%u frequency=unknown chapter_levels=%u stopped_before_build=%u resident_skipped=%u\n",
                    level.c_str(), built_pipelines.load(),
                    total.load() - done_count, unsigned(inventory_complete.load()),
                    (unsigned long long)avoided_compiles.load(), (unsigned long long)joined_jobs.load(),
                    (unsigned long long)synchronous_hits.load(), threads, published_pipelines.load(),
                    refused_entries.load(), pool->failed.load(), cancelled_jobs.load(), chapter_levels.load(),
                    stopped_before_build.load(), resident_skipped.load());
        std::fflush(stdout);
    }
};

void PipelineCache::StartRecipeBackgroundWarmUp() {
    if (!RecipeBackground::Enabled() || background || !recipe_exit || recipe_exit->Closing()) return;
    auto& db = Storage::DataBase::Instance();
    if (AsyncCompilation()) {
        std::printf("Recipe background: level=%s refused=async-shaders (requires exact synchronous draws)\n",
                    db.LevelRecipeLevel().c_str());
        return;
    }
    if (db.IsOpened() && db.HasLevelRecipes() && !db.LevelRecipeLevel().empty())
        StartBackgroundWarmUp(true);
}
void PipelineCache::FinishRecipeWarmupWorkers() {
    delete std::exchange(parked_recipe_pool, nullptr);
}
void PipelineCache::JoinRecipePipeline(const GraphicsPipelineKey& key) {
    const auto found = graphics_pipelines.find(key);
    JoinRecipePipeline(fmt::format("g_{:#018x}.key", std::hash<GraphicsPipelineKey>{}(key)),
                       found != graphics_pipelines.end() && bool(found->second));
}
void PipelineCache::JoinRecipePipeline(const ComputePipelineKey& key) {
    const auto found = compute_pipelines.find(key);
    JoinRecipePipeline(fmt::format("c_{:#018x}.key", key.value),
                       found != compute_pipelines.end() && bool(found->second));
}
void PipelineCache::JoinRecipePipeline(std::string name, bool available) {
    if (!background || !background->recipe || recipe_exit->Closing()) return;
    auto& warm = *background;
    if (available) {
        warm.avoided_compiles += warm.published.erase(name);
        return;
    }
    const auto job = warm.tickets.find(name);
    if (job != warm.tickets.end()) {
        if (job->second->CancelPending()) {
            // A queued worker may be yielding to HOT persistence. Do not make
            // the GPU thread wait for that IO backlog: compile this exact draw
            // through the native path while the cancelled job keeps its owners.
            ++warm.synchronous_hits;
            return;
        }
        ++warm.joined_jobs;
        OrderStalls::MeasureWait<OrderStalls::RecipeJoin>([&](bool& pending) {
            job->second->WaitObserved([&](bool value) { pending = value; });
        });
        PumpWarmUp();       // completed results publish before the pump's rate limit
        if (warm.published.erase(name)) ++warm.avoided_compiles;
        else ++warm.synchronous_hits; // a failed worker still takes the native exact path
    } else {
        ++warm.synchronous_hits;
    }
}

bool PipelineCache::StartBackgroundWarmUp(bool recipe) {
    if (recipe && !recipe_exit) return false;
    auto admission = recipe ? recipe_exit->Enter() : RecipeBackground::WorkGate::Lease{};
    if (recipe && !admission) return false;
    if (!Storage::DataBase::Instance().ConcurrentReads()) {
        return false;
    }
    if (!CheckCacheProfile()) {
        return true; // nothing cached yet
    }
    background = new BackgroundWarmup;
    auto& warm = *background;
    warm.started = std::chrono::steady_clock::now();
    warm.recipe = recipe;
    warm.level = recipe ? Storage::DataBase::Instance().LevelRecipeLevel() : "";
    warm.threads = recipe ? RecipeBackground::Threads(
        std::getenv("ORDER1886_RECIPE_WARMUP_THREADS"), Ps4Threads::Available()) :
        WarmupThreadCount(Ps4Threads::Available());
    if (recipe && parked_recipe_pool) {
        warm.pool.reset(std::exchange(parked_recipe_pool, nullptr));
        warm.pool->built = 0;
        warm.pool->failed = 0;
    } else {
        // The recipe read job stays on its thread for the whole warm-up (bounded read
        // ahead), so it gets one of its own and warm.threads keep building.
        warm.pool = std::make_unique<WarmupPool>(warm.threads + (recipe ? 1u : 0u), true,
                                                recipe ? instance.GetDevice() : vk::Device{});
    }
    if (recipe) {
        for (const auto& [key, pipeline] : graphics_pipelines) {
            if (pipeline) warm.resident_graphics.insert(key);
        }
        for (const auto& [key, pipeline] : compute_pipelines) {
            if (pipeline) warm.resident_compute.insert(key);
        }
    }
    if (recipe && !recipe_exit->SetReporter([&warm] { warm.Report(); })) {
        parked_recipe_pool = warm.pool.release();
        delete background;
        background = nullptr;
        return true;
    }
    // The first job reads the whole store; with one thread the builds queue behind it.
    warm.pool->Push([this, &warm] {
        const auto reader_started = std::chrono::steady_clock::now();
        auto operation = warm.recipe ? recipe_exit->Enter() : RecipeBackground::WorkGate::Lease{};
        SCOPE_EXIT { warm.reader_ns = ElapsedNs(reader_started); warm.reading = false; };
        if (warm.recipe && !operation) return true;
        auto& db = Storage::DataBase::Instance();
        if (warm.recipe) {
            std::vector<std::string> chapter;
            std::unordered_set<std::string> unique_levels;
            if (const char* text = std::getenv("ORDER1886_RECIPE_CHAPTER_LEVELS")) {
                std::string_view rest{text};
                while (!rest.empty()) {
                    const auto end = rest.find(',');
                    const auto name = rest.substr(0, end);
                    if (std::ranges::find(OrderLevelIdentity::Levels, name,
                                         &OrderLevelIdentity::Entry::name) !=
                        std::end(OrderLevelIdentity::Levels) &&
                        unique_levels.insert(std::string{name}).second) chapter.emplace_back(name);
                    if (end == std::string_view::npos) break;
                    rest.remove_prefix(end + 1);
                }
            }
            const char* predict = std::getenv("ORDER1886_CONTINUE_HINT");
            const char* state = std::getenv("ORDER1886_USER_DIR");
            if (warm.level == "mnu_010_begin" && chapter.empty() && state && predict &&
                std::string_view{predict} == "1") {
                const auto hint = Storage::LevelRecipes::ContinueHint(state);
                if (!hint.empty()) {
                    chapter.emplace_back(hint);
                    std::printf("Recipe priority: Continue candidate=%.*s\n", int(hint.size()), hint.data());
                }
            }
            // Use the same inventory filter and worker queue as a chapter hint.
            // A wrong prediction cannot select a level or publish an unverified key.
            const auto successor = OrderLevelIdentity::BackgroundSuccessor(
                warm.level, !chapter.empty() || std::getenv("ORDER1886_RECIPE_CHAPTER_LEVELS") != nullptr);
            if (!successor.empty()) {
                chapter.emplace_back(successor);
                std::printf("Recipe priority: source=%s successor=%.*s\n",
                            warm.level.c_str(), int(successor.size()), successor.data());
            }
            warm.chapter_levels = u32(chapter.size());
            const auto keys = db.RecipeBackgroundKeys(chapter, [&] { return warm.stopping.load() || recipe_exit->Closing(); });
            if (!keys) return true;
            warm.total = u32(keys->size());
            warm.inventory_complete = true;
            // Every waiting entry holds decoded stages and shader modules, and a
            // transition drops them on the GPU thread. Limit only the reader's lead.
            std::printf("Recipe read ahead: limit=64\n");
            const auto stop = [&] { return warm.stopping.load() || recipe_exit->Closing(); };
            for (const auto& key : *keys) {
                if (stop() || !warm.read.WaitForSpace(64, stop)) break;
                if (!db.WaitForRecipeBackgroundIO([&] {
                        return warm.stopping.load() || recipe_exit->Closing(); })) break;
                std::vector<u8> bytes;
                db.LoadRecipeBackgroundKey(key, bytes);
                if (bytes.empty()) { ++warm.done; ++warm.refused_entries; continue; }
                try { ReadWarmEntry(warm, std::move(bytes), key); }
                catch (const std::exception&) { ++warm.done; ++warm.refused_entries; }
            }
            warm.stages.clear();
            return true;
        }
        warm.total = u32(db.CountBlobs(Storage::BlobType::PipelineKey));
        db.ForEachBlob(
            Storage::BlobType::PipelineKey,
            [&](std::vector<u8>&& data) { ReadWarmEntry(warm, std::move(data)); },
            [&] { return warm.stopping.load(std::memory_order_relaxed); });
        warm.stages.clear();
        warm.reader_ns = ElapsedNs(reader_started);
        warm.reading = false;
        return true;
    });
    if (!recipe) std::printf("Pipeline warm-up: loading in the background (%u threads)\n", warm.threads);
    return true;
}

void PipelineCache::ReadWarmEntry(BackgroundWarmup& warm, std::vector<u8>&& data,
                                   std::string_view expected) {
    const auto entry_started = std::chrono::steady_clock::now();
    SCOPE_EXIT { warm.entry_ns += ElapsedNs(entry_started); ++warm.entries; };
    const auto skip = [&] {
        warm.done.fetch_add(1, std::memory_order_relaxed);
        if (warm.recipe) ++warm.refused_entries;
    };
    Serialization::Archive ar{std::move(data)};
    Serialization::Reader pldata{ar};
    u32 version{};
    pldata.Read(version);
    if (version != Serialization::PipelineKeyVersion) {
        return skip();
    }
    u32 is_compute{};
    pldata.Read(is_compute);

    BackgroundWarmup::Entry entry{};
    entry.compute = is_compute != 0;
    std::array<u64, MaxShaderStages> hashes{};
    if (entry.compute) {
        entry.compute_key.Deserialize(ar);
        ComputePipeline::SerializationSupport sdata{};
        sdata.Deserialize(ar);
        hashes[0] = entry.compute_key.value;
        if (!hashes[0]) {
            return skip();
        }
    } else {
        entry.graphics_key.Deserialize(ar);
        entry.sdata.Deserialize(ar);
        for (u32 i = 0; i < MaxShaderStages; ++i) {
            hashes[i] = entry.graphics_key.stage_hashes[i];
        }
    }

    const auto name = entry.compute ? fmt::format("c_{:#018x}.key", entry.compute_key.value) :
        fmt::format("g_{:#018x}.key", std::hash<GraphicsPipelineKey>{}(entry.graphics_key));
    if (!expected.empty() && expected != name) return skip();
    // Skip a built pipeline before reading its stages: after a transition that is most of
    // the inventory, and each new shader hash would cost a module only to be dropped.
    if (entry.compute ? warm.resident_compute.contains(entry.compute_key)
                      : warm.resident_graphics.contains(entry.graphics_key)) {
        warm.done.fetch_add(1, std::memory_order_relaxed);
        ++warm.resident_skipped;
        return;
    }
    auto& db = Storage::DataBase::Instance();
    for (u32 i = 0; i < MaxShaderStages; ++i) {
        if (!hashes[i]) {
            continue;
        }
        auto& stage = warm.stages[hashes[i]];
        if (!stage) {
            stage = std::make_shared<WarmStage>();
            stage->device = instance.GetDevice();
            stage->compute = entry.compute;
            stage->program = std::make_unique<Program>();
            stage->effective_info = std::make_unique<Shader::Info>();
            stage->spec.info = &stage->program->info;
            const auto io_started = std::chrono::steady_clock::now();
            u64 module_time = 0;
            std::vector<u8> meta_blob;
            db.Load(Storage::BlobType::ShaderMeta, fmt::format("{:#018x}", hashes[i]), meta_blob);
            if (!meta_blob.empty()) {
                Serialization::Archive meta_ar{std::move(meta_blob)};
                if (LoadShaderMeta(meta_ar, stage->program->info, *stage->effective_info,
                                   stage->fetch, stage->spec,
                                   stage->perm_idx, &stage->variant_hash) &&
                    MatchesPipelineKind(stage->program->info, stage->compute) &&
                    MatchesPipelineKind(*stage->effective_info, stage->compute)) {
                    std::vector<u32> spv;
                    db.Load(Storage::BlobType::ShaderBinary,
                            fmt::format("{:#018x}", stage->variant_hash),
                            spv);
                    if (!spv.empty() && stage->variant_hash == hashes[i] &&
                        VertexSubgroupPolicy::CacheCompatible(spv) &&
                        ShaderVariant::Identity(stage->spec, stage->program->info.pgm_hash, spv) ==
                            stage->variant_hash &&
                        (!stage->compute ||
                         ValidateComputeSPV(spv, instance, "background cache",
                                            stage->program->info.pgm_hash, stage->variant_hash))) {
                        LearnOrderShader(stage->program->info.pgm_hash, spv, stage->variant_hash);
                        if (OrderLightDumpEnabled()) {
                            ObserveOrderLightShader(*stage->effective_info, spv);
                        }
                        const auto module_started = std::chrono::steady_clock::now();
                        stage->module = CompileSPV(spv, stage->device);
                        module_time = ElapsedNs(module_started);
                        warm.module_ns += module_time;
                        ++warm.modules;
                    }
                }
            }
            warm.shader_io_ns += ElapsedNs(io_started) - module_time;
            if (!stage->module) {
                stage->merged = true; // unusable: info stays null
            }
        }
        if (stage->compute != entry.compute) {
            return skip();
        }
        entry.stages[i] = stage;
    }
    entry.queued = std::chrono::steady_clock::now();
    warm.read.Push(std::move(entry));
}

bool PipelineCache::MergeWarmStage(WarmStage& stage) {
    stage.merged = true;
    const u64 hash = stage.program->info.pgm_hash;
    auto [entry, fresh] = program_cache.try_emplace(hash);
    if (fresh) entry.value() = std::move(stage.program);
    Program& program = *entry.value();
    if (program.pending) return false;
    const auto found = std::ranges::find(program.modules, stage.variant_hash,
                                         &Program::Module::variant_hash);
    if (found != program.modules.end()) {
        if (!(found->spec == stage.spec)) return false;
        stage.result = found->module;
        stage.info = found->info.get();
    } else {
        stage.spec.info = &program.info;
        program.AddPermut(stage.module, std::move(stage.spec), std::move(stage.effective_info),
                           stage.variant_hash);
        stage.module_kept = true;
        stage.result = stage.module;
        stage.info = program.modules.back().info.get();
    }
    return true;
}

void PipelineCache::PublishWarmResults(BackgroundWarmup& warm, bool drain) {
    // Built pipelines: the first one ready for a key wins (the game may have compiled it).
    warm.built.ConsumeReady([&](auto& built) {
        const bool compute = bool(built.compute);
        const bool kept =
            built.graphics
                ? PublishFirst(graphics_pipelines, built.graphics_key, std::move(built.graphics))
                : PublishFirst(compute_pipelines, built.compute_key, std::move(built.compute));
        warm.loaded += kept;
        if (kept && warm.recipe) {
            ++warm.published_pipelines;
            const auto name = compute ? fmt::format("c_{:#018x}.key", built.compute_key.value) :
                fmt::format("g_{:#018x}.key", std::hash<GraphicsPipelineKey>{}(built.graphics_key));
            warm.published.insert(name);
        }
        warm.done.fetch_add(1, std::memory_order_relaxed);
    }, drain);
}

void PipelineCache::PumpWarmUp() {
    if (!background || background->finished) {
        return;
    }
    auto admission = background->recipe ? recipe_exit->Enter() : RecipeBackground::WorkGate::Lease{};
    if (background->recipe && !admission) return;
    auto& warm = *background;
    using namespace std::chrono_literals;
    const auto pump_started = std::chrono::steady_clock::now();
    if (warm.last_pump.time_since_epoch().count()) {
        warm.pump_gap_max_ns = std::max(warm.pump_gap_max_ns,
            u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    pump_started - warm.last_pump).count()));
    }
    warm.last_pump = pump_started;
    SCOPE_EXIT {
        const auto ns = ElapsedNs(pump_started);
        warm.pump_ns += ns;
        warm.pump_max_ns = std::max(warm.pump_max_ns, ns);
    };

    PublishWarmResults(warm, false);
    if (warm.stopping.load()) return; // publish completed work without admitting more
    const auto now = std::chrono::steady_clock::now();
    if (now - warm.last_batch < 4ms) {
        return;
    }
    warm.last_batch = now;
    ++warm.batches;
    const u32 done = warm.done + warm.pool->failed;
    Ps4Overlay::SetBackgroundLoading(done, std::max(warm.total.load(), done));

    static const std::array<Shader::RuntimeInfo, MaxShaderStages> no_runtime_infos{};
    const size_t batch = warm.recipe ? (warm.pool->HasRoom() ? 1 : 0) : 32;
    for (auto& entry : warm.read.Take(batch)) {
        warm.read_queue_ns += ElapsedNs(entry.queued);
        if (entry.compute ? compute_pipelines.contains(entry.compute_key)
                          : graphics_pipelines.contains(entry.graphics_key)) {
            warm.done.fetch_add(1, std::memory_order_relaxed); // the game compiled it first
            continue;
        }
        std::array<const Shader::Info*, MaxShaderStages> infos{};
        std::array<vk::ShaderModule, MaxShaderStages> modules{};
        std::optional<Shader::Gcn::FetchShaderData> fetch;
        bool usable = true;
        {
            std::unique_lock lock{programs_mutex};
            for (u32 i = 0; i < MaxShaderStages && usable; ++i) {
                if (!entry.stages[i]) {
                    continue;
                }
                auto& stage = *entry.stages[i];
                if (!stage.merged) {
                    MergeWarmStage(stage);
                }
                usable = stage.info != nullptr;
                infos[i] = stage.info;
                modules[i] = stage.result;
                fetch = stage.fetch; // the blocking load keeps the last stage's too
            }
        }
        if (!usable) {
            if (warm.recipe) ++warm.refused_entries;
            warm.done.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        std::array<std::shared_ptr<Shader::Info>, MaxShaderStages> snapshots{};
        for (u32 i = 0; i < MaxShaderStages; ++i) {
            if (infos[i]) snapshots[i] = std::make_shared<Shader::Info>(*infos[i]);
        }
        const auto name = entry.compute ? fmt::format("c_{:#018x}.key", entry.compute_key.value) :
            fmt::format("g_{:#018x}.key", std::hash<GraphicsPipelineKey>{}(entry.graphics_key));
        auto ticket = warm.recipe ? std::make_shared<RecipeBackground::Ticket>() : nullptr;
        if (ticket && !recipe_exit->Track(ticket)) return;
        auto job = [this, &warm, ticket, queued = std::chrono::steady_clock::now(),
                          compute = entry.compute, graphics_key = entry.graphics_key,
                         compute_key = entry.compute_key, sdata = entry.sdata, live_infos = infos,
                         snapshots, modules,
                         fetch]() mutable {
            auto operation = warm.recipe ? recipe_exit->Enter() : RecipeBackground::WorkGate::Lease{};
            // The pool counts false as a failed compilation. Closing admission
            // or the I/O queue before Begin leaves a known key pending instead.
            if (warm.recipe && (!operation ||
                    !Storage::DataBase::Instance().WaitForRecipeBackgroundIO([&] {
                        return warm.stopping.load() || recipe_exit->Closing();
                    }))) {
                if (ticket) ticket->CancelPending();
                ++warm.stopped_before_build;
                return true;
            }
            if (ticket && !ticket->Begin()) {
                ++warm.cancelled_jobs;
                ++warm.done; // the native draw took this exact pending key
                return true;
            }
            SCOPE_EXIT { if (ticket) ticket->Finish(); };
            CompileDiagnostics::BackgroundScope phase{warm.recipe};
            const auto build_started = std::chrono::steady_clock::now();
            warm.build_queue_ns += ElapsedNs(queued);
            SCOPE_EXIT { warm.build_ns += ElapsedNs(build_started); ++warm.completed; };
            BackgroundWarmup::Built built{graphics_key, compute_key};
            std::array<const Shader::Info*, MaxShaderStages> infos{};
            for (u32 i = 0; i < MaxShaderStages; ++i) infos[i] = snapshots[i].get();
            if (compute) {
                ComputePipeline::SerializationSupport compute_data{};
                built.compute = std::make_unique<ComputePipeline>(
                    instance, scheduler, desc_heap, profile, warm.pool->Cache(*pipeline_cache), compute_key,
                    *infos[0], modules[0], compute_data, true);
                built.compute->PublishInfo(live_infos[0]);
            } else {
                built.graphics = std::make_unique<GraphicsPipeline>(
                    instance, scheduler, desc_heap, profile, graphics_key, warm.pool->Cache(*pipeline_cache), infos,
                    no_runtime_infos, fetch, modules, sdata, true);
                built.graphics->PublishStages(live_infos);
            }
            if (warm.recipe) {
                ++warm.built_pipelines;
                auto& db = Storage::DataBase::Instance();
                if (compute) db.RecordLevelPipeline(fmt::format("c_{:#018x}.key", compute_key.value),
                                                     std::span{&compute_key.value, 1}, true);
                else db.RecordLevelPipeline(fmt::format("g_{:#018x}.key",
                    std::hash<GraphicsPipelineKey>{}(graphics_key)), graphics_key.stage_hashes, true);
            }
            warm.built.Push(std::move(built));
            return true;
        };
        if (warm.recipe) {
            if (!warm.pool->TryPush(std::move(job))) {
                warm.read.Push(std::move(entry));
                continue;
            }
            warm.tickets.insert_or_assign(name, std::move(ticket));
        } else {
            warm.pool->Push(std::move(job), true);
        }
        ++warm.submitted;
    }

    if (!warm.recipe && now - warm.last_report >= 1s) {
        warm.last_report = now;
        std::printf("Warm-up progress: %.2f s, read %u, submitted %u, completed %u, done %u/%u, "
                    "batches %u, reading %u\n",
                    std::chrono::duration<double>(now - warm.started).count(),
                    warm.entries.load(), warm.submitted.load(), warm.completed.load(),
                    warm.done.load(), warm.total.load(), warm.batches, unsigned(warm.reading.load()));
    }

    if (warm.reading || !warm.read.Empty() || !warm.pool->Idle() || !warm.built.Empty()) {
        return;
    }
    if (warm.recipe) {
        warm.finished = true;
        return; // exactly one per-level summary is emitted when this owner stops
    }
    std::printf("Pipeline warm-up: %u of %u pipelines in %.2f s in the background (%u threads)\n",
                warm.loaded, warm.total.load(),
                std::chrono::duration<double>(now - warm.started).count(), warm.threads);
    LOG_INFO(Render, "Preloaded {} pipelines in the background", warm.loaded);
    CompileDiagnostics::Summary();
    ReportPipelineBinaryCache();
    std::printf("Warm-up profile: reader wall %.3f s, entries %.3f s, shader IO/meta %.3f s, "
                "modules %.3f s (%u); GPU pump %.3f s, max %.3f ms, gap max %.3f ms, "
                "batches %u; builds %.3f thread-s, read queue %.3f item-s, "
                "build queue %.3f item-s\n",
                warm.reader_ns.load() / 1e9, warm.entry_ns.load() / 1e9,
                warm.shader_io_ns.load() / 1e9, warm.module_ns.load() / 1e9, warm.modules.load(),
                warm.pump_ns / 1e9, warm.pump_max_ns / 1e6, warm.pump_gap_max_ns / 1e6,
                warm.batches, warm.build_ns.load() / 1e9, warm.read_queue_ns.load() / 1e9,
                warm.build_queue_ns.load() / 1e9);
    std::printf("Pipeline binary profile: keys %.3f thread-s, disk/decode/migration %.3f thread-s, "
                "binary handles %.3f thread-s, driver restore %.3f thread-s, "
                "driver compile %.3f thread-s\n",
                binary_key_ns.load() / 1e9, binary_load_ns.load() / 1e9,
                binary_handles_ns.load() / 1e9, binary_restore_ns.load() / 1e9,
                binary_compile_ns.load() / 1e9);
    extern std::atomic<u64> g_ps4_pipeline_total_ns, g_ps4_pipeline_driver_ns;
    extern std::atomic<u32> g_ps4_pipelines_built;
    const u32 built = std::max(1u, g_ps4_pipelines_built.load());
    std::printf("Pipeline build time: %u graphics pipelines, %.1f ms each (driver %.1f ms, the rest "
                "%.1f ms), %.1f s in all\n",
                built, g_ps4_pipeline_total_ns / 1e6 / built, g_ps4_pipeline_driver_ns / 1e6 / built,
                (g_ps4_pipeline_total_ns - g_ps4_pipeline_driver_ns) / 1e6 / built,
                g_ps4_pipeline_total_ns / 1e9);
    // The idle threads stay parked (StopWarmUp).
    warm.finished = true;
    Ps4Overlay::SetBackgroundLoading(0, 0);
    Storage::DataBase::Instance().FinishPreload();
}

void PipelineCache::StopWarmUp() {
    if (!background) {
        return;
    }
    auto admission = background->recipe ? recipe_exit->Enter() : RecipeBackground::WorkGate::Lease{};
    if (background->recipe && !admission) return; // _Exit retains owners, as in the native exit path
    background->stopping = true;
    if (background->recipe) {
        auto& warm = *background;
        const auto start = std::chrono::steady_clock::now();
        for (auto& [name, ticket] : warm.tickets) ticket->CancelPending();
        const auto cancelled = ElapsedNs(start);
        warm.pool->Drain();
        const auto idle = ElapsedNs(start);
        // StopWarmUp already holds admission. Reentering the gate after close
        // would refuse every pump while the exit thread waits for this lease.
        PublishWarmResults(warm, true);
        const auto pumped = ElapsedNs(start);
        // The parked pool retains its caches and reuses them on the next
        // recipe, and all completed pipelines are already published. Do not
        // copy them into the main cache here: this runs on the GPU thread at a
        // level change, the copy measured 67-68 ms (task 0053) and nothing
        // saves the main cache. Only a later synchronous miss reads it, and may
        // find less there. Never skip the drain.
        std::printf("Recipe caches: retained by parked pool\n");
        warm.Report();
        recipe_exit->ClearReporter(); // synchronize _Exit reporter before releasing its owner
        parked_recipe_pool = warm.pool.release();
        const auto cleared = ElapsedNs(start);
        delete background; // workers remain parked, never terminate during gameplay
        background = nullptr;
        if (const auto* trace = std::getenv("ORDER1886_STAGE_TRACE"); trace && *trace) {
            std::printf("Recipe park: cancel_ns=%llu drain_ns=%llu pump_ns=%llu "
                        "report_ns=%llu destroy_ns=%llu\n",
                        (unsigned long long)cancelled, (unsigned long long)(idle - cancelled),
                        (unsigned long long)(pumped - idle),
                        (unsigned long long)(cleared - pumped),
                        (unsigned long long)(ElapsedNs(start) - cleared));
        }
        return;
    }
    background->pool->Drain();
    // ponytail: leaked with its parked threads (this runs at exit only): a thread that ended
    // while the game ran crashed in ntdll (RtlWakeAllConditionVariable). Join them once the
    // cause is known.
    background = nullptr;
    Ps4Overlay::SetBackgroundLoading(0, 0);
}

void PipelineCache::Sync() {
    StopWarmUp();
    FinishCompilations();
    FinishRecipeWarmupWorkers();
    Storage::DataBase::Instance().Close();
}

} // namespace Vulkan

namespace Shader {

void Info::Serialize(Serialization::Archive& ar) const {
    MetaFields::InfoData(ar,*this);
}

bool Info::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader info{ar};

    info.Read(this, sizeof(Shader::InfoPersistent));
    info.Read(flattened_ud_buf);

    return srt_info.Deserialize(ar);
}

void Gcn::FetchShaderData::Serialize(Serialization::Archive& ar) const {
    Serialization::Writer fetch{ar};
    ar.Grow(6 + attributes.size() * sizeof(VertexAttribute));

    fetch.Write(size);
    fetch.Write(vertex_offset_sgpr);
    fetch.Write(instance_offset_sgpr);
    fetch.Write(attributes);
}

bool Gcn::FetchShaderData::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader fetch{ar};

    fetch.Read(size);
    fetch.Read(vertex_offset_sgpr);
    fetch.Read(instance_offset_sgpr);
    fetch.Read(attributes);

    return true;
}

void PersistentSrtInfo::Serialize(Serialization::Archive& ar) const {
    MetaFields::Walker(ar,*this);
}

bool PersistentSrtInfo::Deserialize(Serialization::Archive& ar) {
    Serialization::Reader srt{ar};

    srt.Read(this, sizeof(*this));

    if (walker_func_size) {
        if (walker_func_size > ar.Remaining()) throw Serialization::DecodeError{"truncated SRT walker"};
        walker_func = RegisterWalkerCode(ar.CurrPtr(), walker_func_size);
        ar.Advance(walker_func_size);
    }

    return true;
}

void StageSpecialization::Serialize(Serialization::Archive& ar) const {
    MetaFields::Specialization(ar,*this);
}

bool StageSpecialization::Deserialize(Serialization::Archive& ar) {
    return MetaFields::ReadSpecialization(ar,*this);
}

} // namespace Shader
