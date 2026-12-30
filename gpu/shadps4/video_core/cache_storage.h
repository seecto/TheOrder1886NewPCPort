// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/path_util.h"
#include "common/singleton.h"
#include "common/types.h"

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace Storage {
class LevelRecipes;

enum class BlobType : u32 {
    ShaderMeta,
    ShaderBinary,
    PipelineKey,
    ShaderProfile,
};

class DataBase {
public:
    static DataBase& Instance() {
        return *Common::Singleton<DataBase>::Instance();
    }

    /// Opens the pipeline store. With a profile, a store that holds another one is left alone and
    /// this device gets a sibling folder (order_pipeline_store.h).
    void Open(std::span<const u8> profile = {},
              const std::function<bool(std::span<const u8>)>& matches = {});
    void Close();
    [[nodiscard]] bool IsOpened() const {
        return opened;
    }
    void FinishPreload();
    /// removes every cached blob (an incompatible cache is rebuilt, not ignored).
    void Clear();

    bool Save(BlobType type, const std::string& name, std::vector<u8>&& data);
    bool Save(BlobType type, const std::string& name, std::vector<u32>&& data);

    void Load(BlobType type, const std::string& name, std::vector<u8>& data);
    void Load(BlobType type, const std::string& name, std::vector<u32>& data);

    /// `stop` returning true ends the walk early (background warm-up at exit).
    void ForEachBlob(BlobType type, const std::function<void(std::vector<u8>&& data)>& func,
                     const std::function<bool()>& stop = {});
    /// blobs are plain files written beside and renamed into place, so other threads
    /// may read them while the IO thread saves (the zip archive cannot).
    [[nodiscard]] bool ConcurrentReads() const;
    /// number of blobs ForEachBlob visits (the loading screen's total).
    size_t CountBlobs(BlobType type);

    void ConfigureLevelRecipes(std::string_view compatibility, std::span<const u8> profile,
                              const std::function<bool(std::span<const u8>)>& matches);
    void BeginLevelRecipeRecording();
    // GPU command thread only. Accepted IO jobs retain their original store.
    using ResidentCheck = std::function<bool(const std::string&, std::vector<u8>&&)>;
    bool SelectLevelRecipes(std::string_view level, const ResidentCheck& resident = {});
    size_t ResidentRecipeCount() const;
    void PauseLevelRecipeRecording() { recipe_recording.store(false, std::memory_order_release); }
    bool IsRecordingLevelRecipes() const {
        return recipe_recording.load(std::memory_order_relaxed);
    }
    size_t LevelRecipeSize() const;
    /// Shader build: opens `store` on the recipe folder this run reads; empty if unavailable.
    std::filesystem::path OpenRecipeStore(LevelRecipes& store);
    bool HasLevelRecipes() const { return bool(level_recipe); }
    const std::string& LevelRecipeLevel() const { return recipe_level; }
    // Called on native key use/creation. Its accepted IO job runs after prior
    // stage/key persistence jobs and survives Close's admission gate.
    void RecordLevelPipeline(std::string key, std::span<const u64> stages, bool deferred = false);
    // Called only by the optional recipe worker while the selected owner is stable.
    std::optional<std::vector<std::string>> RecipeBackgroundKeys(
        std::span<const std::string> chapter_levels, const std::function<bool()>& stop = {});
    void LoadRecipeBackgroundKey(const std::string& name, std::vector<u8>& bytes);
    bool WaitForRecipeBackgroundIO(const std::function<bool()>& stop);

private:
    std::filesystem::path cache_path{};
    std::atomic<bool> opened{};
    bool recipe_configured{};
    std::filesystem::path recipe_root;
    std::string recipe_compatibility;
    std::vector<u8> recipe_profile;
    std::function<bool(std::span<const u8>)> recipe_matches;
    std::string recipe_level;
    std::shared_ptr<LevelRecipes> level_recipe;
    std::atomic<bool> recipe_recording{};
};

} // namespace Storage
