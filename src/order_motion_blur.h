/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The Order's lens-to-post constants copy. Only the loader's private memory image
 * is changed, before execution. Never scale the lens itself (it can be reused). */
#ifndef ORDER_MOTION_BLUR_H
#define ORDER_MOTION_BLUR_H

#include <stdint.h>
#include <string.h>

enum { ORDER_BLUR_COPY = 0x81e230 };

static inline int order_blur_scale(const char *mode, float *scale) {
    if (!strcmp(mode, "low")) *scale = 0.25f;
    else if (!strcmp(mode, "medium")) *scale = 0.5f;
    else if (!strcmp(mode, "auto")) *scale = 1.0f;
    else return 0;
    return 1;
}

/* scale_offset addresses a separate aligned float after the loaded image.
 * Byte guards include both fields and the original enabled lens sanitizer. */
static inline int order_scale_blur(unsigned char *data, size_t size, size_t scale_offset) {
    static const unsigned char sanitizer[] = {0xc5,0xfa,0x10,0x86,0x4c,0x01,0x00,0x00};
    static const unsigned char original[] = {
        0xc5,0xfa,0x10,0x86,0x4c,0x01,0x00,0x00, 0xc5,0xfa,0x11,0x83,0x80,0x03,0x00,0x00,
        0xc5,0xfa,0x10,0x86,0x50,0x01,0x00,0x00, 0xc5,0xfa,0x11,0x83,0x84,0x03,0x00,0x00,
    };
    if (size < 0x835086 + sizeof sanitizer || scale_offset < size || scale_offset % 4 ||
        scale_offset - (ORDER_BLUR_COPY + 16) > INT32_MAX ||
        memcmp(data + 0x835086, sanitizer, sizeof sanitizer) ||
        memcmp(data + ORDER_BLUR_COPY, original, sizeof original)) return 0;

    /* VMULSS copies lanes 1..3 from its first source. Lane 1 is the adjacent
     * parameter, copied bit for bit. Restore xmm0 as in the two scalar copies. */
    unsigned char replacement[] = {
        0xc5,0xfa,0x7e,0x86,0x4c,0x01,0x00,0x00, /* vmovq  xmm0, [rsi+0x14c] */
        0xc5,0xfa,0x59,0x05,0x00,0x00,0x00,0x00, /* vmulss xmm0, xmm0, [rip+scale] */
        0xc5,0xf9,0xd6,0x83,0x80,0x03,0x00,0x00, /* vmovq  [rbx+0x380], xmm0 */
        0xc5,0xfa,0x10,0x86,0x50,0x01,0x00,0x00, /* vmovss xmm0, [rsi+0x150] */
    };
    const int32_t disp = (int32_t)(scale_offset - (ORDER_BLUR_COPY + 16));
    memcpy(replacement + 12, &disp, sizeof disp);
    memcpy(data + ORDER_BLUR_COPY, replacement, sizeof replacement);
    return 1;
}
#endif
