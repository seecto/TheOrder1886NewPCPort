// SPDX-License-Identifier: GPL-2.0-or-later
// helpers of the background pipeline cache warm-up (vk_pipeline_serialization.cpp).

#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

namespace Vulkan {

inline bool UseOnDemandPipelines(bool binary_cache, bool supported, bool capture_only) {
    return binary_cache && supported && !capture_only;
}

/// Warm-up threads: one on four cores or fewer, otherwise all but two, at most six.
inline unsigned WarmupThreadCount(unsigned cores) {
    return cores <= 4 ? 1u : std::min(cores - 2, 6u);
}

/// Items made on worker threads, handed to the GPU thread a few at a time so that a frame
/// never pays for the whole cache at once.
template <typename T>
class WarmupInbox {
public:
    void Push(T item) {
        std::scoped_lock lock{mutex};
        items.push_back(std::move(item));
    }

    // Only the background reader may wait. The owner always takes without
    // waiting. Shutdown can close the admission gate without touching this
    // inbox, so recheck the stop predicate even if the consumer disappears.
    template <typename Stop>
    bool WaitForSpace(std::size_t limit, Stop stop) {
        std::unique_lock lock{mutex};
        while (items.size() >= limit) {
            if (stop()) return false;
            space.wait_for(lock, std::chrono::milliseconds(2));
        }
        return !stop();
    }

    /// At most `max` items, oldest first.
    std::vector<T> Take(std::size_t max) {
        std::scoped_lock lock{mutex};
        const std::size_t count = std::min(max, items.size());
        std::vector<T> out;
        out.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            out.push_back(std::move(items.front()));
            items.pop_front();
        }
        if (count) space.notify_one();
        return out;
    }

    // Only drain after producers have stopped. Publication stays on the owner
    // thread, outside the inbox lock and inside its existing admission.
    template <typename Publish>
    void ConsumeReady(Publish publish, bool drain) {
        do {
            auto batch = Take(64);
            for (auto& item : batch) publish(item);
            if (batch.size() < 64) break;
        } while (drain);
    }

    bool Empty() {
        std::scoped_lock lock{mutex};
        return items.empty();
    }

private:
    std::mutex mutex;
    std::condition_variable space;
    std::deque<T> items;
};

/// The first pipeline ready for a key is kept: a warm-up pipeline that arrives after the
/// game compiled the same one (or the reverse) is dropped. True when `value` was stored.
template <typename Map, typename Key, typename Value>
bool PublishFirst(Map& map, const Key& key, Value&& value) {
    return map.try_emplace(key, std::forward<Value>(value)).second;
}

} // namespace Vulkan
