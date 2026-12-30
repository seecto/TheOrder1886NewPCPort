// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <source_location>
#include <thread>
#include <type_traits>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

// Defined in the project's common/assert.cpp. Preserve its optional diagnostic
// dump and exit status without calling the synchronous logging macro first.
void assert_fail_impl();

namespace Vulkan::WaitWatchdog {

inline constexpr u64 SliceNs = 2'000'000'000;

template <typename Handle>
u64 HandleValue(Handle handle) {
    using Native = typename Handle::NativeType;
    if constexpr (std::is_pointer_v<Native>) {
        return reinterpret_cast<u64>(static_cast<Native>(handle));
    } else {
        return static_cast<u64>(static_cast<Native>(handle));
    }
}

struct Event {
    const char* operation; // Static string; the writer may outlive the waiting thread.
    vk::Result result;
    vk::Queue queue{};
    u64 object{};
    u64 target{};
    std::optional<u64> observed{};
    std::optional<vk::Result> sample_result{};
    std::source_location caller = std::source_location::current();
    bool pending{};
};

namespace Detail {
class Writer {
public:
    static Writer& Get() {
        // The process can exit with guest threads still active.
        static auto* writer = new Writer;
        return *writer;
    }

    using Clock = std::chrono::steady_clock;
    struct Slot {
        std::mutex guard;
        std::optional<Event> active;
        Clock::time_point start{};
        bool reported{};
    };

    Slot* Begin(Event event) {
        // No per-thread allocation or unbounded registration for short-lived workers.
        // The table holds snapshots only. No lock crosses a Vulkan call or I/O.
        thread_local size_t hint{};
        for (size_t n = 0; n < slots.size(); ++n) {
            auto& slot = slots[(hint + n) % slots.size()];
            std::unique_lock lock(slot.guard, std::try_to_lock);
            if (!lock || slot.active) continue;
            hint = (hint + n) % slots.size();
            slot.active = event;
            slot.start = Clock::now();
            slot.reported = false;
            return &slot;
        }
        dropped.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }

    void Record(Event event) {
        std::unique_lock lock{mutex, std::try_to_lock};
        if (!lock || count == events.size()) {
            dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        events[(head + count++) % events.size()] = event;
        wake.notify_one();
    }

    void RecordFatal(Event event) {
        std::unique_lock lock{mutex};
        if (!fatal) {
            fatal = event;
            wake.notify_one();
        }
        // Give stderr time to flush, with a bound if the output pipe is stuck.
        flushed.wait_for(lock, std::chrono::milliseconds(250), [this] { return fatal_flushed; });
    }

private:
    Writer() {
        std::thread([this] { Run(); }).detach();
    }

    void CheckPending(Clock::time_point now) {
        for (auto& slot : slots) {
            std::unique_lock lock(slot.guard, std::try_to_lock);
            if (!lock || !slot.active || slot.reported ||
                now - slot.start < std::chrono::nanoseconds(SliceNs)) continue;
            auto event = *slot.active;
            slot.reported = true;
            lock.unlock();
            event.pending = true;
            Record(event);
        }
    }

    void Run() {
        auto next = Clock::now();
        for (;;) {
            if (const auto now = Clock::now(); now >= next) {
                CheckPending(now);
                next = now + std::chrono::milliseconds(100);
            }
            std::unique_lock lock{mutex};
            if (!wake.wait_until(lock, next, [this] {
                    return (fatal && !fatal_flushed) || count != 0;
                })) continue;
            const bool is_fatal = fatal && !fatal_flushed;
            Event event = is_fatal ? *fatal : events[head];
            if (!is_fatal) {
                head = (head + 1) % events.size();
                --count;
            }
            lock.unlock();

            char observed[32] = "unavailable";
            if (event.observed) {
                std::snprintf(observed, sizeof(observed), "%llu",
                              static_cast<unsigned long long>(*event.observed));
            }
            char sample[32] = "n/a";
            if (event.sample_result) {
                std::snprintf(sample, sizeof(sample), "%d", static_cast<int>(*event.sample_result));
            }
            char status[48] = "pending >2s";
            if (!event.pending) {
                const char* result = event.result == vk::Result::eErrorDeviceLost ? "DEVICE_LOST" :
                    event.result == vk::Result::eTimeout ? "TIMEOUT" :
                    event.result == vk::Result::eSuccess ? "SUCCESS" : "ERROR";
                std::snprintf(status, sizeof(status), "result=%d (%s)", int(event.result), result);
            }
            std::fprintf(stderr,
                         "GPU wait watchdog: %s%s %s queue=0x%llx object=0x%llx "
                         "target=%llu observed=%s sample=%s caller=%s:%u (%s) dropped=%llu\n",
                         is_fatal ? "fatal " : "", event.operation, status,
                         static_cast<unsigned long long>(HandleValue(event.queue)),
                         static_cast<unsigned long long>(event.object),
                         static_cast<unsigned long long>(event.target), observed,
                         sample, event.caller.file_name(), unsigned(event.caller.line()),
                         event.caller.function_name(),
                         static_cast<unsigned long long>(dropped.exchange(0)));
            std::fflush(stderr);
            if (is_fatal) {
                lock.lock();
                fatal_flushed = true;
                flushed.notify_all();
            }
        }
    }

    std::mutex mutex;
    std::condition_variable wake;
    std::condition_variable flushed;
    std::array<Slot, 64> slots{};
    std::array<Event, 64> events{};
    size_t head{}, count{};
    std::atomic<u64> dropped{};
    std::optional<Event> fatal;
    bool fatal_flushed = false;
};
} // namespace Detail

// Publish the values known at entry even if the ICD never returns from a
// timeout-based wait. A pending report is not a return value or a release.
template<class Call>
inline auto Observe(Event event, Call call) {
    struct Guard {
        Detail::Writer::Slot* slot{};
        ~Guard() {
            if (!slot) return;
            std::lock_guard lock(slot->guard);
            slot->active.reset();
        }
    } guard;
    try {
        guard.slot = Detail::Writer::Get().Begin(event);
    } catch (...) {
        // Run the underlying operation exactly once, even if tracing cannot start.
    }
    return call();
}

inline void Report(Event event) noexcept {
    try {
        Detail::Writer::Get().Record(event);
    } catch (...) {
        // The diagnostic must not interrupt an in-flight wait.
    }
}

template<class FaultReport>
[[noreturn]] inline void Fail(Event event, FaultReport report) noexcept {
    // Driver fault queries, dump capture and CRT handles can all be stuck on
    // device loss. Arm this before touching any of them. Fatal waits never resume.
    try {
        std::thread([] {
            std::this_thread::sleep_for(std::chrono::seconds(3));
            std::_Exit(23);
        }).detach();
    } catch (...) {
        std::_Exit(23);
    }
    try {
        Detail::Writer::Get().RecordFatal(event);
    } catch (...) {
        // Thread creation failure must still fail closed.
    }
    try {
        report();
        assert_fail_impl();
    } catch (...) {
        // Failure to collect optional diagnostics cannot restore the device.
    }
    std::_Exit(23);
}

[[noreturn]] inline void Fail(Event event) noexcept {
    Fail(event, [] {});
}

} // namespace Vulkan::WaitWatchdog
