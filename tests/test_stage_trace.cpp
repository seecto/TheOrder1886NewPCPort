// SPDX-License-Identifier: GPL-2.0-or-later
#include "ps4_stage_trace.h"
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

static void Check(bool condition, const char* message) {
    if (!condition) { std::fprintf(stderr, "FAIL: %s\n", message); std::exit(1); }
}
static std::string Read(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}
static size_t Rows(const std::string& text, std::set<uint32_t>* tids = nullptr) {
    std::istringstream stream(text); std::string line; uint64_t ordinal = 0;
    while (std::getline(stream, line)) {
        if (line.empty() || line[0] < '0' || line[0] > '9') continue;
        std::istringstream fields(line); std::string field;
        std::getline(fields, field, ','); Check(std::stoull(field) == ++ordinal, "ordered unique ordinals");
        std::getline(fields, field, ','); Check(std::stoull(field) != 0, "timestamp recorded");
        std::getline(fields, field, ','); Check(std::stoul(field) != 0, "thread identity recorded");
        if (tids) tids->insert(uint32_t(std::stoul(field)));
    }
    return size_t(ordinal);
}

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "--exit-after-flush") {
#ifdef _WIN32
        _putenv_s("ORDER1886_STAGE_TRACE", argv[2]);
#else
        setenv("ORDER1886_STAGE_TRACE", argv[2], 1);
#endif
        Ps4StageTrace::Record(Ps4StageTrace::PrepareBegin, 1);
        Ps4StageTrace::Record(Ps4StageTrace::PrepareEnd, 1);
        Ps4StageTrace::Shutdown();
        std::_Exit(0); // caller verifies rows/footer: no static destruction can help this path.
    }
    Check(argc == 2, "unique output prefix required");
    const std::string prefix = argv[1];
    {
        Ps4StageTrace::Trace off(nullptr);
        Check(!off.Enabled(), "unset trace disabled"); off.Shutdown(); off.Shutdown();
    }
    const std::string normal = prefix + ".normal.csv";
    {
        Ps4StageTrace::Trace trace(normal.c_str(), 128);
        Check(trace.Enabled(), "exclusive output created");
        for (uint64_t i = 0; i != 32; ++i) {
            trace.Record(Ps4StageTrace::PrepareBegin, i + 1);
            trace.Record(Ps4StageTrace::PrepareEnd, i + 1);
        }
        trace.Shutdown(); Check(!trace.Enabled(), "shutdown closes admission");
        trace.Record(Ps4StageTrace::SwapBegin, 999); trace.Shutdown();
    }
    const auto normal_text = Read(normal);
    Check(Rows(normal_text) == 64, "immediate shutdown preserves entire final batch");
    Check(normal_text.find("# complete=1 attempted=64 accepted=64 written=64 dropped=0") != std::string::npos,
          "loss-free completion counters");
    {
        Ps4StageTrace::Trace collision(normal.c_str(), 16);
        Check(!collision.Enabled(), "existing trace cannot be reopened or truncated");
    }
    Check(Read(normal) == normal_text, "existing evidence unchanged byte-for-byte");
    const std::string multi = prefix + ".multi.csv";
    {
        Ps4StageTrace::Trace trace(multi.c_str(), 8192);
        std::atomic<int> ready{0}; std::vector<std::thread> workers;
        for (int worker = 0; worker != 4; ++worker) workers.emplace_back([&] {
            ready.fetch_add(1); while (ready.load() != 4) std::this_thread::yield();
            for (int i = 0; i != 500; ++i) {
                trace.Record(Ps4StageTrace::GnmWaitIdleBegin, 0, i);
                trace.Record(Ps4StageTrace::GnmWaitIdleEnd, 0, i);
            }
        });
        for (auto& worker : workers) worker.join(); trace.Shutdown();
    }
    std::set<uint32_t> tids;
    const auto multi_text = Read(multi);
    Check(Rows(multi_text, &tids) == 4000 && tids.size() == 4, "all concurrent producers attributed");
    Check(multi_text.find("# complete=1 attempted=4000 accepted=4000 written=4000 dropped=0") != std::string::npos,
          "concurrent completion counters");
    const std::string overflow = prefix + ".overflow.csv";
    {
        Ps4StageTrace::Trace trace(overflow.c_str(), 16);
        for (int i = 0; i != 32; ++i) trace.Record(Ps4StageTrace::PrepareBegin, i);
        trace.Shutdown();
    }
    const auto overflow_text = Read(overflow);
    Check(Rows(overflow_text) == 16, "bounded capacity does not overwrite");
    Check(overflow_text.find("# complete=0 attempted=32 accepted=16 written=16 dropped=16 unpublished=0") != std::string::npos,
          "capacity exhaustion is explicit and invalidates complete trace");
    const std::string race = prefix + ".race.csv";
    {
        Ps4StageTrace::Trace trace(race.c_str(), 128000);
        std::atomic<bool> ready{false}; std::thread producer([&] {
            ready.store(true);
            for (int i = 0; i != 100000; ++i) trace.Record(Ps4StageTrace::PrepareBegin, i);
        });
        while (!ready.load()) std::this_thread::yield();
        trace.Shutdown(); producer.join();
    }
    Check(Read(race).find("# complete=1") != std::string::npos, "shutdown races close admission safely");
    std::puts("stage trace lifecycle, collision, concurrency, overflow and shutdown checks passed");
}
