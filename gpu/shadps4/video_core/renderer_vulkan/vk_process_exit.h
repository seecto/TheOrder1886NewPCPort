// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <memory>

namespace Vulkan {
class Instance;
bool ProcessExitDrainRequested();
void MarkProcessExitPhase(const char* phase);
void RegisterProcessExitDevice(const Instance& instance);
void UnregisterProcessExitDevice(const Instance& instance);

class ProcessExitDrain {
  public:
    ProcessExitDrain();
    ~ProcessExitDrain();
    ProcessExitDrain(const ProcessExitDrain&) = delete;
    ProcessExitDrain& operator=(const ProcessExitDrain&) = delete;

  private:
    struct State;
    std::unique_ptr<State> state;
};
// Keep this token alive through _Exit. It holds admission closed; releasing it
// would let producer threads submit new work after the drain's fence.
std::unique_ptr<ProcessExitDrain> BeginProcessExitDrain();
} // namespace Vulkan
