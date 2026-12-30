// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_process_exit.h"
#include "video_core/renderer_vulkan/order_process_exit.h"
#include "video_core/renderer_vulkan/order_recipe_background.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

namespace Vulkan {
namespace {
std::mutex registry_mutex;
const Instance* registered_device{};
using Clock = std::chrono::steady_clock;

bool Acquire(std::unique_lock<std::mutex>& lock, Clock::time_point deadline) {
    return ProcessExit::AcquireUntil(
        [&] { return lock.try_lock(); }, Clock::now,
        [] { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }, deadline);
}

void Report(const char* phase, vk::Result result = vk::Result::eSuccess) {
    const auto now =
        std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::printf("GPU exit drain: utc_unix=%.6f phase=%s result=%d\n", now, phase, int(result));
    std::fflush(stdout);
}
} // namespace

bool ProcessExitDrainRequested() {
    return ProcessExit::DrainRequested(std::getenv("ORDER1886_EXIT_GPU_DRAIN"));
}

void MarkProcessExitPhase(const char* phase) {
    const auto now =
        std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::printf("GPU process exit: utc_unix=%.6f phase=%s\n", now, phase);
    std::fflush(stdout);
}

void RegisterProcessExitDevice(const Instance& instance) {
    std::scoped_lock lock{registry_mutex};
    registered_device = &instance;
}

void UnregisterProcessExitDevice(const Instance& instance) {
    std::scoped_lock lock{registry_mutex};
    if (registered_device == &instance)
        registered_device = nullptr;
}

struct ProcessExitDrain::State {
    std::unique_lock<std::mutex> registry{registry_mutex, std::defer_lock};
    std::unique_lock<std::mutex> submissions{Scheduler::submit_mutex, std::defer_lock};
    // Never destroy possibly pending fences. The token is exclusively for
    // imminent _Exit, which also deliberately avoids renderer destruction.
    std::array<vk::Fence, 3> fences{};
};

ProcessExitDrain::ProcessExitDrain() : state{std::make_unique<State>()} {
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    Report("requested");
    if (!Acquire(state->registry, deadline)) {
        Report("registry-timeout");
        return;
    }
    if (!registered_device) {
        Report("no-device");
        return;
    }
    if (!Acquire(state->submissions, deadline)) {
        Report("admission-timeout");
        return;
    }
    Report("admission-closed");
    const auto& instance = *registered_device;
    const auto device = instance.GetDevice();
    const std::array queues{instance.GetGraphicsQueue(), instance.GetPresentQueue(),
                            instance.GetSparseQueue()};
    u32 count = 0;
    for (u32 i = 0; i < queues.size(); ++i) {
        if (std::find(queues.begin(), queues.begin() + i, queues[i]) != queues.begin() + i)
            continue;
        const auto [created, fence] = device.createFence({});
        if (created != vk::Result::eSuccess) {
            Report("create-fence-failed", created);
            return;
        }
        state->fences[count++] = fence;
        // Empty submissions fence work already submitted; do NOT flush guest
        // command buffers or pending operations, and never invoke destructors.
        const auto submitted = queues[i].submit(0, nullptr, fence);
        if (submitted != vk::Result::eSuccess) {
            Report("fence-submit-failed", submitted);
            instance.ReportDeviceFault(submitted, "exit drain fence submit");
            return;
        }
    }
    const auto remaining = std::max(Clock::duration::zero(), deadline - Clock::now());
    const auto nanoseconds =
        std::chrono::duration_cast<std::chrono::nanoseconds>(remaining).count();
    const auto result = device.waitForFences(count, state->fences.data(), true, u64(nanoseconds));
    Report(result == vk::Result::eSuccess ? "submitted-work-fenced" :
           result == vk::Result::eTimeout ? "fence-wait-timeout" : "fence-wait-failed", result);
    instance.ReportDeviceFault(result, "exit drain fence wait");
    // This does not prove the display engine has finished a WSI present. It
    // distinguishes GPU execution still in flight at process teardown.
}

ProcessExitDrain::~ProcessExitDrain() = default;

std::unique_ptr<ProcessExitDrain> BeginProcessExitDrain() {
    if (RecipeBackground::Enabled()) RecipeBackground::CloseRegisteredWork();
    return ProcessExitDrainRequested() ? std::make_unique<ProcessExitDrain>() : nullptr;
}
} // namespace Vulkan
