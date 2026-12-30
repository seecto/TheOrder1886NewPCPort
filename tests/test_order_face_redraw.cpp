// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/order_face_redraw.h"
#include "video_core/renderer_vulkan/order_vertex_model.h"
#include "video_core/renderer_vulkan/vk_order_scene.h"
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <vector>
int main(int argc, char** argv) {
    if (argc == 2) {
        // Read a recorded module as data, never execute it or create a device.
        const auto bytes = std::filesystem::file_size(argv[1]);
        assert(bytes >= 20 && bytes <= 64 * 1024 * 1024 && bytes % 4 == 0);
        std::vector<u32> code(bytes / 4);
        std::ifstream input(argv[1], std::ios::binary);
        input.read(reinterpret_cast<char*>(code.data()), bytes);
        assert(input && code[0] == 0x07230203);
        const auto model = Vulkan::ReadOrderVertexModel(code);
        // Test registration/query with RT and census absent: ordinary rendering
        // needs this structural classification too, not only ray tracing.
        Vulkan::LearnOrderShader(0x1886, code, 0xface01);
        const bool skinned = model.kind == Vulkan::OrderVertexModel::Kind::Skinned;
        const bool registered = skinned && Vulkan::FaceRedraw::NeedsVertexModels();
        assert(Vulkan::IsOrderSkinnedVertexShader(0xface01) == registered);
        assert(!Vulkan::IsOrderSkinnedVertexShader(0xface02));
        // Same native program, another structural module with no position output.
        // Do not inherit the first module's classification after specialization.
        const std::vector<u32> unknown{0x07230203,      0x00010000, 0, 2,          0,
                                       (5U << 16) | 15, 0,          1, 0x6e69616d, 0};
        Vulkan::LearnOrderShader(0x1886, unknown, 0xface02);
        assert(!Vulkan::IsOrderSkinnedVertexShader(0xface02));
        assert(Vulkan::IsOrderSkinnedVertexShader(0xface01) == registered);
        std::printf("Vertex model kind=%u skinned=%u registered=%u positions=%u matrices=%u "
                    "weights=%u,%u bones=%u,%u\n",
                    unsigned(model.kind), unsigned(skinned), unsigned(registered), model.positions,
                    model.matrices, model.weights[0], model.weights[1], model.bones[0],
                    model.bones[1]);
        return 0;
    }
    using namespace Vulkan::FaceRedraw;
    assert(Parse(nullptr) == Mode::Skinned);
    assert(Parse("0") == Mode::Off && Parse("1") == Mode::Skinned && Parse("2") == Mode::Broad);
    assert(Parse("1.0") == Mode::Off && Parse("garbage") == Mode::Off);
    for (bool skinned : {false, true}) {
        assert(Factor(Mode::Off, skinned, true) == 0.f);
        assert(Factor(Mode::Skinned, skinned, true) == (skinned ? -1.f : 0.f));
        assert(Factor(Mode::Skinned, skinned, false) == 0.f);
        assert(Factor(Mode::Broad, skinned, true) == -1.f);
        assert(Factor(Mode::Broad, skinned, false) == 0.f);
    }
    std::puts("Face redraw: structural skinned selection, non-skinned exclusion, off/default/broad "
              "and depth direction");
}
