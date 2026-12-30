// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "common/types.h"
#include <filesystem>
#include <functional>
#include <mutex>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace Storage {
// CPU storage only. The renderer still validates every profile, stage, variant
// and pipeline before building anything from these derived private records.
class LevelRecipes {
  public:
    // A transition may skip only keys whose validated envelope resolved to
    // an existing native pipeline on this same device. Never build from this hint.
    using ResidentCheck = std::function<bool(const std::string&, std::vector<u8>&&)>;
    using ResidentSet = std::unordered_set<std::string>;
    ResidentSet TakeResident(const ResidentCheck& check);
    bool WasResident(const std::string& key) const { return resident.contains(key); }
    size_t ResidentCount() const { return resident.size(); }
    using ProfileMatch = std::function<bool(std::span<const u8>)>;
    bool Configure(const std::filesystem::path& root, std::string_view name_space,
                   std::string_view compatibility, std::string_view level,
                   std::span<const u8> profile, const ProfileMatch& matches,
                   const ResidentSet& checked = {});
    bool Enabled() const { return enabled; }
    const std::string& Reason() const { return reason; }
    std::vector<std::string> Keys() const;
    std::vector<std::string> DeferredKeys() const;
    std::vector<std::string> RelatedKeys(std::string_view level,
                                        const std::function<bool()>& stop = {}) const;
    // Ordering hints only. The primary inventory and normal read path still validate each entry.
    std::vector<std::string> UpcomingKeys(std::string_view level,
                                          const std::function<bool()>& stop = {}) const;
    bool LoadBackgroundKey(std::string_view name, std::vector<u8>& bytes);
    bool Reserve(std::string_view key, bool deferred = false);
    void Retry(std::string_view key, bool deferred = false);
    bool StoreBlob(std::string_view name, std::span<const u8> bytes);
    bool LoadBlob(std::string_view name, std::vector<u8>& bytes) const;
    using BlobReader = std::function<bool(std::string_view, std::vector<u8>&)>;
    // Complete prerequisite capture is separate from index publication.
    bool CapturePipeline(std::string_view key, std::span<const u64> stages, const BlobReader& read,
                         bool deferred = false);
    struct PendingCapture { std::string key; std::vector<u64> stages; };
    // Producers only change bounded key metadata. Only the existing IO writer
    // flushes this journal or retries a graph; no second filesystem writer.
    bool QueuePending(std::string_view key, std::span<const u64> stages);
    std::optional<PendingCapture> NextPending();
    bool FlushPending();
    size_t PendingCount() const;
    // Caller stores every prerequisite and the key before committing its index.
    bool CommitKey(std::string_view key, bool deferred = false);
    static bool ValidComponent(std::string_view value);
    static bool ValidBlob(std::string_view value);
    static bool ValidKey(std::string_view value);
    // CPU seeding uses the same envelope checksum and redirected-path guards.
    static bool ReadEnvelope(const std::filesystem::path& path, std::vector<u8>& bytes);
    static std::string_view ContinueHint(const std::filesystem::path& state);
    static bool SafePath(const std::filesystem::path& path);

  private:
    void RememberKey(const std::string& name, const std::vector<u8>& bytes);
    std::map<std::string, std::vector<u8>> checked_keys;
    size_t checked_bytes{};
    bool retain_keys{};
    ResidentSet resident;
    bool enabled{};
    std::string reason{"not configured"};
    std::filesystem::path directory, blobs, index, deferred_index, pending_index;
    bool ReadPending();
    void CompletePending(std::string_view key);
    std::vector<std::string> ReadKeys(const std::filesystem::path& path, bool validate,
                                      const std::function<bool()>& stop = {}) const;
    mutable std::mutex mutex;
    std::vector<std::string> keys;
    std::unordered_set<std::string> committed, seen;
    std::vector<std::string> deferred_keys;
    std::unordered_set<std::string> deferred_indexed, deferred_committed, deferred_seen;
    std::map<std::string, std::vector<u64>> pending;
    std::unordered_set<std::string> pending_attempted;
    std::vector<std::string> pending_journal;
};
} // namespace Storage
