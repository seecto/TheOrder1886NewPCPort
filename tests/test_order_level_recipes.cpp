// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/order_cache_io_queue.h"
#include "video_core/renderer_vulkan/order_warmup_options.h"
#include "video_core/order_level_recipes.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <fstream>

int main(int argc, char** argv) {
    if (argc == 3 && std::string_view{argv[1]} == "--reject-redirect")
        return Storage::LevelRecipes::SafePath(argv[2]) ? 1 : 0;
#ifdef _WIN32
    _putenv_s("ORDER1886_LEVEL_RECIPES", "1");
    _putenv_s("ORDER1886_PREPARE_SHADERS", "0");
#else
    setenv("ORDER1886_LEVEL_RECIPES", "1", 1);
    setenv("ORDER1886_PREPARE_SHADERS", "0", 1);
#endif
    assert(Vulkan::WarmupOptions::Blocking()); // recipe mode never enables pending-draw skipping
    using Storage::LevelRecipes;
    const auto root = std::filesystem::absolute(
        "out/recipe-store-test-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    assert(!std::filesystem::exists(root));
    const std::vector<u8> profile{1, 2, 3, 4}, data{9, 8, 7, 6};
    const auto match = [&](std::span<const u8> other) {
        return std::vector<u8>(other.begin(), other.end()) == profile;
    };
    constexpr auto key = "g_0x0123456789abcdef.key";
    constexpr auto shader = "0x0123456789abcdef.spv";
    assert(LevelRecipes::ValidKey(key) && LevelRecipes::ValidBlob(shader));
    assert(LevelRecipes::ValidBlob("0x0123456789abcdef.meta"));
    assert(!LevelRecipes::ValidBlob("../profile.bin") && !LevelRecipes::ValidKey("g_bad.key"));
    assert(!LevelRecipes::ValidComponent("../native") && !LevelRecipes::ValidComponent("x/y"));

    {
        assert(LevelRecipes::ContinueHint(root).empty());
        const auto write_slot = [&](const char* slot, size_t offset, u64 hash, size_t size = 102400) {
            const auto path = root / "savedata" / "1" / "CUSA00035" / slot;
            std::filesystem::create_directories(path);
            std::vector<u8> bytes(size);
            for (unsigned i = 0; i < 8; ++i) bytes[offset + i] = u8(hash >> (8 * i));
            std::ofstream file{path / "SYSTEM.DAT", std::ios::binary};
            assert(file.write(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        };
        constexpr u64 plaza = 0x0457a7a8dcec8f71ULL;
        write_slot("Profile", 76, plaza);
        assert(LevelRecipes::ContinueHint(root).empty());
        write_slot("Playthrough00", 60, plaza);
        assert(LevelRecipes::ContinueHint(root) == "may_020_plaza");
        write_slot("Playthrough00", 61, plaza);
        assert(LevelRecipes::ContinueHint(root).empty());
        write_slot("Playthrough00", 60, plaza, 212);
        assert(LevelRecipes::ContinueHint(root).empty());
        for (u64 hash : {0x123456789abcdef0ULL, 0xabf518b95fd9dd5aULL}) {
            write_slot("Profile", 76, hash);
            write_slot("Playthrough00", 36, hash);
            assert(LevelRecipes::ContinueHint(root).empty());
        }
    }
    LevelRecipes first;
    assert(first.Configure(root, "native", "v18-m12-k10", "wch_070", profile, match));
    assert(first.Keys().empty() && first.Reserve(key) && !first.Reserve(key));
    assert(!first.CommitKey(key)); // no index publication without the actual key blob
    assert(first.StoreBlob(shader, data) && first.StoreBlob(key, data));
    assert(first.CommitKey(key) && first.CommitKey(key) && first.Keys().size() == 1);
    first.Retry(key);
    assert(first.Reserve(key));
    LevelRecipes cold;
    assert(cold.Configure(root, "native", "v18-m12-k10", "wch_070", profile, match));
    std::vector<u8> restored;
    assert(cold.Keys().size() == 1 && cold.LoadBlob(shader, restored) && restored == data);
    assert(cold.Reserve(key)); // each session may refresh/repair already recorded prerequisites
    { // A new store (another card or driver) opens with nothing to build from, so preparation
      // counts entries, not stores that open.
        LevelRecipes fresh;
        assert(fresh.Configure(root, "native-p0123456789abcdef", "v18-m12-k10", "wch_070",
                               profile, match));
        assert(fresh.Enabled() && fresh.Keys().empty());
    }

    { // A transition hint can only skip an indexed key in the exact live set.
#ifdef _WIN32
        // The process environment can also enable background collection.
        _putenv_s("ORDER1886_RECIPE_BACKGROUND_WARMUP", "0");
#else
        setenv("ORDER1886_RECIPE_BACKGROUND_WARMUP", "0", 1);
#endif
        assert(cold.Configure(root, "native", "v18-m12-k10", "wch_070", profile, match));
        assert(cold.TakeResident([](auto&&, auto&&) { return true; }).empty());
#ifdef _WIN32
        _putenv_s("ORDER1886_RECIPE_BACKGROUND_WARMUP", "1");
#else
        setenv("ORDER1886_RECIPE_BACKGROUND_WARMUP", "1", 1);
#endif
        LevelRecipes from, to, miss;
        assert(from.Configure(root, "native", "v18-m12-k10", "may_020", profile, match));
        assert(from.LoadBackgroundKey(key, restored));
        assert(!from.LoadBackgroundKey("c_0x0123456789abcdef.key", restored));
        auto verified = from.TakeResident([&](const auto& name, auto&& bytes) {
            return name == key && bytes == data;
        });
        assert(verified.size() == 1 && verified.contains(key));
        assert(from.TakeResident([](const auto&, auto&&) { return true; }).empty());
        verified.emplace("g_0x1111111111111111.key");
        const auto path = root / "native/v18-m12-k10";
        const auto length = std::filesystem::file_size(path / "wch_070.recipe");
        assert(std::filesystem::remove(path / "blobs" / key));
        assert(to.Configure(root, "native", "v18-m12-k10", "wch_070", profile, match, verified));
        assert(to.Keys() == cold.Keys() && to.WasResident(key) && to.ResidentCount() == 1);
        assert(to.Reserve(key, true)); // live in memory, not yet verified on disk
        assert(!to.CommitKey(key, true));
        assert(to.StoreBlob(key, data) && to.CommitKey(key, true));
        assert(std::filesystem::file_size(path / "wch_070.recipe") == length);
        assert(to.DeferredKeys().empty() && to.Reserve(key));
        assert(!to.Reserve(key, true));
        assert(to.TakeResident([](const auto&, auto&&) { return true; }).empty());
        assert(from.LoadBackgroundKey(key, restored));
        auto rejected = from.TakeResident([](const auto&, auto&&) { return false; });
        assert(miss.Configure(root, "native", "v18-m12-k10", "wch_070", profile, match, rejected));
        assert(!miss.WasResident(key) && miss.Keys() == cold.Keys());
        assert(miss.TakeResident({}).empty()); // known -> unknown clears retained payloads
        assert(miss.TakeResident([](auto&&, auto&&) { return true; }).empty());
#ifdef _WIN32
        _putenv_s("ORDER1886_RECIPE_BACKGROUND_WARMUP", "");
#else
        unsetenv("ORDER1886_RECIPE_BACKGROUND_WARMUP");
#endif
        assert(!miss.Configure(root, "native", "v18-m12-k10", "wch_070", profile,
                               [](auto) { return false; }, verified));
    }

    LevelRecipes no_recipe, different_epoch, incompatible;
    assert(no_recipe.Configure(root, "native", "v18-m12-k10", "may_020", profile, match));
    assert(no_recipe.Keys().empty());
    assert(different_epoch.Configure(root, "native", "v19-m12-k10", "wch_070", profile, match));
    assert(different_epoch.Keys().empty() && !different_epoch.LoadBlob(shader, restored));
    const std::vector<u8> changed{4, 3, 2, 1};
    assert(!incompatible.Configure(
        root, "native", "v18-m12-k10", "wch_070", changed,
        [&](std::span<const u8> b) { return std::vector<u8>(b.begin(), b.end()) == changed; }));
    assert(!incompatible.Enabled() && cold.LoadBlob(shader, restored) && restored == data);

    const auto directory = root / "native/v18-m12-k10";
    { // interrupted appends do not become a valid recipe item
        std::ofstream file{directory / "wch_070.recipe", std::ios::app};
        file << "g_0x1111111111111111.key";
    }
    LevelRecipes tail;
    assert(tail.Configure(root, "native", "v18-m12-k10", "wch_070", profile, match));
    assert(tail.Keys().size() == 1);
    constexpr auto next = "c_0x2222222222222222.key";
    assert(tail.StoreBlob(next, data) && tail.CommitKey(next));
    LevelRecipes repaired;
    assert(repaired.Configure(root, "native", "v18-m12-k10", "wch_070", profile, match));
    // The incomplete tail was not published when read, but is now separated.
    // It references no valid blob, so the renderer/store must still reject it.
    assert(!repaired.LoadBlob("g_0x1111111111111111.key", restored));
    { // corrupt payloads are refused before any renderer can consume them
        std::fstream file{directory / "blobs" / shader,
                          std::ios::in | std::ios::out | std::ios::binary};
        file.seekp(-1, std::ios::end);
        file.put('\0');
    }
    assert(!repaired.LoadBlob(shader, restored) && restored.empty());
    assert(repaired.StoreBlob(shader, data) && repaired.LoadBlob(shader, restored) &&
           restored == data);
    {
        // Accepted snapshots drain in FIFO order after admission closes.
        Storage::CacheIOQueue queue;
        queue.Open();
        std::promise<void> gate;
        auto ready = gate.get_future().share();
        std::atomic<bool> admission{true};
        constexpr auto late = "g_0x3333333333333333.key";
        assert(queue.Submit(std::packaged_task<void()>{[&, ready] {
                                ready.wait();
                                assert(!admission.load());
                                assert(repaired.StoreBlob(late, data));
                            }},
                            data.size()));
        assert(
            queue.Submit(std::packaged_task<void()>{[&] { assert(repaired.CommitKey(late)); }}, 0));
        admission = false;
        gate.set_value();
        queue.Close();
        const auto stats = queue.Snapshot();
        assert(stats.accepted == 2 && stats.completed == 2 && stats.failed == 0);
        assert(repaired.LoadBlob(late, restored) && restored == data);
    }
    {
        constexpr auto captured = "g_0x4444444444444444.key";
        const std::array<u64, 2> stages{0x4444444444444444, 0};
        auto read = [&](std::string_view name, std::vector<u8>& bytes) {
            if (name.ends_with(".spv"))
                return false;
            bytes = data;
            return true;
        };
        assert(repaired.Reserve(captured));
        const auto count = repaired.Keys().size();
        assert(!repaired.CapturePipeline(captured, stages, read));
        assert(repaired.Keys().size() == count && repaired.Reserve(captured));
        assert(
            repaired.CapturePipeline(captured, stages, [&](std::string_view, std::vector<u8>& b) {
                b = data;
                return true;
            }));
        assert(repaired.Keys().size() == count + 1);
        // A cold primary source still resolves the compatible saved prerequisites.
        LevelRecipes reload;
        assert(reload.Configure(root, "native", "v18-m12-k10", "wch_070", profile, match));
        assert(reload.CapturePipeline(captured, stages,
                                      [](std::string_view, std::vector<u8>&) { return false; }));
    }
    {
#ifdef _WIN32
        _putenv_s("ORDER1886_RECIPE_BACKGROUND_WARMUP", "1");
#else
        setenv("ORDER1886_RECIPE_BACKGROUND_WARMUP", "1", 1);
#endif
        constexpr auto deferred = "g_0x7777777777777777.key";
        const std::array<u64, 1> stages{0x7777777777777777};
        const auto read = [&](std::string_view, std::vector<u8>& bytes) { bytes = data; return true; };
        const auto hot_count = repaired.Keys().size();
        assert(repaired.Reserve(deferred, true));
        assert(repaired.CapturePipeline(deferred, stages, read, true));
        assert(repaired.Keys().size() == hot_count); // do not turn startup into a global preload
        assert(!repaired.Reserve(deferred, true));
        LevelRecipes next_visit;
        assert(next_visit.Configure(root, "native", "v18-m12-k10", "wch_070", profile, match));
        assert(next_visit.Keys().size() == hot_count && next_visit.DeferredKeys().size() == 1);
        assert(next_visit.RelatedKeys("wch_070").size() == hot_count + 1);
        // An interrupted append can still name a missing key. Names only order
        // existing work, and the deferred index must never enter this hint.
        const auto upcoming = next_visit.UpcomingKeys("wch_070");
        for (const auto& key : next_visit.Keys())
            assert(std::find(upcoming.begin(), upcoming.end(), key) != upcoming.end());
        assert(std::find(upcoming.begin(), upcoming.end(), deferred) == upcoming.end());
        assert(next_visit.UpcomingKeys("../escape").empty());
        assert(next_visit.UpcomingKeys("wch_070", [] { return true; }).empty());
        assert(next_visit.RelatedKeys("../escape").empty());
        assert(next_visit.RelatedKeys("wch_070", [] { return true; }).empty());
        assert(next_visit.LoadBackgroundKey(deferred, restored) && restored == data);
        assert(!next_visit.Reserve(deferred, true));
        {
            // Indexed names survive a damaged envelope. Only the reader
            // validates payloads and a primary-store recovery repairs in place.
            const auto names = directory / "wch_070.background";
            const auto prior_size = std::filesystem::file_size(names);
            { std::ofstream corrupt{directory / "blobs" / deferred, std::ios::binary};
              corrupt << "invalid"; }
            LevelRecipes retry;
            assert(retry.Configure(root, "native", "v18-m12-k10", "wch_070", profile, match));
            assert(retry.Keys().size() == hot_count && retry.DeferredKeys().size() == 1);
            assert(!retry.LoadBackgroundKey(deferred, restored) && restored.empty());
            assert(retry.Reserve(deferred, true));
            assert(retry.CapturePipeline(deferred, stages, read, true));
            assert(retry.LoadBackgroundKey(deferred, restored) && restored == data);
            assert(!retry.Reserve(deferred, true) && retry.DeferredKeys().size() == 1);
            assert(std::filesystem::file_size(names) == prior_size);
        }
        constexpr auto queued = "g_0x8888888888888888.key";
        const std::array<u64, 2> queued_stages{0x8888888888888888, 0};
        assert(next_visit.QueuePending(queued, queued_stages));
        assert(next_visit.QueuePending(queued, queued_stages)); // per-level/key dedupe
        assert(next_visit.PendingCount() == 1);
        const auto pending_file = directory / "wch_070.pending";
        assert(!std::filesystem::exists(pending_file)); // producer did no filesystem write
        {
            Storage::CacheIOQueue writer;
            writer.Open();
            assert(writer.Submit(std::packaged_task<void()>{[&] { assert(next_visit.FlushPending()); }}, 0));
            writer.Close();
            assert(writer.Snapshot().failed == 0);
        }
        LevelRecipes interrupted_visit;
        assert(interrupted_visit.Configure(root, "native", "v18-m12-k10", "wch_070", profile, match));
        assert(interrupted_visit.PendingCount() == 1);
        const auto retry = interrupted_visit.NextPending();
        assert(retry && retry->key == queued && retry->stages == std::vector<u64>(queued_stages.begin(), queued_stages.end()));
        assert(!interrupted_visit.NextPending()); // no busy retry on an incomplete graph
        assert(!interrupted_visit.CapturePipeline(queued, queued_stages,
            [](std::string_view, std::vector<u8>&) { return false; }, true));
        assert(interrupted_visit.PendingCount() == 1); // refused work remains durable
        {
            std::ofstream file{pending_file, std::ios::binary | std::ios::app};
            file << "+ g_0x9999999999999999.key 0x9999999999999999"; // torn append
        }
        LevelRecipes later_visit;
        assert(later_visit.Configure(root, "native", "v18-m12-k10", "wch_070", profile, match));
        assert(later_visit.PendingCount() == 1 && later_visit.NextPending());
        {
            Storage::CacheIOQueue writer;
            writer.Open();
            assert(writer.Submit(std::packaged_task<void()>{[&] {
                assert(later_visit.CapturePipeline(queued, queued_stages, read, true));
                assert(later_visit.PendingCount() == 0);
                assert(later_visit.FlushPending());
            }}, 0));
            writer.Close();
            assert(writer.Snapshot().failed == 0);
        }
        LevelRecipes completed_visit;
        assert(completed_visit.Configure(root, "native", "v18-m12-k10", "wch_070", profile, match));
        assert(completed_visit.PendingCount() == 0);
        assert(!completed_visit.NextPending());
        assert(!completed_visit.QueuePending("../escape", queued_stages));
        {
            LevelRecipes parallel;
            assert(parallel.Configure(root, "native", "v18-m12-k10", "pending_parallel", profile, match));
            Storage::CacheIOQueue writer;
            std::thread::id writer_id;
            std::promise<void> started;
            writer.Open([&] { writer_id = std::this_thread::get_id(); started.set_value(); }, {}, [&] {
                assert(std::this_thread::get_id() == writer_id);
                assert(parallel.FlushPending());
            });
            assert(started.get_future().wait_for(std::chrono::seconds(1)) == std::future_status::ready);
            const auto produce = [&](unsigned first) {
                for (unsigned i = first; i < first + 32; ++i) {
                    char name[25];
                    std::snprintf(name, sizeof(name), "g_0x%016llx.key", static_cast<unsigned long long>(i + 1));
                    assert(parallel.QueuePending(name, queued_stages));
                    writer.RequestIdle();
                    assert(writer.Submit(std::packaged_task<void()>{[&] {
                        assert(std::this_thread::get_id() == writer_id);
                    }}, 0));
                }
            };
            std::thread a{produce, 0}, b{produce, 32};
            a.join(); b.join(); writer.Close();
            assert(writer.Snapshot().hot_refused == 0 && writer.Snapshot().failed == 0);
            LevelRecipes restart;
            assert(restart.Configure(root, "native", "v18-m12-k10", "pending_parallel", profile, match));
            assert(restart.PendingCount() == 64); // no lost journal prefix during producer races
            for (unsigned i = 0; i < 64; ++i) assert(restart.NextPending());
            assert(!restart.NextPending());
        }
        {
            const auto bad = directory / "pending_bad.pending";
            { std::ofstream file{bad}; file << "ORDER1886_LEVEL_RECIPE_PENDING_1\n+ ../escape 0x1111111111111111\n"; }
            LevelRecipes invalid;
            assert(!invalid.Configure(root, "native", "v18-m12-k10", "pending_bad", profile, match));
            assert(std::filesystem::exists(bad)); // corrupt evidence is preserved
        }
        assert(next_visit.Reserve(deferred)); // actual use promotes to the blocking tier
        assert(next_visit.CapturePipeline(deferred, stages, read));
        assert(next_visit.Keys().size() == hot_count + 1);
        LevelRecipes promoted;
        assert(promoted.Configure(root, "native", "v18-m12-k10", "wch_070", profile, match));
        assert(promoted.Keys().size() == hot_count + 1);
#ifdef _WIN32
        _putenv_s("ORDER1886_RECIPE_BACKGROUND_WARMUP", "0");
#else
        setenv("ORDER1886_RECIPE_BACKGROUND_WARMUP", "0", 1);
#endif
        LevelRecipes disabled;
        assert(disabled.Configure(root, "native", "v18-m12-k10", "wch_070", profile, match));
        assert(disabled.DeferredKeys().empty() && disabled.Keys().size() == hot_count + 1);
    }
    // Keep these owned fixtures as evidence; the worker does not delete files.
    assert(root.parent_path() == std::filesystem::absolute("out"));
}
