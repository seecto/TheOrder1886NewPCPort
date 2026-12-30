// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Vulkan::RecipeBackground {
// Caller owns the queue lock. On refusal the job and its captured resource
// owners remain with the producer, so a deferred draw cannot disappear.
template <class Queue, class Job>
bool TryAppend(Queue &queue, Job &&job, std::size_t capacity) {
  if (queue.size() >= capacity)
    return false;
  queue.push_back(std::forward<Job>(job));
  return true;
}
inline bool Enabled() {
  const char *value = std::getenv("ORDER1886_RECIPE_BACKGROUND_WARMUP");
  return value && std::string_view{value} == "1";
}
inline unsigned Threads(const char *value, unsigned cores) {
  unsigned count = 2;
  if (value && *value) {
    char *end{};
    const auto n = std::strtoul(value, &end, 10);
    if (end != value && !*end && n >= 1 && n <= 2)
      count = unsigned(n);
  }
  return std::min(count, std::max(1u, cores));
}
// All candidates must belong to this immutable global snapshot. Unknown global
// access frequencies use lexical order; callers must not invent hit counts.
inline std::vector<std::string>
Plan(std::vector<std::string> global, const std::vector<std::string> &hot,
     const std::vector<std::string> &learned,
     const std::vector<std::string> &chapter,
     const std::unordered_map<std::string, unsigned> &frequency = {}) {
  std::unordered_set<std::string> available(global.begin(), global.end()), seen;
  std::vector<std::string> result;
  const auto append = [&](const auto &keys) {
    for (const auto &key : keys)
      if (available.contains(key) && seen.insert(key).second)
        result.push_back(key);
  };
  append(hot);
  append(learned);
  append(chapter);
  std::sort(global.begin(), global.end(), [&](const auto &a, const auto &b) {
    const auto fa = frequency.find(a), fb = frequency.find(b);
    const auto na = fa == frequency.end() ? 0u : fa->second;
    const auto nb = fb == frequency.end() ? 0u : fb->second;
    return na != nb ? na > nb : a < b;
  });
  append(global);
  return result;
}

// Shared by the actual worker job and the requesting GPU thread. No renderer
// map, guest memory, Vulkan handle or other job is accessed while waiting.
class Ticket {
public:
  bool Begin() {
    std::scoped_lock lock{mutex};
    if (cancelled || started)
      return false;
    started = true;
    return true;
  }
  bool Pending() {
    std::scoped_lock lock{mutex};
    return !started && !cancelled;
  }
  void Finish() {
    {
      std::scoped_lock lock{mutex};
      finished = true;
    }
    ready.notify_all();
  }
  bool CancelPending() {
    {
      std::scoped_lock lock{mutex};
      if (started)
        return false; // accepted host calls retain their owner until completion
      cancelled = true;
    }
    ready.notify_all();
    return true;
  }
  bool Wait() { return WaitObserved([](bool) {}); }
  // Observe the predicate under the same lock as the wait. The observer
  // must not block or re-enter this ticket.
  template <typename Observe>
  bool WaitObserved(Observe observe) {
    std::unique_lock lock{mutex};
    observe(!finished && !cancelled);
    ready.wait(lock, [&] { return finished || cancelled; });
    return finished && !cancelled;
  }

private:
  std::mutex mutex;
  std::condition_variable ready;
  bool started{}, finished{}, cancelled{};
};

// A process-exit caller only closes this CPU admission gate. It never touches
// a renderer map, a shader, a pipeline or a Vulkan queue. Accepted host calls
// finish before cache IO closes; later queued jobs cannot enter.
class WorkGate {
public:
  class Lease {
  public:
    Lease() = default;
    Lease(Lease &&other) noexcept
        : owner{std::exchange(other.owner, nullptr)} {}
    Lease(const Lease &) = delete;
    ~Lease() {
      if (owner)
        owner->Leave();
    }
    explicit operator bool() const { return owner != nullptr; }

  private:
    friend class WorkGate;
    explicit Lease(WorkGate *owner) : owner{owner} {}
    WorkGate *owner{};
  };
  Lease Enter() {
    std::scoped_lock lock{mutex};
    if (closing.load())
      return {};
    ++active;
    return Lease{this};
  }
  bool Closing() const { return closing.load(); }
  // Only weak references to queued jobs. A failed enqueue expires normally.
  // The exit caller must never walk the GPU owner's mutable ticket map.
  bool Track(const std::shared_ptr<Ticket>& ticket) {
    std::scoped_lock lock{mutex};
    if (closing.load()) {
      ticket->CancelPending();
      return false;
    }
    std::erase_if(queued, [](const auto& weak) {
      const auto job = weak.lock();
      return !job || !job->Pending();
    });
    queued.push_back(ticket);
    return true;
  }
  bool SetReporter(std::function<void()> value) {
    std::scoped_lock lock{mutex};
    if (closing.load())
      return false;
    reporter = std::move(value);
    return true;
  }
  void ClearReporter() {
    std::scoped_lock lock{mutex};
    reporter = {};
  }
  void CloseAndWait() {
    std::unique_lock lock{mutex};
    closing = true;
    for (const auto& weak : queued)
      if (auto job = weak.lock())
        job->CancelPending(); // wake exact-key waiters even when both workers are busy
    queued.clear();
    idle.wait(lock, [&] { return active == 0; });
    // Reporter reads only atomic counters/immutable identity. ClearReporter
    // synchronizes its lifetime before the GPU owner destroys its state.
    if (reporter)
      reporter();
  }

private:
  void Leave() {
    {
      std::scoped_lock lock{mutex};
      --active;
    }
    idle.notify_all();
  }
  std::mutex mutex;
  std::condition_variable idle;
  std::atomic<bool> closing{false};
  unsigned active{};
  std::vector<std::weak_ptr<Ticket>> queued;
  std::function<void()> reporter;
};
inline std::mutex exit_registry_mutex;
inline std::vector<std::weak_ptr<WorkGate>> exit_registry;
inline std::shared_ptr<WorkGate> MakeRegisteredGate() {
  auto gate = std::make_shared<WorkGate>();
  std::scoped_lock lock{exit_registry_mutex};
  std::erase_if(exit_registry, [](const auto &old) { return old.expired(); });
  exit_registry.push_back(gate);
  return gate;
}
inline void CloseRegisteredWork() {
  const auto start = std::chrono::steady_clock::now();
  std::vector<std::shared_ptr<WorkGate>> owners;
  {
    std::scoped_lock lock{exit_registry_mutex};
    for (const auto &weak : exit_registry)
      if (auto gate = weak.lock())
        owners.push_back(std::move(gate));
  }
  for (auto &gate : owners)
    gate->CloseAndWait();
  const auto elapsed = std::chrono::steady_clock::now() - start;
  std::printf("Recipe exit: owners=%zu gate_ms=%.3f\n", owners.size(),
              std::chrono::duration<double, std::milli>(elapsed).count());
}
} // namespace Vulkan::RecipeBackground
