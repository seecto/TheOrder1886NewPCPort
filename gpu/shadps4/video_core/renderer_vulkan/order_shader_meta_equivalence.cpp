// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/order_shader_meta_record.h"

namespace Vulkan {
bool EquivalentShaderMeta(std::span<const u8> source, std::span<const u8> target,
                          std::span<const u32> spirv, u64 expected_variant) try {
    constexpr size_t MaxMeta = 64 * 1024 * 1024;
    if (!expected_variant || source.size() > MaxMeta || target.size() > MaxMeta ||
        spirv.size() < 5 || spirv[0] != 0x07230203)
        return false;
    MetaInspection::Record a{source}, b{target};
    if (!a.Decode(source) || !b.Decode(target) || a.binary_version != b.binary_version ||
        a.variant != expected_variant || b.variant != expected_variant ||
        ShaderVariant::Identity(a.spec, a.original.pgm_hash, spirv) != expected_variant ||
        ShaderVariant::Identity(b.spec, b.original.pgm_hash, spirv) != expected_variant ||
        !a.SnapshotIndependentLayout() || !b.SnapshotIndependentLayout())
        return false;
    const auto a_contract = a.Contract(), b_contract = b.Contract();
    return a.NativeExtent(a_contract.size()) && b.NativeExtent(b_contract.size()) &&
           a_contract == b_contract; // full bytes, not a hash-only equality
} catch (const Serialization::DecodeError &) {
    return false;
} catch (const std::invalid_argument &) {
    return false;
}
} // namespace Vulkan
