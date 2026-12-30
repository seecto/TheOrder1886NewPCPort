#include <atomic>
#include <cassert>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include "ps4_frame_trace.h"

namespace {
struct Blocked {
    std::mutex mutex;
    std::condition_variable wake;
    bool entered{}, release{}, fail{}, closed{};
    std::vector<unsigned> output;
};
struct TestSink {
    Blocked& gate;
    bool Write(std::span<const unsigned> batch) {
        std::unique_lock lock(gate.mutex);
        gate.entered = true;
        gate.wake.notify_all();
        if (!gate.wake.wait_for(lock, std::chrono::seconds(2), [&] { return gate.release; }))
            return false;
        for (auto value : batch) gate.output.push_back(value);
        return !gate.fail;
    }
    bool Close() noexcept { gate.closed = true; return true; }
};

// A producer can retain the process recorder across a guest-side shutdown.
void TestLateProducerAndStuckWriter() {
    struct Gate {
        std::atomic<bool> entered{}, release{}, closed{}, resume{};
    };
    struct Sink {
        std::shared_ptr<Gate> gate;
        bool Write(std::span<const unsigned>) {
            gate->entered.store(true);
            gate->release.wait(false);
            return true;
        }
        bool Close() noexcept { gate->closed.store(true); return true; }
    };
    auto gate = std::make_shared<Gate>();
    Ps4PerfStats::TraceQueue<unsigned, 8, 1> queue;
    queue.Start(Sink{gate});
    auto late = std::thread([&queue, gate] {
        queue.Record(1);
        gate->resume.wait(false);
        queue.Record(2); // shutdown won, discard the late callback safely
    });
    auto wait = [](const std::atomic<bool>& flag) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!flag.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        assert(flag.load());
    };
    wait(gate->entered);
    assert(!queue.Shutdown(std::chrono::milliseconds(10)) && queue.TimedOut());
    gate->resume.store(true);
    gate->resume.notify_one();
    late.join();
    gate->release.store(true);
    gate->release.notify_one();
    wait(gate->closed);
    assert(!queue.Shutdown() && queue.TimedOut());
}

void TestQueue(bool overflow, bool fail) {
    Blocked gate;
    gate.fail = fail;
    Ps4PerfStats::TraceQueue<unsigned, 8, 2> queue;
    queue.Start(TestSink{gate});
    queue.Record(0);
    queue.Record(1);
    {
        std::unique_lock lock(gate.mutex);
        assert(gate.wake.wait_for(lock, std::chrono::seconds(2), [&] { return gate.entered; }));
    }
    // An I/O-bound writer cannot hold the recording lock. Fill the entire queue
    // while the sink is waiting for the producer to proceed.
    for (unsigned i = 2; i < 10; ++i) queue.Record(i);
    if (overflow) queue.Record(10);
    {
        std::lock_guard lock(gate.mutex);
        gate.release = true;
        gate.wake.notify_all();
    }
    assert(queue.Shutdown() == !(overflow || fail));
    assert(queue.Shutdown() == !(overflow || fail));
    queue.Record(11);
    assert(gate.closed);
    assert(gate.output.size() == (fail ? 2u : 10u));
    for (unsigned i = 0; i < gate.output.size(); ++i) assert(gate.output[i] == i);
}
} // namespace


int main(int argc, char** argv) {
    assert(argc == 2);
    {
        Ps4PerfStats::RecordingGate gate;
        std::atomic<bool> entered{}, resume{};
        int frames = 0, stalls = 0;
        std::thread flip([&] {
            gate.Run([&] {
                ++stalls;
                entered.store(true);
                entered.notify_one();
                resume.wait(false);
                ++frames;
            });
        });
        entered.wait(false);
        assert(!gate.Close(std::chrono::milliseconds(1)));
        gate.Run([] { assert(false); });
        resume.store(true);
        resume.notify_one();
        assert(gate.Close());
        assert(frames == 1 && stalls == 1);
        flip.join();
    }
    TestLateProducerAndStuckWriter();
    TestQueue(false, false);
    TestQueue(true, false);
    TestQueue(false, true);
    {
        Ps4PerfStats::FrameTrace disabled(nullptr);
        assert(!disabled.Enabled() && !disabled.Requested() && disabled.Shutdown());
        disabled.Record("guest_flip", 10, 1, 4096, false);
    }
    {
        Ps4PerfStats::FrameTrace writer(argv[1]);
        assert(writer.Enabled());
        writer.Record("host_present", 10, 0, 0, true);
        writer.Record("guest_flip", 20, 99, 4096, false);
        Ps4PerfStats::FrameTrace existing(argv[1]);
        assert(!existing.Enabled() && existing.Requested() && !existing.Shutdown());
        assert(writer.Shutdown()); // consumed and closed before the normal _Exit path
    }
    std::ifstream input(argv[1]);
    std::ostringstream content;
    content << input.rdbuf();
    assert(content.str() == "event,timestamp_ns,render_serial,buffer_address,loading\n"
                            "host_present,10,0,0,1\nguest_flip,20,99,4096,0\n");
    return 0;
}
