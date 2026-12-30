// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/order_process_exit.h"
#include <cassert>
#include <mutex>

int main() {
    using Vulkan::ProcessExit::DrainRequested;
    assert(DrainRequested(nullptr));
    assert(DrainRequested(""));
    assert(DrainRequested("1"));
    assert(!DrainRequested("0"));
    assert(DrainRequested("00"));
    assert(DrainRequested("01"));
    assert(DrainRequested("false"));
    assert(DrainRequested(" 0"));
    assert(DrainRequested("0 "));

    using Vulkan::ProcessExit::AcquireUntil;
    int clock = 0, attempts = 0;
    auto now = [&] { return clock; };
    auto pause = [&] { ++clock; };
    assert(!AcquireUntil(
        [&] {
            ++attempts;
            return false;
        },
        now, pause, 3));
    assert(clock == 3 && attempts == 3);
    assert(!AcquireUntil(
        [] {
            assert(false);
            return true;
        },
        now, pause, 3));

    clock = attempts = 0;
    assert(AcquireUntil([&] { return ++attempts == 3; }, now, pause, 3));
    assert(clock == 2 && attempts == 3);

    // Admission remains owned by the caller through its exit work, rather
    // than being released by a temporary helper before persistence/_Exit.
    std::mutex mutex;
    std::unique_lock<std::mutex> held{mutex, std::defer_lock};
    clock = 0;
    assert(AcquireUntil([&] { return held.try_lock(); }, now, pause, 3));
    assert(held.owns_lock());
    held.unlock();
    assert(!held.owns_lock());
}
