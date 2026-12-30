// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <cstring>
#include <limits>
#include <map>
#include "common/serdes.h"
#include "video_core/order_cache_io_queue.h"
#include "video_core/renderer_vulkan/order_warmup_options.h"
#include "video_core/renderer_vulkan/order_shader_variant.h"
#include "video_core/renderer_vulkan/order_compile_diagnostics.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"

int main() {
    // A clean close races a producer while the first write is still in flight.
    // Every accepted request must finish in FIFO order; late writes are refused.
    Storage::CacheIOQueue queue;
    queue.Open();
    std::promise<void> started, release;
    auto ready = release.get_future().share();
    assert(queue.Submit(std::packaged_task<void()>{[&] { started.set_value(); ready.wait(); }}, 1));
    started.get_future().wait();
    std::vector<int> order;
    assert(queue.Submit(std::packaged_task<void()>{[&] { order.push_back(0); }}, 4));
    assert(queue.Submit(std::packaged_task<void()>{[&] { order.push_back(1); }}, 4));
    std::thread producer([&] {
        for (int i = 2; i < 256; ++i)
            queue.Submit(std::packaged_task<void()>{[&, i] { order.push_back(i); }}, 4);
    });
    std::thread closer([&] { queue.Close(); });
    release.set_value();
    producer.join(); closer.join();
    auto stats = queue.Snapshot();
    assert(stats.accepted == stats.completed && stats.completed == order.size() + 1);
    assert(order.size() >= 2 && std::is_sorted(order.begin(), order.end()));
    assert(!queue.Submit(std::packaged_task<void()>{[] {}}, 1));
    queue.Open();
    assert(!queue.Submit(std::packaged_task<void()>{[] {}}, 129 * 1024 * 1024));
    assert(queue.Submit(std::packaged_task<void()>{[] { throw std::runtime_error{"write failed"}; }}, 1));
    assert(queue.Submit(std::packaged_task<void()>{[] {}}, 1));
    queue.Close();
    stats = queue.Snapshot();
    assert(stats.accepted == 2 && stats.completed == 2 && stats.failed == 1 && stats.rejected == 1);
    assert(Vulkan::WarmupOptions::ThreadCount(nullptr, 24) == 6);
    assert(Vulkan::WarmupOptions::ThreadCount("0", 24) == 0);
    assert(Vulkan::WarmupOptions::ThreadCount("2", 24) == 2);
    assert(Vulkan::WarmupOptions::ThreadCount("6", 2) == 2);
    assert(Vulkan::WarmupOptions::ThreadCount("-1", 24) == 6);
    assert(Vulkan::WarmupOptions::ThreadCount("6junk", 24) == 6);
    // The reference PC (24 threads) keeps 8 shader build workers.
    assert(Vulkan::WarmupOptions::RebuildWorkers(nullptr, 24) == 8);
    assert(Vulkan::WarmupOptions::RebuildWorkers(nullptr, 8) == 4);
    assert(Vulkan::WarmupOptions::RebuildWorkers(nullptr, 1) == 1);
    assert(Vulkan::WarmupOptions::RebuildWorkers("3", 24) == 3);
    for (const char* bad : {"", "0", "9", "-1", "4x"}) {
        assert(Vulkan::WarmupOptions::RebuildWorkers(bad, 24) == 8);
    }
    using namespace Shader;
    using Vulkan::ShaderVariant::Identity;
    Info info{};
    StageSpecialization a{}, b{};
    a.info = b.info = &info;
    a.runtime_info.Initialize(HwStage::Compute, SwStage::Compute);
    a.runtime_info.hw.cs.workgroup_size = {8, 8, 1};
    b = a;
    b.runtime_info.hw.cs.workgroup_size[0] = 16;
    const std::array<u32, 3> code{0x07230203, 0x10600, 7};
    const auto ka = Identity(a, 123, code), kb = Identity(b, 123, code);
    assert(ka && kb && ka != kb);
    std::map<u64, unsigned> forward, reverse;
    forward.emplace(Identity(a, 123, code), 1);
    forward.emplace(Identity(b, 123, code), 2);
    reverse.emplace(Identity(b, 123, code), 2);
    reverse.emplace(Identity(a, 123, code), 1);
    assert(forward == reverse);
    auto untouched = a;
    auto* inactive = reinterpret_cast<unsigned char*>(&untouched.runtime_info.hw);
    std::memset(inactive + sizeof(HwComputeRuntimeInfo), 0xa5,
                sizeof(untouched.runtime_info.hw) - sizeof(HwComputeRuntimeInfo));
    Info other_info{};
    untouched.info = &other_info;
    assert(Identity(untouched, 123, code) == ka);
    auto changed_code = code;
    changed_code[2]++;
    assert(Identity(a, 123, changed_code) != ka);
    assert(Identity(a, 124, code) != ka);
    a.buffers.emplace_back();
    a.buffers.back().stride = 16;
    const auto buffer_key = Identity(a, 123, code);
    a.buffers.back().stride = 32;
    assert(Identity(a, 123, code) != buffer_key);
    a.runtime_info.Initialize(HwStage::Geometry, SwStage::Geometry);
    a.runtime_info.hw.gs.vs_copy_hash = 456;
    a.runtime_info.hw.gs.vs_copy = code;
    const auto gs_key = Identity(a, 123, code);
    a.runtime_info.hw.gs.vs_copy = changed_code;
    assert(Identity(a, 123, code) == gs_key); // address/content resolved by vs_copy_hash
    a.runtime_info.hw.gs.vs_copy_hash++;
    assert(Identity(a, 123, code) != gs_key);

    // Old metadata is refused before any legacy layout is decoded.
    Serialization::Archive legacy;
    Serialization::Writer{legacy}.Write(u32{11});
    legacy = Serialization::Archive{legacy.TakeOff()};
    Info effective{};
    std::optional<Gcn::FetchShaderData> fetch;
    size_t ordinal{};
    u64 hash{};
    assert(!Vulkan::LoadShaderMeta(legacy, info, effective, fetch, a, ordinal, &hash));
    assert(Vulkan::CompileDiagnostics::counts[size_t(
        Vulkan::CompileDiagnostics::Refusal::MetaVersion)].load() == 1);
    Serialization::Archive truncated;
    Serialization::Writer{truncated}.Write(u32{12});
    truncated = Serialization::Archive{truncated.TakeOff()};
    assert(!Vulkan::LoadShaderMeta(truncated, info, effective, fetch, a, ordinal, &hash));
    Serialization::Archive broken;
    Serialization::Writer{broken}.Write(std::numeric_limits<size_t>::max());
    broken = Serialization::Archive{broken.TakeOff()};
    std::string oversized;
    bool refused = false;
    try { Serialization::Reader{broken}.Read(oversized); }
    catch (const Serialization::DecodeError&) { refused = true; }
    assert(refused && oversized.empty());
    // Exercise the exact production metadata codec, including checksum and stable ID.
    info.hw_stage = HwStage::Compute;
    info.sw_stage = SwStage::Compute;
    info.pgm_hash = 123;
    b.info = &info;
    const auto stable = Identity(b, info.pgm_hash, code);
    auto encoded = Vulkan::EncodeShaderMeta(info, info, b, stable, 991);
    auto damaged = encoded;
    Serialization::Archive roundtrip{std::move(encoded)};
    Info decoded{}, decoded_effective{};
    StageSpecialization decoded_spec{};
    decoded_spec.info = &decoded;
    assert(Vulkan::LoadShaderMeta(roundtrip, decoded, decoded_effective, fetch,
                                  decoded_spec, ordinal, &hash));
    assert(hash == stable && ordinal == 991 && decoded.pgm_hash == 123);
    assert(Identity(decoded_spec, decoded.pgm_hash, code) == stable);
    damaged[damaged.size() / 2] ^= 1;
    Serialization::Archive corrupt{std::move(damaged)};
    assert(!Vulkan::LoadShaderMeta(corrupt, decoded, decoded_effective, fetch,
                                   decoded_spec, ordinal, &hash));
    std::puts("Order cache: stable variants, inactive bytes, legacy/truncation refusal, concurrent close/drain/reopen/failure");
}
