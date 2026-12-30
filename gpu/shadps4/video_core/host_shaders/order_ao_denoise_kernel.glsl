// SPDX-License-Identifier: GPL-2.0-or-later
// Shared by the texture and tile access paths, and compiled by the CPU test.
// Keep the original 5x5 sample order, clamp, weights and fallback.
float ORDER_DENOISE_FUNCTION(ivec2 p) {
    const float z = ORDER_DENOISE_DEPTH(p);
    const vec3 normal = ORDER_DENOISE_NORMAL(p);
    const vec3 position = ViewPosition(vec2(p) + 0.5f, z);
    const ivec2 last = ivec2(size) - 1;
    float sum = 0.0f, weight = 0.0f;
    for (int y = -2; y <= 2; ++y) {
        for (int x = -2; x <= 2; ++x) {
            const ivec2 q = clamp(p + ivec2(x, y) * int(mip), ivec2(0), last);
            const vec3 other = ViewPosition(vec2(q) + 0.5f, ORDER_DENOISE_DEPTH(q));
            const float plane = abs(dot(other - position, normal)) / (0.004f * z + 0.002f);
            const float facing = max(dot(ORDER_DENOISE_NORMAL(q), normal), 0.0f);
            const float w = exp(-plane) * pow(facing, power);
            sum += ORDER_DENOISE_AO(q) * w;
            weight += w;
        }
    }
    return weight > 1e-4f ? sum / weight : ORDER_DENOISE_AO(p);
}
