// SPDX-License-Identifier: GPL-2.0-or-later
#include "ps4_present_diagnostics.h"
#include <cstdio>
#include <cstdlib>

static void Check(bool value, const char* message) {
    if (!value) { std::fprintf(stderr, "FAIL: %s\n", message); std::exit(1); }
}
int main() {
    using Ps4PresentDiagnostics::ImageCount;
    uint32_t result = 99;
    for (const char* invalid : {"", "0", "-1", "+2", " 3", "3 ", "3junk", "9",
                                "4294967295", "4294967296", "999999999999999999999999"}) {
        Check(!ImageCount(invalid, 2, 0, result), "reject malformed/unbounded request");
        Check(result == 99, "rejection preserves selected/default value");
    }
    Check(ImageCount("8", 2, 0, result) && result == 8, "unlimited surface remains bounded");
    Check(ImageCount("1", 2, 4, result) && result == 2, "respect surface minimum");
    Check(ImageCount("8", 2, 4, result) && result == 4, "respect surface maximum");
    result = 99;
    Check(!ImageCount("3", 9, 0, result) && result == 99, "unsupported surface minimum refuses experiment");
    Check(!ImageCount("3", 3, 2, result) && result == 99, "invalid surface interval refuses experiment");
    std::puts("present diagnostic image-count bounds passed");
}
