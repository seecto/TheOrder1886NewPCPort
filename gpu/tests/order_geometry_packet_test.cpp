// SPDX-License-Identifier: GPL-2.0-or-later
// Standalone CPU fixture. No Vulkan, title, device, build system or shader compiler.
#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

#include "gpu/shadps4/video_core/renderer_vulkan/order_geometry_packet.h"

using namespace Vulkan::OrderGeometry;

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); \
    std::exit(EXIT_FAILURE); } } while (false)

namespace {
constexpr Limits Budget{1024, 128};
Draw Fixture() {
    Draw d;
    d.identity = {1, 2, 3};
    d.index_version = {10, 20};
    d.topology = Topology::TriangleList;
    d.index_type = IndexType::Uint16;
    d.index_count = 3;
    d.base_vertex = -2;
    d.first_instance = 17;
    d.instance_count = 2;
    d.capture_first_vertex = 0;
    d.capture_vertex_count = 4;
    d.admission.opaque_coverage_proven = true;
    d.admission.clipping_contract_proven = true;
    d.admission.deterministic_vertex_position_proven = true;
    return d;
}
std::vector<std::byte> Bytes(std::initializer_list<std::uint32_t> indices, unsigned width = 2) {
    std::vector<std::byte> bytes;
    for (const auto index : indices)
        for (unsigned i = 0; i < width; ++i) bytes.push_back(std::byte((index >> (8 * i)) & 255));
    return bytes;
}
void Reject(Draw d, const std::vector<std::byte>& bytes, Refusal expected,
            Limits limits = Budget, bool proven = true) {
    Refusal why{};
    CHECK(!DrawPacket::Snapshot(d, bytes, proven, limits, why));
    CHECK(why == expected);
}
CaptureCompletion CompleteAt(const Draw& d) {
    return {d.identity, {7, 10}, {7, 10}};
}
std::vector<ClipEntry> Entries(const DrawPacket& packet) {
    std::vector<ClipEntry> entries(static_cast<std::size_t>(packet.CaptureSlots()));
    const auto& d = packet.Description();
    for (std::uint64_t instance = 0; instance < d.instance_count; ++instance)
        for (const auto vertex : packet.EffectiveVertices()) {
            const auto slot = *packet.CaptureSlot(d.first_instance + instance, vertex);
            entries[slot] = {{float(vertex), float(instance), 0.5f, 1.0f},
                             d.identity.capture_generation};
        }
    return entries;
}
void RejectClip(const DrawPacket& p, const std::vector<ClipEntry>& entries,
                CaptureCompletion completion, Refusal expected) {
    Refusal why{};
    CHECK(!ClipPacket::Complete(p, entries, completion, why));
    CHECK(why == expected);
}
} // namespace

int main() {
    auto d = Fixture();
    auto bytes = Bytes({2, 5, 3}); // effective 0,3,1: slot 2 is an intentional hole
    Refusal why = Refusal::AllocationFailed;
    auto p = DrawPacket::Snapshot(d, bytes, true, Budget, why);
    CHECK(p && why == Refusal::None);
    CHECK(p->IndexBytes().size() == 6 && p->TriangleCount() == 1);
    CHECK(p->EffectiveVertices()[0] == 0 && p->EffectiveVertices()[1] == 3);
    CHECK(p->CaptureSlots() == 8); // firstInstance is a bias, never allocation multiplier
    CHECK(p->CaptureSlot(17, 3) == 3 && p->CaptureSlot(18, 0) == 4);
    CHECK(!p->CaptureSlot(16, 0) && !p->CaptureSlot(19, 0) && !p->CaptureSlot(17, 4));

    // Same address, new content: old owned bytes and decoding must remain unchanged.
    const auto* same_address = bytes.data();
    bytes[0] = std::byte{3};
    ++d.index_version.content_generation;
    ++d.identity.capture_generation;
    auto replacement = DrawPacket::Snapshot(d, bytes, true, Budget, why);
    CHECK(replacement && bytes.data() == same_address);
    CHECK(p->IndexBytes()[0] == std::byte{2} && p->EffectiveVertices()[0] == 0);
    CHECK(replacement->EffectiveVertices()[0] == 1);
    CHECK(p->Description().index_version != replacement->Description().index_version);
    CHECK(p->Description().identity != replacement->Description().identity);
    bytes = Bytes({2, 5, 3});
    d = Fixture();

    // uint32 little-endian indices and a selected byte subrange, not a VA lookup.
    auto wide = d;
    wide.index_type = IndexType::Uint32;
    wide.base_vertex = -65536;
    wide.index_byte_offset = 4;
    auto wide_bytes = Bytes({0xdeadbeef, 65536, 65539, 65537}, 4);
    auto q = DrawPacket::Snapshot(wide, wide_bytes, true, Budget, why);
    CHECK(q && q->IndexBytes().size() == 12 && q->EffectiveVertices()[1] == 3);
    CHECK(q->IndexBytes()[2] == std::byte{1});
    auto positive = d;
    positive.base_vertex = 7;
    positive.capture_first_vertex = 7;
    positive.capture_vertex_count = 3;
    auto shifted = DrawPacket::Snapshot(positive, Bytes({0, 1, 2}), true, Budget, why);
    CHECK(shifted && shifted->EffectiveVertices()[0] == 7 && shifted->CaptureSlot(18, 9) == 5);
    auto sentinel = d;
    sentinel.base_vertex = -65533;
    sentinel.capture_vertex_count = 3;
    auto no_restart = DrawPacket::Snapshot(sentinel, Bytes({65533, 65534, 65535}), true, Budget, why);
    CHECK(no_restart && no_restart->EffectiveVertices()[2] == 2); // 0xffff is data here
    auto last_instance = d;
    last_instance.first_instance = std::numeric_limits<std::uint32_t>::max();
    last_instance.instance_count = 1;
    auto last = DrawPacket::Snapshot(last_instance, bytes, true, Budget, why);
    CHECK(last && last->CaptureSlot(last_instance.first_instance, 0) == 0);
    auto x = d;
    x.base_vertex = -3;
    Reject(x, bytes, Refusal::IndexOutOfRange);
    x.base_vertex = std::numeric_limits<std::int32_t>::min();
    Reject(x, bytes, Refusal::IndexOutOfRange);
    x = d; x.base_vertex = std::numeric_limits<std::int32_t>::max();
    Reject(x, bytes, Refusal::IndexOutOfRange);
    x = d; x.capture_first_vertex = 1;
    Reject(x, bytes, Refusal::IndexOutOfRange);
    x = d; x.index_type = IndexType::Unknown;
    Reject(x, bytes, Refusal::UnsupportedIndexType);
    x = d; x.index_count = 2;
    Reject(x, bytes, Refusal::MalformedTriangleList);
    x = d; x.index_count = 0;
    Reject(x, bytes, Refusal::EmptyDraw);
    x = d; x.instance_count = 0;
    Reject(x, bytes, Refusal::EmptyDraw);
    x = d; x.index_byte_offset = 1;
    Reject(x, bytes, Refusal::MisalignedIndexOffset);
    x = d; x.index_byte_offset = 2;
    Reject(x, bytes, Refusal::IndexBytesUnavailable);
    Reject(d, {}, Refusal::IndexBytesUnavailable);
    Reject(d, Bytes({2, 5}), Refusal::IndexBytesUnavailable);
    Reject(d, bytes, Refusal::IndexCapacity, {5, 128});
    Reject(d, bytes, Refusal::CaptureCapacity, {1024, 7});
    Reject(d, bytes, Refusal::IndexCapacity, {});
    Reject(d, bytes, Refusal::UnprovenIndexSnapshot, Budget, false);

    constexpr auto Max = std::numeric_limits<std::uint64_t>::max();
    x = d; x.index_count = Max;
    Reject(x, bytes, Refusal::ArithmeticOverflow);
    x = d; x.index_byte_offset = Max - 1;
    Reject(x, bytes, Refusal::ArithmeticOverflow);
    x = d; x.first_instance = Max;
    Reject(x, bytes, Refusal::ArithmeticOverflow);
    x = d; x.capture_first_vertex = Max;
    Reject(x, bytes, Refusal::ArithmeticOverflow);
    x = d; x.capture_vertex_count = Max;
    Reject(x, bytes, Refusal::ArithmeticOverflow);
    x = d; x.capture_vertex_count = 0;
    Reject(x, bytes, Refusal::InvalidCaptureRange);
    x = d; x.capture_first_vertex = std::uint64_t{1} << 31;
    Reject(x, bytes, Refusal::InvalidCaptureRange);
    x = d; x.first_instance = std::uint64_t{1} << 32;
    Reject(x, bytes, Refusal::ArithmeticOverflow);
    x = d; x.capture_vertex_count = 1ull << 30; x.instance_count = 4;
    Reject(x, bytes, Refusal::CaptureCapacity, {1024, Max});

    x = d; x.identity.capture_generation = 0;
    Reject(x, bytes, Refusal::UnprovenIdentity);
    x = d; x.index_version.content_generation = 0;
    Reject(x, bytes, Refusal::UnprovenIdentity);
    x = d; x.index_version.incarnation = 0;
    Reject(x, bytes, Refusal::UnprovenIdentity);
    x = d; x.topology = Topology::TriangleStrip;
    Reject(x, bytes, Refusal::UnsupportedTopology);
    x = d; x.primitive_restart = true;
    Reject(x, bytes, Refusal::PrimitiveRestart);
    x = d; x.indirect = true;
    Reject(x, bytes, Refusal::IndirectDraw);
    x = d; x.admission.opaque_coverage_proven = false;
    Reject(x, bytes, Refusal::UnsupportedMaterial);
    for (auto flag : {&Admission::discard, &Admission::blend, &Admission::sample_mask,
                      &Admission::alpha_to_coverage}) {
        x = d; x.admission.*flag = true;
        Reject(x, bytes, Refusal::UnsupportedMaterial);
    }
    x = d; x.admission.clipping_contract_proven = false;
    Reject(x, bytes, Refusal::UnprovenClipping);
    for (auto flag : {&Admission::tessellation, &Admission::geometry_shader}) {
        x = d; x.admission.*flag = true;
        Reject(x, bytes, Refusal::UnsupportedStages);
    }
    x = d; x.admission.deterministic_vertex_position_proven = false;
    Reject(x, bytes, Refusal::UnprovenVertexDeterminism);

    const auto completion = CompleteAt(d);
    auto entries = Entries(*p);
    CHECK(entries[2].written_generation == 0 && entries[6].written_generation == 0);
    auto clip = ClipPacket::Complete(*p, entries, completion, why);
    CHECK(clip && why == Refusal::None); // sparse range holes do not run the VS
    CHECK(clip->PositionForIndex(0, 1)->x == 3 && clip->PositionForIndex(1, 1)->y == 1);
    CHECK(!clip->PositionForIndex(2, 0) && !clip->PositionForIndex(0, 3));
    entries[3].position.x = 900;
    CHECK(clip->PositionForIndex(0, 1)->x == 3); // no capture-stream borrowing
    entries = Entries(*p);
    auto bad_completion = completion;
    ++bad_completion.identity.frame;
    RejectClip(*p, entries, bad_completion, Refusal::CaptureIdentityMismatch);
    bad_completion = completion; bad_completion.observed_completed.tick = 9;
    RejectClip(*p, entries, bad_completion, Refusal::CaptureNotComplete);
    bad_completion = completion; bad_completion.observed_completed.timeline = 8;
    RejectClip(*p, entries, bad_completion, Refusal::CaptureNotComplete);
    bad_completion = completion; bad_completion.producer.tick = 0;
    RejectClip(*p, entries, bad_completion, Refusal::CaptureNotComplete);
    auto short_entries = entries; short_entries.pop_back();
    RejectClip(*p, short_entries, completion, Refusal::CaptureSizeMismatch);
    auto long_entries = entries; long_entries.emplace_back();
    RejectClip(*p, long_entries, completion, Refusal::CaptureSizeMismatch);
    entries[4].written_generation = 0; // second instance must be complete too
    RejectClip(*p, entries, completion, Refusal::UnwrittenVertex);
    entries = Entries(*p); --entries[0].written_generation;
    RejectClip(*p, entries, completion, Refusal::UnwrittenVertex);
    for (auto component : {&ClipPosition::x, &ClipPosition::y, &ClipPosition::z, &ClipPosition::w}) {
        entries = Entries(*p);
        entries[0].position.*component = std::numeric_limits<float>::quiet_NaN();
        RejectClip(*p, entries, completion, Refusal::NonfinitePosition);
        entries[0].position.*component = std::numeric_limits<float>::infinity();
        RejectClip(*p, entries, completion, Refusal::NonfinitePosition);
    }
    for (float w : {0.0f, -1.0f}) {
        entries = Entries(*p); entries[0].position.w = w;
        RejectClip(*p, entries, completion, Refusal::InvalidHomogeneousW);
    }

    auto retirement = RetirementPoint::Seal(*clip, {7, 11}, {7, 15});
    CHECK(retirement);
    CHECK(!retirement->CanRetire({7, 10}) && !retirement->CanRetire({7, 11}));
    CHECK(!retirement->CanRetire({7, 14}) && !retirement->CanRetire({8, 100}));
    CHECK(retirement->CanRetire({7, 15}) && retirement->CanRetire({7, 16}));
    CHECK(!RetirementPoint::Seal(*clip, {7, 9}, {7, 15}));
    CHECK(!RetirementPoint::Seal(*clip, {7, 11}, {7, 10}));
    CHECK(!RetirementPoint::Seal(*clip, {8, 11}, {8, 15}));
    std::puts("order_geometry_packet: CPU fixtures passed");
}
