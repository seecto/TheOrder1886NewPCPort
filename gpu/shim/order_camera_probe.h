// SPDX-License-Identifier: GPL-2.0-or-later
// Original CPU collector by Codex. Signature/layout derived from TOport, pin
// 45d12a7995bb22ee098f20350a4fe8edf9b26380, vk_camera_motion.cpp:221-235
// (Claude, b251dda6ca65a266f1f95848f696f5e07d62029a; GPL-2.0-or-later).
// No renderer or motion-vector implementation is copied/enabled here.
#pragma once

#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace OrderCameraProbe {
inline constexpr std::size_t WordCount = 216;
inline constexpr std::size_t ByteCount = WordCount * sizeof(std::uint32_t);
static_assert(ByteCount == 864 && sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
static_assert(std::endian::native == std::endian::little, "Snapshots use the x64 bound-byte layout");

enum class Validation { Match, WrongExtent, NonfiniteKnownField, SignatureMismatch, InvalidProjection };

class Snapshot {
public:
    // The caller supplies immutable, actually bound bytes readable for this call.
    // A span checks extent, not OS page accessibility or producer authority.
    static Validation Copy(std::span<const std::byte> bytes, Snapshot& result) noexcept {
        if (bytes.size() != ByteCount) return Validation::WrongExtent;
        Snapshot copy;
        std::memcpy(copy.words_.data(), bytes.data(), ByteCount);
        for (const auto index : {0u, 1u, 4u, 5u}) {
            if (!std::isfinite(copy.Float(index))) return Validation::NonfiniteKnownField;
        }
        if (copy.Float(0) != 3000.0f || copy.Float(4) < 64.0f || copy.Float(5) < 64.0f ||
            std::abs(copy.Float(1) * copy.Float(0) - 1.0f) > 1e-3f)
            return Validation::SignatureMismatch;
        for (std::size_t index = 8; index != 20; ++index) {
            if (!std::isfinite(copy.Float(index))) return Validation::NonfiniteKnownField;
        }
        for (std::size_t index = 180; index != 192; ++index) {
            if (!std::isfinite(copy.Float(index))) return Validation::NonfiniteKnownField;
        }
        for (const auto index : {52u, 57u, 62u, 63u}) {
            if (!std::isfinite(copy.Float(index))) return Validation::NonfiniteKnownField;
        }
        if (copy.Float(52) == 0.0f || copy.Float(57) == 0.0f) return Validation::InvalidProjection;
        result = copy;
        return Validation::Match;
    }
    [[nodiscard]] const std::array<std::uint32_t, WordCount>& Words() const noexcept { return words_; }
    // Bit-cast views, never decimal serialization. Raw words remain authoritative,
    // including unknown packed words, NaN payloads, infinities and signed zero.
    [[nodiscard]] std::array<float, WordCount> Floats() const noexcept {
        return std::bit_cast<std::array<float, WordCount>>(words_);
    }
    [[nodiscard]] bool operator==(const Snapshot&) const noexcept = default;
private:
    [[nodiscard]] float Float(std::size_t index) const noexcept { return std::bit_cast<float>(words_[index]); }
    std::array<std::uint32_t, WordCount> words_{};
};

enum class SourceKind : std::uint8_t { BoundRing, BoundBuffer };
struct Binding {
    std::uint64_t shader_hash{};
    std::uint32_t slot{};
    SourceKind source_kind{};
    std::uint64_t source_label{}; // Opaque label only; never stored/dereferenced as a guest pointer.
    std::uint32_t target_width{}, target_height{};
    std::uint64_t request_id{};
    [[nodiscard]] bool operator==(const Binding&) const noexcept = default;
};
struct Mapping { Binding binding{}; std::uint32_t occurrences{}; };
inline constexpr std::size_t MaxCandidates = 8, MaxMappings = 8, MaxEpochs = 512;
inline constexpr std::uint32_t MaxObservationsPerEpoch = 4096;
struct Candidate {
    Snapshot snapshot{};
    std::array<Mapping, MaxMappings> mappings{};
    std::size_t mapping_count{};
};
enum Issue : std::uint32_t {
    None = 0, InvalidIdentity = 1u << 0, EpochGap = 1u << 1, ReusedRequest = 1u << 2,
    InvalidInput = 1u << 3, CandidateOverflow = 1u << 4, MappingOverflow = 1u << 5,
    ObservationOverflow = 1u << 6, MissingCandidate = 1u << 7, AmbiguousCandidate = 1u << 8,
    MissingResolve = 1u << 9, AmbiguousResolve = 1u << 10, AmbiguousMapping = 1u << 11,
    ProtocolError = 1u << 12,
};
struct Epoch {
    std::uint64_t epoch{}, request_id{};
    std::array<Candidate, MaxCandidates> candidates{};
    std::size_t candidate_count{};
    std::uint32_t observations{}, rejected_signatures{}, recognized_resolves{}, issues{};
    bool sealed = false;
    [[nodiscard]] bool Qualified() const noexcept { return sealed && issues == None; }
};
enum class Goal : std::uint16_t { Epochs32 = 32, Epochs256 = 256 };
struct Config {
    bool enabled = false;
    Goal goal = Goal::Epochs32;
    std::size_t max_epochs = 128, candidate_limit = 4, mapping_limit = MaxMappings;
};
enum class State { Disabled, Collecting, Complete, EpochLimit, InvalidConfig };
enum class BeginResult { Started, StartedInvalid, AlreadyOpen, Stopped };
enum class Observation { Added, Duplicate, NotCamera, Rejected, NoEpoch, Stopped };
enum class DrainConfirmation { NotDrained, CallerConfirmedDrained };
enum class SealResult { Sealed, NeedDrain, NoEpoch, Stopped };

// Single-owner CPU component. Future callers must serialize observations and
// confirm their existing draw-pipe drain; this class cannot prove that drain.
class Collector {
public:
    explicit Collector(Config config = {}) : config_(config) {
        if (!config.enabled) return;
        const auto goal = static_cast<std::size_t>(config.goal);
        if ((goal != 32 && goal != 256) || config.max_epochs < goal || config.max_epochs > MaxEpochs ||
            config.candidate_limit == 0 || config.candidate_limit > MaxCandidates ||
            config.mapping_limit == 0 || config.mapping_limit > MaxMappings) {
            state_ = State::InvalidConfig;
            return;
        }
        epochs_.reserve(config.max_epochs); // One bounded allocation; none when disabled.
        state_ = State::Collecting;
    }
    Collector(const Collector&) = delete;
    Collector& operator=(const Collector&) = delete;
    Collector(Collector&&) = delete;
    Collector& operator=(Collector&&) = delete;
    [[nodiscard]] State Status() const noexcept { return state_; }
    [[nodiscard]] std::size_t Consecutive() const noexcept { return consecutive_; }
    [[nodiscard]] std::span<const Epoch> Epochs() const noexcept { return epochs_; }

    BeginResult BeginEpoch(std::uint64_t epoch, std::uint64_t request_id) {
        if (state_ != State::Collecting) return BeginResult::Stopped;
        if (active_) {
            active_->issues |= ProtocolError;
            consecutive_ = 0;
            return BeginResult::AlreadyOpen;
        }
        active_.emplace();
        active_->epoch = epoch;
        active_->request_id = request_id;
        if (epoch == 0 || request_id == 0) active_->issues |= InvalidIdentity;
        if (!epochs_.empty()) {
            const auto previous = epochs_.back().epoch;
            if (epoch <= previous || epoch - previous != 1) active_->issues |= EpochGap;
            for (const auto& old : epochs_) {
                if (old.request_id == request_id) active_->issues |= ReusedRequest;
            }
        }
        if (active_->issues != None) consecutive_ = 0;
        return active_->issues == None ? BeginResult::Started : BeginResult::StartedInvalid;
    }

    Observation Observe(std::span<const std::byte> bytes, const Binding& binding) {
        if (state_ != State::Collecting) return Observation::Stopped;
        if (!active_) { consecutive_ = 0; return Observation::NoEpoch; }
        if (!CountObservation()) return Observation::Rejected;
        if (binding.request_id != active_->request_id || binding.request_id == 0 ||
            binding.shader_hash == 0 || binding.source_label == 0 || binding.target_width == 0 ||
            binding.target_height == 0 || (binding.source_kind != SourceKind::BoundRing &&
                                         binding.source_kind != SourceKind::BoundBuffer)) {
            active_->issues |= InvalidInput;
            return Observation::Rejected;
        }
        Snapshot snapshot;
        const auto validation = Snapshot::Copy(bytes, snapshot);
        if (validation == Validation::SignatureMismatch) {
            ++active_->rejected_signatures;
            return Observation::NotCamera;
        }
        if (validation != Validation::Match) {
            active_->issues |= InvalidInput;
            return Observation::Rejected;
        }
        for (std::size_t i = 0; i != active_->candidate_count; ++i) {
            auto& candidate = active_->candidates[i];
            if (candidate.snapshot != snapshot) continue;
            for (std::size_t j = 0; j != candidate.mapping_count; ++j) {
                if (candidate.mappings[j].binding == binding) {
                    ++candidate.mappings[j].occurrences;
                    return Observation::Duplicate;
                }
            }
            if (candidate.mapping_count == config_.mapping_limit) {
                active_->issues |= MappingOverflow;
                return Observation::Rejected;
            }
            candidate.mappings[candidate.mapping_count++] = {binding, 1};
            return Observation::Added;
        }
        if (active_->candidate_count == config_.candidate_limit) {
            active_->issues |= CandidateOverflow;
            return Observation::Rejected;
        }
        auto& candidate = active_->candidates[active_->candidate_count++];
        candidate.snapshot = snapshot;
        candidate.mappings[0] = {binding, 1};
        candidate.mapping_count = 1;
        return Observation::Added;
    }

    // Count dispatches, not bindings: two recognized resolves invalidate an epoch.
    // An unrecognized shader is ordinary unrelated work and does not count.
    bool ObserveResolve(std::uint64_t epoch, std::uint64_t request_id, std::uint64_t shader_hash) {
        if (state_ != State::Collecting) return false;
        if (!active_) { consecutive_ = 0; return false; }
        if (epoch != active_->epoch || request_id != active_->request_id || request_id == 0) {
            active_->issues |= InvalidIdentity;
            return false;
        }
        if (shader_hash != 0x92311acaull && shader_hash != 0xe57f0150ull) return false;
        if (!CountObservation()) return false;
        ++active_->recognized_resolves;
        return true;
    }

    SealResult SealEpoch(std::uint64_t epoch, std::uint64_t request_id, DrainConfirmation drain) {
        if (state_ != State::Collecting) return SealResult::Stopped;
        if (!active_) { consecutive_ = 0; return SealResult::NoEpoch; }
        if (drain != DrainConfirmation::CallerConfirmedDrained) {
            active_->issues |= ProtocolError;
            consecutive_ = 0;
            return SealResult::NeedDrain;
        }
        if (epoch != active_->epoch || request_id != active_->request_id || epoch == 0 || request_id == 0)
            active_->issues |= InvalidIdentity;
        if (active_->candidate_count == 0) active_->issues |= MissingCandidate;
        if (active_->candidate_count > 1) active_->issues |= AmbiguousCandidate;
        if (active_->candidate_count == 1 && active_->candidates[0].mapping_count != 1)
            active_->issues |= AmbiguousMapping;
        if (active_->recognized_resolves == 0) active_->issues |= MissingResolve;
        if (active_->recognized_resolves > 1) active_->issues |= AmbiguousResolve;
        active_->sealed = true;
        if (active_->Qualified()) ++consecutive_; else consecutive_ = 0;
        epochs_.push_back(*active_);
        active_.reset();
        if (consecutive_ == static_cast<std::size_t>(config_.goal)) state_ = State::Complete;
        else if (epochs_.size() == config_.max_epochs) state_ = State::EpochLimit;
        return SealResult::Sealed;
    }
private:
    bool CountObservation() noexcept {
        if (active_->observations == MaxObservationsPerEpoch) {
            active_->issues |= ObservationOverflow;
            return false;
        }
        ++active_->observations;
        return true;
    }
    Config config_;
    State state_ = State::Disabled;
    std::size_t consecutive_ = 0;
    std::vector<Epoch> epochs_;
    std::optional<Epoch> active_;
};
} // namespace OrderCameraProbe
