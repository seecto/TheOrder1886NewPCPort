// SPDX-License-Identifier: GPL-2.0-or-later
#include "ps4_perf_stats.h"
#include "ps4_frame_trace.h"
#include "video_core/order_frame_stalls.h"
#include "../../src/runtime_stall.h"

#include <chrono>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include "video_core/renderer_vulkan/vk_instance.h"

#ifdef _WIN32
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#endif

extern "C" uint64_t order_stall_clock() {
    return OrderStalls::Now();
}
extern "C" void order_stall_complete(StallSource source, uint64_t start) {
    using namespace OrderStalls;
    constexpr std::array mapping{Pad, Video, Audio, AudioPace, PadWorker};
    totals.Complete(mapping[source], Now() - start);
}

namespace Ps4PerfStats {

namespace {

std::mutex mutex;
Sample latest;
PresentationCounter guest_output;
std::once_flag started;
std::atomic<unsigned> requested_items{DefaultItems};

// stdout and stderr share one inherited file handle on Windows. The CRT may
// split formatted unbuffered writes into individual characters. Submit a
// complete line in one operation, even while a different thread prints stats.
inline bool LogLine(const std::string& fields) {
    const auto line = "\n" + fields + "\n";
#ifdef _WIN32
    DWORD written{};
    return WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line.data(), static_cast<DWORD>(line.size()),
                     &written, nullptr) && written == line.size();
#else
    return std::fwrite(line.data(), 1, line.size(), stdout) == line.size();
#endif
}

// Format and write stalls away from presentation, even when frame capture is off.
struct StallSink {
    std::unique_ptr<TraceFile> file;
    bool first = true;

    bool Write(std::span<const OrderStalls::Row> rows) {
        if (first) {
            first = false;
            const auto header = OrderStalls::Header();
            if (!LogLine("FrameStallColumns " + header)) return false;
            const auto path = std::getenv("ORDER1886_STALL_CSV");
            if (path && *path) {
                file = std::make_unique<TraceFile>();
                if (!file->Open(path) || !file->Write(header + "\n")) return false;
            }
        }
        for (const auto& row : rows) {
            const auto text = OrderStalls::Format(row);
            if (!LogLine("FrameStall " + text) || (file && !file->Write(text + "\n"))) return false;
        }
        return true;
    }
    bool Close() noexcept { return !file || file->Close(); }
};

// Guest exit runs atexit while callbacks can still be using the queues.
// Shut down the writers explicitly but retain both recorders until process teardown.
RecordingGate& Admission() {
    static auto* gate = new RecordingGate;
    return *gate;
}

auto& Stalls() {
    static auto* queue = new TraceQueue<OrderStalls::Row, 256, 1>;
    return *queue;
}

void WriteStall(const OrderStalls::Row& row) {
    Stalls().Record(row);
}

FrameTrace& Trace() {
    static auto* trace = new FrameTrace(std::getenv("ORDER1886_FRAME_TRACE"));
    return *trace;
}

#ifdef _WIN32
uint64_t Ticks(const FILETIME& time) {
    return (uint64_t(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

// This process's use of the GPU's 3D engines, as Task Manager shows it ("GPU Engine" counters,
// any vendor). Negative until the second sample or without the counters.
class GpuUsage {
public:
    GpuUsage() {
        if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS) {
            query = nullptr;
            return;
        }
        if (PdhAddEnglishCounterW(query, L"\\GPU Engine(*)\\Utilization Percentage", 0, &counter) !=
            ERROR_SUCCESS) {
            PdhCloseQuery(query);
            query = nullptr;
            return;
        }
        PdhCollectQueryData(query);
        pid = L"pid_" + std::to_wstring(GetCurrentProcessId()) + L"_";
    }

    float Percent() {
        if (!query || PdhCollectQueryData(query) != ERROR_SUCCESS) {
            return -1.0f;
        }
        DWORD size = 0, count = 0;
        if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &count,
                                         nullptr) != PDH_MORE_DATA) {
            return -1.0f;
        }
        buffer.resize(size);
        auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
        if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &count,
                                         items) != ERROR_SUCCESS) {
            return -1.0f;
        }
        double total = 0.0;
        for (DWORD i = 0; i < count; ++i) {
            const wchar_t* name = items[i].szName;
            if (items[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA && wcsstr(name, pid.c_str()) &&
                wcsstr(name, L"engtype_3D")) {
                total += items[i].FmtValue.doubleValue;
            }
        }
        return std::clamp(float(total), 0.0f, 100.0f);
    }

private:
    PDH_HQUERY query = nullptr;
    PDH_HCOUNTER counter = nullptr;
    std::wstring pid;
    std::vector<unsigned char> buffer;
};

void Run(const Vulkan::Instance* instance) {
    std::unique_ptr<GpuUsage> gpu;
    FILETIME created, ended, kernel, user;
    uint64_t last_process = 0, last_wall = 0;
    const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
    constexpr double GiB = 1024.0 * 1024.0 * 1024.0;
    while (true) {
        Sample s;
        const unsigned items = requested_items.load(std::memory_order_relaxed);
        if (items & (Gpu | Vram)) s.gpu_name = std::string(instance->GetModelName());
        if (GetProcessTimes(GetCurrentProcess(), &created, &ended, &kernel, &user)) {
            const uint64_t process = Ticks(kernel) + Ticks(user);
            const uint64_t wall = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count()) / 100;
            if (last_wall && wall > last_wall && process >= last_process) {
                s.cpu_percent = CpuPercent(process - last_process, wall - last_wall, cores);
            }
            last_process = process;
            last_wall = wall;
        }
        PROCESS_MEMORY_COUNTERS memory{};
        if (K32GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory))) {
            s.ram_used_gb = double(memory.WorkingSetSize) / GiB;
        }
        MEMORYSTATUSEX system{.dwLength = sizeof(MEMORYSTATUSEX)};
        if (GlobalMemoryStatusEx(&system)) {
            s.ram_total_gb = double(system.ullTotalPhys) / GiB;
        }
        if ((items & Vram) && instance->CanReportMemoryUsage()) {
            s.vram_used_gb = double(instance->GetDeviceMemoryUsage()) / GiB;
            s.vram_total_gb = double(instance->GetDeviceMemoryBudgetNow()) / GiB;
        }
        if (items & Gpu) {
            if (!gpu) gpu = std::make_unique<GpuUsage>();
            s.gpu_percent = gpu->Percent();
        }
        {
            std::scoped_lock lock{mutex};
            latest = std::move(s);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
}
#else
void Run(const Vulkan::Instance* instance) {
    while (true) {
        Sample s;
        s.gpu_name = std::string(instance->GetModelName());
        {
            std::scoped_lock lock{mutex};
            latest = std::move(s);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
}
#endif

} // namespace

void StartRecording() {
    // The swap thread must never pay even the initial file creation cost.
    (void)Admission();
    auto& trace = Trace();
    if (trace.Requested()) {
        LogLine("Frame trace: asynchronous writer requested");
        LogLine("FrameStall coverage: wall>50ms or pipeline_driver_ns>0");
    }
    try {
        Stalls().Start(StallSink{});
    } catch (const std::exception&) {
        LogLine("FrameStall CSV writer startup failed");
    }
    std::atexit(StopRecording);
}

void StopRecording() {
    static std::once_flag closed;
    std::call_once(closed, [] {
        auto& trace = Trace();
        if (!Admission().Close()) std::_Exit(23);
        const bool frames_done = trace.Shutdown();
        // Never write a fallback to a stalled output handle. The missing completion
        // marker invalidates the run. Do not flush that handle again on the exit path.
        if (!Stalls().Shutdown()) {
            if (Stalls().TimedOut()) std::_Exit(23);
            LogLine("FrameStall CSV writer incomplete");
        } else if (trace.Requested()) {
            LogLine(frames_done ? "Frame trace: asynchronous writer complete"
                                : "Frame trace: incomplete timing evidence");
        }
    });
}

void Start(const Vulkan::Instance& instance, unsigned items) {
    requested_items.store(items, std::memory_order_relaxed);
    // ponytail: never joined; a thread that ended while the game ran crashed in ntdll
    // (vk_pipeline_serialization.cpp, StopWarmUp). It sleeps between samples.
    std::call_once(started, [&] { std::thread(Run, &instance).detach(); });
}

void OnGuestFlip(uint64_t render_serial, uint64_t buffer_address, bool blank) {
    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    Admission().Run([&] {
        static OrderStalls::Recorder recorder;
        recorder.Flip(uint64_t(now_ns), render_serial, blank, OrderStalls::totals, WriteStall);
        std::scoped_lock lock{mutex};
        guest_output.Present(uint64_t(now_ns), false);
        Trace().Record("guest_flip", uint64_t(now_ns), render_serial, buffer_address, blank);
    });
}

void OnHostPresented(uint64_t timestamp_ns, bool loading) {
    Admission().Run([&] {
        if (loading) OrderStalls::totals.loads.fetch_add(1, std::memory_order_relaxed);
        Trace().Record("host_present", timestamp_ns, 0, 0, loading);
    });
}

Sample Latest() {
    std::scoped_lock lock{mutex};
    auto sample = latest;
    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    const auto timing = guest_output.Latest(uint64_t(now_ns));
    sample.game_fps = timing.fps;
    sample.game_frame_ms = timing.interval_ms;
    sample.game_stale = timing.stale;
    return sample;
}

} // namespace Ps4PerfStats

extern "C" void order_pad_delay(const char* what, uint64_t start, uint64_t elapsed) {
    Ps4PerfStats::LogLine(std::string("PadDelay op=") + what + " start_ns=" + std::to_string(start) +
            " elapsed_ns=" + std::to_string(elapsed));
}
