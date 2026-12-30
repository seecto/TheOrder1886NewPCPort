// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "video_core/renderer_vulkan/order_shader_meta_fields.h"
#include "video_core/renderer_vulkan/order_shader_variant.h"
#include "video_core/order_cache_versions.h"
#include "common/serdes.h"
#include <algorithm>
#include <cstring>

namespace Vulkan::MetaInspection {
using namespace Shader;
// Inert decoder shared with the CPU-only translator test. The archive owns the
// walker bytes. No consumer may register or execute a decoded function pointer.
struct Record {
    Serialization::Archive archive;
    Info original{}, effective{};
    StageSpecialization spec{};
    u32 meta_version{}, binary_version{};
    u64 variant{};
    size_t decoded_size{};
    explicit Record(std::span<const u8> bytes)
        : archive{std::vector<u8>(bytes.begin(), bytes.end())} {}
    void InfoData(Info &info) {
        Serialization::Reader reader{archive};
        reader.Read(static_cast<InfoPersistent *>(&info), sizeof(InfoPersistent));
        if (info.buffers.size() > info.buffers.capacity() ||
            info.images.size() > info.images.capacity() ||
            info.samplers.size() > info.samplers.capacity() ||
            info.fmasks.size() > info.fmasks.capacity())
            throw Serialization::DecodeError{"invalid resource count"};
        size_t words{};
        reader.Read(words);
        if (words > archive.Remaining() / sizeof(u32))
            throw Serialization::DecodeError{"truncated flat snapshot"};
        info.flattened_ud_buf.resize(words);
        reader.Read(info.flattened_ud_buf.data(), words * sizeof(u32));
        reader.Read(info.srt_info);
        const auto code_bytes = info.srt_info.walker_func_size;
        if (!code_bytes && info.srt_info.walker_func)
            throw Serialization::DecodeError{"stored pointer without walker code"};
        if (code_bytes > archive.Remaining())
            throw Serialization::DecodeError{"truncated walker bytes"};
        // Borrow DATA bytes until this Record dies. Never register, map executable
        // pages, invoke, or inspect instructions while deciding seeding equivalence.
        info.srt_info.walker_func =
            code_bytes ? reinterpret_cast<PFN_SrtWalker>(archive.CurrPtr()) : nullptr;
        archive.Advance(code_bytes);
        if (info.hw_stage > HwStage::Compute || info.sw_stage >= SwStage::NumLogicalStages)
            throw Serialization::DecodeError{"invalid stage"};
    }
    bool Decode(std::span<const u8> bytes) {
        if (bytes.size() < 32)
            return false;
        u64 checksum{};
        std::memcpy(&checksum, bytes.data() + bytes.size() - 8, 8);
        if (checksum != XXH3_64bits(bytes.data(), bytes.size() - 8))
            return false;
        Serialization::Reader reader{archive};
        size_t ordinal{};
        reader.Read(meta_version);
        reader.Read(binary_version);
        reader.Read(variant);
        reader.Read(ordinal);
        if (meta_version != NativeCacheSchema::ShaderMeta ||
            (binary_version != NativeCacheSchema::ShaderBinary &&
             binary_version != NativeCacheSchema::ShaderBinary + 32))
            return false;
        if (!MetaFields::ReadSpecialization(archive, spec))
            return false;
        InfoData(original);
        InfoData(effective);
        spec.info = &original;
        decoded_size = archive.SizeBytes() - archive.Remaining();
        return archive.Remaining() >= 8;
    }
    bool NativeExtent(size_t canonical_size) const {
        // Legacy Archive::Grow(fetch preallocation) can leave zero spare bytes
        // after the last field. Reproduce that exact writer extent; do not accept
        // arbitrary extra bytes, even zero, or nonzero data in that spare tail.
        const auto bytes = archive.View();
        return bytes.size() == canonical_size + 8 && decoded_size <= canonical_size &&
               std::all_of(bytes.begin() + decoded_size, bytes.begin() + canonical_size,
                           [](u8 value) { return value == 0; });
    }
    bool SnapshotIndependentLayout() const {
        for (const auto *info : {&original, &effective}) {
            // Preloading never fetches buffer sharps, but images with no captured
            // count still infer their layout from the old snapshot. Refuse those.
            for (const auto &image : info->images)
                if (!image.declared_binding_count)
                    return false;
            if (info->flattened_ud_buf.size() < NUM_USER_DATA_REGS ||
                info->flattened_ud_buf.size() != info->srt_info.flattened_bufsize_dw)
                return false;
        }
        return true;
    }
    std::vector<u8> Contract() {
        // Live lookups refresh BOTH user data and the flat snapshot before shader
        // specialization/binding. Keep shape, resources and exact SRT code here;
        // drop only these historical VALUES, not arbitrary metadata differences.
        for (auto *info : {&original, &effective})
            std::fill(info->flattened_ud_buf.begin(), info->flattened_ud_buf.end(), 0);
        Serialization::Archive canonical;
        Serialization::Writer writer{canonical};
        writer.Write(meta_version);
        writer.Write(binary_version);
        writer.Write(variant);
        writer.Write(size_t{0}); // encounter ordinal never selects a persisted slot
        MetaFields::Specialization(canonical, spec);
        MetaFields::InfoData(canonical, original);
        MetaFields::InfoData(canonical, effective);
        return canonical.TakeOff();
    }
};
} // namespace Vulkan::MetaInspection
