// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/order_recipe_background.h"
#include "video_core/renderer_vulkan/vk_warmup_inbox.h"
#include "video_core/order_cache_io_queue.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <thread>

using namespace std::chrono_literals;
using namespace Vulkan::RecipeBackground;
int main() {
  // A menu prediction cannot admit a key outside the existing inventory.
  assert(Plan({"a", "b", "c", "d"}, {"b"}, {"missing", "b", "d"}, {"a", "d"}) ==
         (std::vector<std::string>{"b", "d", "a", "c"}));
  assert(!Enabled()); // parent suite strips inherited experiment switches
  assert(Threads(nullptr, 24) == 2 && Threads("1", 24) == 1);
  assert(Threads("32", 24) == 2 && Threads("0", 24) == 2 &&
         Threads(nullptr, 1) == 1);
  {
    // Close during a HOT write with a full deferred queue. Journal all
    // recoverable jobs on the same writer and drain a failed handoff normally.
    Storage::CacheIOQueue queue;
    std::promise<void> started, release;
    auto gate = release.get_future().share();
    std::thread::id writer;
    unsigned hot{}, saved{}, flushed{}, fallback{};
    queue.Open({}, {}, [&] {
      assert(writer == std::this_thread::get_id());
      flushed = saved;
    });
    assert(queue.Submit(std::packaged_task<void()>{[&] {
      writer = std::this_thread::get_id();
      started.set_value();
      gate.wait();
    }}, 0));
    assert(started.get_future().wait_for(1s) == std::future_status::ready);
    for (unsigned i = 0; i < 1024; ++i) {
      assert(queue.Submit(std::packaged_task<void()>{[&, i] {
        assert(i == 1023);
        ++fallback;
      }}, 64, Storage::CacheIOQueue::Class::Deferred, std::to_string(i), [&, i] {
        assert(writer == std::this_thread::get_id() && hot == 1);
        if (i == 1023) return false;
        ++saved;
        return true;
      }));
    }
    assert(queue.Submit(std::packaged_task<void()>{[&] { ++hot; }}, 16));
    auto close = std::async(std::launch::async, [&] { queue.Close(); });
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    assert(!queue.WaitForHotIdle([&] {
      assert(std::chrono::steady_clock::now() < deadline);
      return false;
    })); // closing has shut admission while the first write is still active
    release.set_value();
    assert(close.wait_for(500ms) == std::future_status::ready);
    close.get();
    const auto stats = queue.Snapshot();
    assert(stats.completed == 1026 && stats.accepted == 1026 && !stats.failed);
    assert(stats.deferred_saved_for_retry == 1023 && flushed == 1023 && fallback == 1);
  }
  {
    Storage::CacheIOQueue queue;
    std::promise<void> started, release;
    auto gate = release.get_future().share();
    std::vector<char> order;
    std::thread::id writer;
    queue.Open();
    assert(queue.Submit(std::packaged_task<void()>{[&] {
      writer = std::this_thread::get_id(); started.set_value(); gate.wait();
    }}, 0));
    assert(started.get_future().wait_for(1s) == std::future_status::ready);
    for (unsigned i = 0; i < 1024; ++i)
      assert(queue.Submit(std::packaged_task<void()>{[&] {
        assert(writer == std::this_thread::get_id()); order.push_back('d');
      }}, 0, Storage::CacheIOQueue::Class::Deferred, std::to_string(i)));
    assert(queue.Submit(std::packaged_task<void()>{[] { assert(false); }}, 0,
                        Storage::CacheIOQueue::Class::Deferred, "0"));
    assert(!queue.Submit(std::packaged_task<void()>{[] { assert(false); }}, 0,
                         Storage::CacheIOQueue::Class::Deferred, "overflow"));
    // DEFERRED cannot consume the reserved 1024 HOT slots.
    for (unsigned i = 0; i < 1024; ++i)
      assert(queue.Submit(std::packaged_task<void()>{[&] {
        assert(writer == std::this_thread::get_id()); order.push_back('h');
      }}, 0));
    release.set_value();
    queue.Close();
    const auto stats = queue.Snapshot();
    assert(stats.hot_refused == 0 && stats.deferred_refused == 1 && stats.deferred_duplicates == 1);
    assert(stats.accepted == 2049 && stats.completed == 2049 && stats.failed == 0);
    assert(order.size() == 2048);
    for (size_t i = 0; i < order.size(); ++i) assert(order[i] == (i < 1024 ? 'h' : 'd'));
  }
  {
    Storage::CacheIOQueue queue;
    std::promise<void> started, release;
    auto gate = release.get_future().share();
    std::atomic<bool> cancel{false};
    queue.Open();
    assert(queue.Submit(std::packaged_task<void()>{[&] { started.set_value(); gate.wait(); }}, 0));
    assert(started.get_future().wait_for(1s) == std::future_status::ready);
    assert(queue.Submit(std::packaged_task<void()>{[] {}}, 64 * 1024 * 1024,
                        Storage::CacheIOQueue::Class::Deferred, "large"));
    assert(!queue.Submit(std::packaged_task<void()>{[] {}}, 1,
                         Storage::CacheIOQueue::Class::Deferred, "too-large"));
    assert(queue.Submit(std::packaged_task<void()>{[] {}}, 64 * 1024 * 1024));
    auto waiting = std::async(std::launch::async, [&] {
      return queue.WaitForHotIdle([&] { return cancel.load(); });
    });
    assert(waiting.wait_for(20ms) == std::future_status::timeout);
    cancel = true;
    assert(waiting.wait_for(1s) == std::future_status::ready && !waiting.get());
    release.set_value();
    queue.Close();
    assert(queue.Snapshot().hot_refused == 0 && queue.Snapshot().deferred_refused == 1);
  }
  {
    Storage::CacheIOQueue queue;
    std::promise<void> hot_started, release_hot, deferred_started, release_deferred, journalled;
    auto hot_gate = release_hot.get_future().share();
    auto deferred_gate = release_deferred.get_future().share();
    std::atomic<unsigned> flushes{0};
    queue.Open({}, {}, [&] {
      if (flushes.fetch_add(1) == 0) journalled.set_value();
    });
    assert(queue.Submit(std::packaged_task<void()>{[&] { hot_started.set_value(); hot_gate.wait(); }}, 0));
    assert(hot_started.get_future().wait_for(1s) == std::future_status::ready);
    assert(queue.Submit(std::packaged_task<void()>{[&] {
      deferred_started.set_value(); deferred_gate.wait();
    }}, 0, Storage::CacheIOQueue::Class::Deferred, "graph"));
    queue.RequestIdle();
    release_hot.set_value();
    assert(deferred_started.get_future().wait_for(1s) == std::future_status::ready);
    // Refused-key metadata is durable before even an admitted deferred graph
    // finishes; shutdown does not need to drain the entire graph backlog first.
    assert(journalled.get_future().wait_for(0ms) == std::future_status::ready);
    release_deferred.set_value();
    queue.Close();
    assert(queue.Snapshot().failed == 0);
  }
  {
    Storage::CacheIOQueue queue;
    std::promise<void> done;
    std::vector<char> order;
    unsigned attempts = 0;
    queue.Open({}, [&] {
      if (attempts >= 2) return false;
      order.push_back('i');
      if (++attempts == 1) {
        assert(queue.Submit(std::packaged_task<void()>{[&] { order.push_back('h'); }}, 0));
        return true;
      }
      done.set_value();
      return false;
    });
    queue.RequestIdle();
    assert(done.get_future().wait_for(1s) == std::future_status::ready);
    // Close requests a final flush; the callback has no remaining graph.
    queue.Close();
    assert(order.size() == 3 && order[0] == 'i' && order[1] == 'h' && order[2] == 'i');
    assert(queue.Snapshot().failed == 0);
  }
  const std::vector<std::string> all{"g", "c", "d", "a", "b", "a"};
  assert((Plan(all, {"d", "absent"}, {"b", "d"}, {"c", "b"}) ==
          std::vector<std::string>{"d", "b", "c", "a", "g"}));
  assert((Plan(all, {}, {}, {}, {{"g", 12}, {"b", 2}}) ==
          std::vector<std::string>{"g", "b", "a", "c", "d"}));
  for (int level = 0; level < 128; ++level) {
    Ticket cancelled;
    assert(cancelled.CancelPending());
    bool pending = true;
    const auto observe = [&](bool value) { pending = value; };
    assert(!cancelled.Begin() && !cancelled.WaitObserved(observe) && !pending);
    Ticket completed;
    assert(completed.Begin());
    completed.Finish();
    pending = true;
    assert(completed.WaitObserved(observe) && !pending);
    Ticket requested, unrelated;
    assert(requested.Begin() && unrelated.Begin());
    assert(!requested.CancelPending()); // accepted host calls keep ownership
    std::promise<bool> observed;
    auto probe = observed.get_future();
    auto a = std::async(std::launch::async, [&] {
      return requested.WaitObserved([&](bool value) { observed.set_value(value); });
    });
    assert(probe.wait_for(1s) == std::future_status::ready && probe.get());
    auto b = std::async(std::launch::async, [&] { return unrelated.Wait(); });
    requested.Finish();
    assert(a.wait_for(1s) == std::future_status::ready && a.get());
    assert(b.wait_for(0ms) ==
           std::future_status::timeout); // never wait the whole batch
    unrelated.Finish();
    assert(b.wait_for(1s) == std::future_status::ready && b.get());
  }
  {
    Vulkan::WarmupInbox<int> inbox;
    inbox.Push(1);
    std::atomic<bool> stop{false};
    const auto reader = [&] { return inbox.WaitForSpace(1, [&] { return stop.load(); }); };
    auto room = std::async(std::launch::async, reader);
    assert(room.wait_for(10ms) == std::future_status::timeout);
    assert(inbox.Take(1).at(0) == 1);
    assert(room.wait_for(1s) == std::future_status::ready && room.get());
    inbox.Push(2);
    auto exit = std::async(std::launch::async, reader);
    assert(exit.wait_for(10ms) == std::future_status::timeout);
    stop = true; // close with no further owner calls
    assert(exit.wait_for(1s) == std::future_status::ready && !exit.get());
    assert(inbox.Take(1).at(0) == 2 && !reader());
  }
  for (int level = 0; level < 64; ++level) {
    auto gate = MakeRegisteredGate();
    std::atomic<unsigned> reports{0};
    assert(gate->SetReporter([&] { ++reports; }));
    std::future<void> closing;
    {
      Vulkan::WarmupInbox<std::unique_ptr<unsigned>> completed;
      for (unsigned i = 0; i < 130; ++i)
        completed.Push(std::make_unique<unsigned>(i));
      unsigned published = 0;
      const auto publish = [&](auto& item) {
        assert(item && *item == published);
        ++published;
        item.reset();
      };
      auto host_call = gate->Enter();
      completed.ConsumeReady(publish, false);
      assert(published == 64 && !completed.Empty());
      assert(host_call);
      closing = std::async(std::launch::async, [&] { gate->CloseAndWait(); });
      const auto deadline = std::chrono::steady_clock::now() + 1s;
      while (!gate->Closing() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
      assert(gate->Closing() && !gate->Enter());
      assert(closing.wait_for(0ms) == std::future_status::timeout &&
             reports == 0);
      // A normal pump can no longer enter. Finish accepted results under
      // the original lease while the closer waits for this exact owner.
      completed.ConsumeReady(publish, true);
      completed.ConsumeReady(publish, true);
      assert(published == 130 && completed.Empty());
      Ticket queued;
      if (!gate->Enter())
        queued.CancelPending();
      assert(!queued.Wait()); // rejected work still wakes an exact-key waiter
    }
    assert(closing.wait_for(1s) == std::future_status::ready);
    closing.get();
    assert(reports == 1 && !gate->SetReporter([] {}));
    gate->ClearReporter(); // no reporter may outlive its original level owner
    gate->CloseAndWait();
    assert(reports == 1);
  }
  CloseRegisteredWork(); // expired weak owners are harmless
  {
    auto gate = MakeRegisteredGate();
    auto running = std::make_shared<Ticket>();
    auto waiting = std::make_shared<Ticket>();
    auto late = std::make_shared<Ticket>();
    assert(gate->Track(running) && running->Begin() && gate->Track(waiting));
    auto waiter = std::async(std::launch::async, [&] { return waiting->Wait(); });
    std::future<void> exit;
    {
      auto lease = gate->Enter();
      exit = std::async(std::launch::async, [] { CloseRegisteredWork(); });
      assert(waiter.wait_for(500ms) == std::future_status::ready && !waiter.get());
      assert(!waiting->Begin() && !gate->Track(late) && !late->Wait());
      assert(exit.wait_for(0ms) == std::future_status::timeout);
      running->Finish();
      assert(running->Wait());
    }
    assert(exit.wait_for(500ms) == std::future_status::ready);
    exit.get();
  }
  // Repeated bounded admission must retain every refused producer's captures;
  // every accepted callback executes exactly once through the real helper.
  std::deque<std::function<void()>> jobs;
  std::mutex queue_mutex;
  std::atomic<unsigned> completed{0}, refused{0};
  std::atomic<bool> finished{false};
  std::thread consumer([&] {
    for (;;) {
      std::function<void()> job;
      {
        std::scoped_lock lock{queue_mutex};
        if (!jobs.empty()) {
          job = std::move(jobs.front());
          jobs.pop_front();
        } else if (finished.load())
          break;
      }
      if (job)
        job();
      else
        std::this_thread::yield();
    }
  });
  for (unsigned i = 0; i < 4000; ++i) {
    auto owner = std::make_shared<unsigned>(i);
    std::function<void()> job = [owner, &completed] {
      completed.fetch_add(*owner + 1);
    };
    bool accepted = false;
    while (!accepted) {
      {
        std::scoped_lock lock{queue_mutex};
        accepted = TryAppend(jobs, std::move(job), 4);
        assert(jobs.size() <= 4);
      }
      if (!accepted) {
        assert(job && owner.use_count() == 2);
        ++refused;
      }
    }
  }
  finished = true;
  consumer.join();
  assert(completed == 4000u * 4001u / 2);
  std::unordered_map<int, std::unique_ptr<int>> native;
  assert(Vulkan::PublishFirst(native, 7, std::make_unique<int>(42)));
  assert(!Vulkan::PublishFirst(native, 7, std::make_unique<int>(99)));
  assert(*native.at(7) ==
         42); // a late background result never replaces the native winner
}
