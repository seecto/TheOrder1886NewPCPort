// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/order_level_recipes.h"
#include "video_core/order_level_identity.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <sstream>
#include <xxhash.h>
#ifdef _WIN32
#include <windows.h>
#endif

namespace Storage {
namespace {
constexpr std::array<u8, 8> Magic{'O', 'R', 'D', 'L', 'R', 'C', '0', '1'};
constexpr u64 MaxBlob = 64 * 1024 * 1024; // parser bound, not a capture/storage quota
constexpr std::string_view IndexHeader = "ORDER1886_LEVEL_RECIPE_1";
constexpr std::string_view PendingHeader = "ORDER1886_LEVEL_RECIPE_PENDING_1";

bool PlainPath(const std::filesystem::path& path) {
    // These are owned cache files, but refuse redirected ancestors/temporaries.
    for (auto p = std::filesystem::absolute(path); !p.empty(); p = p.parent_path()) {
#ifdef _WIN32
        // Windows symlinks and junctions are both reparse points. A second
        // symlink_status opens every ancestor again for each pipeline key.
        const auto attributes = GetFileAttributesW(p.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            const auto reason = GetLastError();
            if (reason != ERROR_FILE_NOT_FOUND && reason != ERROR_PATH_NOT_FOUND)
                return false;
        } else if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            return false;
        }
#else
        std::error_code error;
        if (std::filesystem::is_symlink(std::filesystem::symlink_status(p, error)))
            return false;
#endif
        if (p == p.parent_path())
            break;
    }
    return true;
}

void Put(std::vector<u8>& output, u64 value) {
    for (unsigned i = 0; i < 8; ++i)
        output.push_back(u8(value >> (i * 8)));
}
u64 Get(const u8* p) {
    u64 value{};
    for (unsigned i = 0; i < 8; ++i)
        value |= u64(p[i]) << (i * 8);
    return value;
}

bool Read(const std::filesystem::path& path, std::vector<u8>& bytes) {
    bytes.clear();
    if (!PlainPath(path))
        return false;
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size < 24 || size > MaxBlob + 24)
        return false;
    std::ifstream file{path, std::ios::binary};
    std::array<u8, 24> header{};
    if (!file.read(reinterpret_cast<char*>(header.data()), header.size()) ||
        !std::equal(Magic.begin(), Magic.end(), header.begin()) ||
        Get(header.data() + 8) != size - 24)
        return false;
    std::vector<u8> payload(size - 24);
    if (!file.read(reinterpret_cast<char*>(payload.data()), payload.size()) ||
        XXH3_64bits(payload.data(), payload.size()) != Get(header.data() + 16))
        return false;
    bytes = std::move(payload);
    return true;
}

bool Write(const std::filesystem::path& path, std::span<const u8> bytes) {
    if (bytes.empty() || bytes.size() > MaxBlob || !PlainPath(path))
        return false;
    static std::atomic<u64> sequence{};
    auto temporary = path;
    temporary += ".tmp-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
                 std::to_string(sequence++);
    if (std::filesystem::exists(temporary) || !PlainPath(temporary))
        return false;
    bool created = false;
    const auto remove_own_temporary = [&] {
        if (created) {
            std::error_code error;
            std::filesystem::remove(temporary, error);
        }
    };
    std::vector<u8> header(Magic.begin(), Magic.end());
    Put(header, bytes.size());
    Put(header, XXH3_64bits(bytes.data(), bytes.size()));
    {
        std::ofstream file{temporary, std::ios::binary | std::ios::trunc};
        if (!file)
            return false;
        created = true;
        file.write(reinterpret_cast<const char*>(header.data()), header.size());
        file.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        file.flush();
        if (!file) {
            file.close();
            remove_own_temporary();
            return false;
        }
    }
    bool replaced{};
#ifdef _WIN32
    replaced = MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
    std::error_code error;
    std::filesystem::rename(temporary, path, error);
    replaced = !error;
#endif
    if (!replaced)
        remove_own_temporary();
    return replaced;
}

bool Hex(std::string_view value) {
    return value.size() == 18 && value.substr(0, 2) == "0x" &&
           value.substr(2).find_first_not_of("0123456789abcdef") == std::string_view::npos;
}
} // namespace

bool LevelRecipes::ValidComponent(std::string_view value) {
    return !value.empty() && value.size() <= 160 && value.front() != '.' &&
           value.find_first_not_of(
               "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.") ==
               std::string_view::npos;
}

bool LevelRecipes::ReadEnvelope(const std::filesystem::path& path, std::vector<u8>& bytes) {
    return Read(path, bytes);
}

// A speculative priority only. Never pass this to game entry, recording or
// native level selection. Unknown save layouts simply use the ordinary queue.
std::string_view LevelRecipes::ContinueHint(const std::filesystem::path& state) try {
    if (!state.is_absolute()) return {};
    const auto root = state / "savedata" / "1" / "CUSA00035";
    auto prefix = [&](const char* slot, auto& buffer) {
        const auto file = root / slot / "SYSTEM.DAT";
        std::error_code error;
        if (!PlainPath(file) || !std::filesystem::is_regular_file(file, error) ||
            std::filesystem::file_size(file, error) != 102400 || error) return false;
        std::ifstream input{file, std::ios::binary};
        return bool(input.read(reinterpret_cast<char*>(buffer.data()), buffer.size()));
    };
    std::array<u8, 84> profile{};
    std::array<u8, 212> playthrough{};
    if (!prefix("Profile", profile) || !prefix("Playthrough00", playthrough)) return {};
    const auto hash = Get(profile.data() + 76);
    const auto name = Vulkan::OrderLevelIdentity::Name(hash);
    if (name.empty() || name == "mnu_010_begin") return {};
    for (size_t offset = 12; offset + 8 <= playthrough.size(); offset += 24)
        if (Get(playthrough.data() + offset) == hash) return name;
    return {};
} catch (const std::filesystem::filesystem_error&) {
    return {};
}

bool LevelRecipes::SafePath(const std::filesystem::path& path) {
    return PlainPath(path);
}

bool LevelRecipes::ValidKey(std::string_view value) {
    return value.size() == 24 && (value.substr(0, 2) == "g_" || value.substr(0, 2) == "c_") &&
           Hex(value.substr(2, 18)) && value.substr(20) == ".key";
}

bool LevelRecipes::ValidBlob(std::string_view value) {
    if (value == "profile.bin" || ValidKey(value))
        return true;
    return (value.size() == 22 || value.size() == 23) && Hex(value.substr(0, 18)) &&
           (value.substr(18) == ".meta" || value.substr(18) == ".spv");
}

// The sole background reader and the HOT configure job never overlap on the
// same store. Transition takes this snapshot after draining the old reader.
// Retain only a bounded set of checked key envelopes, never shaders or metadata.
void LevelRecipes::RememberKey(const std::string& name, const std::vector<u8>& bytes) {
    constexpr size_t limit = 24 * 1024 * 1024;
    if (!retain_keys || bytes.empty() || bytes.size() > 8192 || checked_keys.size() >= 16384 ||
        bytes.size() > limit - checked_bytes) return;
    if (checked_keys.try_emplace(name, bytes).second) checked_bytes += bytes.size();
}

LevelRecipes::ResidentSet LevelRecipes::TakeResident(const ResidentCheck& check) {
    ResidentSet result;
    if (check && enabled) {
        result.reserve(checked_keys.size());
        for (auto& [name, bytes] : checked_keys)
            if (check(name, std::move(bytes))) result.insert(name);
    }
    checked_keys.clear();
    checked_bytes = 0;
    return result;
}

bool LevelRecipes::Configure(const std::filesystem::path& root, std::string_view name_space,
                             std::string_view compatibility, std::string_view level,
                             std::span<const u8> profile, const ProfileMatch& matches,
                             const ResidentSet& checked) try {
    enabled = false;
    if (!ValidComponent(name_space) || !ValidComponent(compatibility) || !ValidComponent(level) ||
        profile.empty() || profile.size() > 4096 || !matches) {
        reason = "invalid identity";
        return false;
    }
    directory = root / name_space / compatibility;
    blobs = directory / "blobs";
    index = directory / (std::string(level) + ".recipe");
    deferred_index = directory / (std::string(level) + ".background");
    pending_index = directory / (std::string(level) + ".pending");
    if (!PlainPath(blobs) || !PlainPath(index)) {
        reason = "redirected path";
        return false;
    }
    std::filesystem::create_directories(blobs);
    const auto profile_path = blobs / "profile.bin";
    if (std::filesystem::exists(profile_path)) {
        std::vector<u8> stored;
        if (!Read(profile_path, stored) || !matches(stored)) {
            reason = "incompatible or corrupt profile (preserved)";
            return false;
        }
    } else if (!Write(profile_path, profile)) {
        reason = "profile write failed";
        return false;
    }
    const char* background = std::getenv("ORDER1886_RECIPE_BACKGROUND_WARMUP");
    retain_keys = background && std::string_view{background} == "1";
    keys.clear();
    resident.clear();
    checked_keys.clear();
    checked_bytes = 0;
    committed.clear();
    seen.clear();
    if (std::filesystem::exists(index)) {
        if (std::filesystem::file_size(index) > 4 * 1024 * 1024) {
            reason = "recipe index parser bound";
            return false;
        }
        std::ifstream file{index, std::ios::binary};
        std::string line;
        if (!std::getline(file, line) || line != IndexHeader) {
            reason = "invalid recipe header";
            return false;
        }
        size_t count = 0;
        while (std::getline(file, line)) {
            if (file.eof())
                break; // an interrupted trailing append is not committed
            if (++count > 65536) {
                reason = "recipe index parser bound";
                return false;
            }
            std::vector<u8> key_bytes;
            if (!ValidKey(line) || committed.contains(line) || resident.contains(line)) continue;
            if (checked.contains(line)) {
                resident.insert(line);
            } else {
                if (!Read(blobs / line, key_bytes)) continue;
                RememberKey(line, key_bytes);
                committed.insert(line);
            }
            keys.push_back(line);
        }
    }
    deferred_keys.clear();
    if (retain_keys)
        deferred_keys = ReadKeys(deferred_index, false);
    // Names are scheduling hints only. Opening thousands of envelopes here
    // delayed the title's first flip and repeated the background reader's IO.
    deferred_indexed = {deferred_keys.begin(), deferred_keys.end()};
    deferred_committed.clear();
    deferred_seen.clear();
    pending.clear(); pending_attempted.clear(); pending_journal.clear();
    if (background && std::string_view{background} == "1" && !ReadPending()) {
        reason = "invalid pending journal (preserved)";
        return false;
    }
    enabled = true;
    reason = "ready";
    return true;
} catch (const std::filesystem::filesystem_error&) {
    reason = "filesystem unavailable";
    return false;
}

std::vector<std::string> LevelRecipes::Keys() const {
    std::scoped_lock lock{mutex};
    return keys;
}
std::vector<std::string> LevelRecipes::ReadKeys(const std::filesystem::path& path, bool validate,
                                                 const std::function<bool()>& stop) const {
    std::vector<std::string> result;
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size > 4 * 1024 * 1024 || !PlainPath(path)) return result;
    std::ifstream file{path, std::ios::binary};
    std::string line;
    if (!std::getline(file, line) || line != IndexHeader) return result;
    std::unordered_set<std::string> unique;
    size_t count = 0;
    while (std::getline(file, line)) {
        if (file.eof()) break;
        if (++count > 65536 || (stop && stop())) return {};
        std::vector<u8> bytes;
        if (ValidKey(line) && unique.insert(line).second && (!validate || Read(blobs / line, bytes)))
            result.push_back(line);
    }
    return result;
}
std::vector<std::string> LevelRecipes::DeferredKeys() const {
    std::scoped_lock lock{mutex};
    return deferred_keys;
}
bool LevelRecipes::LoadBackgroundKey(std::string_view name, std::vector<u8>& bytes) {
    bytes.clear();
    if (!ValidKey(name) || !LoadBlob(name, bytes)) return false;
    std::scoped_lock lock{mutex};
    RememberKey(std::string(name), bytes);
    if (resident.contains(std::string(name))) committed.emplace(name);
    if (auto it = deferred_indexed.find(std::string(name)); it != deferred_indexed.end())
        deferred_committed.insert(*it);
    return true;
}
std::vector<std::string> LevelRecipes::UpcomingKeys(std::string_view level,
                                                     const std::function<bool()>& stop) const {
    if (!enabled || !ValidComponent(level)) return {};
    return ReadKeys(directory / (std::string(level) + ".recipe"), false, stop);
}
std::vector<std::string> LevelRecipes::RelatedKeys(std::string_view level,
                                                   const std::function<bool()>& stop) const {
    if (!enabled || !ValidComponent(level)) return {};
    auto result = ReadKeys(directory / (std::string(level) + ".recipe"), true, stop);
    auto deferred = ReadKeys(directory / (std::string(level) + ".background"), true, stop);
    result.insert(result.end(), deferred.begin(), deferred.end());
    return result;
}
bool LevelRecipes::Reserve(std::string_view key, bool deferred) {
    if (!enabled || !ValidKey(key))
        return false;
    std::scoped_lock lock{mutex};
    if (deferred) {
        if (committed.contains(std::string(key)) || deferred_committed.contains(std::string(key)))
            return false;
        return deferred_seen.insert(std::string(key)).second;
    }
    return seen.insert(std::string(key)).second;
}
void LevelRecipes::Retry(std::string_view key, bool deferred) {
    std::scoped_lock lock{mutex};
    (deferred ? deferred_seen : seen).erase(std::string(key));
}
bool LevelRecipes::StoreBlob(std::string_view name, std::span<const u8> bytes) {
    if (!enabled || !ValidBlob(name))
        return false;
    std::vector<u8> previous;
    if (Read(blobs / name, previous) && previous.size() == bytes.size() &&
        std::equal(previous.begin(), previous.end(), bytes.begin()))
        return true;
    return Write(blobs / name, bytes);
}
bool LevelRecipes::LoadBlob(std::string_view name, std::vector<u8>& bytes) const {
    bytes.clear();
    return enabled && ValidBlob(name) && Read(blobs / name, bytes);
}
bool LevelRecipes::CapturePipeline(std::string_view key, std::span<const u64> stages,
                                   const BlobReader& read, bool deferred) try {
    if (!enabled || !ValidKey(key) || !read || stages.size() > 16 ||
        std::none_of(stages.begin(), stages.end(), [](u64 value) { return value != 0; })) {
        Retry(key, deferred);
        return false;
    }
    const auto copy = [&](std::string_view name) {
        std::vector<u8> bytes;
        if (!read(name, bytes))
            bytes.clear();
        if (bytes.empty())
            LoadBlob(name, bytes);
        return !bytes.empty() && StoreBlob(name, bytes);
    };
    bool complete = true;
    for (u64 stage : stages) {
        if (!stage)
            continue;
        char stem[19];
        std::snprintf(stem, sizeof(stem), "0x%016llx", static_cast<unsigned long long>(stage));
        complete = copy(std::string(stem) + ".meta") && complete;
        complete = copy(std::string(stem) + ".spv") && complete;
    }
    complete = copy(key) && complete;
    if (complete && CommitKey(key, deferred)) {
        CompletePending(key);
        return true;
    }
    Retry(key, deferred);
    return false;
} catch (...) {
    Retry(key, deferred);
    throw;
}

bool LevelRecipes::QueuePending(std::string_view key, std::span<const u64> stages) {
    if (!enabled || !ValidKey(key) || stages.empty() || stages.size() > 16 ||
        std::none_of(stages.begin(), stages.end(), [](u64 value) { return value != 0; })) return false;
    std::scoped_lock lock{mutex};
    const std::string name{key};
    if (pending.contains(name))
        return true;
    if (pending.size() >= 65536) return false; // matches the known-key inventory parser bound
    pending.emplace(name, std::vector<u64>{stages.begin(), stages.end()});
    std::string record = "+ " + name;
    for (auto stage : stages) {
        char hex[19];
        std::snprintf(hex, sizeof(hex), "0x%016llx", static_cast<unsigned long long>(stage));
        record += " " + std::string{hex};
    }
    pending_journal.push_back(record + "\n");
    return true;
}

std::optional<LevelRecipes::PendingCapture> LevelRecipes::NextPending() {
    std::scoped_lock lock{mutex};
    for (const auto& [key, stages] : pending)
        if (pending_attempted.insert(key).second) return PendingCapture{key, stages};
    return {}; // failed graphs remain durable, retried on a later load instead of spinning
}

void LevelRecipes::CompletePending(std::string_view key) {
    std::scoped_lock lock{mutex};
    const std::string name{key};
    if (pending.erase(name)) {
        pending_attempted.erase(name);
        pending_journal.push_back("- " + name + "\n");
    }
}

size_t LevelRecipes::PendingCount() const {
    std::scoped_lock lock{mutex};
    return pending.size();
}

bool LevelRecipes::FlushPending() {
    std::unique_lock lock{mutex};
    if (pending_journal.empty()) return true;
    const auto journal = pending_journal;
    lock.unlock(); // no GPU-thread Reserve/Commit waits for filesystem IO
    if (!PlainPath(pending_index)) return false;
    std::error_code error;
    const bool exists = std::filesystem::exists(pending_index, error);
    if (error) return false;
    bool tail = false;
    if (exists) {
        std::ifstream input{pending_index, std::ios::binary};
        input.seekg(-1, std::ios::end);
        char last{};
        if (input.get(last)) tail = last != '\n';
    }
    std::ofstream file{pending_index, std::ios::binary | std::ios::app};
    if (!file) return false;
    if (!exists) file << PendingHeader << '\n';
    if (tail) file << " !incomplete\n"; // never promote an unterminated valid-looking record
    for (const auto& line : journal) file << line;
    file.flush();
    if (!file) return false;
    lock.lock();
    pending_journal.erase(pending_journal.begin(), pending_journal.begin() + journal.size());
    return true;
}

bool LevelRecipes::ReadPending() {
    std::error_code error;
    if (!std::filesystem::exists(pending_index, error)) return !error;
    if (error || !PlainPath(pending_index) || std::filesystem::file_size(pending_index, error) > MaxBlob || error)
        return false;
    std::ifstream file{pending_index, std::ios::binary};
    std::string line;
    if (!std::getline(file, line) || line != PendingHeader) return false;
    while (std::getline(file, line)) {
        if (file.eof()) break; // do not commit an interrupted append
        if (line.ends_with(" !incomplete")) continue;
        std::istringstream fields{line};
        char action{};
        std::string key, word;
        if (!(fields >> action >> key) || !ValidKey(key)) return false;
        if (action == '-') {
            if (fields >> word) return false;
            pending.erase(key);
            continue;
        }
        if (action != '+') return false;
        std::vector<u64> stages;
        while (fields >> word) {
            if (stages.size() == 16 || !Hex(word)) return false;
            u64 value{};
            const auto parsed = std::from_chars(word.data() + 2, word.data() + word.size(), value, 16);
            if (parsed.ec != std::errc{} || parsed.ptr != word.data() + word.size()) return false;
            stages.push_back(value);
        }
        if (stages.empty() || std::none_of(stages.begin(), stages.end(), [](u64 value) { return value != 0; }))
            return false;
        pending[key] = std::move(stages);
        if (pending.size() > 65536) return false;
    }
    return !file.bad();
}

bool LevelRecipes::CommitKey(std::string_view key, bool deferred) {
    const auto& destination = deferred ? deferred_index : index;
    std::vector<u8> payload;
    if (!ValidKey(key) || !LoadBlob(key, payload) || !PlainPath(destination))
        return false;
    std::scoped_lock lock{mutex};
    auto& published = deferred ? deferred_committed : committed;
    auto& ordered = deferred ? deferred_keys : keys;
    // A device hit did not inspect the on-disk envelope during selection.
    // A successful read or repair now confirms its existing HOT index entry.
    if (resident.contains(std::string(key))) {
        committed.emplace(key);
        return true;
    }
    if (deferred && committed.contains(std::string(key))) return true;
    if (published.contains(std::string(key)))
        return true;
    if (deferred && deferred_indexed.contains(std::string(key))) {
        // Repaired a missing/corrupt envelope from the primary source. Its
        // original index entry is now usable without a duplicate append.
        published.insert(std::string(key));
        return true;
    }
    const bool exists = std::filesystem::exists(destination);
    bool tail = false;
    if (exists) {
        std::ifstream input{destination, std::ios::binary};
        input.seekg(-1, std::ios::end);
        char last{};
        if (input.get(last))
            tail = last != '\n';
    }
    std::ofstream file{destination, std::ios::binary | std::ios::app};
    if (!file)
        return false;
    if (!exists)
        file << IndexHeader << '\n';
    if (tail)
        file << '\n';
    file << key << '\n';
    file.flush();
    if (!file)
        return false;
    published.insert(std::string(key));
    if (deferred) deferred_indexed.insert(std::string(key));
    ordered.emplace_back(key);
    return true;
}
} // namespace Storage
