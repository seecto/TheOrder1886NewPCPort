// SPDX-License-Identifier: GPL-2.0-or-later
// GLSL/C++ coordinate contract. Step1 needs12x12; step2 needs16x16.
const int OrderDenoiseGroup = 8;
const int OrderDenoiseMaxSide = 16;
int OrderDenoiseSide(int step) { return OrderDenoiseGroup + 4 * step; }
ivec2 OrderDenoiseOrigin(ivec2 group, int step) {
    return group * OrderDenoiseGroup - ivec2(2 * step);
}
ivec2 OrderDenoiseLoadPixel(ivec2 origin, int index, int side, ivec2 last) {
    return clamp(origin + ivec2(index % side,index / side),ivec2(0),last);
}
int OrderDenoiseTileIndex(ivec2 pixel, ivec2 origin) {
    const ivec2 at=pixel-origin;
    return at.y * OrderDenoiseMaxSide + at.x;
}
