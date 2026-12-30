// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "common/types.h"
#include <span>
namespace Serialization {
struct Archive;
}
namespace Shader {
struct InfoPersistent;
struct Info;
struct RuntimeInfo;
struct PersistentSrtInfo;
struct StageSpecialization;
namespace MetaFields {
// Preserve the native schema12 ABI and all meaningful fields, excluding host
// padding, unused static-vector capacity and process-local pointer values.
void Persistent(Serialization::Archive &ar, const InfoPersistent &value);
void Runtime(Serialization::Archive &ar, const RuntimeInfo &value);
void Resources(Serialization::Archive &ar, const StageSpecialization &value);
void Walker(Serialization::Archive &ar, const PersistentSrtInfo &value);
void InfoData(Serialization::Archive &ar, const Info &value);
void Specialization(Serialization::Archive &ar, const StageSpecialization &value);
bool ReadSpecialization(Serialization::Archive &ar, StageSpecialization &value);
} // namespace MetaFields
} // namespace Shader
namespace Vulkan {
// Strict seeding equivalence, never executes/maps walker code or creates a GPU
// object. Both metadata records must identify the SAME supplied SPIR-V. Caller
// additionally requires source and target SPIR-V byte equality and GPU profile.
bool EquivalentShaderMeta(std::span<const u8> source, std::span<const u8> target,
                          std::span<const u32> spirv, u64 expected_variant);
} // namespace Vulkan
