// SPDX-License-Identifier: GPL-2.0-or-later
// See vk_order_camera_lead.h.

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "video_core/renderer_vulkan/vk_order_ao.h"
#include "video_core/renderer_vulkan/vk_order_camera_lead.h"

#ifdef _WIN32
#include <windows.h>
#define PSAPI_VERSION 2
#include <psapi.h>
#endif

extern "C" {
// runtime_memory.c
void runtime_memory_read_backing(uintptr_t address, void* data, uint64_t size);
int runtime_memory_region(uintptr_t address, uintptr_t* start, uintptr_t* end, int* mapped);
}

namespace Vulkan {

namespace {

constexpr uintptr_t ImageBase = 0x0800000000ull; ///< runtime_memory.c LOW_MIN
constexpr uintptr_t UserBase = 0x1000000000ull;  ///< and USER_MIN
constexpr size_t MaxCandidates = 4096;
constexpr float ScanTolerance = 0.002f;
constexpr float Degree = 0.01745329252f;
/// A camera moving faster than this between two frames can tell a newer copy from a stale one.
constexpr float MovingAngle = 0.15f * Degree;
constexpr u32 TrustedMoves = 24;

bool IsRotation(const ViewRotation& r) {
    for (int i = 0; i < 3; ++i) {
        float length = 0.0f;
        for (int k = 0; k < 3; ++k) {
            length += r[i * 3 + k] * r[i * 3 + k];
        }
        if (!(std::abs(length - 1.0f) < 0.02f)) {
            return false;
        }
    }
    return true;
}

u32 Weight(u64 bits) {
    return static_cast<u32>(std::popcount(bits));
}

/// Guest memory as it is now. The direct and flexible range is read from its backing (GPU page
/// protections aside); the image and low memory are ordinary allocations outside that table.
void ReadGuest(u64 address, void* data, size_t size) {
    if (address >= UserBase) {
        runtime_memory_read_backing(static_cast<uintptr_t>(address), data, size);
        return;
    }
#ifdef _WIN32
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), data, size,
                           &got)) {
        std::memset(data, 0, size);
    }
#else
    std::memset(data, 0, size);
#endif
}

} // namespace

float RotationAngle(const ViewRotation& a, const ViewRotation& b) {
    float sum = 0.0f;
    for (int i = 0; i < 9; ++i) {
        const float d = a[i] - b[i];
        sum += d * d;
    }
    // |A - B| = 2 sqrt(2) sin(angle / 2).
    return 2.0f * std::asin(std::min(1.0f, std::sqrt(sum / 8.0f)));
}

OrderCameraLead& OrderCameraLead::Get() {
    static OrderCameraLead lead;
    return lead;
}

OrderCameraLead::~OrderCameraLead() {
    stop = true;
    if (scan_thread.joinable()) {
        scan_thread.join();
    }
}

bool OrderCameraLead::Read(const Candidate& candidate, ViewRotation& out) {
    std::array<float, 11> stored{};
    const u32 floats = candidate.stride * 2 + 3;
    ReadGuest(candidate.address, stored.data(), floats * sizeof(float));
    for (u32 k = 0; k < 3; ++k) {
        const u32 p = candidate.row[k];
        for (u32 c = 0; c < 3; ++c) {
            const float value = candidate.sign[k] * stored[k * candidate.stride + c];
            out[candidate.transposed ? c * 3 + p : p * 3 + c] = value;
        }
    }
    return IsRotation(out);
}

FrameView OrderCameraLead::Capture() {
    const u64 serial = LatestOrderCameraSerial();
    const auto& camera = LatestOrderCamera();
    if (!camera || serial == camera_serial) {
        still_frames = 0;
        return {};
    }
    camera_serial = serial;
    FrameView view{
        .valid = true,
        .index = ++frame_index,
        .ndc_to_view_x = camera->ndc_to_view_x,
        .ndc_to_view_y = camera->ndc_to_view_y,
        .near_plane = camera->near_plane,
        .far_plane = camera->far_plane,
        .depth_a = camera->depth_a,
        .depth_b = camera->depth_b,
    };
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column) {
            view.rotation[row * 3 + column] = camera->world_to_view[column][row];
        }
    }
    std::scoped_lock lock{mutex};
    Score(view);
    const bool still =
        previous.valid && RotationAngle(previous.rotation, view.rotation) < 0.02f * Degree;
    still_frames = still ? still_frames + 1 : 0;
    previous = view;
    // Search while the camera holds still (then every copy, old or newer, agrees), unless a copy
    // already found is right or still being judged.
    if (still_frames >= 6 && view.index >= next_scan_at && !scanning &&
        std::ranges::none_of(candidates, [](const Candidate& c) {
            return c.seen < TrustedMoves || Right(c);
        })) {
        next_scan_at = view.index + 600;
        StartScan(view.rotation);
    }
    if (view.index % 1800 == 0) {
        Report();
    }
    return view;
}

void OrderCameraLead::Score(const FrameView& now) {
    if (!previous.valid || now.index != previous.index + 1) {
        return;
    }
    const float moved = RotationAngle(previous.rotation, now.rotation);
    if (moved < MovingAngle || moved > 25.0f * Degree) {
        return; // still, or a cut
    }
    ++moving_frames;
    const float tolerance = std::max(0.04f * Degree, 0.2f * moved);
    for (auto& candidate : candidates) {
        if (candidate.read_index != previous.index) {
            continue;
        }
        // What it held before the previous frame was presented, against what is drawn now.
        const bool hit = RotationAngle(candidate.read, now.rotation) < tolerance;
        candidate.hits = (candidate.hits << 1) | u64(hit);
        candidate.seen = std::min(candidate.seen + 1, 64u);
    }
    // Copies that are not newer are dropped: what a stale copy or an unrelated matrix shows.
    std::erase_if(candidates, [](const Candidate& c) {
        return c.seen >= 16 && Weight(c.hits) * 2 < c.seen;
    });
}

bool OrderCameraLead::Right(const Candidate& candidate) {
    return candidate.seen >= TrustedMoves && Weight(candidate.hits) * 100 >= candidate.seen * 90;
}

const OrderCameraLead::Candidate* OrderCameraLead::Best() const {
    const Candidate* best = nullptr;
    for (const auto& candidate : candidates) {
        // A miss can be the copy running two frames ahead; two in the last four is something else.
        if (!Right(candidate) || Weight(candidate.hits & 0xf) < 3) {
            continue;
        }
        // Keep the one in use while it stays good.
        if (candidate.address == used_address) {
            return &candidate;
        }
        if (!best || Weight(candidate.hits) * best->seen > Weight(best->hits) * candidate.seen) {
            best = &candidate;
        }
    }
    return best;
}

std::optional<ViewRotation> OrderCameraLead::AtPresent(const FrameView& view) {
    if (!view.valid) {
        return std::nullopt;
    }
    std::scoped_lock lock{mutex};
    ++presented;
    for (auto& candidate : candidates) {
        ViewRotation value{};
        candidate.read_index = view.index;
        if (!Read(candidate, value)) {
            value = {};
        }
        candidate.read = value;
    }
    const Candidate* best = Best();
    if (!best) {
        return std::nullopt;
    }
    if (best->address != used_address) {
        used_address = best->address;
        std::printf("Frame warp: camera copy at %#llx in use (%u of %u moving frames right)\n",
                    static_cast<unsigned long long>(best->address), Weight(best->hits), best->seen);
        std::fflush(stdout);
    }
    ++newer;
    return best->read;
}

void OrderCameraLead::Report() {
    u32 best_hits = 0, best_seen = 0;
    for (const auto& candidate : candidates) {
        if (candidate.seen && Weight(candidate.hits) * std::max(best_seen, 1u) >
                                  best_hits * candidate.seen) {
            best_hits = Weight(candidate.hits);
            best_seen = candidate.seen;
        }
    }
    std::printf("Frame warp: camera search: %zu copies, best right in %u of %u moving frames, "
                "%llu moving frames; newer camera for %llu of %llu presents\n",
                candidates.size(), best_hits, best_seen,
                static_cast<unsigned long long>(moving_frames),
                static_cast<unsigned long long>(newer),
                static_cast<unsigned long long>(presented));
    std::fflush(stdout);
}

void OrderCameraLead::StartScan(const ViewRotation& rotation) {
    if (scan_thread.joinable()) {
        scan_thread.join();
    }
    scanning = true;
    scan_thread = std::thread([this, rotation] {
        Scan(rotation);
        scanning = false;
    });
}

namespace {

struct Matcher {
    ViewRotation r;
    std::array<u8, 1040> wanted{}; ///< by |value| * 1024

    explicit Matcher(const ViewRotation& rotation) : r{rotation} {
        for (const float value : r) {
            const int bin = int(std::abs(value) * 1024.0f);
            for (int i = bin - 2; i <= bin + 2; ++i) {
                if (i >= 0 && i < int(wanted.size())) {
                    wanted[i] = 1;
                }
            }
        }
    }

    /// Which row (of the matrix, or of its transpose) `v` is, up to sign.
    bool Row(const float* v, bool transposed, u32 exclude, u8& row, float& sign) const {
        for (u32 p = 0; p < 3; ++p) {
            if (exclude & (1u << p)) {
                continue;
            }
            for (const float s : {1.0f, -1.0f}) {
                bool same = true;
                for (u32 c = 0; c < 3 && same; ++c) {
                    const float want = transposed ? r[c * 3 + p] : r[p * 3 + c];
                    same = std::abs(v[c] * s - want) < ScanTolerance;
                }
                if (same) {
                    row = u8(p);
                    sign = s;
                    return true;
                }
            }
        }
        return false;
    }
};

} // namespace

void OrderCameraLead::Scan(ViewRotation rotation) {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const auto begin = std::chrono::steady_clock::now();
    const Matcher matcher{rotation};
    std::vector<Candidate> found;
    u64 bytes = 0;

    constexpr size_t Chunk = 1 << 20;
    constexpr size_t Page = 4096;
    constexpr size_t Tail = 64; ///< a matrix may cross the chunk's end
    std::vector<float> buffer((Chunk + Tail) / sizeof(float));
    std::vector<PSAPI_WORKING_SET_EX_INFORMATION> pages(Chunk / Page);

    const auto search = [&](uintptr_t address, size_t floats, size_t limit) {
        const float* data = buffer.data();
        // Matrices are 16-byte aligned.
        for (size_t i = 0; i < limit && found.size() < MaxCandidates; i += 4) {
            const float first = std::abs(data[i]);
            if (!(first < 1.01f) || !matcher.wanted[size_t(first * 1024.0f)]) {
                continue;
            }
            const float length =
                data[i] * data[i] + data[i + 1] * data[i + 1] + data[i + 2] * data[i + 2];
            if (!(std::abs(length - 1.0f) < 0.01f)) {
                continue;
            }
            for (const bool transposed : {false, true}) {
                Candidate c{.address = address + i * sizeof(float), .transposed = transposed};
                if (!matcher.Row(data + i, transposed, 0, c.row[0], c.sign[0])) {
                    continue;
                }
                for (const u32 stride : {4u, 3u}) {
                    if (i + stride * 2 + 3 > floats ||
                        !matcher.Row(data + i + stride, transposed, 1u << c.row[0], c.row[1],
                                     c.sign[1]) ||
                        !matcher.Row(data + i + stride * 2, transposed,
                                     (1u << c.row[0]) | (1u << c.row[1]), c.row[2], c.sign[2])) {
                        continue;
                    }
                    c.stride = stride;
                    found.push_back(c);
                    break;
                }
            }
        }
    };

    // Only pages in the working set: the camera is in memory in use, and reading untouched
    // memory would take it into use.
    const auto range = [&](uintptr_t start, uintptr_t end, bool guest) {
        start &= ~uintptr_t(Page - 1);
        for (uintptr_t at = start; at < end && !stop; at += Chunk) {
            const size_t size = std::min<uintptr_t>(end - at, Chunk);
            const size_t count = size / Page;
            for (size_t p = 0; p < count; ++p) {
                pages[p].VirtualAddress = reinterpret_cast<void*>(at + p * Page);
            }
            if (!count || !QueryWorkingSetEx(GetCurrentProcess(), pages.data(),
                                             DWORD(count * sizeof(pages[0])))) {
                continue;
            }
            for (size_t p = 0; p < count;) {
                if (!pages[p].VirtualAttributes.Valid) {
                    ++p;
                    continue;
                }
                size_t q = p + 1;
                while (q < count && pages[q].VirtualAttributes.Valid) {
                    ++q;
                }
                const uintptr_t from = at + p * Page;
                const size_t length = (q - p) * Page;
                const size_t extra = std::min<uintptr_t>(end - (from + length), Tail);
                std::memset(buffer.data() + length / sizeof(float), 0, Tail);
                if (guest) {
                    runtime_memory_read_backing(from, buffer.data(), length + extra);
                } else {
                    SIZE_T got = 0;
                    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(from),
                                           buffer.data(), length + extra, &got)) {
                        p = q;
                        continue;
                    }
                }
                search(from, (length + extra) / sizeof(float), length / sizeof(float));
                bytes += length;
                p = q;
            }
        }
    };

    // The guest's direct and flexible memory.
    uintptr_t at = UserBase, start = 0, end = 0;
    int mapped = 0;
    while (!stop && found.size() < MaxCandidates &&
           runtime_memory_region(at, &start, &end, &mapped) && end > at) {
        if (mapped) {
            range(std::max(start, at), end, true);
        }
        at = end;
    }
    // The executable's image and other memory the runtime gives the guest.
    for (uintptr_t address = ImageBase; address < UserBase && !stop;) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info))) {
            break;
        }
        const uintptr_t next = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
        if (info.State == MEM_COMMIT && !(info.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
            range(address, std::min(next, UserBase), false);
        }
        address = next;
    }
    if (stop) {
        return;
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - begin)
                        .count();
    std::printf("Frame warp: camera search read %llu MiB in %lld ms: %zu copies of the camera\n",
                static_cast<unsigned long long>(bytes >> 20), static_cast<long long>(ms),
                found.size());
    std::fflush(stdout);
    std::scoped_lock lock{mutex};
    // Copies already known keep their record.
    for (const auto& c : found) {
        if (candidates.size() < MaxCandidates &&
            std::ranges::none_of(candidates, [&](const Candidate& k) {
                return k.address == c.address && k.transposed == c.transposed && k.stride == c.stride;
            })) {
            candidates.push_back(c);
        }
    }
#endif
}

} // namespace Vulkan
