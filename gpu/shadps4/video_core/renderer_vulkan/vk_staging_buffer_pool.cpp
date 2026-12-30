// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/order_frame_stalls.h"
#include "ps4_toggles.h"
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#ifdef _WIN32
#include <windows.h>
#endif

#include "common/alignment.h"
#include "common/assert.h"
#include "common/types.h"
#include "core/devtools/widget/gpu_memory.h"
#include "video_core/order_memory_policy.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"

namespace Vulkan {

using VideoCore::MemoryType;

namespace {

// staging memory is populated (allocated and cleared) by the kernel on first CPU access,
// ~2 ms per 16 MiB block. Streaming bursts a few seconds apart re-created the blocks trimmed
// in between and copies into them ran at 0.3 GB/s (stutter). Blocks now live 30 s idle, the
// upload ring keeps ORDER1886_STAGING_KEEP_MB (512) and is populated at startup.
constexpr u64 RING_IDLE_FRAMES = 3000;
constexpr u64 LARGE_IDLE_FRAMES = 3000;
constexpr u64 PREWARM_BLOCKS = 8;
constexpr u64 LARGE_MIN_GRANULARITY = 64_KB;
constexpr u64 BLOCK_SIZE = 16_MB;

u64 RoundAllocationSize(u64 size) {
    const u64 step = std::max(std::bit_floor(size) / 4, LARGE_MIN_GRANULARITY);
    return Common::AlignUp(size, step);
}

} // Anonymous namespace

StagingBufferPool::StagingBufferPool(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_} {
    const char* trace = std::getenv("ORDER1886_STAGE_TRACE");
    trace_allocations = trace && *trace;
    const char* env = std::getenv("ORDER1886_STAGING_KEEP_MB");
    keep_blocks = (env ? std::strtoull(env, nullptr, 10) : 512) * 1_MB / BLOCK_SIZE;
    device_keep_blocks = VideoCore::MemoryPolicy::DeviceRingKeepBlocks(
        keep_blocks,
        VideoCore::MemoryPolicy::LowVram(instance.IsIntegrated(),
                                         instance.GetDeviceLocalMemorySize()),
        BLOCK_SIZE);
    Ring& ring = rings[u32(MemoryType::HostUncached)];
    for (u64 i = 0; i < PREWARM_BLOCKS; ++i) {
        auto& block = ring.blocks.emplace_back(Block{
            .buffer = std::make_unique<VideoCore::StreamBuffer>(
                instance, scheduler, MemoryType::HostUncached, BLOCK_SIZE),
            .last_used_frame = frame,
        });
        if (!block.buffer->mapped_data.empty()) {
            std::memset(block.buffer->mapped_data.data(), 0, block.buffer->mapped_data.size());
        }
    }

    // Private diagnostic: move the measured detile allocation bursts ahead of the
    // first flip. Only use idle, unsubmitted storage. Request/Reserve still choose
    // the allocation and retain the normal scheduler and deferred lifetimes.
    const char* preset = std::getenv("ORDER1886_DEVICE_STAGING_PREWARM");
    if (!preset || (std::strcmp(preset, "2560") && std::strcmp(preset, "3840"))) {
        return;
    }
    if (instance.GetVendorID() != 0x10de || !instance.CanReportMemoryUsage()) {
        return;
    }
    const auto budget = instance.GetDeviceMemoryBudgetNow();
    const auto usage = instance.GetDeviceMemoryUsage();
    if (usage >= budget || budget - usage < 12288_MB) {
        std::printf("Device staging prewarm skipped: insufficient device budget\n");
        return;
    }
    const auto start = OrderStalls::Now();
    const bool wide = std::strcmp(preset, "3840") == 0;
    const unsigned blocks = wide ? 18 : 14;
    constexpr auto type = MemoryType::DeviceLocal;
    auto& local = rings[u32(type)].blocks;
    auto& buffers = large_caches[u32(type)];
    u64 bytes = 0;
    for (unsigned i = 0; i < blocks; ++i) {
        local.emplace_back(Block{
            .buffer = std::make_unique<VideoCore::StreamBuffer>(instance, scheduler, type, BLOCK_SIZE),
            .last_used_frame = frame,
        });
        bytes += BLOCK_SIZE;
    }
    const auto reserve = [&](u64 size, unsigned count) {
        for (unsigned i = 0; i < count; ++i) {
            buffers.emplace_back(LargeBuffer{
                .buffer = std::make_unique<VideoCore::Buffer>(instance, 0, size, type,
                                                              "StagingBufferPool:Dedicated"),
                .tick = 0,
                .last_used_frame = frame,
                .held = false,
            });
            bytes += size;
        }
    };
    reserve(24_MB, wide ? 2 : 6);
    if (wide) {
        reserve(28_MB, 4);
        reserve(48_MB, 5);
        reserve(56_MB, 1);
    }
    reserve(128_MB, 2);
    std::printf("Device staging prewarm preset=%s bytes=%llu ring=%zu dedicated=%zu ns=%llu\n",
                preset, (unsigned long long)bytes, local.size(), buffers.size(),
                (unsigned long long)(OrderStalls::Now() - start));
#ifdef _WIN32
    const char* upload = std::getenv("ORDER1886_UPLOAD_STAGING_PREWARM");
    if (!upload || std::strcmp(upload, "1")) return;
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (!GlobalMemoryStatusEx(&status) || status.ullAvailPhys < 8192_MB ||
        status.ullAvailPageFile < 12288_MB) {
        std::printf("Upload staging prewarm skipped: insufficient host budget\n");
        return;
    }
    const auto host_start = OrderStalls::Now();
    constexpr auto host = MemoryType::HostUncached;
    auto& uploads = large_caches[u32(host)];
    u64 touched = 0;
    const auto populate = [&](VideoCore::Buffer& buffer) {
        if (!buffer.mapped_data.empty()) {
            std::memset(buffer.mapped_data.data(), 0, buffer.mapped_data.size());
            touched += buffer.mapped_data.size();
        }
    };
    const u64 total = std::min<u64>(keep_blocks, wide ? 19 : 16);
    while (ring.blocks.size() < total) {
        auto& block = ring.blocks.emplace_back(Block{
            .buffer = std::make_unique<VideoCore::StreamBuffer>(instance, scheduler, host, BLOCK_SIZE),
            .last_used_frame = frame,
        });
        populate(*block.buffer);
    }
    const auto prefill = [&](u64 size, unsigned count) {
        for (unsigned i = 0; i < count; ++i) {
            auto& item = uploads.emplace_back(LargeBuffer{
                .buffer = std::make_unique<VideoCore::Buffer>(instance, 0, size, host,
                                                              "StagingBufferPool:Dedicated"),
                .tick = 0,
                .last_used_frame = frame,
                .held = false,
            });
            populate(*item.buffer);
        }
    };
    prefill(24_MB, wide ? 2 : 6);
    if (wide) {
        prefill(28_MB, 4);
        prefill(48_MB, 6);
        prefill(56_MB, 1);
    }
    prefill(128_MB, 2);
    std::printf("Upload staging prewarm preset=%s bytes=%llu ring=%zu dedicated=%zu ns=%llu\n",
                preset, (unsigned long long)touched, ring.blocks.size(), uploads.size(),
                (unsigned long long)(OrderStalls::Now() - host_start));
#endif
}

StagingBufferPool::~StagingBufferPool() = default;

StagingBufferRef StagingBufferPool::Request(u64 size, MemoryType type, u64 alignment,
                                            bool deferred, std::source_location caller) {
    OrderStalls::totals.staging_bytes.fetch_add(size, std::memory_order_relaxed);
    Ring& ring = rings[u32(type)];
    const bool dedicated = deferred || size > BLOCK_SIZE;
    const auto request = [&] {
        return dedicated ? RequestLarge(size, type, deferred)
                         : RequestFromRing(ring, size, alignment, type);
    };
    if (!trace_allocations) {
        OrderStalls::Scope timer{OrderStalls::Staging};
        return request();
    }
    const auto count = [&] { return dedicated ? large_caches[u32(type)].size() : ring.blocks.size(); };
    const size_t before = count();
    const u64 begin = OrderStalls::Now();
    const auto ref = request();
    const u64 end = OrderStalls::Now();
    OrderStalls::totals.Complete(OrderStalls::Staging, end - begin);
    // Do not move acquisition or lifetime. Observe pool growth before returning to the caller.
    if (before != count() || end - begin >= 250'000 || size >= BLOCK_SIZE) {
        const char* file = caller.file_name();
        for (const char* p = file; *p; ++p) {
            if (*p == '/' || *p == '\\') file = p + 1;
        }
        std::printf("StagePool begin=%llu ns=%llu type=%u dedicated=%u deferred=%u "
                    "requested=%llu capacity=%llu fresh=%u entries=%zu tick=%llu at=%s:%u\n",
                    (unsigned long long)begin, (unsigned long long)(end - begin), unsigned(type),
                    unsigned(dedicated), unsigned(deferred), (unsigned long long)size,
                    (unsigned long long)ref.buffer->SizeBytes(), unsigned(before != count()),
                    count(), (unsigned long long)scheduler.CurrentTick(), file, unsigned(caller.line()));
    }
    return ref;
}

StagingBufferRef StagingBufferPool::RequestFromRing(Ring& ring, u64 size, u64 alignment,
                                                    MemoryType type) {
    Block* best{};
    u64 best_offset{};
    for (size_t i = 0; i < ring.blocks.size(); ++i) {
        const size_t index = (ring.current + i) % ring.blocks.size();
        Block* block = &ring.blocks[index];
        if (const auto offset = block->buffer->Reserve(size, alignment, false)) {
            ring.current = index;
            best = block;
            best_offset = *offset;
            break;
        }
    }

    if (!best) {
        best = &ring.blocks.emplace_back(Block{
            .buffer =
                std::make_unique<VideoCore::StreamBuffer>(instance, scheduler, type, BLOCK_SIZE),
            .last_used_frame = frame,
        });
        ring.current = ring.blocks.size() - 1;
        best_offset = *best->buffer->Reserve(size, alignment, false);
    }

    auto& buffer = *best->buffer;
    best->last_used_frame = frame;

    StagingBufferRef ref{
        .buffer = &buffer,
        .offset = best_offset,
        .size = size,
        .type = type,
    };
    if (!buffer.mapped_data.empty()) {
        ref.mapped = buffer.mapped_data.data() + best_offset;
    }
    return ref;
}

StagingBufferRef StagingBufferPool::RequestLarge(u64 size, MemoryType type, bool deferred) {
    auto& cache = large_caches[u32(type)];
    const u64 max_size = std::max(size + size / 4, RoundAllocationSize(size));

    LargeBuffer* best{};
    for (LargeBuffer& entry : cache) {
        const u64 entry_size = entry.buffer->SizeBytes();
        if (entry.held || entry_size < size || entry_size > max_size ||
            !scheduler.IsFree(entry.tick)) {
            continue;
        }
        if (!best || entry_size < best->buffer->SizeBytes()) {
            best = &entry;
        }
    }

    if (!best) {
        best = &cache.emplace_back(LargeBuffer{
            .buffer = std::make_unique<VideoCore::Buffer>(instance, 0, RoundAllocationSize(size),
                                                          type, "StagingBufferPool:Dedicated"),
            .tick = 0,
            .last_used_frame = frame,
            .held = false,
        });
    }

    best->tick = scheduler.CurrentTick();
    best->last_used_frame = frame;
    best->held = deferred;

    VideoCore::Buffer& buffer = *best->buffer;
    StagingBufferRef ref{
        .buffer = &buffer,
        .offset = 0,
        .size = size,
        .type = type,
    };
    if (!buffer.mapped_data.empty()) {
        ref.mapped = buffer.mapped_data.data();
    }
    return ref;
}

void StagingBufferPool::FreeDeferred(const StagingBufferRef& ref) {
    auto& cache = large_caches[u32(ref.type)];
    const auto it = std::ranges::find_if(
        cache, [&](const LargeBuffer& entry) { return entry.buffer.get() == ref.buffer; });
    ASSERT_MSG(it != cache.end() && it->held, "FreeDeferred on an allocation that is not held");
    it->held = false;
    it->tick = scheduler.CurrentTick();
    it->last_used_frame = frame;
}

void StagingBufferPool::TickFrame() {
    ++frame;
    for (Ring& ring : rings) {
        TrimRing(ring);
    }
    for (auto& cache : large_caches) {
        TrimLarge(cache);
    }
    PublishStats();
}

void StagingBufferPool::TrimRing(Ring& ring) {
    auto& blocks = ring.blocks;
    const u64 keep = &ring == &rings[u32(MemoryType::DeviceLocal)] ? device_keep_blocks : keep_blocks;
    for (size_t i = blocks.size(); i-- > 0;) {
        const Block& block = blocks[i];
        if (blocks.size() <= keep || frame - block.last_used_frame < RING_IDLE_FRAMES ||
            !scheduler.IsFree(block.buffer->LastTick())) {
            continue;
        }
        blocks.erase(blocks.begin() + i);
        if (i < ring.current) {
            --ring.current;
        } else if (i == ring.current) {
            ring.current = 0;
        }
    }
    if (ring.current >= blocks.size()) {
        ring.current = 0;
    }
}

void StagingBufferPool::TrimLarge(std::vector<LargeBuffer>& cache) {
    std::erase_if(cache, [this](const LargeBuffer& entry) {
        return !entry.held && frame - entry.last_used_frame >= LARGE_IDLE_FRAMES &&
               scheduler.IsFree(entry.tick);
    });
}

void StagingBufferPool::PublishStats() const {
    using namespace Core::Devtools::Widget;
    if (!GpuMemoryViewer::IsEnabled()) {
        return;
    }
    static constexpr std::array<const char*, NUM_TYPES> names = {"DeviceLocal", "HostUncached",
                                                                 "HostCached"};
    GpuMemoryGroup group{.name = "Staging"};
    for (size_t i = 0; i < NUM_TYPES; ++i) {
        u64 bytes = 0;
        for (const Block& block : rings[i].blocks) {
            bytes += block.buffer->SizeBytes();
        }
        for (const LargeBuffer& entry : large_caches[i]) {
            bytes += entry.buffer->SizeBytes();
        }
        if (bytes != 0) {
            group.rows.push_back({.name = names[i], .bytes = bytes});
        }
    }
    GpuMemoryViewer::Publish(std::move(group));
}

} // namespace Vulkan
