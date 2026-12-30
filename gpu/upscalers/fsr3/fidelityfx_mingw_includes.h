// SPDX-License-Identifier: GPL-2.0-or-later
// Original Order: 1886 integration by Codex; no third-party implementation copied.
#pragma once

// FidelityFX SDK 1.1.4 expects these declarations through MSVC's transitive
// includes. Use MinGW's real CRT declarations, preserving Windows wchar_t and
// secure-formatting behavior; the non-Windows SDK helper assumes UTF-32 instead.
// Kept outside the MIT-licensed SDK so its pinned sources/notices stay intact.
#if defined(__MINGW32__)
#include <stdlib.h>  // _countof, including its array-only C++ overload.
#include <wchar.h>   // swprintf_s used by the Windows diagnostic callback.
#include <math.h>    // Global floor/log2 used by the Vulkan backend.
#include <mutex>    // std::mutex and std::lock_guard.
#include <new>      // Placement new for the backend's mutex.
#endif
