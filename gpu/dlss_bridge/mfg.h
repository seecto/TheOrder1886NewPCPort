// The community MFG Unlocker (dashdogy/MFG-Unlocker 1.7.3) for DLSS Frame Generation 3x and 4x on
// GeForce RTX 40, chosen by the player: MFGUnlocker.dll is loaded once, before the first NGX call,
// and patches DLSS-G in this process from its own worker thread.
#pragma once
#include <string>

namespace order_mfg {

// The SHA-256 the file must have. Tests substitute their fake library's.
extern const char* Pin;

// Once per process. Does nothing unless ORDER1886_MFG_UNLOCKER_DIR is set; loads the file only when
// ORDER1886_FG asks for 3x or 4x, every NVIDIA card is an RTX 40 and neither DLSS INT8 nor openNR
// is named. Says in the log why it is off when the folder is set and it is.
void Load() noexcept;
bool Loaded() noexcept;

// Whether the unlocker's own log, as far as it concerns process `process`, says that every DLSS-G
// module it found was patched. Strict: a log in any other form reads as not patched.
bool LogShowsPatched(const std::string& log, unsigned long process) noexcept;
// DLSS-G's maximum of generated frames to use when NGX reports `reported`. Without the unlocker,
// NGX's answer. With it, an answer of 1 reads as 3 only when its log of this run, beside the
// program, shows DLSS-G patched (waited for up to `wait_ms`), or with the experimental
// ORDER1886_MFG_UNLOCKER_ASSUME=1. Says in the log what was reported and what is used.
int Maximum(int reported, unsigned wait_ms = 1000) noexcept;
void ResetForTest() noexcept;

} // namespace order_mfg
