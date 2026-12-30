/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <stdint.h>

/* The Windows runtime links the C front end and ps4gpu in one executable. The
 * standalone decoder and pad tests have no swap thread or counters to update. */
typedef enum { STALL_PAD, STALL_VIDEO, STALL_AUDIO, STALL_AUDIO_PACE, STALL_PAD_WORKER } StallSource;
#ifdef __cplusplus
extern "C" {
#endif
uint64_t order_stall_clock(void);
void order_pad_delay(const char *what, uint64_t start, uint64_t elapsed);
void order_stall_complete(StallSource source, uint64_t start);
#ifdef __cplusplus
}
#endif
#if defined(ORDER1886_STALL_TIMERS) && !defined(__cplusplus)
typedef struct { const char *what; uint64_t start; } PadTimer;
static inline void order_pad_end(PadTimer *timer) {
    const uint64_t elapsed=order_stall_clock()-timer->start;
    if (elapsed>20000000) order_pad_delay(timer->what,timer->start,elapsed);
}
#define ORDER_PAD_TIME(label) \
    PadTimer order_pad_scope __attribute__((cleanup(order_pad_end))) = {label, order_stall_clock()}
typedef struct { StallSource source; uint64_t start; } StallScope;
static inline void order_stall_end(StallScope *timer) {
    order_stall_complete(timer->source, timer->start);
}
#define ORDER_STALL_TIME(kind) \
    StallScope order_stall_scope __attribute__((cleanup(order_stall_end))) = {kind, order_stall_clock()}
#else
#define ORDER_PAD_TIME(label) ((void)0)
#define ORDER_STALL_TIME(kind) ((void)0)
#endif
