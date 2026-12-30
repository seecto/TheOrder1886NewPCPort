// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Which pipeline store this device uses. A store holds SPIR-V translated for one shader profile;
// another GPU, or a driver exposing other features, gets a folder of its own beside it. The level
// recipes take the same folder name, so both stores of the other profile stay as they are.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "shader_recompiler/profile.h"

namespace Storage {

/// The file beside the stores that names the folder in use when it is not the usual one, for the
/// scripts that build and prepare (scripts/order1886_build_shaders.py).
constexpr const char* PipelineStoreNote = "pipeline-store.txt";

/// The profile without the padding behind its last field, which differs between runs.
inline std::span<const std::uint8_t> ProfileFields(const Shader::Profile& profile) {
    constexpr std::size_t size =
        offsetof(Shader::Profile, supports_shader_stencil_export) + sizeof(bool);
    static_assert(size == 63 && sizeof(Shader::Profile) == 64,
                  "the profile changed: end this range at its new last field");
    return {reinterpret_cast<const std::uint8_t*>(&profile), size};
}

/// `base` while it holds no profile or this device's (as `matches` compares them), else
/// `base`-p<hash of `profile`>. `profile` must hold no padding bytes (ProfileFields).
inline std::filesystem::path SelectPipelineStore(
    const std::filesystem::path& base, std::span<const std::uint8_t> profile,
    const std::function<bool(std::span<const std::uint8_t>)>& matches) {
    if (profile.empty() || !matches) {
        return base;
    }
    std::ifstream file{base / "profile.bin", std::ios::binary};
    if (!file) {
        return base;
    }
    const std::vector<std::uint8_t> stored{std::istreambuf_iterator<char>{file},
                                           std::istreambuf_iterator<char>{}};
    if (stored.empty() || matches(stored)) {
        return base;
    }
    std::uint64_t hash = 0xcbf29ce484222325ull; // FNV-1a
    for (const std::uint8_t byte : profile) {
        hash = (hash ^ byte) * 0x100000001b3ull;
    }
    std::string suffix = "-p";
    for (int shift = 60; shift >= 0; shift -= 4) {
        suffix += "0123456789abcdef"[(hash >> shift) & 15];
    }
    auto sibling = base;
    sibling += suffix;
    return sibling;
}

/// Records the folder in use in `root`, or removes the record when it is `base`. A store that was
/// never anywhere else gets no file.
inline void NotePipelineStore(const std::filesystem::path& root, const std::filesystem::path& base,
                              const std::filesystem::path& selected) {
    const auto note = root / PipelineStoreNote;
    std::error_code error;
    if (selected == base) {
        std::filesystem::remove(note, error);
        return;
    }
    std::ofstream file{note, std::ios::binary | std::ios::trunc};
    file << selected.filename().string();
}

} // namespace Storage
