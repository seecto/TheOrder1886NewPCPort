// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Frame generation's frame count (order_fg_limit.h) against a fake provider that reports 3 and
// fails above 1, as an MFG Unlocker that did not take would: it ends at 2x and does not give up.
// With the provider's own maximum one failure is retried at the same count.
#include <cassert>
#include <cstdio>
#include "order_fg_limit.h"

namespace {

struct FakeProvider {
    int reports = 3, fails_above = 1, creates = 0, dispatches = 0;
    bool unlocker = false;
    int fails_once_at = 0; ///< this dispatch fails whatever its count
    int Create() {
        ++creates;
        return reports;
    }
    bool Dispatch(uint32_t count) {
        return ++dispatches != fails_once_at && count <= uint32_t(fails_above);
    }
};

struct Run {
    uint32_t count = 0;
    int failures = 0;
};

// One presented frame after another, as OrderFrameGen::Prepare and Record use the limit.
Run Frames(OrderFgLimit& limit, FakeProvider& provider, int chosen, int frames) {
    Run run;
    bool context = false, broken = false, restart = false;
    for (int frame = 0; frame < frames && run.failures < 3; ++frame) {
        if (context && (broken || restart)) {
            context = false;
        }
        restart = false;
        if (broken) {
            broken = false;
            if (++run.failures >= 3) {
                break;
            }
        }
        if (!context) {
            limit.Offered(provider.Create(), provider.unlocker);
            context = true;
        }
        run.count = limit.Wanted(chosen);
        bool all = true;
        for (uint32_t i = 0; i < run.count; ++i) {
            if (!provider.Dispatch(run.count)) {
                all = false;
                if (limit.StepDown(run.count)) {
                    restart = true;
                } else {
                    broken = true;
                }
                break;
            }
        }
        if (all) {
            limit.Dispatched();
        }
    }
    return run;
}

} // namespace

int main() {
    // 4x and 3x asked for of an unlocker: one failed frame, then 2x for good.
    for (const int chosen : {2, 3}) {
        OrderFgLimit limit;
        FakeProvider provider;
        provider.unlocker = true;
        const Run run = Frames(limit, provider, chosen, 10);
        assert(run.count == 1 && run.failures == 0 && limit.stepped_down);
        assert(provider.creates == 2 && provider.dispatches == 1 + 9);
    }
    // The provider's own maximum: the same count once more, 2x only when that fails too.
    {
        OrderFgLimit limit;
        FakeProvider provider;
        const Run run = Frames(limit, provider, 3, 10);
        assert(run.count == 1 && run.failures == 1 && limit.stepped_down);
        assert(provider.creates == 3 && provider.dispatches == 2 + 8);
    }
    // One failure in the middle of good frames, twice apart: 4x is kept.
    {
        OrderFgLimit limit;
        FakeProvider provider;
        provider.fails_above = 3;
        provider.fails_once_at = 5;
        Run run = Frames(limit, provider, 3, 10);
        assert(run.count == 3 && !limit.stepped_down && run.failures == 1 && provider.creates == 2);
        provider.fails_once_at = provider.dispatches + 5;
        run = Frames(limit, provider, 3, 10);
        assert(run.count == 3 && !limit.stepped_down && !limit.failed_once);
    }
    // A provider that takes what it reports is left alone.
    {
        OrderFgLimit limit;
        FakeProvider provider;
        provider.fails_above = 3;
        const Run run = Frames(limit, provider, 3, 10);
        assert(run.count == 3 && !limit.stepped_down && provider.creates == 1);
    }
    // One that fails at 2x too still gives up after three failures of its own.
    {
        OrderFgLimit limit;
        FakeProvider provider;
        provider.fails_above = 0;
        const Run run = Frames(limit, provider, 3, 10);
        assert(run.failures == 3 && provider.creates == 4);
    }
    OrderFgLimit limit;
    limit.Offered(-1);
    assert(limit.most == 1 && limit.Wanted(3) == 1);
    limit.Offered(5);
    assert(limit.Wanted(5) == 3 && limit.Wanted(0) == 1 && limit.Wanted(2) == 2);
    assert(!limit.StepDown(1) && !limit.stepped_down);
    std::puts("fg limit: passed");
    return 0;
}
