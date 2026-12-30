#pragma once
#include <stdint.h>

// Private, x64, caller-owned command plan. Pointers remain valid until the
// next plan for this instance. No SDK types or allocators cross this boundary.
struct ShadowFrame {
    uint32_t width, height, index;
    float projection[16], view[16], sun[3];
};
enum ShadowSlot : uint32_t { Depth, Normal, Penumbra, Visibility, Scratch, History, Motion, HitDistance, Occlusion };
struct OcclusionFrame {
    ShadowFrame current;
    float previous_projection[16], previous_view[16];
    float jitter[2], previous_jitter[2];
    float radius;
    uint32_t reset;
    float max_blur_pixels;
    uint32_t history_frames;
};
struct ShadowImage {
    ShadowSlot slot;
    uint32_t index, binding, writable, format, divisor;
};
struct ShadowPass {
    const void* spirv;
    const char* entry;
    const char* name;
    uint32_t bytes, pipeline, x, y, count, constant_bytes;
    ShadowImage images[16];
    alignas(16) uint8_t constants[2048];
};
struct ShadowPlan {
    uint32_t count, sampler_set, resource_set, sampler_base, constant_binding;
    ShadowPass passes[32];
};
#ifdef order_sigma_EXPORTS
#define SHADOW_API extern "C" __declspec(dllexport)
#else
#define SHADOW_API extern "C"
#endif
SHADOW_API void* ShadowCreate(uint32_t frame_size, uint32_t plan_size);
SHADOW_API void* OcclusionCreate(uint32_t frame_size, uint32_t plan_size);
SHADOW_API int OcclusionSchedule(void*, const OcclusionFrame*, ShadowPlan*);
SHADOW_API void ShadowDestroy(void*);
SHADOW_API int ShadowSchedule(void*, const ShadowFrame*, ShadowPlan*);
