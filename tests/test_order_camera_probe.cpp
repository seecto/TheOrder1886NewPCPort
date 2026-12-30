// SPDX-License-Identifier: GPL-2.0-or-later
#include "order_camera_probe.h"

#include <cstdio>
#include <cstdlib>

using namespace OrderCameraProbe;
static void Check(bool value, const char* message) {
    if (!value) { std::fprintf(stderr, "FAIL: %s\n", message); std::exit(1); }
}
using Words = std::array<std::uint32_t, WordCount>;
static void Put(Words& words, std::size_t i, float f) { words[i] = std::bit_cast<std::uint32_t>(f); }
static Words Camera() {
    Words words{};
    Put(words, 0, 3000.0f); Put(words, 1, 1.0f / 3000.0f);
    Put(words, 4, 3840.0f); Put(words, 5, 1600.0f);
    for (const auto base : {8u, 180u}) {
        Put(words, base, 1.0f); Put(words, base + 5, 1.0f); Put(words, base + 10, 1.0f);
    }
    Put(words, 52, 1.1f); Put(words, 57, 2.1f); Put(words, 62, 1.0f); Put(words, 63, -0.1f);
    // Unknown packed words are deliberately not constrained to finite floats.
    words[48] = 0x7fc12345; words[67] = 0xff800000; words[100] = 0x80000000;
    return words;
}
static std::span<const std::byte> Bytes(const Words& words) { return std::as_bytes(std::span(words)); }
static Binding Site(std::uint64_t request) { return {0x12345678, 3, SourceKind::BoundRing, 0x42, 3840, 1600, request}; }
static Config Enabled() { Config config; config.enabled = true; return config; }
static void ValidEpoch(Collector& probe, std::uint64_t epoch, std::uint64_t request) {
    const auto words = Camera();
    Check(probe.BeginEpoch(epoch, request) == BeginResult::Started, "valid epoch starts");
    Check(probe.Observe(Bytes(words), Site(request)) == Observation::Added, "camera snapshot admitted");
    Check(probe.ObserveResolve(epoch, request, 0x92311aca), "resolve recognized");
    Check(probe.SealEpoch(epoch, request, DrainConfirmation::CallerConfirmedDrained) == SealResult::Sealed,
          "caller-drained epoch sealed");
}
static const Epoch& Last(const Collector& probe) { return probe.Epochs().back(); }

static void ValidationAndOwnership() {
    auto words = Camera(); Snapshot snap;
    Check(Snapshot::Copy({}, snap) == Validation::WrongExtent, "empty extent rejected");
    Check(Snapshot::Copy(Bytes(words).first(ByteCount - 1), snap) == Validation::WrongExtent, "short extent rejected");
    std::array<std::byte, ByteCount + 1> longer{};
    Check(Snapshot::Copy(longer, snap) == Validation::WrongExtent, "oversized binding rejected");
    Check(Snapshot::Copy(Bytes(words), snap) == Validation::Match, "known signature accepted");
    Check(snap.Words() == words, "all 216 raw words preserved");
    Check(std::bit_cast<Words>(snap.Floats()) == words, "all float representations preserved losslessly");
    const auto original = snap.Words(); words.fill(0);
    Check(snap.Words() == original, "copied snapshot independent of input lifetime/rewrites");
    // Unaligned readable byte spans do not become unaligned float dereferences.
    std::array<std::byte, ByteCount + 1> unaligned{};
    std::memcpy(unaligned.data() + 1, original.data(), ByteCount);
    Check(Snapshot::Copy(std::span(unaligned).subspan(1), snap) == Validation::Match, "unaligned copy accepted");
    for (const auto index : {0u, 1u, 4u, 5u, 8u, 19u, 52u, 57u, 62u, 63u, 180u, 191u}) {
        words = Camera(); words[index] = 0x7fc00001;
        Check(Snapshot::Copy(Bytes(words), snap) == Validation::NonfiniteKnownField, "known NaN rejected");
        words[index] = 0x7f800000;
        Check(Snapshot::Copy(Bytes(words), snap) == Validation::NonfiniteKnownField, "known infinity rejected");
    }
    for (const auto index : {0u, 1u, 4u, 5u}) {
        words = Camera(); Put(words, index, 2.0f);
        Check(Snapshot::Copy(Bytes(words), snap) == Validation::SignatureMismatch, "signature mismatch rejected");
    }
    words = Camera(); Put(words, 52, 0.0f);
    Check(Snapshot::Copy(Bytes(words), snap) == Validation::InvalidProjection, "zero projection rejected");
    Check(snap.Words() == original, "rejected copy preserves previous immutable snapshot");
}

static void DisabledAndEpochIdentity() {
    Collector off; const auto words = Camera();
    Check(!Epoch{}.Qualified(), "unsealed epoch cannot claim qualification");
    Check(off.Status() == State::Disabled && off.Epochs().empty(), "default disabled");
    Check(off.BeginEpoch(1, 1) == BeginResult::Stopped, "disabled epoch refuses collection");
    Check(off.Observe(Bytes(words), Site(1)) == Observation::Stopped, "disabled snapshot refuses collection");
    Check(!off.ObserveResolve(1, 1, 0x92311aca), "disabled resolve refused");
    Check(off.SealEpoch(1, 1, DrainConfirmation::CallerConfirmedDrained) == SealResult::Stopped, "disabled seal refused");
    Collector probe(Enabled()); ValidEpoch(probe, 1, 10);
    Check(probe.Consecutive() == 1, "first qualified epoch counted");
    Check(probe.BeginEpoch(3, 30) == BeginResult::StartedInvalid, "gap explicitly invalidates epoch");
    probe.Observe(Bytes(words), Site(30)); probe.ObserveResolve(3, 30, 0x92311aca);
    probe.SealEpoch(3, 30, DrainConfirmation::CallerConfirmedDrained);
    Check((Last(probe).issues & EpochGap) && probe.Consecutive() == 0, "missing epoch breaks streak");
    ValidEpoch(probe, 4, 40);
    Check(probe.BeginEpoch(5, 40) == BeginResult::StartedInvalid, "request reuse rejected");
    probe.Observe(Bytes(words), Site(40)); probe.ObserveResolve(5, 40, 0x92311aca);
    probe.SealEpoch(5, 40, DrainConfirmation::CallerConfirmedDrained);
    Check((Last(probe).issues & ReusedRequest) && probe.Consecutive() == 0, "request reuse breaks streak");
    probe.BeginEpoch(6, 60);
    Check(probe.SealEpoch(6, 60, DrainConfirmation::NotDrained) == SealResult::NeedDrain,
          "no sealing before explicit caller drain");
    Check(probe.Epochs().size() == 4, "undrained epoch not published");
    probe.Observe(Bytes(words), Site(60)); probe.ObserveResolve(6, 60, 0x92311aca);
    probe.SealEpoch(6, 60, DrainConfirmation::CallerConfirmedDrained);
    Check(Last(probe).issues & ProtocolError, "premature seal cannot later qualify");
    probe.BeginEpoch(7, 70);
    Check(probe.BeginEpoch(8, 80) == BeginResult::AlreadyOpen, "cannot replace an open epoch silently");
    probe.Observe(Bytes(words), Site(70)); probe.ObserveResolve(7, 70, 0x92311aca);
    probe.SealEpoch(7, 70, DrainConfirmation::CallerConfirmedDrained);
    Check(Last(probe).issues & ProtocolError, "overlapping begin poisons existing epoch");
    probe.BeginEpoch(0, 0); probe.SealEpoch(0, 0, DrainConfirmation::CallerConfirmedDrained);
    Check(Last(probe).issues & InvalidIdentity, "zero request/epoch never qualifies");
}

static void CandidateAndResolveMultiplicity() {
    auto words = Camera(); Collector probe(Enabled());
    probe.BeginEpoch(1, 100);
    Check(probe.Observe(Bytes(words), Site(100)) == Observation::Added, "initial candidate added");
    Check(probe.Observe(Bytes(words), Site(100)) == Observation::Duplicate, "exact bytes+mapping deduplicated");
    probe.ObserveResolve(1, 100, 0xe57f0150); probe.SealEpoch(1, 100, DrainConfirmation::CallerConfirmedDrained);
    Check(Last(probe).Qualified() && Last(probe).candidate_count == 1 &&
          Last(probe).candidates[0].mappings[0].occurrences == 2, "duplicates are bindings, not epochs");
    probe.BeginEpoch(2, 200); probe.Observe(Bytes(words), Site(200));
    words[100] ^= 1; probe.Observe(Bytes(words), Site(200));
    probe.ObserveResolve(2, 200, 0x92311aca); probe.SealEpoch(2, 200, DrainConfirmation::CallerConfirmedDrained);
    Check((Last(probe).issues & AmbiguousCandidate) && probe.Consecutive() == 0, "no first-candidate selection");
    words = Camera(); probe.BeginEpoch(3, 300); probe.Observe(Bytes(words), Site(300));
    auto other = Site(300); ++other.slot; probe.Observe(Bytes(words), other);
    probe.ObserveResolve(3, 300, 0x92311aca); probe.SealEpoch(3, 300, DrainConfirmation::CallerConfirmedDrained);
    Check(Last(probe).candidate_count == 1 && Last(probe).candidates[0].mapping_count == 2 &&
          (Last(probe).issues & AmbiguousMapping), "same bytes retain every distinct bounded mapping");
    probe.BeginEpoch(4, 400); probe.Observe(Bytes(words), Site(400));
    Check(!probe.ObserveResolve(4, 400, 0x11111111), "unrecognized shader does not qualify");
    probe.SealEpoch(4, 400, DrainConfirmation::CallerConfirmedDrained);
    Check(Last(probe).issues & MissingResolve, "missing resolve breaks streak");
    probe.BeginEpoch(5, 500); probe.Observe(Bytes(words), Site(500));
    probe.ObserveResolve(5, 500, 0x92311aca); probe.ObserveResolve(5, 500, 0xe57f0150);
    probe.SealEpoch(5, 500, DrainConfirmation::CallerConfirmedDrained);
    Check(Last(probe).issues & AmbiguousResolve, "two recognized dispatches never qualify");
    probe.BeginEpoch(6, 600); probe.ObserveResolve(6, 600, 0x92311aca);
    probe.SealEpoch(6, 600, DrainConfirmation::CallerConfirmedDrained);
    Check(Last(probe).issues & MissingCandidate, "missing candidate breaks streak");
    probe.BeginEpoch(7, 700); auto wrong = Site(701);
    Check(probe.Observe(Bytes(words), wrong) == Observation::Rejected, "cross-request binding rejected");
    Check(!probe.ObserveResolve(7, 701, 0x92311aca), "cross-request resolve rejected");
    probe.SealEpoch(7, 700, DrainConfirmation::CallerConfirmedDrained);
    Check(Last(probe).issues & InvalidInput, "cross-request observation recorded as invalid");
    probe.BeginEpoch(8, 800); probe.Observe(Bytes(words), Site(800));
    probe.ObserveResolve(8, 800, 0x92311aca); probe.SealEpoch(9, 900, DrainConfirmation::CallerConfirmedDrained);
    Check(Last(probe).issues & InvalidIdentity, "wrong seal identity rejected");
}

static void CapacityAndGoals() {
    auto config = Enabled(); config.candidate_limit = 1; config.mapping_limit = 1;
    auto words = Camera(); Collector small(config); small.BeginEpoch(1, 1);
    small.Observe(Bytes(words), Site(1)); words[100] ^= 1;
    Check(small.Observe(Bytes(words), Site(1)) == Observation::Rejected, "candidate cap bounded");
    small.ObserveResolve(1, 1, 0x92311aca); small.SealEpoch(1, 1, DrainConfirmation::CallerConfirmedDrained);
    Check((Last(small).issues & CandidateOverflow) && Last(small).candidate_count == 1, "truncation cannot qualify");
    words = Camera(); small.BeginEpoch(2, 2); small.Observe(Bytes(words), Site(2));
    auto other = Site(2); other.source_kind = SourceKind::BoundBuffer;
    Check(small.Observe(Bytes(words), other) == Observation::Rejected, "mapping cap bounded");
    small.ObserveResolve(2, 2, 0x92311aca); small.SealEpoch(2, 2, DrainConfirmation::CallerConfirmedDrained);
    Check(Last(small).issues & MappingOverflow, "mapping truncation cannot qualify");
    small.BeginEpoch(3, 3);
    for (std::uint32_t i = 0; i != MaxObservationsPerEpoch; ++i) small.Observe(Bytes(words), Site(3));
    Check(small.Observe(Bytes(words), Site(3)) == Observation::Rejected, "binding repeat count bounded");
    small.SealEpoch(3, 3, DrainConfirmation::CallerConfirmedDrained);
    Check((Last(small).issues & ObservationOverflow) && Last(small).observations == MaxObservationsPerEpoch,
          "observation counter cannot wrap");
    Collector normal(Enabled());
    for (std::uint64_t epoch = 1; epoch <= 32; ++epoch) ValidEpoch(normal, epoch, epoch);
    Check(normal.Status() == State::Complete && normal.Epochs().size() == 32 && normal.Consecutive() == 32,
          "32 qualified epochs stop collection");
    Check(normal.BeginEpoch(33, 33) == BeginResult::Stopped, "no observations past target");
    config = Enabled(); config.goal = Goal::Epochs256; config.max_epochs = 256;
    Collector extended(config);
    for (std::uint64_t epoch = 1; epoch <= 256; ++epoch) ValidEpoch(extended, epoch, epoch);
    Check(extended.Status() == State::Complete && extended.Consecutive() == 256, "explicit 256-epoch goal supported");
    config = Enabled(); config.max_epochs = 32; Collector exhausted(config);
    for (std::uint64_t epoch = 1; epoch <= 32; ++epoch) {
        exhausted.BeginEpoch(epoch, epoch); exhausted.SealEpoch(epoch, epoch, DrainConfirmation::CallerConfirmedDrained);
    }
    Check(exhausted.Status() == State::EpochLimit && exhausted.Epochs().size() == 32 &&
          exhausted.Consecutive() == 0, "missing candidates cannot create infinite collection");
    Check(exhausted.BeginEpoch(33, 33) == BeginResult::Stopped, "epoch capacity stops collection");
    config = Enabled(); config.goal = Goal::Epochs256;
    Check(Collector(config).Status() == State::InvalidConfig, "256 requires an explicit sufficient total bound");
    config = Enabled(); config.max_epochs = MaxEpochs + 1;
    Check(Collector(config).Status() == State::InvalidConfig, "total epoch hard bound enforced");
    config = Enabled(); config.candidate_limit = MaxCandidates + 1;
    Check(Collector(config).Status() == State::InvalidConfig, "candidate hard bound enforced");
}

static void StreakBoundaryAndStreamCounterexample() {
    Collector interrupted(Enabled());
    for (std::uint64_t epoch = 1; epoch <= 31; ++epoch) ValidEpoch(interrupted, epoch, epoch);
    Check(interrupted.Consecutive() == 31 && interrupted.Status() == State::Collecting,
          "31 epochs alone cannot complete");
    const auto words = Camera();
    Check(interrupted.BeginEpoch(33, 33) == BeginResult::StartedInvalid, "gap interrupts near-complete streak");
    interrupted.Observe(Bytes(words), Site(33));
    interrupted.ObserveResolve(33, 33, 0x92311aca);
    interrupted.SealEpoch(33, 33, DrainConfirmation::CallerConfirmedDrained);
    Check(interrupted.Consecutive() == 0 && !Last(interrupted).Qualified(), "gap resets all 31 prior qualifications");
    for (std::uint64_t epoch = 34; epoch <= 64; ++epoch) ValidEpoch(interrupted, epoch, epoch);
    Check(interrupted.Consecutive() == 31 && interrupted.Status() == State::Collecting,
          "31 post-gap qualifications cannot borrow a pre-gap epoch");
    ValidEpoch(interrupted, 65, 65);
    Check(interrupted.Consecutive() == 32 && interrupted.Status() == State::Complete,
          "only the 32nd consecutive post-gap qualification completes");

    // Counterexample, not an acceptance test: the collector does not prove that
    // distinct per-epoch candidates belong to one persistent camera stream.
    Collector alternating(Enabled());
    for (std::uint64_t epoch = 1; epoch <= 32; ++epoch) {
        auto camera = Camera(); auto binding = Site(epoch);
        const bool other = (epoch % 2) == 0;
        if (other) {
            Put(camera, 4, 1920.0f); Put(camera, 5, 800.0f);
            binding.shader_hash = 0x87654321;
            binding.slot = 7;
            binding.source_kind = SourceKind::BoundBuffer;
            binding.source_label = 0x99;
            binding.target_width = 1920;
            binding.target_height = 800;
        }
        Check(alternating.BeginEpoch(epoch, epoch) == BeginResult::Started, "alternating epoch starts");
        Check(alternating.Observe(Bytes(camera), binding) == Observation::Added, "one alternate candidate admitted");
        Check(alternating.ObserveResolve(epoch, epoch, other ? 0xe57f0150 : 0x92311aca),
              "either recognized resolve variant can qualify an epoch");
        alternating.SealEpoch(epoch, epoch, DrainConfirmation::CallerConfirmedDrained);
    }
    Check(alternating.Status() == State::Complete && alternating.Consecutive() == 32,
          "completion alone cannot prove cross-epoch camera/shader/slot/source/shape continuity");
    Check(alternating.Epochs()[0].candidates[0].mappings[0].binding !=
          alternating.Epochs()[1].candidates[0].mappings[0].binding,
          "counterexample retains distinct camera-stream evidence");
}

int main() {
    ValidationAndOwnership(); DisabledAndEpochIdentity(); CandidateAndResolveMultiplicity(); CapacityAndGoals();
    StreakBoundaryAndStreamCounterexample();
    std::puts("camera probe CPU validation, ownership, ambiguity, identity and bounded-goal checks passed");
}
