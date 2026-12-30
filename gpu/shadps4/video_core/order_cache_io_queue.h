// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <condition_variable>
#include <chrono>
#include <functional>
#include <future>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_set>

// Adapted shutdown contract from DivinusX
// 091089874cf5bcc919fc4c1d49e8f53a83c88b80, cache_storage.cpp (GPL-2.0-or-later).
// One mutex orders acceptance against closing. HOT work always drains. On
// close a DEFERRED capture can retain its exact graph in the writer's journal.
namespace Storage {
class CacheIOQueue {
public:
    enum class Class { Hot, Deferred };
    struct Stats {
        size_t accepted{}, completed{}, rejected{}, failed{};
        size_t hot_refused{}, deferred_refused{}, deferred_duplicates{}, deferred_saved_for_retry{};
    };
    ~CacheIOQueue() { Close(); }
    void Open(const std::function<void()>& initialize = {},
              std::function<bool()> idle_work = {}, std::function<void()> journal = {}) {
        std::scoped_lock lifecycle{lifecycle_mutex};
        if (worker.joinable()) return;
        {
            std::scoped_lock lock{mutex};
            closing = false;
            stats = {};
            retry_idle = false;
            idle_enabled = bool(idle_work);
            journal_enabled = bool(journal);
            journal_requested = false;
        }
        worker = std::thread([this, initialize, idle_work = std::move(idle_work), journal = std::move(journal)] {
            if (initialize) initialize();
            std::unique_lock lock{mutex};
            while (true) {
                cv.wait(lock, [this] { return closing || !jobs.empty() || !deferred.empty() || retry_idle || journal_requested; });
                if (jobs.empty() && journal_requested && journal && (!closing || deferred.empty())) {
                    journal_requested = false;
                    lock.unlock();
                    try { journal(); }
                    catch (...) { lock.lock(); ++stats.failed; lock.unlock(); }
                    lock.lock();
                    continue; // persist refused keys before draining deferred graphs
                }
                if (jobs.empty() && deferred.empty()) {
                    if (!retry_idle || !idle_work) {
                        retry_idle = false;
                        if (closing) return;
                        continue;
                    }
                    retry_idle = false;
                    lock.unlock();
                    bool again = false;
                    try { again = idle_work(); }
                    catch (...) { lock.lock(); ++stats.failed; lock.unlock(); }
                    lock.lock();
                    retry_idle |= again;
                    continue; // new HOT jobs always precede another pending capture
                }
                const bool hot = !jobs.empty();
                auto& queue = hot ? jobs : deferred;
                auto job = std::move(queue.front());
                queue.pop();
                queued_bytes -= job.bytes;
                if (!hot) deferred_bytes -= job.bytes;
                running_hot = hot;
                const bool save_for_retry = closing && !hot && journal && job.on_close;
                lock.unlock();
                bool failed = false, retained = false;
                if (save_for_retry) {
                    try { retained = job.on_close(); }
                    catch (...) {} // fall back to the accepted graph
                }
                if (!retained) {
                    try { job.task(); job.task.get_future().get(); }
                    catch (...) { failed = true; }
                }
                lock.lock();
                if (retained) {
                    ++stats.deferred_saved_for_retry;
                    journal_requested = true; // one batch flush before join
                }
                ++stats.completed;
                stats.failed += failed;
                if (!hot) deferred_keys.erase(job.key);
                running_hot = false;
                retry_idle |= bool(idle_work);
                hot_idle.notify_all();
            }
        });
    }
    bool Submit(std::packaged_task<void()> task, size_t bytes,
                Class kind = Class::Hot, std::string key = {}, std::function<bool()> on_close = {}) {
        std::scoped_lock lock{mutex};
        const bool background = kind == Class::Deferred;
        if (background && !key.empty() && deferred_keys.contains(key)) {
            ++stats.deferred_duplicates;
            return true;
        }
        // Regenerable writes are explicitly refused when bounded storage is full.
        // The caller receives false; accepted work is never silently dropped.
        if (closing || jobs.size() + deferred.size() >= MaxItems || bytes > MaxBytes - queued_bytes ||
            (background && (key.empty() || deferred.size() >= MaxItems / 2 ||
                            bytes > MaxBytes / 2 - deferred_bytes))) {
            ++stats.rejected;
            ++(background ? stats.deferred_refused : stats.hot_refused);
            return false;
        }
        queued_bytes += bytes;
        if (background) {
            deferred_bytes += bytes;
            deferred_keys.insert(key);
        }
        (background ? deferred : jobs).push({std::move(task), bytes, std::move(key), std::move(on_close)});
        ++stats.accepted;
        cv.notify_one();
        return true;
    }
    void RequestIdle() {
        std::scoped_lock lock{mutex};
        if (!closing) { retry_idle = true; journal_requested |= journal_enabled; cv.notify_one(); }
    }
    bool WaitForHotIdle(const std::function<bool()>& stop) {
        std::unique_lock lock{mutex};
        while (!closing && (!jobs.empty() || running_hot)) {
            if (stop && stop()) return false;
            hot_idle.wait_for(lock, std::chrono::milliseconds(10));
        }
        return !closing && !(stop && stop());
    }
    void Close() {
        std::scoped_lock lifecycle{lifecycle_mutex};
        {
            std::scoped_lock lock{mutex};
            closing = true;
            retry_idle |= idle_enabled;
            journal_requested |= journal_enabled;
        }
        cv.notify_all();
        hot_idle.notify_all();
        if (worker.joinable()) worker.join();
    }
    Stats Snapshot() const { std::scoped_lock lock{mutex}; return stats; }
private:
    struct Job {
        std::packaged_task<void()> task;
        size_t bytes;
        std::string key;
        std::function<bool()> on_close;
    };
    static constexpr size_t MaxItems = 2048, MaxBytes = 128 * 1024 * 1024;
    std::mutex lifecycle_mutex;
    mutable std::mutex mutex;
    std::condition_variable cv, hot_idle;
    std::queue<Job> jobs, deferred;
    std::unordered_set<std::string> deferred_keys;
    std::thread worker;
    size_t queued_bytes{}, deferred_bytes{};
    bool closing = true, running_hot = false, retry_idle = false, idle_enabled = false;
    bool journal_enabled = false, journal_requested = false;
    Stats stats;
};
} // namespace Storage
