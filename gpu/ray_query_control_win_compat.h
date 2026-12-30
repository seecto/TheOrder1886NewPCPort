// SPDX-License-Identifier: GPL-2.0-or-later
// The native C declarations also serve the headless test stubs. Keep their
// linkage consistent with ps4_toggles.h when the Scheduler is included from C++.
#ifdef __cplusplus
extern "C" {
#endif
#include "../src/compat_win.h"
#ifdef __cplusplus
}
#endif
