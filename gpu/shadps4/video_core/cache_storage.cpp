// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/polyfill_thread.h"
#include "common/thread.h"
#include "core/emulator_settings.h"

#include "shader_recompiler/order_reflections.h"
#include "shader_recompiler/order_geometry_capture.h"
#include "shader_recompiler/order_ssbo_barrier.h"
#include "video_core/cache_storage.h"
#include "video_core/order_cache_io_queue.h"
#include "video_core/order_level_recipe_options.h"
#include "video_core/order_level_recipes.h"
#include "video_core/order_pipeline_store.h"
#include "video_core/renderer_vulkan/order_recipe_background.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/order_shader_variant.h"

#include <miniz.h>
#ifdef _WIN32
#include <windows.h>
#endif
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <stdexcept>
#include <fstream>

#include <condition_variable>
#include <functional>
#include <future>
#include <mutex>
#include <queue>

namespace {

Storage::CacheIOQueue io_queue;
struct PendingRecipeStore {
    std::shared_ptr<Storage::LevelRecipes> store;
    std::filesystem::path primary;
};
std::mutex pending_stores_mutex;
std::vector<PendingRecipeStore> pending_stores;

bool ReadRecipeSource(const std::filesystem::path& root, std::string_view name, std::vector<u8>& bytes,
                      bool guarded = false) {
    std::error_code error;
    const auto path = root / name;
    const auto size = std::filesystem::file_size(path, error);
    if (error || !size || size > 64 * 1024 * 1024 ||
        (guarded && !Storage::LevelRecipes::SafePath(path))) return false;
    std::ifstream input{path, std::ios::binary};
    bytes.resize(size);
    if (input.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) return true;
    bytes.clear();
    return false;
}

void RegisterPendingStore(const std::shared_ptr<Storage::LevelRecipes>& store,
                          const std::filesystem::path& primary) {
    std::scoped_lock lock{pending_stores_mutex};
    if (std::none_of(pending_stores.begin(), pending_stores.end(),
                     [&](const auto& entry) { return entry.store == store; }))
        pending_stores.push_back({store, primary});
    io_queue.RequestIdle();
}

void FlushPendingRecipeJournals() {
    std::vector<PendingRecipeStore> stores;
    { std::scoped_lock lock{pending_stores_mutex}; stores = pending_stores; }
    for (const auto& entry : stores)
        if (!entry.store->FlushPending())
            throw std::runtime_error{"Level recipe pending journal flush failed; keys retained"};
}

// Invoked exclusively by CacheIOQueue's original writer after admitted HOT and
// DEFERRED work drains. One graph per callback lets a new HOT job preempt the
// next graph. Failed graphs remain journalled and get another attempt next load.
bool RetryPendingRecipe() {
    std::vector<PendingRecipeStore> stores;
    { std::scoped_lock lock{pending_stores_mutex}; stores = pending_stores; }
    for (const auto& entry : stores) {
        if (!entry.store->FlushPending()) {
            throw std::runtime_error{"Level recipe pending journal flush failed; keys retained"};
        }
        // Exit drains accepted jobs and journals refused keys; it must not turn
        // thousands of refused graphs into a new unbounded shutdown workload.
        if (!Storage::DataBase::Instance().IsOpened()) continue;
        if (const auto pending = entry.store->NextPending()) {
            entry.store->CapturePipeline(pending->key, pending->stages,
                [&](std::string_view name, std::vector<u8>& bytes) {
                    return ReadRecipeSource(entry.primary, name, bytes, true);
                }, true);
            return true;
        }
    }
    return false;
}

mz_zip_archive zip_ar{};
std::atomic<bool> ar_is_read_only{true};
std::recursive_mutex zip_mutex;

} // namespace

namespace Storage {


constexpr std::string GetBlobFileExtension(BlobType type) {
    switch (type) {
    case BlobType::ShaderMeta: {
        return "meta";
    }
    case BlobType::ShaderBinary: {
        return "spv";
    }
    case BlobType::PipelineKey: {
        return "key";
    }
    case BlobType::ShaderProfile: {
        return "bin";
    }
    default:
        UNREACHABLE();
    }
}

void DataBase::ConfigureLevelRecipes(std::string_view compatibility, std::span<const u8> profile,
                                    const std::function<bool(std::span<const u8>)>& matches) {
    if (recipe_configured) return;
    recipe_configured = true;
    if (!LevelRecipesRequested()) return;
    const char* state = std::getenv("ORDER1886_USER_DIR");
    const char* level = std::getenv("ORDER1886_LEVEL_RECIPE_LEVEL");
    const char* gpu_user = std::getenv("ORDER1886_GPU_USER_DIR");
    const auto abi = gpu_user ? std::filesystem::path{gpu_user}.filename().string() : std::string{};
    if (!state || !LevelRecipes::ValidComponent(abi) ||
        EmulatorSettings.IsPipelineCacheArchived()) {
        std::printf("Level recipe: unavailable (state and plain cache required)\n");
        return;
    }
    const char* shader_dir = std::getenv("ORDER1886_SHADER_DIR");
    recipe_root = std::filesystem::path{reinterpret_cast<const char8_t*>(
                      shader_dir && *shader_dir ? shader_dir : state)} / "level-recipes" / abi;
    recipe_compatibility = compatibility;
    recipe_profile.assign(profile.begin(), profile.end());
    recipe_matches = matches;
    if (level && *level) SelectLevelRecipes(level);
    else std::printf("Level recipe: awaiting native level identity\n");
}

size_t DataBase::ResidentRecipeCount() const {
    return level_recipe ? level_recipe->ResidentCount() : 0;
}

bool DataBase::SelectLevelRecipes(std::string_view level, const ResidentCheck& resident) {
    if (!LevelRecipesRequested() || !IsOpened() || !recipe_matches ||
        (recipe_level == level && level_recipe)) return false;
    PauseLevelRecipeRecording();
    // The profile, path and device are fixed for this open database. The
    // previous reader is drained and only the GPU caller examines live maps.
    LevelRecipes::ResidentSet checked;
    if (level_recipe) {
        if (!level.empty() && resident && Vulkan::RecipeBackground::Enabled())
            checked = level_recipe->TakeResident(resident);
        else
            level_recipe->TakeResident({}); // pending captures may outlive this selection
    }
    level_recipe.reset();
    recipe_level.clear();
    if (level.empty()) return false;
    auto store = std::make_shared<LevelRecipes>();
    bool configured = false;
    if (Vulkan::RecipeBackground::Enabled()) {
        // Configure can create the derived profile. Keep that write on the same
        // writer too; only the loading/transition caller waits for this HOT job.
        auto job = std::make_shared<std::packaged_task<bool()>>([&, store, name = std::string{level}] {
            return store->Configure(recipe_root, cache_path.filename().string(),
                                    recipe_compatibility, name, recipe_profile, recipe_matches, checked);
        });
        auto ready = job->get_future();
        if (!io_queue.Submit(std::packaged_task<void()>{[job] { (*job)(); }}, 0)) {
            std::printf("Level recipe: HOT configure admission refused; native fallback\n");
            return false;
        }
        configured = ready.get();
    } else {
        configured = store->Configure(recipe_root, cache_path.filename().string(),
                                       recipe_compatibility, level, recipe_profile, recipe_matches);
    }
    if (!configured) {
        std::printf("Level recipe: unavailable level=%.*s reason=%s\n", int(level.size()), level.data(), store->Reason().c_str());
        return false;
    }
    recipe_level = level;
    level_recipe = std::move(store);
    // A cold primary store still needs its ordinary profile for later launches
    // with recipes disabled. Never replace an existing incompatible profile.
    std::error_code error;
    if (!std::filesystem::exists(cache_path / "profile.bin", error) && !error)
        Save(BlobType::ShaderProfile, "profile", std::vector<u8>(recipe_profile));
    std::printf("Level recipe: selected level=%s size=%zu\n", recipe_level.c_str(), LevelRecipeSize());
    return true;
}

std::filesystem::path DataBase::OpenRecipeStore(LevelRecipes& store) {
    const auto name = cache_path.filename().string();
    if (!IsOpened() || !recipe_matches ||
        !store.Configure(recipe_root, name, recipe_compatibility, "rebuild", recipe_profile,
                         recipe_matches)) {
        return {};
    }
    return recipe_root / name / recipe_compatibility;
}

size_t DataBase::LevelRecipeSize() const {
    return level_recipe ? level_recipe->Keys().size() : 0;
}

void DataBase::BeginLevelRecipeRecording() {
    recipe_recording.store(IsOpened() && bool(level_recipe), std::memory_order_release);
    // Do not compete with this level's blocking HOT preload for disk access.
    if (Vulkan::RecipeBackground::Enabled() && IsRecordingLevelRecipes() &&
        level_recipe && level_recipe->PendingCount())
        RegisterPendingStore(level_recipe, cache_path);
}

void DataBase::RecordLevelPipeline(std::string key, std::span<const u64> stages, bool deferred) {
    if (!IsOpened() || !IsRecordingLevelRecipes() || !level_recipe) return;
    auto store = level_recipe;
    if (!store->Reserve(key, deferred)) return;
    const auto root = cache_path;
    std::vector<u64> variants(stages.begin(), stages.end());
    auto request = std::packaged_task<void()>{[root, store, key, deferred, variants = std::move(variants)] {
        // Close sets opened=false BEFORE draining accepted jobs. Read this
        // immutable snapshot directly, not through the opened-gated Load API.
        const auto read = [&](std::string_view name, std::vector<u8>& bytes) {
            return ReadRecipeSource(root, name, bytes);
        };
        if (!store->CapturePipeline(key, variants, read, deferred)) {
            std::printf("Level recipe: capture incomplete key=%s; will retry on later use\n", key.c_str());
        }
    }};
    const auto kind = deferred ? CacheIOQueue::Class::Deferred : CacheIOQueue::Class::Hot;
    const auto identity = deferred ? fmt::format("{}:{}", reinterpret_cast<uintptr_t>(store.get()), key) : "";
    std::function<bool()> on_close;
    if (deferred) {
        // The writer owns the final journal flush. Never capture the caller's
        // stage span or the current level (it can change before shutdown).
        on_close = [store, root, key, ids = std::vector<u64>(stages.begin(), stages.end())] {
            if (!store->QueuePending(key, ids)) return false;
            RegisterPendingStore(store, root);
            return true;
        };
    }
    if (!io_queue.Submit(std::move(request), key.size() + stages.size_bytes(), kind, identity,
                         std::move(on_close))) {
        store->Retry(key, deferred);
        if (deferred && store->QueuePending(key, stages)) {
            RegisterPendingStore(store, root);
        } else {
            std::printf("Level recipe: capture queue refused key=%s pending_retained=0\n", key.c_str());
        }
    }
}

bool DataBase::WaitForRecipeBackgroundIO(const std::function<bool()>& stop) {
    return io_queue.WaitForHotIdle(stop);
}

std::optional<std::vector<std::string>> DataBase::RecipeBackgroundKeys(
    std::span<const std::string> chapter_levels, const std::function<bool()>& stop) {
    if (!IsOpened() || !level_recipe || !ConcurrentReads()) return std::nullopt;
    std::vector<std::string> global, chapter;
    std::error_code error;
    for (std::filesystem::directory_iterator it{cache_path, error}, end; !error && it != end;
         it.increment(error)) {
        if ((stop && stop()) || global.size() >= 65536) return std::nullopt;
        const auto name = it->path().filename().string();
        if (LevelRecipes::ValidKey(name) && it->is_regular_file(error) &&
            LevelRecipes::SafePath(it->path())) global.push_back(name);
    }
    if (error) return std::nullopt; // do not silently prepare a partial global inventory
    // At the menu, idle time should go towards the next playable level first.
    // The menu's .background can include thousands of unrelated global entries.
    const bool upcoming = recipe_level == "mnu_010_begin" && !chapter_levels.empty();
    for (const auto& level : chapter_levels) {
        if (stop && stop()) return std::nullopt;
        auto keys = upcoming ? level_recipe->UpcomingKeys(level, stop)
                             : level_recipe->RelatedKeys(level, stop);
        chapter.insert(chapter.end(), keys.begin(), keys.end());
    }
    const auto hot = level_recipe->Keys();
    const auto learned = level_recipe->DeferredKeys();
    // Complete derived recipes remain usable when their primary files are cold.
    global.insert(global.end(), hot.begin(), hot.end());
    global.insert(global.end(), learned.begin(), learned.end());
    // A guessed destination may reorder eligible keys, never expand eligibility.
    if (upcoming)
        return Vulkan::RecipeBackground::Plan(std::move(global), hot, chapter, learned);
    global.insert(global.end(), chapter.begin(), chapter.end());
    return Vulkan::RecipeBackground::Plan(std::move(global), hot, learned, chapter);
}
void DataBase::LoadRecipeBackgroundKey(const std::string& name, std::vector<u8>& bytes) {
    bytes.clear();
    if (!IsOpened() || !LevelRecipes::ValidKey(name)) return;
    if (level_recipe && level_recipe->LoadBackgroundKey(name, bytes)) return;
    const auto path = cache_path / name;
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || !size || size > 64 * 1024 * 1024 || !LevelRecipes::SafePath(path)) return;
    std::ifstream file{path, std::ios::binary};
    bytes.resize(size);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) bytes.clear();
}

void DataBase::Open(std::span<const u8> profile,
                    const std::function<bool(std::span<const u8>)>& matches) {
    if (opened) {
        return;
    }

    const auto& game_info = Common::ElfInfo::Instance();

    using namespace Common::FS;
    ar_is_read_only = true;
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        std::scoped_lock zip_lock{zip_mutex};
        mz_zip_zero_struct(&zip_ar);

        cache_path = GetUserPath(PathType::CacheDir) /
                     std::filesystem::path{std::string{game_info.GameSerial()} +
                         Shader::GeometryCapture::CacheSuffix() + Shader::OrderReflectionCacheSuffix() +
                         Shader::OrderSsboBarrierSuffix() +
                         Vulkan::ShaderVariant::CacheSuffix}.replace_extension(".zip");

        if (!mz_zip_reader_init_file(&zip_ar, cache_path.string().c_str(),
                                     MZ_ZIP_FLAG_READ_ALLOW_WRITING) ||
            !mz_zip_validate_archive(&zip_ar, 0)) {
            LOG_INFO(Render, "Cache archive {} is not found or archive is corrupted",
                     cache_path.string().c_str());
            mz_zip_reader_end(&zip_ar);
            if (std::filesystem::exists(cache_path)) {
                LOG_WARNING(Render, "Preserving unreadable cache archive; persistence disabled");
                return;
            }
            if (!mz_zip_writer_init_file(&zip_ar, cache_path.string().c_str(), 0)) return;
            ar_is_read_only = false;
        }
    } else {
        const char* shader_dir = std::getenv("ORDER1886_SHADER_DIR");
        cache_path = (shader_dir && *shader_dir
                          ? std::filesystem::path{reinterpret_cast<const char8_t*>(shader_dir)} / "pipelines"
                          : GetUserPath(PathType::CacheDir)) / game_info.GameSerial();
        cache_path += Shader::GeometryCapture::Enabled()
                          ? Shader::GeometryCapture::CacheSuffix()
                          : std::string{Shader::OrderReflectionCacheSuffix()};
        cache_path += Shader::OrderSsboBarrierSuffix();
        cache_path += Vulkan::ShaderVariant::CacheSuffix;
        // Chosen before the IO queue opens: nothing has read or written either folder yet.
        const auto base = cache_path;
        cache_path = SelectPipelineStore(base, profile, matches);
        if (cache_path != base) {
            std::printf("Pipeline cache: the stored profile is another GPU's or driver's; using %s\n",
                        cache_path.filename().string().c_str());
        }
        const char* root = shader_dir && *shader_dir ? shader_dir : std::getenv("ORDER1886_USER_DIR");
        if (!profile.empty() && root && *root) {
            NotePipelineStore(std::filesystem::path{reinterpret_cast<const char8_t*>(root)}, base,
                              cache_path);
        }
        if (!std::filesystem::exists(cache_path)) {
            std::filesystem::create_directories(cache_path);
        }
    }

    static std::once_flag exit_hook;
    std::call_once(exit_hook, [] {
        std::atexit([] { DataBase::Instance().Close(); });
    });
    if (Vulkan::RecipeBackground::Enabled())
        io_queue.Open([] { Common::SetCurrentThreadName("shadPS4:PipelineCacheIO"); },
                      RetryPendingRecipe, FlushPendingRecipeJournals);
    else
        io_queue.Open([] { Common::SetCurrentThreadName("shadPS4:PipelineCacheIO"); });
    opened = true;
}

void DataBase::Close() {
    recipe_recording.store(false, std::memory_order_release);
    if (!IsOpened()) {
        return;
    }

    // A Save racing past IsOpened still meets the queue's locked acceptance gate.
    opened = false;
    const auto drain_start = std::chrono::steady_clock::now();
    io_queue.Close();
    const auto stats = io_queue.Snapshot();
    std::printf("Cache IO: accepted=%zu completed=%zu rejected=%zu failed=%zu drained=1\n",
                stats.accepted, stats.completed, stats.rejected, stats.failed);
    if (Vulkan::RecipeBackground::Enabled()) {
        size_t pending = 0;
        std::scoped_lock lock{pending_stores_mutex};
        for (const auto& entry : pending_stores) pending += entry.store->PendingCount();
        const auto elapsed = std::chrono::steady_clock::now() - drain_start;
        std::printf("Recipe IO: hot_refused=%zu deferred_refused=%zu duplicates=%zu pending_exit=%zu "
                    "deferred_saved_for_retry=%zu join_ms=%.3f\n",
                    stats.hot_refused, stats.deferred_refused, stats.deferred_duplicates, pending,
                    stats.deferred_saved_for_retry, std::chrono::duration<double, std::milli>(elapsed).count());
        std::fflush(stdout);
        pending_stores.clear(); // failed keys remain in the durable per-level journal
    }

    if (EmulatorSettings.IsPipelineCacheArchived()) {
        std::scoped_lock zip_lock{zip_mutex};
        if (!ar_is_read_only) {
            mz_zip_writer_finalize_archive(&zip_ar);
            mz_zip_writer_end(&zip_ar);
        }
    }

    opened = false;
    LOG_INFO(Render, "Cache dumped");
}

template <typename T>
bool WriteVector(const BlobType type, std::filesystem::path&& path_, std::vector<T>&& v) {
    const auto bytes = v.size() * sizeof(T);
    auto request = std::packaged_task<void()>{[type, path = std::move(path_), data = std::move(v)]() mutable {
        path.replace_extension(GetBlobFileExtension(type));
        if (EmulatorSettings.IsPipelineCacheArchived()) {
            std::scoped_lock zip_lock{zip_mutex};
            if (ar_is_read_only || !mz_zip_writer_add_mem(&zip_ar, path.string().c_str(), data.data(),
                                                        data.size() * sizeof(T), MZ_BEST_COMPRESSION))
                throw std::runtime_error{"failed cache archive write"};
        } else {
            // The IO queue serializes writers. Existing blobs survive a failed write.
            using namespace Common::FS;
            auto temp = path;
            temp += ".tmp";
            {
                const auto file = IOFile{temp, FileAccessMode::Create};
                if (!file.IsOpen() || file.Write(data) != data.size() || !file.Flush())
                    throw std::runtime_error{"failed cache blob write"};
            }
#ifdef _WIN32
            if (!MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
                throw std::runtime_error{"failed cache blob replacement"};
#else
            std::error_code error;
            std::filesystem::rename(temp, path, error);
            if (error) throw std::runtime_error{"failed cache blob replacement"};
#endif
        }
    }};
    return io_queue.Submit(std::move(request), bytes);
}

namespace {
// Owned by the caller walking this recipe. Jobs on other threads are excluded.
// The named spans partition primary plain-file reads only. This is independent
// of per-frame counters and of the background reader's elapsed times.
struct RecipeReadTimes {
    using Clock = std::chrono::steady_clock;
    u64 calls{}, bytes{};
    Clock::duration opening{}, sizing{}, copying{}, closing{};
    void Report() const {
        const auto ms = [](Clock::duration t) {
            return std::chrono::duration<double, std::milli>(t).count();
        };
        std::printf("Recipe reads: count=%llu bytes=%llu open_ms=%.3f size_ms=%.3f "
                    "copy_ms=%.3f close_ms=%.3f\n",
                    (unsigned long long)calls, (unsigned long long)bytes,
                    ms(opening), ms(sizing), ms(copying), ms(closing));
    }
};
thread_local RecipeReadTimes* recipe_times{};
struct ReadWindow {
    RecipeReadTimes times;
    RecipeReadTimes* previous{recipe_times};
    ReadWindow() {
        const char* path = std::getenv("ORDER1886_STAGE_TRACE");
        if (path && *path) recipe_times = &times;
    }
    ~ReadWindow() {
        if (recipe_times == &times) times.Report();
        recipe_times = previous;
    }
};
} // namespace

template <typename T>
void LoadVector(BlobType type, std::filesystem::path& path, std::vector<T>& v) {
    using namespace Common::FS;
    path.replace_extension(GetBlobFileExtension(type));
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        std::scoped_lock zip_lock{zip_mutex};
        if (!DataBase::Instance().IsOpened()) return;
        int index{-1};
        index = mz_zip_reader_locate_file(&zip_ar, path.string().c_str(), nullptr, 0);
        if (index < 0) {
            LOG_WARNING(Render, "File {} is not found in the archive", path.string().c_str());
            return;
        }
        mz_zip_archive_file_stat stat{};
        mz_zip_reader_file_stat(&zip_ar, index, &stat);
        v.resize(stat.m_uncomp_size / sizeof(T));
        mz_zip_reader_extract_to_mem(&zip_ar, index, v.data(), stat.m_uncomp_size, 0);
    } else {
        using Clock = RecipeReadTimes::Clock;
        auto* times = recipe_times;
        auto then = times ? Clock::now() : Clock::time_point{};
        auto mark = [&](Clock::duration& bucket) {
            const auto now = Clock::now();
            bucket += now - then;
            then = now;
        };
        {
            const auto file = IOFile{path, FileAccessMode::Read};
            if (times) mark(times->opening);
            const auto length = file.GetSize();
            if (times) mark(times->sizing);
            v.resize(length / sizeof(T));
            file.Read(v);
            if (times) mark(times->copying);
        }
        if (times) {
            mark(times->closing);
            times->bytes += v.size() * sizeof(T);
            ++times->calls;
        }
    }
}

bool DataBase::Save(BlobType type, const std::string& name, std::vector<u8>&& data) {
    if (!opened) {
        return false;
    }

    auto path = EmulatorSettings.IsPipelineCacheArchived() ? std::filesystem::path{name}
                                                           : cache_path / name;
    return WriteVector(type, std::move(path), std::move(data));
}

bool DataBase::Save(BlobType type, const std::string& name, std::vector<u32>&& data) {
    if (!opened) {
        return false;
    }

    auto path = EmulatorSettings.IsPipelineCacheArchived() ? std::filesystem::path{name}
                                                           : cache_path / name;
    return WriteVector(type, std::move(path), std::move(data));
}

void DataBase::Load(BlobType type, const std::string& name, std::vector<u8>& data) {
    if (!opened) {
        return;
    }

    auto path = EmulatorSettings.IsPipelineCacheArchived() ? std::filesystem::path{name}
                                                           : cache_path / name;
    path.replace_extension(GetBlobFileExtension(type));
    if (level_recipe) {
        std::error_code error;
        if (!std::filesystem::exists(path, error) && !error &&
            level_recipe->LoadBlob(path.filename().string(), data)) return;
    }
    LoadVector(type, path, data);
    if (data.empty() && level_recipe)
        level_recipe->LoadBlob(path.filename().string(), data);
}

void DataBase::Load(BlobType type, const std::string& name, std::vector<u32>& data) {
    if (!opened) {
        return;
    }

    auto path = EmulatorSettings.IsPipelineCacheArchived() ? std::filesystem::path{name}
                                                           : cache_path / name;
    path.replace_extension(GetBlobFileExtension(type));
    if (level_recipe) {
        std::error_code error;
        std::vector<u8> bytes;
        if (!std::filesystem::exists(path, error) && !error &&
            level_recipe->LoadBlob(path.filename().string(), bytes) && bytes.size() % sizeof(u32) == 0) {
            data.resize(bytes.size() / sizeof(u32));
            std::memcpy(data.data(), bytes.data(), bytes.size());
            return;
        }
    }
    LoadVector(type, path, data);
    if (data.empty() && level_recipe) {
        std::vector<u8> bytes;
        if (level_recipe->LoadBlob(path.filename().string(), bytes) && bytes.size() % sizeof(u32) == 0) {
            data.resize(bytes.size() / sizeof(u32));
            std::memcpy(data.data(), bytes.data(), bytes.size());
        }
    }
}

size_t DataBase::CountBlobs(BlobType type) {
    if (type == BlobType::PipelineKey && LevelRecipeSize()) return LevelRecipeSize();
    const auto& ext = GetBlobFileExtension(type);
    size_t count = 0;
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        std::scoped_lock zip_lock{zip_mutex};
        if (!opened) return 0;
        const auto num_files = mz_zip_reader_get_num_files(&zip_ar);
        for (int index = 0; index < num_files; ++index) {
            std::array<char, MZ_ZIP_MAX_ARCHIVE_FILENAME_SIZE> file_name{};
            mz_zip_reader_get_filename(&zip_ar, index, file_name.data(), file_name.size());
            count += std::string{file_name.data()}.ends_with(ext);
        }
        return count;
    }
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator{cache_path, error}) {
        count += entry.path().extension().string().ends_with(ext);
    }
    return count;
}

bool DataBase::ConcurrentReads() const {
    return !EmulatorSettings.IsPipelineCacheArchived();
}

void DataBase::ForEachBlob(BlobType type, const std::function<void(std::vector<u8>&& data)>& func,
                           const std::function<bool()>& stop) {
    if (type == BlobType::PipelineKey && LevelRecipeSize()) {
        ReadWindow window;
        for (const auto& key : level_recipe->Keys()) {
            if (stop && stop()) return;
            std::vector<u8> data;
            if (level_recipe->WasResident(key)) continue;
            Load(type, key, data);
            if (!data.empty()) func(std::move(data));
        }
        return;
    }
    const auto& ext = GetBlobFileExtension(type);
    if (EmulatorSettings.IsPipelineCacheArchived()) {
        std::scoped_lock zip_lock{zip_mutex};
        if (!opened) return;
        const auto num_files = mz_zip_reader_get_num_files(&zip_ar);
        for (int index = 0; index < num_files; ++index) {
            std::array<char, MZ_ZIP_MAX_ARCHIVE_FILENAME_SIZE> file_name{};
            file_name.fill(0);
            mz_zip_reader_get_filename(&zip_ar, index, file_name.data(), file_name.size());
            if (std::string{file_name.data()}.ends_with(ext)) {
                mz_zip_archive_file_stat stat{};
                mz_zip_reader_file_stat(&zip_ar, index, &stat);
                std::vector<u8> data(stat.m_uncomp_size);
                mz_zip_reader_extract_to_mem(&zip_ar, index, data.data(), data.size(), 0);
                func(std::move(data));
            }
        }
    } else {
        for (const auto& file_name : std::filesystem::directory_iterator{cache_path}) {
            if (stop && stop()) {
                return;
            }
            if (file_name.path().extension().string().ends_with(ext)) {
                using namespace Common::FS;
                const auto& file = IOFile{file_name, FileAccessMode::Read};
                if (file.IsOpen()) {
                    std::vector<u8> data(file.GetSize());
                    file.Read(data);
                    func(std::move(data));
                }
            }
        }
    }
}

void DataBase::Clear() {
    if (!opened || EmulatorSettings.IsPipelineCacheArchived()) {
        return;
    }
    std::error_code ec;
    u64 removed = 0;
    for (const auto& entry : std::filesystem::directory_iterator(cache_path, ec)) {
        if (entry.is_regular_file(ec) && std::filesystem::remove(entry.path(), ec)) {
            ++removed;
        }
    }
    LOG_WARNING(Render, "Pipeline cache cleared ({} files): it is rebuilt for this build", removed);
}

void DataBase::FinishPreload() {
    std::scoped_lock zip_lock{zip_mutex};
    if (opened && EmulatorSettings.IsPipelineCacheArchived() && ar_is_read_only) {
        mz_zip_writer_init_from_reader(&zip_ar, cache_path.string().c_str());
        ar_is_read_only = false;
    }
}

} // namespace Storage
