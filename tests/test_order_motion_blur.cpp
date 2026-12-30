// SPDX-License-Identifier: GPL-2.0-or-later
// Standalone x86-64 fixture. No game bytes are loaded or executed.
// clang++ -std=c++23 -mavx tests/test_order_motion_blur.cpp -o out/blur-test
#include "../src/order_motion_blur.h"
#include "../gpu/shim/ps4_settings.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <vector>

extern "C" {
alignas(16) float test_scale = 1.0f;
extern const unsigned char test_copy[];
__attribute__((sysv_abi)) float test_lens(float* constants, const float* lens);
}

// Assemble an independent reference and compare the loader's encoding to it,
// including the RIP target. Only this test routine runs on synthetic inputs.
asm(R"(
    .text
    .globl test_lens
test_lens:
    push %rbx
    mov %rdi, %rbx
    .globl test_copy
test_copy:
    vmovq 0x14c(%rsi), %xmm0
    vmulss test_scale(%rip), %xmm0, %xmm0
    vmovq %xmm0, 0x380(%rbx)
    vmovss 0x150(%rsi), %xmm0
    pop %rbx
    ret
)");

int main() {
    const unsigned char original[] = {
        0xc5,0xfa,0x10,0x86,0x4c,0x01,0x00,0x00, 0xc5,0xfa,0x11,0x83,0x80,0x03,0x00,0x00,
        0xc5,0xfa,0x10,0x86,0x50,0x01,0x00,0x00, 0xc5,0xfa,0x11,0x83,0x84,0x03,0x00,0x00,
    };
    constexpr size_t size = 0x840000;
    std::vector<unsigned char> data(size);
    auto* site = data.data() + ORDER_BLUR_COPY;
    memcpy(site, original, sizeof original);
    assert(!order_scale_blur(data.data(), size, size)); // sanitizer not present
    memcpy(data.data() + 0x835086, original, 8);
    auto before = data;
    assert(!order_scale_blur(data.data(), 0x835086, size));
    assert(!order_scale_blur(data.data(), size, size - 4));
    assert(!order_scale_blur(data.data(), size, size + 1));
    assert(!order_scale_blur(data.data(), size, size + (1ull << 32)));
    for (size_t i = 0; i < sizeof original; ++i) {
        site[i] ^= 1;
        assert(!order_scale_blur(data.data(), size, size));
        site[i] ^= 1;
        assert(data == before);
    }
    assert(order_scale_blur(data.data(), size, size));
    assert(!order_scale_blur(data.data(), size, size));
    assert(!memcmp(site, test_copy, 12) && !memcmp(site + 16, test_copy + 16, 16));
    int32_t relative, reference;
    memcpy(&relative, site + 12, 4);
    memcpy(&reference, test_copy + 12, 4);
    assert(ORDER_BLUR_COPY + 16 + relative == size);
    assert(uintptr_t(test_copy) + 16 + reference == uintptr_t(&test_scale));
    memcpy(site, original, sizeof original);
    assert(data == before);

    std::array<float, 128> lens{};
    std::array<float, 256> constants{};
    lens[0x150 / 4] = 17.25f;
    auto check = [&](float factor) {
        assert(test_scale == factor);
        for (float amount : {0.f, 0.125f, 0.5f, 1.f, 1.75f}) {
            lens[0x14c / 4] = amount;
            const auto source = lens;
            auto expected = constants;
            expected[0x380 / 4] = amount * factor;
            expected[0x384 / 4] = 17.25f;
            assert(test_lens(constants.data(), lens.data()) == 17.25f);
            assert(constants == expected && lens == source);
        }
    };
    assert(!order_blur_scale("bogus", &test_scale));
    assert(order_blur_scale("low", &test_scale));
    Ps4Settings::UpdateAutoBlur(1, true); // manual modes have no Auto pointer
    check(0.25f);
    assert(order_blur_scale("medium", &test_scale));
    Ps4Settings::UpdateAutoBlur(0, false);
    check(0.5f);
    assert(order_blur_scale("auto", &test_scale));
    Ps4Settings::auto_blur_scale = &test_scale;
    check(1.f);
    // Requested but never presented: the authored amount stays.
    for (unsigned i = 0; i < 3 * Ps4Settings::AutoBlurGrace; ++i) {
        Ps4Settings::UpdateAutoBlur(0, true);
        check(1.f);
    }
    // 1/multiplier at 2x, 3x and 4x.
    for (unsigned generated : {1u, 2u, 3u, 1u}) {
        Ps4Settings::UpdateAutoBlur(generated, true);
        check(1.0f / float(generated + 1));
    }
    // Frames without generation are held below the grace count, and a generated one restarts it.
    Ps4Settings::UpdateAutoBlur(3, true);
    for (int round = 0; round < 2; ++round) {
        for (unsigned i = 1; i < Ps4Settings::AutoBlurGrace; ++i) {
            Ps4Settings::UpdateAutoBlur(0, true);
            check(0.25f);
        }
        Ps4Settings::UpdateAutoBlur(3, true);
        check(0.25f);
    }
    for (unsigned i = 1; i < Ps4Settings::AutoBlurGrace; ++i) {
        Ps4Settings::UpdateAutoBlur(0, true);
    }
    check(0.25f);
    Ps4Settings::UpdateAutoBlur(0, true);
    check(1.f);
    // Off or given up: at once.
    Ps4Settings::UpdateAutoBlur(1, true);
    check(0.5f);
    Ps4Settings::UpdateAutoBlur(0, false);
    check(1.f);
    puts("PASS blur copy, signature guards, manual levels and Auto presentation feedback");
}
