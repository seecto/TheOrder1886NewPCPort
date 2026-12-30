// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace Storage {
struct RecipeSeedRequest {
    std::filesystem::path source_state, player_state;
    std::string abi, feature, compatibility;
    bool apply{};
    // An explicit level selects the hot indexes of recorded visits only.
    std::string merge_level{};
    std::vector<std::filesystem::path> visits{};
};
struct RecipeSeedResult {
    size_t levels{}, keys{}, blobs{}, copied_blobs{}, equivalent_meta_blobs{}, equivalent_key_blobs{};
    bool applied{};
    size_t existing_keys{}, added_keys{};
};
// Caller owns all states' session locks. No native device is created. Refuses
// incompatible/corrupt/conflicting data; publishes indexes after prerequisites.
RecipeSeedResult SeedLevelRecipes(const RecipeSeedRequest &request);
} // namespace Storage
