// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/order_level_identity.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>

using Vulkan::OrderLevelIdentity::Name;
using Vulkan::OrderLevelIdentity::Probe;

using Vulkan::OrderLevelIdentity::BackgroundSuccessor;
static_assert(BackgroundSuccessor("wmp_020_lobby", false) == "tsl_020_teslaslab");
static_assert(BackgroundSuccessor("bwy_060_escape", false) == "wmp_320_lobby");
static_assert(BackgroundSuccessor("cat_010_streets", false) == "cat_020_underground");
static_assert(BackgroundSuccessor("air_090_bar", false) == "air_110_death");
static_assert(BackgroundSuccessor("wmp_020_lobby", true).empty());
static_assert(BackgroundSuccessor("mnu_010_begin", false).empty());
static_assert(BackgroundSuccessor("wmp_020_lobby_extra", false).empty());
static_assert(BackgroundSuccessor({}, false).empty());
static_assert([] {
    int count = 0;
    for (const auto &source : Vulkan::OrderLevelIdentity::Levels) {
        const auto next = BackgroundSuccessor(source.name, false);
        if (next.empty())
            continue;
        if (next == source.name || !BackgroundSuccessor(source.name, true).empty())
            return false;
        bool known = false;
        for (const auto &entry : Vulkan::OrderLevelIdentity::Levels)
            known |= entry.name == next;
        if (!known)
            return false;
        ++count;
    }
    return count == 4;
}());

int main(int argc, char **argv) {
    if (argc == 3 && std::string_view(argv[1]) == "--elf") {
        std::ifstream file{argv[2], std::ios::binary};
        std::vector<uint8_t> elf{std::istreambuf_iterator<char>{file}, {}};
        assert(elf.size() > 64 &&
               std::memcmp(elf.data(),
                           "\x7f"
                           "ELF",
                           4) == 0 &&
               elf[4] == 2 && elf[5] == 1);
        const auto u64 = [&](size_t at) {
            uint64_t v{};
            assert(at <= elf.size() - 8);
            std::memcpy(&v, elf.data() + at, 8);
            return v;
        };
        uint16_t count{}, stride{};
        std::memcpy(&stride, elf.data() + 54, 2);
        std::memcpy(&count, elf.data() + 56, 2);
        const auto ph = u64(32);
        assert(stride >= 56 && count && count <= 64 && ph + uint64_t(stride) * count <= elf.size());
        std::vector<uint8_t> image;
        for (unsigned i = 0; i < count; ++i) {
            const auto at = size_t(ph + i * stride);
            uint32_t type{};
            std::memcpy(&type, elf.data() + at, 4);
            if (type != 1)
                continue;
            const auto offset = u64(at + 8), va = u64(at + 16), files = u64(at + 32),
                       memory = u64(at + 40);
            assert(files <= memory && offset <= elf.size() && files <= elf.size() - offset &&
                   va <= 512 * 1024 * 1024 && memory <= 512 * 1024 * 1024 - va);
            image.resize(std::max<uint64_t>(image.size(), va + memory));
            std::memcpy(image.data() + va, elf.data() + offset, files);
        }
        Probe probe;
        assert(probe.Configure(image, reinterpret_cast<uintptr_t>(image.data())));
        std::puts(
            "Native level layout: actual ELF instruction/symbol guards passed; GPU_execution=0");
        return 0;
    }
    assert(argc == 1);
    std::vector<uint8_t> image(Probe::GameGlobal + 8);
    const auto put = [&](size_t offset, std::initializer_list<uint8_t> bytes) {
        std::copy(bytes.begin(), bytes.end(), image.begin() + offset);
    };
    put(0x1fd171, {0x48, 0x89, 0x1d, 0x40, 0xe7, 0x4a, 0x01});
    put(0x44c6d3, {0x48, 0x8d, 0x05, 0x36, 0xe7, 0x1c, 0x01, 0x48, 0x89, 0x03});
    put(0x44b0c3, {0x49, 0x8b, 0x44, 0x24, 0x30});
    put(0x44a63a, {0x41, 0x8b, 0x8c, 0x24, 0x78, 0x0c, 0x00, 0x00, 0x48, 0x83, 0xf9, 0x0f});
    const uint64_t hash = 0xa28138fe53a0e33aULL;
    std::memcpy(image.data() + 0x148b3f0, &hash, 8);
    std::memcpy(image.data() + 0x148b3f9, "pro_020_westminster", 19);
    const uintptr_t base = 0x100000000ULL, game = 0x200000000ULL;
    std::memcpy(image.data() + Probe::GameGlobal, &game, 8);
    std::vector<uint8_t> object(0xc80);
    const uint64_t vtable = base + Probe::GameVtable;
    std::memcpy(object.data(), &vtable, 8);
    std::memcpy(object.data() + 0x30, &hash, 8);
    uint32_t transition = 7;
    std::memcpy(object.data() + 0xc78, &transition, 4);
    const auto read = [&](uintptr_t address, void *out, size_t size) {
        if (address >= base && address - base <= image.size() &&
            size <= image.size() - (address - base)) {
            std::memcpy(out, image.data() + address - base, size);
            return true;
        }
        if (address >= game && address - game <= object.size() &&
            size <= object.size() - (address - game)) {
            std::memcpy(out, object.data() + address - game, size);
            return true;
        }
        return false;
    };
    Probe probe;
    assert(!probe.Read(read));
    assert(!probe.Configure(image, 0));
    assert(!probe.Configure(std::span{image}.first(1024), base));
    assert(probe.Configure(image, base));
    auto result = probe.Read(read);
    assert(result && result->hash == hash && Name(result->hash) == "pro_020_westminster");
    for (uint32_t state = 0; state < 18; ++state) {
        std::memcpy(object.data() + 0xc78, &state, 4);
        assert(bool(probe.Read(read)) == (state >= 7 && state <= 15));
    }
    std::memcpy(object.data() + 0xc78, &transition, 4);
    unsigned hashes = 0;
    const auto torn = [&](uintptr_t at, void *out, size_t size) {
        if (!read(at, out, size))
            return false;
        if (at == game + 0x30 && ++hashes == 2) {
            const uint64_t other = 0;
            std::memcpy(out, &other, 8);
        }
        return true;
    };
    assert(!probe.Read(torn));
    assert(!probe.Read([](uintptr_t, void *, size_t) { return false; }));
    object[0] ^= 1;
    assert(!probe.Read(read));
    object[0] ^= 1;
    for (const auto &entry : Vulkan::OrderLevelIdentity::Levels) {
        assert(!Name(entry.hash).empty());
        std::memcpy(object.data() + 0x30, &entry.hash, 8);
        assert(probe.Read(read)->hash == entry.hash);
    }
    assert(Name(0).empty());
    image[0x1fd171] ^= 1;
    assert(!probe.Configure(image, base) && !probe.Configured());
    std::puts("Native level identity: 83 labels, state/bounds/layout/torn/read failure checks "
              "passed; GPU_execution=0");
}
