// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <cstdio>
#include <windows.h>

namespace order_dlss {
inline std::uint64_t QpcNs() noexcept {
    LARGE_INTEGER counter{}, frequency{};
    if (!QueryPerformanceCounter(&counter) || !QueryPerformanceFrequency(&frequency) ||
        frequency.QuadPart <= 0)
        return 0;
    const auto ticks = std::uint64_t(counter.QuadPart), hz = std::uint64_t(frequency.QuadPart);
    return ticks / hz * 1000000000ull + ticks % hz * 1000000000ull / hz;
}
inline void InitTiming(const char* phase, std::uint64_t begin, unsigned result) noexcept {
    const auto end = QpcNs();
    std::printf("DLSS init: phase=%s start_qpc_ns=%llu end_qpc_ns=%llu ms=%.3f result=%u\n", phase,
                static_cast<unsigned long long>(begin), static_cast<unsigned long long>(end),
                double(end - begin) / 1000000.0, result);
    std::fflush(stdout);
}
} // namespace order_dlss
