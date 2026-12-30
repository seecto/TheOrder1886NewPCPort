// SPDX-License-Identifier: GPL-2.0-or-later
// Level names/hashes: saxons-kicks/theorder1886-port4270135b, ENGINE_RE table;
// CUSA00076 01.02 layout independently byte-checked against the local executable.
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

namespace Vulkan::OrderLevelIdentity {
struct Entry {
    uint64_t hash;
    std::string_view name;
};
inline constexpr Entry Levels[] = {
    {0xa28138fe53a0e33aULL, "pro_020_westminster"},
    {0x0757a7b1def9877fULL, "may_010_intro"},
    {0x0457a7a8dcec8f71ULL, "may_020_plaza"},
    {0x136946d5bb491fc2ULL, "may_035_street_end"},
    {0x0115f5624eb343b9ULL, "may_040_atrium"},
    {0xb4bcad533ee49530ULL, "may_050_courtyard"},
    {0x98a31fca8596f4bcULL, "may_060_underground"},
    {0x0157a7bbd8ec8675ULL, "may_070_chase"},
    {0x2d0e81e6876a130aULL, "may_100_mopup"},
    {0x0031822db1b79b7bULL, "wmp_010_roundtable"},
    {0x96ad7e8d353c78e1ULL, "wmp_020_lobby"},
    {0x612688b87a7f007cULL, "tsl_020_teslaslab"},
    {0xb436cde105a8bc40ULL, "wch_010_arrival"},
    {0xffdd7811ee68194bULL, "wch_020_slums"},
    {0x9e744f45487ceb1cULL, "wch_030_brothel"},
    {0x84d635e1479c43d9ULL, "wch_070_rooftops"},
    {0xff29aed5b06ea1caULL, "wch_080_ambush"},
    {0xd4708c98e9ed31adULL, "wch_090_escape"},
    {0x49aaa19f7cf28a03ULL, "wch_100_clotheslines"},
    {0xb5c05f1bd2ae012eULL, "wch_105_cellar"},
    {0x9b99695c93348153ULL, "wch_110_square"},
    {0x9e996e5f87369845ULL, "wch_115_tracks"},
    {0xa0e5349fda8d1434ULL, "wch_120_mainstreet"},
    {0x0220064ecbe8cdf8ULL, "wch_125_shortcut"},
    {0x9a85511d849453ccULL, "wch_130_hospitalupper"},
    {0xb37466bf45c5dbccULL, "wch_140_hospitallower"},
    {0xec5e1979c41e637cULL, "wch_150_bossfight"},
    {0x335b29716b8ce6b2ULL, "wch_160_psycward"},
    {0xed1c8ea4c12049d4ULL, "wch_170_exit"},
    {0x8aed163e8399a422ULL, "air_010_rappel"},
    {0xfd07fed5ef5de33fULL, "air_020_engineering"},
    {0x67aee5b9ec217cacULL, "air_030_cockpit"},
    {0x2e548fe309de46b7ULL, "air_040_crew"},
    {0xc4dab15f54441a59ULL, "air_045_catwalks"},
    {0xbc4ecdbac0b84459ULL, "air_050_ballroom"},
    {0x9fb1ce16c665381eULL, "air_055_foyer"},
    {0xd066365aff395a3cULL, "air_060_propeller"},
    {0xe41ebc4aea73929cULL, "air_065_exterior"},
    {0x2faf61a92a284a7bULL, "air_070_lifeboats"},
    {0x9e417f9127f39ba6ULL, "air_075_kitchen"},
    {0xfb7d1cf91aacae11ULL, "air_080_lounge"},
    {0x609334d15e3fdbe6ULL, "air_090_bar"},
    {0xb0ede84794eaba6eULL, "air_110_death"},
    {0x9483bc19ae2ca36eULL, "tsl_220_teslaslab"},
    {0x87548ec32d7b63d9ULL, "wmp_210_roundtable"},
    {0x25c4eb9ee1bfedc8ULL, "frl_010_bridgewest"},
    {0x138cffea2a43e3e6ULL, "frl_020_bridgeeast"},
    {0x76e5107f6acc56d6ULL, "wch_210_brothelreturn"},
    {0x4c98357fc7ccf376ULL, "wch_220_brothelexit"},
    {0xf37c6a5fcd396bc4ULL, "bwy_010_tunnel"},
    {0x8e9711ac2980c962ULL, "bwy_020_escort"},
    {0x1ca3c1fce712ff97ULL, "bwy_025_foundry"},
    {0xa5ce34e37e14470bULL, "bwy_030_follow"},
    {0xcf07c2767e1956c9ULL, "bwy_040_drydock"},
    {0x4a5bec386f070f4fULL, "bwy_045_lowerdecks"},
    {0x57644575cadd1b13ULL, "bwy_050_warehouse"},
    {0x80f78bcfa5e4a58eULL, "bwy_055_annex"},
    {0x23f388e14bd086dbULL, "bwy_060_escape"},
    {0xeb461478dc84cd5fULL, "wmp_320_lobby"},
    {0x6d458c41014385e7ULL, "wmp_310_roundtable"},
    {0xc6ed9d7e7aacf1e7ULL, "eih_010_streets"},
    {0x5839806c7b1d2a29ULL, "eih_020_rooftops"},
    {0x673484afc63ed301ULL, "eih_030_back"},
    {0x596302c98c3556b3ULL, "eih_035_house"},
    {0x673384afd736d40fULL, "eih_040_side"},
    {0x5f6602c7912f4ba2ULL, "eih_050_front"},
    {0x17a2402b9c1c0919ULL, "eih_060_entrance"},
    {0x93712de6c461807fULL, "eih_070_terrace"},
    {0xc38dac2cd47da4d1ULL, "eih_080_archives"},
    {0x78325990696ceeecULL, "eih_090_cellar"},
    {0x713f249ed4b5d4c5ULL, "eih_100_lobby"},
    {0xb92789f1347d51a5ULL, "wmp_410_roundtable"},
    {0x1f8e9b5b62f980c1ULL, "pro_010_catacombs"},
    {0x9536976f007d2dd9ULL, "pro_210_flashbacks"},
    {0xd355606c01d886adULL, "emb_020_tunnels"},
    {0xd0e7deac50491af8ULL, "wch_300_brothelagain"},
    {0xf9bd63ed6db3cbb1ULL, "cat_010_streets"},
    {0x045cafccaedf102eULL, "cat_020_underground"},
    {0xd3614f55e5268473ULL, "cat_030_crypts"},
    {0x03eebeed7adf7a6fULL, "cat_040_armory"},
    {0xd107aa37d606b0beULL, "tsl_520_teslaslab"},
    {0x0c0e69c710d282a2ULL, "wmp_530_fin"},
    {0xabf518b95fd9dd5aULL, "mnu_010_begin"},
};
inline std::string_view Name(uint64_t hash) {
    for (const auto &level : Levels)
        if (level.hash == hash)
            return level.name;
    return {};
}

// Observed native transitions on 01.02. This only orders existing background
// work. The game remains the sole authority for the actual destination.
inline constexpr std::string_view BackgroundSuccessor(std::string_view level,
                                                      bool has_explicit_priority) {
    if (has_explicit_priority)
        return {};
    if (level == "wmp_020_lobby")
        return "tsl_020_teslaslab";
    if (level == "bwy_060_escape")
        return "wmp_320_lobby";
    if (level == "cat_010_streets")
        return "cat_020_underground";
    if (level == "air_090_bar")
        return "air_110_death";
    return {};
}

struct Snapshot {
    uint64_t hash{}, checkpoint{};
    uint32_t transition{};
};

class Probe {
  public:
    static constexpr uint64_t GameGlobal = 0x16ab8b8;
    static constexpr uint64_t GameVtable = 0x161ae10;
    bool Configure(std::span<const uint8_t> image, uintptr_t address) {
        base = 0;
        if (!address || image.size() < GameGlobal + 8 ||
            address > std::numeric_limits<uintptr_t>::max() - image.size())
            return false;
        const auto matches = [&](size_t offset, std::initializer_list<uint8_t> bytes) {
            return offset <= image.size() && bytes.size() <= image.size() - offset &&
                   std::memcmp(image.data() + offset, bytes.begin(), bytes.size()) == 0;
        };
        // Constructor stores R7Game singleton; vtable and requested-level/state
        // accesses distinguish this recovered layout from another title/revision.
        if (!matches(0x1fd171, {0x48, 0x89, 0x1d, 0x40, 0xe7, 0x4a, 0x01}) ||
            !matches(0x44c6d3, {0x48, 0x8d, 0x05, 0x36, 0xe7, 0x1c, 0x01, 0x48, 0x89, 0x03}) ||
            !matches(0x44b0c3, {0x49, 0x8b, 0x44, 0x24, 0x30}) ||
            !matches(0x44a63a,
                     {0x41, 0x8b, 0x8c, 0x24, 0x78, 0x0c, 0x00, 0x00, 0x48, 0x83, 0xf9, 0x0f}))
            return false;
        uint64_t prologue{};
        std::memcpy(&prologue, image.data() + 0x148b3f0, sizeof(prologue));
        if (prologue != 0xa28138fe53a0e33aULL ||
            std::memcmp(image.data() + 0x148b3f9, "pro_020_westminster", 19) != 0)
            return false;
        base = address;
        return true;
    }
    bool Configured() const { return base != 0; }

    // Reader must perform a fault-safe copy, never a naked dereference of
    // mutable guest pointers. Repeat the snapshot to refuse a torn transition.
    template <class Reader> std::optional<Snapshot> Read(Reader &&read) const {
        if (!base)
            return {};
        uint64_t game{}, again{}, vtable{}, again_vtable{};
        if (!read(base + GameGlobal, &game, sizeof(game)) || game < 0x10000 ||
            game > std::numeric_limits<uintptr_t>::max() - 0xc80)
            return {};
        Snapshot first{}, second{};
        const auto sample = [&](Snapshot &s, uint64_t &vt) {
            return read(game, &vt, sizeof(vt)) && vt == base + GameVtable &&
                   read(game + 0x30, &s.hash, sizeof(s.hash)) &&
                   read(game + 0x38, &s.checkpoint, sizeof(s.checkpoint)) &&
                   read(game + 0xc78, &s.transition, sizeof(s.transition));
        };
        if (!sample(first, vtable) || !sample(second, again_vtable) ||
            !read(base + GameGlobal, &again, sizeof(again)) || game != again ||
            first.hash != second.hash || first.checkpoint != second.checkpoint ||
            first.transition != second.transition || first.transition < 7 || first.transition > 15)
            return {};
        return first;
    }

  private:
    uintptr_t base{};
};
} // namespace Vulkan::OrderLevelIdentity
