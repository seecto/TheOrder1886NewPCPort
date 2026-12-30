// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "video_core/order_frame_stalls.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#ifdef _WIN32
#include <io.h>
#endif

// Refusal counters adapted from DivinusX 8147dc9478453ec6fb0c04fd0b30cd8d75e51719
// vk_replay_policy.h (GPL-2.0-or-later). Replay policy itself is unchanged.
namespace Vulkan::CompileDiagnostics {
enum class Refusal {
    MetaMissing, MetaVersion, BinaryVersion, MetaCorrupt, MotionVertex,
    CaptureVertex, SpvMissing, PermutationConflict, KeyVersion, BuildFailure,
    IdentityMismatch, ProfileMismatch, ComputeWorkgroup, Count
};
inline constexpr std::array Names{
    "meta_missing", "meta_version", "binary_version", "meta_corrupt", "motion_vertex",
    "capture_vertex", "spv_missing", "permutation_conflict", "key_version", "build_failure",
    "identity_mismatch", "profile_mismatch", "compute_workgroup"
};
inline std::array<std::atomic<unsigned>, size_t(Refusal::Count)> counts{};
inline std::mutex reasons_mutex;
inline std::unordered_map<unsigned long long, Refusal> reasons;
inline std::atomic<bool> preloading{false};
inline std::atomic<bool> preload_off{false};
inline thread_local std::optional<Refusal> last_refusal;
inline thread_local long long driver_ns = 0;
inline thread_local bool recipe_background = false;
inline thread_local bool async_worker = false;
struct AsyncScope {
    bool previous{async_worker};
    AsyncScope() { async_worker = true; }
    ~AsyncScope() { async_worker = previous; }
};
struct BackgroundScope {
    explicit BackgroundScope(bool enabled) : previous{recipe_background} { recipe_background = enabled; }
    ~BackgroundScope() { recipe_background = previous; }
    bool previous;
};
inline void RecordDriver(long long ns) { driver_ns += ns; }
class DriverTimer {
public:
    DriverTimer() : start{std::chrono::steady_clock::now()} {}
    ~DriverTimer() {
        RecordDriver(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start).count());
    }
private:
    std::chrono::steady_clock::time_point start;
};
inline bool Enabled() {
    static const bool enabled = [] {
        const char* e = std::getenv("ORDER1886_COMPILE_LOG");
        return e && std::string_view(e) == "1";
    }();
    return enabled;
}
inline void Remember(unsigned long long program, Refusal r) {
    if (program && Enabled()) {
        std::scoped_lock lock{reasons_mutex};
        reasons.insert_or_assign(program, r);
    }
}
inline bool Refuse(Refusal r, unsigned long long program = 0) {
    last_refusal = r;
    counts[size_t(r)].fetch_add(1, std::memory_order_relaxed);
    Remember(program, r);
    return false;
}
inline std::string Reason(unsigned long long program, const char* fallback) {
    if (preload_off.load()) return "preload_off";
    std::scoped_lock lock{reasons_mutex};
    const auto it = reasons.find(program);
    return it == reasons.end() ? fallback : Names[size_t(it->second)];
}
inline void Summary() {
    std::string line = "Warm-up refusals:";
    for (size_t i = 0; i < counts.size(); ++i) {
        line += " " + std::string(Names[i]) + "=" +
                std::to_string(counts[i].exchange(0, std::memory_order_relaxed));
    }
    std::printf("%s\n", line.c_str());
}
// stdout and stderr share the boot log. One bounded write avoids interleaving
// individual CRT format fields with another thread's game output.
template <size_t N>
inline void WriteRecord(const char (&line)[N], int size) {
    if (size <= 0 || size_t(size) >= N) return;
#ifdef _WIN32
    const int written = _write(_fileno(stderr), line, unsigned(size));
    if (written > 0) return; // do not duplicate a partial record
#endif
    std::fwrite(line, 1, size_t(size), stderr);
}

// Only the GPU owner calls RegisterPipelineData, including async publication.
// Count unique successful live builds even when persistence is unavailable.
// Names are diagnostic evidence; normal preparation still validates the blobs.
class LiveKeys {
public:
    void Start() {
        names.clear();
        static constexpr char first[] = "\nPipeline residual: live_unknown_keys=0\n";
        WriteRecord(first, sizeof(first) - 1);
    }
    void Publish(char kind, unsigned long long hash) {
        char name[32];
        const int length = std::snprintf(name, sizeof(name), "%c_0x%016llx.key", kind, hash);
        if (length != 24 || !names.emplace(name).second) return;
        char line[160];
        const int size = std::snprintf(line, sizeof(line),
            "\nPipeline residual: live_unknown_keys=%zu key=%s\n", names.size(), name);
        WriteRecord(line, size);
    }
    size_t Size() const { return names.size(); }
private:
    std::unordered_set<std::string> names;
};
inline LiveKeys live_keys;

class Event {
public:
    Event(const char* kind, const char* stage, unsigned long long hash, const char* reason)
        : active{Enabled()}, kind{kind}, stage{stage}, hash{hash}, reason{reason},
          driver_start{driver_ns} {
        started = std::chrono::steady_clock::now();
    }
    void Translated() {
        translation_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - started).count();
        OrderStalls::totals.Complete(background ? OrderStalls::Background : OrderStalls::Shader,
                                     translation_ns, hash);
    }
    ~Event() {
        const auto ended = std::chrono::steady_clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            ended - started).count();
        const auto driver = driver_ns - driver_start;
        if (std::string_view(kind) == "pipeline") {
            OrderStalls::totals.Complete(background ? OrderStalls::Background : OrderStalls::Pipeline,
                                         elapsed, hash);
            if (!background) OrderStalls::totals.Complete(OrderStalls::Driver, driver);
        }
        if (!active) return;
        const auto why = Reason(hash, reason);
        char line[512];
        const int size = std::snprintf(line, sizeof(line), "\nCompile event: kind=%s stage=%s hash=%llx phase=%s "
                     "translation_ms=%.3f driver_ms=%.3f other_ms=%.3f reason=%s "
                     "start_steady_ns=%lld end_steady_ns=%lld thread=%llx\n", kind, stage, hash,
                     recipe_background ? "recipe-background" : preloading.load() ? "warmup" : "runtime", translation_ns / 1e6,
                     driver / 1e6, (elapsed - translation_ns - driver) / 1e6, why.c_str(),
                     static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                         started.time_since_epoch()).count()),
                     static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                         ended.time_since_epoch()).count()),
                     static_cast<unsigned long long>(std::hash<std::thread::id>{}(
                         std::this_thread::get_id())));
        WriteRecord(line, size);
    }
private:
    bool active;
    const bool background{recipe_background || async_worker || preloading.load()};
    const char *kind, *stage;
    unsigned long long hash;
    const char* reason;
    std::chrono::steady_clock::time_point started;
    long long translation_ns = 0;
    long long driver_start;
};
} // namespace Vulkan::CompileDiagnostics
