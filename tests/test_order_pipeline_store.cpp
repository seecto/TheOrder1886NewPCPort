// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// The pipeline store of a device (order_pipeline_store.h): an equal profile keeps today's folder
// and writes nothing; another one gets a sibling and leaves the original byte for byte.
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include "shader_recompiler/profile.h"
#include "video_core/order_pipeline_store.h"

namespace fs = std::filesystem;

static std::map<std::string, std::string> Contents(const fs::path& root) {
    std::map<std::string, std::string> files;
    for (const auto& entry : fs::recursive_directory_iterator{root}) {
        if (entry.is_regular_file()) {
            std::ifstream file{entry.path(), std::ios::binary};
            files[entry.path().lexically_relative(root).generic_string()] = {
                std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
        }
    }
    return files;
}

int main(int argc, char** argv) {
    assert(argc == 2);
    const fs::path root{argv[1]};
    fs::remove_all(root);
    const auto base = root / "pipelines" / "CUSA00076";
    fs::create_directories(base);

    Shader::Profile profile{};
    profile.max_viewport_width = 32768;
    profile.subgroup_size = 32;
    profile.support_int64 = true;
    const auto bytes = [](const Shader::Profile& value) {
        return std::span{reinterpret_cast<const std::uint8_t*>(&value), sizeof(value)};
    };
    const auto equal_to = [](const Shader::Profile& mine) {
        return [mine](std::span<const std::uint8_t> stored) {
            Shader::Profile other{};
            if (stored.size() != sizeof(other)) return false;
            std::memcpy(&other, stored.data(), sizeof(other));
            return other == mine;
        };
    };
    const auto select = [&](const Shader::Profile& mine) {
        return Storage::SelectPipelineStore(base, Storage::ProfileFields(mine), equal_to(mine));
    };
    const auto write = [](const fs::path& path, std::span<const std::uint8_t> data) {
        std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(data.data()),
                                                    data.size());
    };

    // A fresh store, and then one of this profile: today's name, no note.
    assert(select(profile) == base);
    write(base / "profile.bin", bytes(profile));
    write(base / "g_0.key", bytes(profile));
    const auto before = Contents(root);
    assert(select(profile) == base);
    Storage::NotePipelineStore(root, base, select(profile));
    assert(Contents(root) == before);

    // Another profile: a sibling named after it, the same one every time.
    auto changed = profile;
    changed.subgroup_size = 64;
    const auto sibling = select(changed);
    assert(sibling != base && sibling.parent_path() == base.parent_path());
    const auto name = sibling.filename().string();
    assert(name.size() == 9 + 2 + 16 && name.starts_with("CUSA00076-p"));
    assert(select(changed) == sibling);
    auto third = profile;
    third.support_int64 = false;
    assert(select(third) != sibling && select(third) != base);
    Storage::NotePipelineStore(root, base, sibling);
    std::string noted;
    std::ifstream{root / Storage::PipelineStoreNote} >> noted;
    assert(noted == name);
    fs::create_directories(sibling);
    write(sibling / "profile.bin", bytes(changed));
    assert(select(changed) == sibling);

    // The padding byte behind the last field does not name another folder.
    auto padded = changed;
    reinterpret_cast<std::uint8_t*>(&padded)[sizeof(padded) - 1] = 0xa5;
    assert(select(padded) == sibling);

    // Back on the first device: the original, byte for byte, and the note gone.
    assert(select(profile) == base);
    Storage::NotePipelineStore(root, base, select(profile));
    assert(!fs::exists(root / Storage::PipelineStoreNote));
    for (const auto& [file, content] : before) {
        assert(Contents(root).at(file) == content);
    }

    // An unexpected size is another profile; an empty file is overwritten as before.
    write(base / "profile.bin", bytes(profile).first(8));
    assert(select(profile) != base);
    write(base / "profile.bin", {});
    assert(select(profile) == base);

    fs::remove_all(root);
    std::puts("Pipeline store: an equal profile keeps the folder, another gets a sibling");
}
