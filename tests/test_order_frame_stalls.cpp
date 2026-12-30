// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/order_frame_stalls.h"
#include "video_core/renderer_vulkan/order_compile_diagnostics.h"
#include <algorithm>
#include <cassert>
#include <iostream>

using namespace OrderStalls;
int main(int argc, char** argv) {
    Recorder recorder;
    Totals events;
    Row seen{};
    int emitted = 0;
    const auto receive = [&](const Row& row) {
        seen = row;
        ++emitted;
    };
    events.Complete(Shader, 77, 123);
    recorder.Flip(10, 1, false, events, receive);
    recorder.Flip(50'000'010, 2, false, events, receive);
    assert(!emitted);
    events.Complete(Pipeline, 51'000'000, 456);
    recorder.Flip(90'000'000, 2, false, events, receive);
    events.loads.fetch_add(1);
    events.Complete(Pad, 2'000'000);
    recorder.Flip(100'000'011, 3, false, events, receive);
    assert(emitted == 1 && seen.end - seen.start == 50'000'001);
    assert(seen.duplicates == 1 && !seen.blank && seen.loading_presents == 1);
    assert(seen.work[Shader].calls == 0 && seen.last_shader == 0);
    assert(seen.work[Pipeline].ns == 51'000'000 && seen.last_pipeline == 456);
    assert(seen.work[Pad].calls == 1);
    for (int i = 1; i <= 20; ++i) {
        recorder.Flip(100'000'011 + i * 60'000'000ULL, i + 4, i == 20, events, receive);
    }
    assert(emitted == 21 && seen.blank && !seen.loading_presents && !seen.last_pipeline);
    const auto header = Header(), csv = Format(seen);
    assert(std::count(header.begin(), header.end(), ',') == std::count(csv.begin(), csv.end(), ','));
    using namespace Vulkan::CompileDiagnostics;
    {
        Event shader{"shader", "fs", 77, "test"};
        shader.Translated();
        RecordDriver(152);
        Event pipeline{"pipeline", "graphics", 22, "test"};
        RecordDriver(250);
    }
    {
        AsyncScope async;
        Event background_event{"pipeline", "compute", 21, "test"};
    }
    assert(totals.values[Shader].calls == 1 && totals.shader == 77);
    assert(totals.values[Background].calls == 1 && totals.pipeline == 22);
    assert(totals.values[Driver].ns == 250 && totals.values[Pipeline].calls == 1);
    WaitStats stats;
    stats.Record(false, 500);
    stats.Record(true, 3);
    stats.Record(true, 22);
    stats.Record(true, 2);
    assert(stats.probes == 4 && stats.incomplete == 3 && stats.elapsed == 27 && stats.longest == 22);
    MeasureWait<RecipeJoin>([](bool& pending) { pending = false; });
    assert(totals.values[RecipeJoin].calls == 0);
    MeasureWait<RecipeJoin>([](bool& pending) { pending = true; });
    assert(totals.values[RecipeJoin].calls == 1 && waits[0].probes == 2 && waits[0].incomplete == 1);
    Recorder fast;
    fast.Flip(1, 1, false, totals, receive);
    MeasureWait<PendingShader>([](bool& pending) { pending = true; });
    fast.Flip(16'000'001, 2, false, totals, receive);
    fast.Flip(80'000'001, 3, false, totals, receive);
    assert(seen.work[PendingShader].calls == 0 && waits[PendingShader - RecipeJoin].incomplete == 1);
    const auto before = emitted;
    events.Complete(Driver, 1200);
    recorder.Flip(1'320'000'011, 26, false, events, receive);
    assert(emitted == before + 1 && seen.work[Driver].ns == 1200);
    recorder.Flip(1'336'000'011, 27, false, events, receive);
    assert(emitted == before + 1);
    const auto start = Now();
    for (Tick i = 1; i <= 200'000; ++i) {
        recorder.Flip(2'000'000'000 + i * 16'666'667, i, false, events, receive);
    }
    std::cerr << "quiet flip mean ns: " << (Now() - start) / 200'000 << '\n';
    if (argc == 2 && std::string_view(argv[1]) == "replay") {
        Recorder real;
        Tick now, id;
        bool blank;
        while (std::cin >> now >> id >> blank) {
            real.Flip(now, id, blank, events, [](const Row& row) {
                std::cout << row.start << ' ' << row.end << ' ' << row.serial << '\n';
            });
        }
    }
}
