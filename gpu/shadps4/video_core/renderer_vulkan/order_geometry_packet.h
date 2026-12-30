// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// CPU admission/ownership contract only. No Vulkan handles, guest addresses or borrowed
// stream slices survive Snapshot/Complete. Refusal must select the ordinary renderer
// before publishing a capture address, descriptor or acceleration-structure input.
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

namespace Vulkan::OrderGeometry {

enum class Topology { Unknown, TriangleList, TriangleStrip, Other };
enum class IndexType { Unknown, Uint16, Uint32 };
enum class Refusal {
    None, UnprovenIdentity, UnprovenIndexSnapshot, UnsupportedTopology,
    UnsupportedIndexType, PrimitiveRestart, IndirectDraw, UnsupportedMaterial,
    UnprovenClipping, UnsupportedStages, UnprovenVertexDeterminism, EmptyDraw,
    ArithmeticOverflow, MalformedTriangleList, MisalignedIndexOffset,
    IndexBytesUnavailable, IndexCapacity, InvalidCaptureRange, CaptureCapacity,
    IndexOutOfRange, AllocationFailed, CaptureIdentityMismatch,
    CaptureNotComplete, CaptureSizeMismatch, UnwrittenVertex, NonfinitePosition,
    InvalidHomogeneousW,
};

// Issued by the producer for this incarnation and exact content version. These are
// NOT guest VA, a frame-age heuristic, or the 32-frame IndexRangeCache identity.
struct BufferVersion {
    std::uint64_t incarnation{};
    std::uint64_t content_generation{};
    bool operator==(const BufferVersion&) const = default;
};

// Unique draw/capture identity. Never reuse a capture_generation while stale slots
// could remain. Zero is reserved for unwritten/unknown; rollover requires quiescence.
struct Identity {
    std::uint64_t frame{};
    std::uint64_t draw{};
    std::uint64_t capture_generation{};
    bool operator==(const Identity&) const = default;
};

struct Admission {
    // Caller proves opaque coverage from the actual shader and bound draw state.
    bool opaque_coverage_proven{};
    bool discard{};
    bool blend{};
    bool sample_mask{};
    bool alpha_to_coverage{};
    // Standard, enabled clipping; no unaccounted user clip/cull distances or
    // clip-disable/window-position path. This does not prove a projection matrix.
    bool clipping_contract_proven{};
    bool tessellation{};
    bool geometry_shader{};
    // Repeated indexed invocations must produce the same position. Reject shaders
    // with unproven side effects, invocation-dependent stores or unstable inputs.
    bool deterministic_vertex_position_proven{};
};

struct Draw {
    Identity identity{};
    BufferVersion index_version{};
    Topology topology{Topology::Unknown};
    IndexType index_type{IndexType::Unknown};
    bool primitive_restart{};
    bool indirect{};
    // Byte offset into the supplied resolved backing, including firstIndex.
    // Snapshot owns exactly index_count * index_size bytes starting here.
    std::uint64_t index_byte_offset{};
    std::uint64_t index_count{};
    std::int32_t base_vertex{};
    std::uint64_t first_instance{};
    std::uint64_t instance_count{};
    // Effective VertexIndex interval [first, first + count), after signed baseVertex.
    // Slots are (InstanceIndex-first_instance)*count + (VertexIndex-first).
    std::uint64_t capture_first_vertex{};
    std::uint64_t capture_vertex_count{};
    Admission admission{};
};

struct Limits {
    // Explicit per-draw budget. Zero admits nothing. Integration must ALSO reserve
    // these slots from a frame allocator before exposing a GPU capture address.
    std::uint64_t max_index_bytes{};
    std::uint64_t max_capture_slots{};
};

namespace Detail {
inline bool Add(std::uint64_t a, std::uint64_t b, std::uint64_t& result) {
    if (b > std::numeric_limits<std::uint64_t>::max() - a) return false;
    result = a + b;
    return true;
}
inline bool Multiply(std::uint64_t a, std::uint64_t b, std::uint64_t& result) {
    if (a && b > std::numeric_limits<std::uint64_t>::max() / a) return false;
    result = a * b;
    return true;
}
inline bool Valid(Identity id) {
    return id.frame && id.draw && id.capture_generation;
}
} // namespace Detail

class DrawPacket {
public:
    // index_snapshot_proven means caller copied/read the exact draw-visible backing
    // coherently, after its ordered writers. Passing a guest pointer is insufficient.
    [[nodiscard]] static std::optional<DrawPacket> Snapshot(
        const Draw& draw, std::span<const std::byte> resolved_index_bytes,
        bool index_snapshot_proven, Limits limits, Refusal& refusal) {
        refusal = Refusal::None;
        const auto fail = [&](Refusal why) -> std::optional<DrawPacket> {
            refusal = why;
            return std::nullopt;
        };
        if (!Detail::Valid(draw.identity) || !draw.index_version.incarnation ||
            !draw.index_version.content_generation) return fail(Refusal::UnprovenIdentity);
        if (!index_snapshot_proven) return fail(Refusal::UnprovenIndexSnapshot);
        if (draw.topology != Topology::TriangleList) return fail(Refusal::UnsupportedTopology);
        if (draw.primitive_restart) return fail(Refusal::PrimitiveRestart);
        if (draw.indirect) return fail(Refusal::IndirectDraw);
        const auto& a = draw.admission;
        if (!a.opaque_coverage_proven || a.discard || a.blend || a.sample_mask ||
            a.alpha_to_coverage) return fail(Refusal::UnsupportedMaterial);
        if (!a.clipping_contract_proven) return fail(Refusal::UnprovenClipping);
        if (a.tessellation || a.geometry_shader) return fail(Refusal::UnsupportedStages);
        if (!a.deterministic_vertex_position_proven)
            return fail(Refusal::UnprovenVertexDeterminism);
        const std::uint64_t width = draw.index_type == IndexType::Uint16 ? 2 :
                                    draw.index_type == IndexType::Uint32 ? 4 : 0;
        if (!width) return fail(Refusal::UnsupportedIndexType);
        if (!draw.index_count || !draw.instance_count) return fail(Refusal::EmptyDraw);
        std::uint64_t bytes{}, byte_end{}, instance_end{}, vertex_end{}, slots{};
        if (!Detail::Multiply(draw.index_count, width, bytes) ||
            !Detail::Add(draw.index_byte_offset, bytes, byte_end) ||
            !Detail::Add(draw.first_instance, draw.instance_count, instance_end) ||
            !Detail::Add(draw.capture_first_vertex, draw.capture_vertex_count, vertex_end) ||
            !Detail::Multiply(draw.capture_vertex_count, draw.instance_count, slots))
            return fail(Refusal::ArithmeticOverflow);
        constexpr std::uint64_t U32Max = std::numeric_limits<std::uint32_t>::max();
        constexpr std::uint64_t I32End = std::uint64_t(std::numeric_limits<std::int32_t>::max()) + 1;
        if (draw.index_count > U32Max || draw.instance_count > U32Max ||
            instance_end > U32Max + 1) return fail(Refusal::ArithmeticOverflow);
        if (draw.index_count % 3) return fail(Refusal::MalformedTriangleList);
        if (draw.index_byte_offset % width) return fail(Refusal::MisalignedIndexOffset);
        if (byte_end > resolved_index_bytes.size()) return fail(Refusal::IndexBytesUnavailable);
        if (bytes > limits.max_index_bytes) return fail(Refusal::IndexCapacity);
        if (!draw.capture_vertex_count || vertex_end > I32End)
            return fail(Refusal::InvalidCaptureRange);
        // The existing bounded BDA store computes slots in u32, so reject wrap here.
        if (slots > U32Max || slots > limits.max_capture_slots ||
            slots > std::numeric_limits<std::size_t>::max()) return fail(Refusal::CaptureCapacity);
        try {
            DrawPacket packet(draw, slots);
            const auto selected = resolved_index_bytes.subspan(
                static_cast<std::size_t>(draw.index_byte_offset), static_cast<std::size_t>(bytes));
            packet.index_bytes_.assign(selected.begin(), selected.end());
            packet.vertices_.reserve(static_cast<std::size_t>(draw.index_count));
            for (std::size_t offset = 0; offset < packet.index_bytes_.size(); offset += width) {
                // Explicit little-endian decoding: no alignment/aliasing assumptions.
                std::uint32_t raw = 0;
                for (std::uint64_t byte = 0; byte < width; ++byte)
                    raw |= std::uint32_t(std::to_integer<unsigned char>(packet.index_bytes_[offset + byte]))
                           << (8 * byte);
                const std::int64_t effective = std::int64_t(raw) + draw.base_vertex;
                if (effective < 0 || std::uint64_t(effective) < draw.capture_first_vertex ||
                    std::uint64_t(effective) >= vertex_end) return fail(Refusal::IndexOutOfRange);
                packet.vertices_.push_back(static_cast<std::uint32_t>(effective));
            }
            return packet;
        } catch (const std::bad_alloc&) {
            return fail(Refusal::AllocationFailed);
        } catch (const std::length_error&) {
            return fail(Refusal::AllocationFailed);
        }
    }

    [[nodiscard]] const Draw& Description() const { return draw_; }
    [[nodiscard]] std::span<const std::byte> IndexBytes() const { return index_bytes_; }
    [[nodiscard]] std::span<const std::uint32_t> EffectiveVertices() const { return vertices_; }
    [[nodiscard]] std::uint64_t CaptureSlots() const { return capture_slots_; }
    [[nodiscard]] std::uint64_t TriangleCount() const { return draw_.index_count / 3; }

    // Absolute InstanceIndex and effective VertexIndex, NOT instance ordinal/raw index.
    // Holes within the range have slots but are not necessarily executed by the VS.
    [[nodiscard]] std::optional<std::size_t> CaptureSlot(
        std::uint64_t instance, std::uint64_t vertex) const {
        if (instance < draw_.first_instance || instance - draw_.first_instance >= draw_.instance_count ||
            vertex < draw_.capture_first_vertex ||
            vertex - draw_.capture_first_vertex >= draw_.capture_vertex_count) return std::nullopt;
        return static_cast<std::size_t>((instance - draw_.first_instance) *
            draw_.capture_vertex_count + vertex - draw_.capture_first_vertex);
    }

private:
    DrawPacket(const Draw& draw, std::uint64_t slots) : draw_(draw), capture_slots_(slots) {}
    Draw draw_;
    std::uint64_t capture_slots_;
    std::vector<std::byte> index_bytes_;
    std::vector<std::uint32_t> vertices_;
};

// Game final VS output_position, BEFORE ConvertDepthMode/ConvertPositionToClipSpace
// and Vulkan viewport adjustments. Game-side jitter already present is preserved.
// Homogeneous (x,y,z,w), no divide by w.
// No assumption about title handedness, z interval, reverse-Z, camera or world matrix.
struct ClipPosition { float x{}, y{}, z{}, w{}; };
// CPU snapshot format, NOT a declaration of the existing 16-byte BDA storage ABI.
// The generation may come from separate GPU metadata after proper synchronization.
struct ClipEntry {
    ClipPosition position{};
    // Set only after all four components have been written for this generation.
    // Integration must define device write ordering and a producer->consumer barrier;
    // a CPU flag or four component atomics alone do not establish completion.
    std::uint64_t written_generation{};
};
struct TimelinePoint {
    std::uint64_t timeline{};
    std::uint64_t tick{};
};
struct CaptureCompletion {
    Identity identity{};
    TimelinePoint producer{};
    TimelinePoint observed_completed{};
};

class ClipPacket {
public:
    [[nodiscard]] static std::optional<ClipPacket> Complete(
        const DrawPacket& packet, std::span<const ClipEntry> entries,
        CaptureCompletion completion, Refusal& refusal) {
        refusal = Refusal::None;
        const auto fail = [&](Refusal why) -> std::optional<ClipPacket> {
            refusal = why;
            return std::nullopt;
        };
        const auto& draw = packet.Description();
        if (completion.identity != draw.identity) return fail(Refusal::CaptureIdentityMismatch);
        if (!completion.producer.timeline || !completion.producer.tick ||
            completion.observed_completed.timeline != completion.producer.timeline ||
            completion.observed_completed.tick < completion.producer.tick)
            return fail(Refusal::CaptureNotComplete);
        if (entries.size() != packet.CaptureSlots()) return fail(Refusal::CaptureSizeMismatch);
        try {
            ClipPacket captured(packet, entries, completion.producer);
            for (std::uint64_t instance = 0; instance < draw.instance_count; ++instance) {
                for (const auto vertex : packet.EffectiveVertices()) {
                    const auto slot = *packet.CaptureSlot(draw.first_instance + instance, vertex);
                    const auto& entry = captured.entries_[slot];
                    if (entry.written_generation != draw.identity.capture_generation)
                        return fail(Refusal::UnwrittenVertex);
                    const auto& p = entry.position;
                    if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) ||
                        !std::isfinite(p.w)) return fail(Refusal::NonfinitePosition);
                    // Camera-plane crossings need a proven clipping reconstruction first.
                    if (p.w <= 0) return fail(Refusal::InvalidHomogeneousW);
                }
            }
            return captured;
        } catch (const std::bad_alloc&) {
            return fail(Refusal::AllocationFailed);
        } catch (const std::length_error&) {
            return fail(Refusal::AllocationFailed);
        }
    }

    [[nodiscard]] const DrawPacket& Geometry() const { return packet_; }
    [[nodiscard]] TimelinePoint CapturePoint() const { return capture_point_; }
    // Only referenced vertices are exposed; sparse, unwritten capture holes are legal.
    [[nodiscard]] std::optional<ClipPosition> PositionForIndex(
        std::uint64_t instance_ordinal, std::uint64_t index_ordinal) const {
        const auto& draw = packet_.Description();
        if (instance_ordinal >= draw.instance_count || index_ordinal >= draw.index_count)
            return std::nullopt;
        return entries_[*packet_.CaptureSlot(draw.first_instance + instance_ordinal,
            packet_.EffectiveVertices()[static_cast<std::size_t>(index_ordinal)])].position;
    }

private:
    ClipPacket(const DrawPacket& packet, std::span<const ClipEntry> entries, TimelinePoint point)
        : packet_(packet), entries_(entries.begin(), entries.end()), capture_point_(point) {}
    DrawPacket packet_;
    std::vector<ClipEntry> entries_;
    TimelinePoint capture_point_;
};

// A single scheduler completion domain ONLY. Tick wrap and unjoined queue domains
// are unsupported. Caller seals the flight after its final query was recorded and
// retains BOTH packet ownership and GPU backing through this point. No later uses
// may be submitted against a sealed flight. This is a predicate, not a GPU allocator.
class RetirementPoint {
public:
    [[nodiscard]] static std::optional<RetirementPoint> Seal(
        const ClipPacket& packet, TimelinePoint build, TimelinePoint last_query) {
        const auto capture = packet.CapturePoint();
        if (build.timeline != capture.timeline || last_query.timeline != capture.timeline ||
            build.tick < capture.tick || last_query.tick < build.tick) return std::nullopt;
        return RetirementPoint(last_query);
    }
    [[nodiscard]] bool CanRetire(TimelinePoint completed) const {
        return completed.timeline == last_query_.timeline && completed.tick >= last_query_.tick;
    }
private:
    explicit RetirementPoint(TimelinePoint last_query) : last_query_(last_query) {}
    TimelinePoint last_query_;
};

} // namespace Vulkan::OrderGeometry
