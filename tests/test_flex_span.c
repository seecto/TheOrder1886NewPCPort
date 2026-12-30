// SPDX-FileCopyrightText: Copyright 2026 The Order 1886 port contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// The committed flexible span (ORDER1886_FLEX_SPAN_MB): argv[1] is the size this run expects.
// The guest may use 448 MiB of it, contiguously; freed pages come back.
#include "../src/runtime_memory.c"
#include <assert.h>

int32_t *runtime_errno(void) { abort(); }
uintptr_t runtime_lookup(const RuntimeExport *table,size_t count,const char *name) {
    (void)table; (void)count; (void)name; abort();
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const uint64_t expected = strtoull(argv[1], NULL, 10) << 20;
    assert(FLEX_SPAN == expected && expected >= FLEXIBLE_SIZE && expected <= FLEX_SPAN_MAX);
    assert(sizeof flex_bitmap * 8 * PAGE >= FLEX_SPAN_MAX);
    /* flex_free zeroes released pages through the backing view; only the flexible part of it is
     * allocated here, the direct memory below it is never touched. */
    unsigned char *flexible = calloc(1, FLEX_SPAN);
    assert(flexible);
    backing_base = (unsigned char *)((uintptr_t)flexible - POOL_SIZE);
    assert(flex_alloc(FLEXIBLE_SIZE) == POOL_SIZE);
    const uint64_t rest = expected - FLEXIBLE_SIZE;
    assert(flex_alloc(rest) == POOL_SIZE + FLEXIBLE_SIZE);
    assert(flex_alloc(PAGE) == UINT64_MAX);
    flex_free(POOL_SIZE + FLEXIBLE_SIZE, rest);
    assert(flex_alloc(rest + PAGE) == UINT64_MAX);
    assert(flex_alloc(rest) == POOL_SIZE + FLEXIBLE_SIZE);
    printf("Flexible span: %s MiB committed, allocator bounded by it\n", argv[1]);
    return 0;
}
