// The community DLSS INT8 package for GeForce RTX 20 and 30 (sdli1995/dlssg_for_sm86): its
// dlssg_sm86.dll is loaded once, before the first NGX call, and hooks NGX in this process. Only
// super resolution is asked of it; its own frame generation stays off.
#pragma once
#include <cstddef>
#include <string>

namespace order_int8 {

struct Member {
    const wchar_t* name; ///< relative to ORDER1886_DLSS_INT8_DIR
    const char* sha256;
};
// Every file of the package, all verified before anything is loaded. Tests substitute fakes.
extern const Member* Members;
extern std::size_t MemberCount;

// Once per process. Does nothing unless ORDER1886_DLSS_INT8_DIR and ORDER1886_DLSS_INT8_MODE are
// set; says in the log why it is off when they are and it is.
void Load() noexcept;
// The DLSS render preset of the loaded mode (M or L), or 0 when the package is not loaded or has
// declined this GPU. Reads the package's log until it has said which.
unsigned Preset() noexcept;
// The package is in the process, whatever it decided.
bool Loaded() noexcept;
// What the package's own log says of this GPU: the last "sr_gate" record in `log`.
enum class Gate { Unknown, Allowed, Refused };
Gate ReadGate(const std::string& log, std::string& reason);
void ResetForTest() noexcept;

} // namespace order_int8
