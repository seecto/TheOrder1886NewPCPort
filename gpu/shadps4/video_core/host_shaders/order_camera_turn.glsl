// SPDX-License-Identifier: GPL-2.0-or-later
// The game limits the length of its velocity to `limit` pixels a frame (16 at its render sizes),
// so a turning camera moves the picture far more than it says. Where the value is at that limit,
// the camera's turn gives the motion: exact for a pure turn, at any depth. Elsewhere the game's
// value stands. Shared by order_fg_motion.comp (frame generation) and order_resolve_prep.comp
// (the upscaler). Motion is in pixels, previous position minus current.
vec2 RepairClippedMotion(vec2 motion, ivec2 p, uvec2 size, vec4 to_previous[3], vec2 ndc_to_view,
                         float limit) {
    if (limit <= 0.0 || dot(motion, motion) < limit * limit) {
        return motion;
    }
    const vec2 ndc = (vec2(p) + 0.5) / vec2(size) * vec2(2.0, -2.0) + vec2(-1.0, 1.0);
    const vec3 ray = vec3(ndc * ndc_to_view, 1.0);
    const vec3 previous = vec3(dot(to_previous[0].xyz, ray), dot(to_previous[1].xyz, ray),
                               dot(to_previous[2].xyz, ray));
    if (previous.z <= 0.0) {
        return motion;
    }
    const vec2 camera =
        (previous.xy / previous.z / ndc_to_view - ndc) * vec2(0.5, -0.5) * vec2(size);
    // Only a longer motion the same way: what the target clipped.
    return dot(camera, motion) > 0.0 && dot(camera, camera) > dot(motion, motion) ? camera : motion;
}
