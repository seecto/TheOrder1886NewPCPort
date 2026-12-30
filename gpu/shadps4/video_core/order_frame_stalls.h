// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>

// Independent of FRAME_STATS and COMPILE_LOG. Completed operations can overlap each other,
// cross a flip or run on a different thread. Never add their durations to infer wall time.
namespace OrderStalls {
using Tick = std::uint64_t;
inline Tick Now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
enum Cause : unsigned {
    Shader, Pipeline, Driver, Background, Descriptor, Staging, Image, Fence, TickWait,
    Readback, HostCopy, Video, Audio, AudioPace, Pad, PadWorker,
    RecipeJoin, GuestReads, PendingShader, LegacyQueue, Count
};
inline constexpr std::array Names{
    "gcn", "pipeline", "pipeline_driver", "background", "descriptor", "staging", "image",
    "fence", "gpu_tick", "readback", "host_copy", "video", "audio", "audio_pace", "pad", "pad_worker",
    "recipe_join", "guest_reads", "pending_shader", "legacy_queue"
};
static_assert(Names.size() == Count);
struct Sample {
    Tick calls{}, ns{};
};
struct Counter {
    std::atomic<Tick> calls{}, ns{};
};
struct Totals {
    std::array<Counter, Count> values{};
    std::atomic<Tick> shader{}, pipeline{}, descriptors{}, staging_bytes{}, loads{};
    void Complete(Cause cause, Tick elapsed, Tick hash = 0) {
        if (hash && cause == Shader) shader.store(hash, std::memory_order_relaxed);
        if (hash && cause == Pipeline) pipeline.store(hash, std::memory_order_relaxed);
        values[cause].ns.fetch_add(elapsed, std::memory_order_relaxed);
        values[cause].calls.fetch_add(1, std::memory_order_relaxed);
    }
};
inline Totals totals;
// An incomplete predicate is evidence of unfinished work, not proof that
// Windows descheduled the caller. Measure only the call, excluding publication.
// Totals survive fast frames that the over-50 ms recorder does not emit.
struct WaitStats {
    std::atomic<Tick> probes{}, incomplete{}, elapsed{}, longest{};
    void Record(bool pending, Tick ns) {
        probes.fetch_add(1, std::memory_order_relaxed);
        if (!pending) return;
        incomplete.fetch_add(1, std::memory_order_relaxed);
        elapsed.fetch_add(ns, std::memory_order_relaxed);
        auto maximum = longest.load(std::memory_order_relaxed);
        while (ns > maximum && !longest.compare_exchange_weak(
                   maximum, ns, std::memory_order_relaxed)) {}
    }
};
inline std::array<WaitStats, Count - RecipeJoin> waits;
template <Cause cause, typename Call>
void MeasureWait(Call&& call) {
    static_assert(cause >= RecipeJoin && cause < Count);
    bool pending = false;
    const auto start = Now();
    call(pending);
    const auto elapsed = Now() - start;
    waits[cause - RecipeJoin].Record(pending, elapsed);
    if (pending) totals.Complete(cause, elapsed);
}
inline void ReportWaits() {
    for (unsigned i = RecipeJoin; i < Count; ++i) {
        const auto& w = waits[i - RecipeJoin];
        std::printf("Compile caller: cause=%s probes=%llu incomplete=%llu elapsed_ns=%llu max_ns=%llu\n",
                    Names[i], (unsigned long long)w.probes.load(),
                    (unsigned long long)w.incomplete.load(), (unsigned long long)w.elapsed.load(),
                    (unsigned long long)w.longest.load());
    }
}
struct Scope {
    Cause cause;
    Tick start{Now()};
    ~Scope() { totals.Complete(cause, Now() - start); }
};
struct Row {
    Tick start{}, end{}, serial{}, duplicates{}, loading_presents{}, descriptors{}, staging_bytes{};
    bool blank{};
    Tick last_shader{}, last_pipeline{};
    std::array<Sample, Count> work{};
};
struct Recorder {
    Tick previous{}, serial{}, duplicates{};
    bool primed{}, blank{};
    // Only the swap thread advances the window. Match the real-frame analysis: duplicate
    // nonblank guest serials stay inside the interval until the next distinct frame.
    template<class Emit>
    void Flip(Tick now, Tick id, bool empty, Totals& events, Emit&& emit) {
        if (primed && id == serial && !blank && !empty) {
            ++duplicates;
            return;
        }
        Row row{};
        row.start = previous;
        row.end = now;
        row.serial = id;
        row.duplicates = duplicates;
        row.blank = blank || empty;
        row.loading_presents = events.loads.exchange(0, std::memory_order_relaxed);
        row.descriptors = events.descriptors.exchange(0, std::memory_order_relaxed);
        row.staging_bytes = events.staging_bytes.exchange(0, std::memory_order_relaxed);
        row.last_shader = events.shader.exchange(0, std::memory_order_relaxed);
        row.last_pipeline = events.pipeline.exchange(0, std::memory_order_relaxed);
        for (unsigned i = 0; i < Count; ++i) {
            row.work[i].ns = events.values[i].ns.exchange(0, std::memory_order_relaxed);
            row.work[i].calls = events.values[i].calls.exchange(0, std::memory_order_relaxed);
        }
        // Keep the sparse stall log, plus every foreground driver interval so
        // the visual bench can separate compilation from rendering costs.
        const bool report = primed && now > previous &&
                            (now - previous > 50'000'000 || row.work[Driver].ns != 0);
        previous = now;
        serial = id;
        blank = empty;
        duplicates = 0;
        primed = true;
        if (report) emit(row);
    }
};
inline std::string Header() {
    std::string out = "start_steady_ns,end_steady_ns,wall_ns,render_serial,duplicates,blank,"
                      "loading_presents,descriptors,staging_bytes,last_shader,last_pipeline";
    for (auto name : Names) {
        out += ",";
        out += name;
        out += "_count,";
        out += name;
        out += "_ns";
    }
    return out;
}
inline std::string Format(const Row& row) {
    char hashes[48];
    std::snprintf(hashes, sizeof(hashes), "0x%016llx,0x%016llx",
                  static_cast<unsigned long long>(row.last_shader),
                  static_cast<unsigned long long>(row.last_pipeline));
    std::string out;
    out.reserve(512);
    for (Tick item : {row.start, row.end, row.end - row.start, row.serial, row.duplicates,
                      Tick(row.blank), row.loading_presents, row.descriptors, row.staging_bytes}) {
        out += std::to_string(item);
        out += ',';
    }
    out += hashes;
    for (const auto& item : row.work) {
        out += ',';
        out += std::to_string(item.calls);
        out += ',';
        out += std::to_string(item.ns);
    }
    return out;
}
} // namespace OrderStalls
