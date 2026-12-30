// Optional raw timing evidence. Existing files are preserved, independent of UI.
#pragma once
#include "ps4_trace_queue.h"
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#ifdef _WIN32
#include <filesystem>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace Ps4PerfStats {
// A private handle keeps writes independent of process-wide CRT flushes.
class TraceFile {
#ifdef _WIN32
    HANDLE file = INVALID_HANDLE_VALUE;
#else
    int file = -1;
#endif
public:
    TraceFile() = default;
    TraceFile(const TraceFile&) = delete;
    TraceFile& operator=(const TraceFile&) = delete;
    ~TraceFile() { Close(); }

    bool Open(const char* path) {
#ifdef _WIN32
        const std::u8string encoded{path, path + std::char_traits<char>::length(path)};
        const std::filesystem::path filename{encoded};
        file = CreateFileW(filename.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        return file != INVALID_HANDLE_VALUE;
#else
        file = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
        return file >= 0;
#endif
    }
    bool Write(std::string_view data) {
#ifdef _WIN32
        DWORD written{};
        return WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) &&
               written == data.size();
#else
        return write(file, data.data(), data.size()) == static_cast<ssize_t>(data.size());
#endif
    }
    bool Close() noexcept {
#ifdef _WIN32
        return file == INVALID_HANDLE_VALUE ||
               CloseHandle(std::exchange(file, INVALID_HANDLE_VALUE)) != 0;
#else
        return file == -1 || close(std::exchange(file, -1)) == 0;
#endif
    }
};

class FrameTrace {
    struct Event {
        uint64_t timestamp, serial, address;
        bool guest, loading;
    };
    static constexpr size_t Batch = 128;
    struct Sink {
        std::unique_ptr<TraceFile> file;
        bool Write(std::span<const Event> rows) {
            std::array<char, 96 * Batch> bytes;
            size_t used = 0;
            for (const auto& e : rows) {
                const int len = std::snprintf(bytes.data() + used, bytes.size() - used,
                    "%s,%llu,%llu,%llu,%d%s", e.guest ? "guest_flip" : "host_present",
                    static_cast<unsigned long long>(e.timestamp),
                    static_cast<unsigned long long>(e.serial),
                    static_cast<unsigned long long>(e.address), int(e.loading), Newline);
                if (len <= 0 || static_cast<size_t>(len) >= bytes.size() - used) return false;
                used += static_cast<size_t>(len);
            }
            return file->Write({bytes.data(), used});
        }
        bool Close() noexcept { return file->Close(); }
    };
#ifdef _WIN32
    static constexpr const char* Newline = "\r\n";
#else
    static constexpr const char* Newline = "\n";
#endif
    TraceQueue<Event, 8192, Batch> queue;
    bool requested{};

public:
    explicit FrameTrace(const char* path) {
        if (!path || !*path) return;
        requested = true;
        try {
            auto file = std::make_unique<TraceFile>();
            std::string header = "event,timestamp_ns,render_serial,buffer_address,loading";
            header += Newline;
            if (file->Open(path) && file->Write(header)) {
                queue.Start(Sink{std::move(file)});
                return;
            }
        } catch (const std::exception&) {
            // An unavailable diagnostic must not prevent the game from starting.
        }
        std::fprintf(stderr, "Frame trace: cannot create new evidence file %s\n", path);
    }
    bool Enabled() const { return queue.Enabled(); }
    bool Requested() const { return requested; }
    bool Shutdown() { return !requested || queue.Shutdown(); }

    void Record(std::string_view event, uint64_t timestamp, uint64_t render_serial,
                uint64_t buffer_address, bool loading) {
        if (Enabled()) {
            queue.Record({timestamp, render_serial, buffer_address, event == "guest_flip", loading});
        }
    }
};
} // namespace Ps4PerfStats
