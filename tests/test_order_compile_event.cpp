// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/order_compile_diagnostics.h"
#include "video_core/renderer_vulkan/order_shader_input.h"
#include <cassert>
#include <cstring>

int main(int argc, char** argv) {
#ifdef _WIN32
    char digest[65]{};
    const std::string_view abc{"abc"};
    assert(Vulkan::CompileDiagnostics::InputDigest(std::as_bytes(std::span{abc}), digest));
    assert(std::strcmp(digest, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
    assert(!Vulkan::CompileDiagnostics::InputDigest({}, digest));
#endif
    const bool enabled = argc == 1 || std::strcmp(argv[1], "off") != 0;
#ifdef _WIN32
    _putenv_s("ORDER1886_COMPILE_LOG", enabled ? "1" : "0");
#else
    setenv("ORDER1886_COMPILE_LOG", enabled ? "1" : "0", 1);
#endif
    assert(Vulkan::CompileDiagnostics::Enabled() == enabled);
    if (argc > 1 && std::strcmp(argv[1], "residual") == 0) {
        auto& keys = Vulkan::CompileDiagnostics::live_keys;
        keys.Start();
        keys.Publish('g', 12);
        keys.Publish('g', 12);
        keys.Publish('c', 12);
        assert(keys.Size() == 2);
        keys.Start();
        assert(keys.Size() == 0);
        return 0;
    }
    Vulkan::CompileDiagnostics::BackgroundScope phase{
        argc > 1 && std::strcmp(argv[1], "background") == 0};
    Vulkan::CompileDiagnostics::Event event{"shader", "fs", 0x123, "fixture"};
    event.Translated();
    Vulkan::CompileDiagnostics::DriverTimer driver;
}
