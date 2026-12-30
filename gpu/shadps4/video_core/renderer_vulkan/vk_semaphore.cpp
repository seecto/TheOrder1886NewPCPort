// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_semaphore.h"
#include "video_core/renderer_vulkan/vk_wait_watchdog.h"

#include "common/assert.h"

namespace Vulkan {

Semaphore::Semaphore(const Instance& instance_) : instance{instance_} {
    const vk::StructureChain semaphore_chain = {
        vk::SemaphoreCreateInfo{},
        vk::SemaphoreTypeCreateInfo{
            .semaphoreType = vk::SemaphoreType::eTimeline,
            .initialValue = 0,
        },
    };
    auto [semaphore_result, sem] =
        instance.GetDevice().createSemaphoreUnique(semaphore_chain.get());
    ASSERT_MSG(semaphore_result == vk::Result::eSuccess, "Failed to create master semaphore: {}",
               vk::to_string(semaphore_result));
    semaphore = std::move(sem);
}

Semaphore::~Semaphore() = default;

void Semaphore::Refresh() {
    const auto result = RefreshCounter();
    if (result != vk::Result::eSuccess) {
        WaitWatchdog::Fail({.operation = "timeline refresh (last known value)", .result = result,
                            .queue = instance.GetGraphicsQueue(),
                            .object = WaitWatchdog::HandleValue(Handle()),
                            .observed = KnownGpuTick()});
    }
}

vk::Result Semaphore::RefreshCounter() {
    u64 this_tick{};
    u64 counter{};
    do {
        this_tick = KnownGpuTick();
        const auto [result, value] = WaitWatchdog::Observe(
            {.operation = "timeline counter query", .queue = instance.GetGraphicsQueue(),
             .object = WaitWatchdog::HandleValue(Handle()), .observed = this_tick},
            [&] { return instance.GetDevice().getSemaphoreCounterValue(*semaphore); });
        if (result != vk::Result::eSuccess) {
            return result;
        }
        counter = value;
        if (counter < this_tick) {
            break;
        }
    } while (!gpu_tick.compare_exchange_weak(this_tick, counter, std::memory_order_release,
                                             std::memory_order_relaxed));
    return vk::Result::eSuccess;
}

void Semaphore::Wait(u64 tick, std::source_location caller) {
    if (IsFree(tick)) {
        return;
    }

    const auto event = [&](const char* operation, vk::Result result,
                           std::optional<vk::Result> sample_result = {}) {
        return WaitWatchdog::Event{
            .operation = operation,
            .result = result,
            .queue = instance.GetGraphicsQueue(),
            .object = WaitWatchdog::HandleValue(Handle()),
            .target = tick,
            .observed = KnownGpuTick(),
            .sample_result = sample_result,
            .caller = caller,
        };
    };

    const auto refresh = [&] {
        const auto result = RefreshCounter();
        if (result != vk::Result::eSuccess) {
            WaitWatchdog::Fail(event("timeline counter query (last known value)", result));
        }
        return result;
    };

    refresh();
    if (IsFree(tick)) {
        return;
    }

    const vk::SemaphoreWaitInfo wait_info = {
        .semaphoreCount = 1,
        .pSemaphores = &semaphore.get(),
        .pValues = &tick,
    };

    while (true) {
        const auto start = std::chrono::steady_clock::now();
        const auto result = WaitWatchdog::Observe(
            event("timeline wait", vk::Result::eNotReady),
            [&] { return instance.GetDevice().waitSemaphores(&wait_info, WaitWatchdog::SliceNs); });
        if (result != vk::Result::eSuccess && result != vk::Result::eTimeout) {
            WaitWatchdog::Fail(event("timeline wait (last known value)", result));
        }

        const bool slow = std::chrono::steady_clock::now() - start >=
                          std::chrono::nanoseconds{WaitWatchdog::SliceNs};
        if (result == vk::Result::eTimeout || slow) {
            WaitWatchdog::Report(event("timeline wait (last known value)", result));
        }
        refresh();
        if (result == vk::Result::eSuccess) {
            return;
        }
        // The counter sample is diagnostic. Retry the wait until Vulkan confirms completion.
    }
}

} // namespace Vulkan
