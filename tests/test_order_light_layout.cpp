// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/order_light_layout.h"
#include <cassert>
#include <cstdio>
#include <fstream>
#include <iterator>

namespace {
struct Module {
    std::vector<uint32_t> words{0x07230203, 0x10600, 0, 1024, 0};
    uint32_t next = 1;
    void Op(uint32_t op, std::initializer_list<uint32_t> a) {
        words.push_back(uint32_t((a.size() + 1) << 16) | op);
        words.insert(words.end(), a.begin(), a.end());
    }
    uint32_t Constant(uint32_t n) {
        const auto id = next++;
        Op(43, {1, id, n});
        return id;
    }
    uint32_t Variable(uint32_t binding, bool flat = false) {
        const auto id = next++;
        Op(59, {1, id, 12});
        Op(71, {id, 33, binding});
        if (flat) {
            const char name[] = "srt_flatbuf";
            const auto count = (sizeof(name) + 3) / 4;
            words.push_back(uint32_t((count + 2) << 16) | 5);
            words.push_back(id);
            const auto at = words.size();
            words.resize(at + count);
            std::memcpy(words.data() + at, name, sizeof(name));
        }
        return id;
    }
    uint32_t Binary(uint32_t op, uint32_t a, uint32_t b) {
        const auto id = next++;
        Op(op, {1, id, a, b});
        return id;
    }
    uint32_t Load(uint32_t var, uint32_t index, uint32_t zero) {
        const auto chain = next++, id = next++;
        Op(65, {1, chain, var, zero, index});
        Op(61, {1, id, chain});
        return id;
    }
};
Module Fixture() {
    Module m;
    const auto zero = m.Constant(0), four = m.Constant(4), sixteen = m.Constant(16);
    const auto stride = m.Constant(48), tile = m.Constant(128), tail = m.Constant(308);
    const auto pitch = m.Constant(73), channel = m.Constant(104);
    const auto flat = m.Variable(4, true), list = m.Variable(1), lights = m.Variable(2);
    const auto matrices = m.Variable(3), image = m.Variable(24);
    const auto pitch_value = m.Load(flat, pitch, zero);
    const auto list_index = m.Binary(132, pitch_value, tile);
    const auto light = m.Load(list, list_index, zero);
    const auto record = m.Binary(132, light, stride);
    const auto flags = m.Load(lights, record, zero);
    const auto shadow = m.Binary(128, light, tail);
    m.Load(matrices, shadow, zero);
    const auto mask = m.Load(flat, channel, zero);
    m.Binary(199, m.Binary(194, flags, sixteen), mask);
    const auto logical_width = m.Constant(1920), logical_height = m.Constant(1080);
    const auto fx = m.next++, fy = m.next++;
    m.Op(112, {1, fx, logical_width});
    m.Op(112, {1, fy, logical_height});
    const auto tx = m.Binary(194, fx, four), ty = m.Binary(194, fy, four), coord = m.next++;
    m.Op(80, {1, coord, tx, ty});
    const auto image_value = m.next++;
    m.Op(61, {1, image_value, image});
    const auto fetch = m.next++;
    m.Op(95, {1, fetch, image_value, coord});
    return m;
}
} // namespace
int main(int argc, char** argv) {
    auto fixture = Fixture();
    const auto layout = Vulkan::OrderLightLayoutReader{fixture.words}.Read();
    assert(layout.Valid() && layout.tile == 24 && layout.indices == 1 && layout.records == 2 &&
           layout.matrices == 3 && layout.pitch_word == 73 && layout.channel_word == 104 &&
           layout.logical_width == 1920 && layout.logical_height == 1080);
    auto missing = fixture;
    // Different record stride must not be silently accepted as the recovered ABI.
    for (size_t i = 5; i < missing.words.size(); i += missing.words[i] >> 16)
        if ((missing.words[i] & 65535) == 43 && missing.words[i + 3] == 48)
            missing.words[i + 3] = 64;
    assert(!Vulkan::OrderLightLayoutReader{missing.words}.Read().Valid());
    const auto extra = fixture.Variable(25), coord = fixture.Constant(4);
    const auto shift = fixture.Binary(194, coord, coord), loaded = fixture.next++;
    fixture.Op(61, {1, loaded, extra});
    const auto fetch = fixture.next++;
    fixture.Op(95, {1, fetch, loaded, shift});
    assert(!Vulkan::OrderLightLayoutReader{fixture.words}.Read().Valid());
    if (argc > 1) {
        std::ifstream file(argv[1], std::ios::binary);
        std::vector<char> data{std::istreambuf_iterator<char>{file}, {}};
        assert(!data.empty() && data.size() % 4 == 0);
        std::vector<uint32_t> words(data.size() / 4);
        std::memcpy(words.data(), data.data(), data.size());
        const auto actual = Vulkan::OrderLightLayoutReader{words}.Read();
        std::printf("Actual light layout: valid=%u tile=%u indices=%u records=%u "
                    "matrices=%u pitch=%u channels=%u logical=%ux%u\n",
                    actual.Valid(), actual.tile, actual.indices, actual.records, actual.matrices,
                    actual.pitch_word, actual.channel_word, actual.logical_width,
                    actual.logical_height);
        assert(actual.Valid());
    }
    std::puts("Light layout: descriptor recovery, record-stride rejection, "
              "ambiguity rejection");
}
