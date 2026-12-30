// SPDX-License-Identifier: GPL-2.0-or-later
// T0 CPU-stage observations. IDs name host requests, not simulated/rendered frames.
// GNM submission IDs carry into PM4 task lifetimes. Only a flip-bearing submission is
// explicitly linked to its flip; do not assign earlier submissions to it by timestamp.
// QPC joins require the recorded frequency. API completion never proves physical scanout.
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <thread>
#ifdef _WIN32
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace Ps4StageTrace {
enum Stage : uint32_t {
    GnmSubmitFlip = 1, GnmSubmit = 2, VoSubmitFlip = 3,
    PrepareBegin = 4, PrepareEnd = 5, FlipQueued = 6, VblankTick = 7,
    FlipTake = 8, SwapBegin = 9, AcquireBegin = 10, AcquireEnd = 11,
    SubmitEnd = 12, QueuePresentBegin = 13, QueuePresentEnd = 14,
    FrameWaitBegin = 15, FrameWaitEnd = 16, SwapEnd = 17,
    GnmSubmitDone = 18, GnmWaitIdleBegin = 19, GnmWaitIdleEnd = 20,
    GnmIdleIrq = 21, PresentFenceBegin = 22, PresentFenceEnd = 23,
    GnmSubmitLockBegin = 24, GnmSubmitLockEnd = 25,
    GuestFlipPublished = 26, FlipIdentity = 27, SwapchainGeneration = 28,
    PresentIdAssigned = 29, PresentWaitBegin = 30, PresentWaitEnd = 31,
    GnmSubmissionEnd = 32, FrameSkipped = 33, FlipRegistered = 34, FlipIrq = 35,
    Pm4TaskBegin = 36, Pm4TaskEnd = 37, Pm4TaskQueued = 38, RenderIdentity = 39,
};

inline uint64_t Now() {
#ifdef _WIN32
    LARGE_INTEGER value; QueryPerformanceCounter(&value); return uint64_t(value.QuadPart);
#else
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}
inline uint64_t Frequency() {
#ifdef _WIN32
    LARGE_INTEGER value; QueryPerformanceFrequency(&value); return uint64_t(value.QuadPart);
#else
    return 1000000000ull;
#endif
}
inline uint32_t ThreadId() {
#ifdef _WIN32
    static thread_local const uint32_t id = GetCurrentThreadId();
#else
    static thread_local const uint32_t id = uint32_t(std::hash<std::thread::id>{}(std::this_thread::get_id()));
#endif
    return id;
}
struct Event {
    std::atomic<uint64_t> ready{0};
    uint64_t qpc{}, seq{}, a{}, b{};
    uint32_t tid{}, stage{};
};

class Trace {
    static constexpr uint64_t Closed = uint64_t(1) << 63;
    struct State {
        std::FILE* file{};
        std::unique_ptr<Event[]> events;
        uint64_t capacity{}, written{};
        std::atomic<uint64_t> admission{Closed}, next{0}, dropped{0}, seq{0};
        std::atomic<bool> stop{false};
        std::mutex done_mutex;
        std::condition_variable done_cv;
        bool done = false;
        uint64_t write_errors = 0;
    };
public:
    static constexpr uint64_t Capacity = uint64_t(1) << 21;
    // Surviving guest threads may call after shutdown: retain singleton storage until process exit.
    static Trace& Get() {
        static Trace* trace = [] {
            auto* value = new Trace(std::getenv("ORDER1886_STAGE_TRACE"));
            std::atexit([] { Trace::Get().Shutdown(); });
            return value;
        }();
        return *trace;
    }
    explicit Trace(const char* path, uint64_t capacity = Capacity) : state(std::make_shared<State>()) {
        if (!path || !*path || capacity == 0 || capacity > Capacity) return;
        int fd = -1;
#ifdef _WIN32
        if (_sopen_s(&fd, path, _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY,
                     _SH_DENYRW, _S_IREAD | _S_IWRITE) != 0) fd = -1;
#else
        fd = ::open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
#endif
        if (fd < 0) {
            std::fprintf(stderr, "Stage trace: exclusive creation failed; existing evidence preserved: %s\n", path);
            return;
        }
#ifdef _WIN32
        state->file = _fdopen(fd, "wb");
        if (!state->file) _close(fd);
#else
        state->file = fdopen(fd, "wb");
        if (!state->file) ::close(fd);
#endif
        if (!state->file) return;
        try { state->events = std::make_unique<Event[]>(capacity); }
        catch (...) { std::fclose(state->file); state->file = nullptr; return; }
        state->capacity = capacity;
        if (std::fprintf(state->file,
                "# schema=order-stage-v2 qpc_frequency=%llu capacity=%llu identity=host_request\n"
                "ordinal,qpc,tid,stage,seq,a,b\n", (unsigned long long)Frequency(),
                (unsigned long long)capacity) < 0 || std::fflush(state->file) != 0) {
            std::fclose(state->file); state->file = nullptr; return;
        }
        try {
            writer = std::thread([owned = state] { WriterLoop(owned); });
            state->admission.store(0, std::memory_order_release);
        } catch (...) { std::fclose(state->file); state->file = nullptr; }
    }
    Trace(const Trace&) = delete;
    Trace& operator=(const Trace&) = delete;
    ~Trace() { Shutdown(); }
    bool Enabled() const { return (state->admission.load(std::memory_order_relaxed) & Closed) == 0; }
    void Record(Stage stage, uint64_t seq, uint64_t a = 0, uint64_t b = 0) {
        State& value = *state;
        if (value.admission.load(std::memory_order_relaxed) & Closed) return;
        // One atomic combines admission and producer count: shutdown cannot miss an admitted writer.
        const uint64_t previous = value.admission.fetch_add(1, std::memory_order_acq_rel);
        if (!(previous & Closed)) {
            const uint64_t index = value.next.fetch_add(1, std::memory_order_relaxed);
            if (index < value.capacity) {
                Event& event = value.events[index];
                event.qpc = Now(); event.tid = ThreadId(); event.stage = stage;
                event.seq = seq; event.a = a; event.b = b;
                event.ready.store(index + 1, std::memory_order_release);
            } else { value.dropped.fetch_add(1, std::memory_order_relaxed); }
        }
        value.admission.fetch_sub(1, std::memory_order_release);
    }
    uint64_t NextSeq() { return state->seq.fetch_add(1, std::memory_order_relaxed) + 1; }
    void Shutdown() {
        std::call_once(shutdown_once, [this] {
            state->admission.fetch_or(Closed, std::memory_order_acq_rel);
            if (!writer.joinable()) return;
            state->stop.store(true, std::memory_order_release);
            std::unique_lock lock{state->done_mutex};
            const bool done = state->done_cv.wait_for(lock, std::chrono::seconds(2),
                                                     [this] { return state->done; });
            lock.unlock();
            if (done) writer.join();
            else {
                // A hung storage device must not hang process exit. Worker retains State: no UAF.
                std::fprintf(stderr, "Stage trace: shutdown timeout; trace is incomplete\n");
                writer.detach();
            }
        });
    }
private:
    static void FlushPublished(State& value) {
        const auto end = std::min(value.next.load(std::memory_order_acquire), value.capacity);
        while (value.written < end) {
            const Event& event = value.events[value.written];
            if (event.ready.load(std::memory_order_acquire) != value.written + 1) break;
            if (std::fprintf(value.file, "%llu,%llu,%u,%u,%llu,%llu,%llu\n",
                    (unsigned long long)(value.written + 1), (unsigned long long)event.qpc,
                    event.tid, event.stage, (unsigned long long)event.seq,
                    (unsigned long long)event.a, (unsigned long long)event.b) < 0) {
                ++value.write_errors; break;
            }
            ++value.written;
        }
        if (std::fflush(value.file) != 0) ++value.write_errors;
    }
    static void WriterLoop(const std::shared_ptr<State>& owned) {
        State& value = *owned;
        while (!value.stop.load(std::memory_order_acquire)) {
            FlushPublished(value);
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while ((value.admission.load(std::memory_order_acquire) & ~Closed) != 0 &&
               std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
        FlushPublished(value);
        const uint64_t attempted = value.next.load(std::memory_order_acquire);
        const uint64_t accepted = std::min(attempted, value.capacity);
        const uint64_t active = value.admission.load(std::memory_order_acquire) & ~Closed;
        const bool complete = active == 0 && accepted == value.written && value.write_errors == 0 &&
                              value.dropped.load(std::memory_order_relaxed) == 0;
        if (std::fprintf(value.file,
                "# complete=%u attempted=%llu accepted=%llu written=%llu dropped=%llu unpublished=%llu write_errors=%llu active=%llu\n",
                unsigned(complete), (unsigned long long)attempted, (unsigned long long)accepted,
                (unsigned long long)value.written, (unsigned long long)value.dropped.load(),
                (unsigned long long)(accepted - value.written), (unsigned long long)value.write_errors,
                (unsigned long long)active) < 0) ++value.write_errors;
        if (std::fflush(value.file) != 0) ++value.write_errors;
        if (std::fclose(value.file) != 0) ++value.write_errors;
        if (value.write_errors) std::fprintf(stderr, "Stage trace: write errors=%llu; trace is invalid\n",
                                           (unsigned long long)value.write_errors);
        value.file = nullptr;
        { std::scoped_lock lock{value.done_mutex}; value.done = true; }
        value.done_cv.notify_all();
    }
    std::shared_ptr<State> state;
    std::thread writer;
    std::once_flag shutdown_once;
};
inline thread_local uint64_t current_seq = 0;
inline bool On() { return Trace::Get().Enabled(); }
inline void Record(Stage stage, uint64_t seq, uint64_t a = 0, uint64_t b = 0) {
    if (On()) Trace::Get().Record(stage, seq, a, b);
}
inline void Shutdown() { Trace::Get().Shutdown(); }
} // namespace Ps4StageTrace
