// SPDX-License-Identifier: GPL-2.0-or-later
// The live switch of ray-traced ambient occlusion (order_rt_switch.h).

#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "video_core/renderer_vulkan/order_rt_switch.h"

using namespace Vulkan::OrderRtSwitch;

int main() {
    // Unset or empty: ambient occlusion starts on.
    for (const char* ambient : {static_cast<const char*>(nullptr), "", "1"}) {
        State state{"1", ambient};
        const Frame frame = state.Resolve(true);
        assert(state.Live() && frame.ambient && frame.scene_occlusion);
    }
    // Switched off it leaves the game's own: nothing is added. A second press puts it back.
    {
        State state{"1", "1"};
        assert(state.Toggle());
        Frame frame = state.Resolve(true);
        assert(!frame.ambient && !frame.scene_occlusion);
        assert(state.Toggle());
        frame = state.Resolve(true);
        assert(frame.ambient && frame.scene_occlusion);
        // The port's occlusion stays off where it was never asked for.
        assert(!state.Resolve(false).scene_occlusion);
    }
    // It can start off and then be switched on.
    {
        State state{"1", "0"};
        assert(!state.Resolve(true).ambient);
        assert(state.Toggle() && state.Resolve(true).ambient);
    }
    // Without live switching the key does nothing and ORDER1886_RT_AO=0 keeps the
    // screen-space occlusion, as before.
    for (const char* live : {static_cast<const char*>(nullptr), "0"}) {
        State state{live, "0"};
        assert(!state.Toggle());
        const Frame frame = state.Resolve(true);
        assert(!frame.ambient && frame.scene_occlusion);
    }
    {
        State state{"1", "0"};
        char text[96];
        const int length = state.Describe(text, sizeof(text));
        assert(length > 0 && length < static_cast<int>(sizeof(text)));
        assert(std::strcmp(text, "F8 ray-traced ambient occlusion: OFF") == 0);
    }
    std::puts("RT switch: all checks passed");
    return 0;
}
