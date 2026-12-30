#include "bridge.h"
#include <cstdio>
#include <cstring>
#include <array>
#include <string>
#include <vector>

int main() {
    if (ShadowCreate(0, 0)) return 1;
    auto handle = ShadowCreate(sizeof(ShadowFrame), sizeof(ShadowPlan));
    if (!handle) return 2;
    ShadowFrame f{3840, 1600};
    f.view[0] = f.view[5] = f.view[10] = f.view[15] = 1;
    f.projection[0] = 1;
    f.projection[5] = 2.4f;
    f.projection[10] = -0.0001f;
    f.projection[11] = 1;
    f.projection[14] = 0.1f;
    f.sun[1] = 1;
    // Startup creates pipelines on a different provider instance. Pipeline IDs must
    // refer to the same shader and entry point on a later, differently sized scene.
    std::array<std::vector<unsigned char>, 32> code;
    std::array<std::string, 32> entries;
    ShadowPlan p{};
    for (f.index = 0; f.index < 2; ++f.index) {
        int err = ShadowSchedule(handle, &f, &p);
        std::printf("schedule=%d passes=%u sets=%u,%u sampler=%u constants=%u\n",
                    err, p.count, p.sampler_set, p.resource_set, p.sampler_base, p.constant_binding);
        if (err) return err;
        bool output = false, input = false;
        for (unsigned i = 0; i < p.count; ++i) {
            const auto& q = p.passes[i];
            uint32_t magic{};
            std::memcpy(&magic, q.spirv, sizeof(magic));
            if (magic != 0x07230203 || !q.x || !q.y) return 20;
            std::printf(" %s %ux%u entry=%s id=%u cb=%u", q.name, q.x, q.y, q.entry, q.pipeline, q.constant_bytes);
            for (unsigned j = 0; j < q.count; ++j) {
                auto r = q.images[j];
                output |= r.slot == Visibility && r.writable;
                input |= r.slot == Penumbra && !r.writable;
                std::printf(" b%u:%u.%u/%u@%u", r.binding, unsigned(r.slot), r.index, r.format, r.divisor);
            }
            std::puts("");
        }
        if (!input || !output || (f.index && p.count != 4)) return 21;
        for (unsigned i = 0; i < p.count; ++i) {
            const auto& q = p.passes[i];
            if (q.pipeline >= code.size() || !q.entry) return 31;
            auto& binary = code[q.pipeline];
            const auto* start = static_cast<const unsigned char*>(q.spirv);
            if (binary.empty()) {
                binary.assign(start, start + q.bytes);
                entries[q.pipeline] = q.entry;
            } else if (binary.size() != q.bytes || std::memcmp(binary.data(), start, q.bytes) ||
                       entries[q.pipeline] != q.entry) return 32;
        }
    }
    for (const unsigned width : {3840u, 1920u}) {
        auto live = ShadowCreate(sizeof(ShadowFrame), sizeof(ShadowPlan));
        if (!live) return 33;
        ShadowFrame test = f;
        test.width = width;
        test.height = width == 3840 ? 1600 : 1080;
        test.projection[5] = float(test.width) / test.height;
        for (test.index = 66; test.index <= 67; ++test.index) {
            if (ShadowSchedule(live, &test, &p) || !p.count) return 34;
            for (unsigned i = 0; i < p.count; ++i) {
                const auto& q = p.passes[i];
                if (q.pipeline >= code.size() || !q.entry || !q.spirv || !q.bytes ||
                    code[q.pipeline].size() != q.bytes || entries[q.pipeline] != q.entry ||
                    std::memcmp(code[q.pipeline].data(), q.spirv, q.bytes)) return 35;
            }
        }
        ShadowDestroy(live);
    }
    std::puts("SIGMA pipeline identity PASS across instances, resolutions and nonzero start");
    ShadowDestroy(handle);
    if (OcclusionCreate(sizeof(ShadowFrame), sizeof(ShadowPlan))) return 22;
    handle = OcclusionCreate(sizeof(OcclusionFrame), sizeof(ShadowPlan));
    if (!handle) return 23;
    OcclusionFrame ao{};
    ao.current = f;
    ao.radius = 0.6f;
    if (OcclusionSchedule(handle, &ao, &p) != 9) return 27;
    ao.max_blur_pixels = 6.f;
    if (OcclusionSchedule(handle, &ao, &p) != 10) return 28;
    ao.history_frames = 6;
    for (unsigned i = 0; i < 3; ++i) {
        ao.current.index = i;
        ao.reset = i != 1;
        std::memcpy(ao.previous_projection, f.projection, sizeof(f.projection));
        std::memcpy(ao.previous_view, ao.current.view, sizeof(f.view));
        ao.current.view[12] += 0.01f;
        ao.previous_jitter[0] = ao.jitter[0];
        ao.jitter[0] = i == 1 ? 0.25f : -0.25f;
        int err = OcclusionSchedule(handle, &ao, &p);
        std::printf("REBLUR frame=%u reset=%u status=%d count=%u\n", i, ao.reset, err, p.count);
        if (err) return err;
        bool mv = false, hit = false, write = false, history = false;
        for (unsigned k = 0; k < p.count; ++k) {
            const auto& q = p.passes[k];
            uint32_t magic{};
            std::memcpy(&magic, q.spirv, sizeof(magic));
            if (magic != 0x07230203 || !q.x || !q.y || q.pipeline >= 32) return 24;
            std::printf("%s id=%u images=%u\n", q.name, q.pipeline, q.count);
            for (unsigned j = 0; j < q.count; ++j) {
                const auto& r = q.images[j];
                mv |= r.slot == Motion && !r.writable;
                hit |= r.slot == HitDistance && !r.writable;
                write |= r.slot == Occlusion && r.writable;
                history |= r.slot == History && r.writable;
                if (r.writable ? r.binding < 3 || r.binding > 6 : r.binding < 20 || r.binding > 31)
                    return 25;
            }
        }
        if (!mv || !hit || !write || !history) return 26;
    }
    ShadowDestroy(handle);
    return 0;
}
