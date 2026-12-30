// Bounded recording for the swap thread. Format and write only on the consumer.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <type_traits>
#include <utility>

namespace Ps4PerfStats {
// One guest callback can publish both a stall and a frame. Close admission
// before draining either queue, including when exit races a late callback.
class RecordingGate {
    static constexpr unsigned Closed = 1u << 31;
    std::atomic<unsigned> state{};
public:
    template<class Record>
    void Run(Record record) {
        auto current = state.load(std::memory_order_relaxed);
        do {
            if (current & Closed) return;
        } while (!state.compare_exchange_weak(current, current + 1, std::memory_order_acquire));
        struct Leave {
            std::atomic<unsigned>& state;
            ~Leave() { state.fetch_sub(1, std::memory_order_release); }
        } leave{state};
        record();
    }

    bool Close(std::chrono::milliseconds timeout = std::chrono::seconds(3)) {
        state.fetch_or(Closed, std::memory_order_acq_rel);
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (state.load(std::memory_order_acquire) != Closed) {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }
};

template<class T, size_t Capacity, size_t Batch>
class TraceQueue {
    static_assert(Batch > 0 && Batch <= Capacity && std::is_trivially_copyable_v<T>);
    struct State {
        std::mutex mutex;
        std::condition_variable wake;
        std::array<T, Capacity> entries;
        size_t head{}, count{};
        bool stopping{}, failed{}, done{};
    };
    std::shared_ptr<State> state;
    std::thread writer;
    std::once_flag once;
    bool complete{}, timed_out{};

    template<class Sink>
    static void Drain(std::shared_ptr<State> q, Sink sink) {
        using namespace std::chrono_literals;
        std::array<T, Batch> batch;
        bool ok = true;
        try {
            for (;;) {
                size_t n;
                {
                    std::unique_lock guard(q->mutex);
                    q->wake.wait_for(guard, 250ms, [&] { return q->stopping || q->count >= Batch; });
                    if (!q->count && q->stopping) break;
                    if (!q->count) continue;
                    n = (std::min)(q->count, Batch);
                    for (size_t i = 0; i < n; ++i) {
                        batch[i] = q->entries[q->head];
                        q->head = (q->head + 1) % Capacity;
                    }
                    q->count -= n;
                }
                if (!sink.Write(std::span<const T>{batch.data(), n})) {
                    ok = false;
                    break;
                }
            }
        } catch (...) {
            ok = false;
        }
        if (!sink.Close()) ok = false;
        {
            std::lock_guard guard(q->mutex);
            q->failed |= !ok;
            q->stopping = true;
            q->done = true;
        }
        q->wake.notify_all();
    }

public:
    // Start once, before the window and any recording threads are published.
    template<class Sink>
    void Start(Sink sink) {
        auto q = std::make_shared<State>();
        writer = std::thread(Drain<Sink>, q, std::move(sink));
        state = std::move(q);
    }

    ~TraceQueue() { Shutdown(); }
    bool Enabled() const { return bool(state); }

    void Record(const T& row) {
        if (!state) return;
        auto& q = *state;
        std::lock_guard guard(q.mutex);
        if (q.stopping) return;
        if (q.count == Capacity) {
            // An incomplete trace cannot be used to qualify a benchmark.
            q.failed = q.stopping = true;
            q.wake.notify_one();
            return;
        }
        q.entries[(q.head + q.count) % Capacity] = row;
        if (++q.count == Batch) q.wake.notify_one();
    }

    // Normal close uses _Exit. The writer retains its queue and sink on timeout.
    bool TimedOut() const { return timed_out; } // Only after Shutdown returns.
    bool Shutdown(std::chrono::milliseconds timeout = std::chrono::seconds(3)) {
        if (!state) return false;
        std::call_once(once, [this, timeout] {
            auto& q = *state;
            std::unique_lock guard(q.mutex);
            q.stopping = true;
            q.wake.notify_one();
            const bool done = q.wake.wait_for(guard, timeout, [&] { return q.done; });
            timed_out = !done;
            complete = done && !q.failed;
            guard.unlock();
            if (done) writer.join();
            else writer.detach();
        });
        return complete;
    }
};
} // namespace Ps4PerfStats
