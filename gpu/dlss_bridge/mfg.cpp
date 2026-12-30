#include "mfg.h"
#include "hw_route.h"
#include "ngx_session.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

namespace order_mfg {
namespace {

// MFGUnlocker.dll of the 1.7.3 release archive, as installed by the launcher's runtime manager.
constexpr char UnlockerHash[] = "ae31d1d40ad47c017e7a61c94b40ee828475ebc544bf4a84711c70b7fa46db7c";

struct {
    bool done{};
    HMODULE module{};
    HANDLE held{INVALID_HANDLE_VALUE}; ///< keeps the checked file from being replaced
} State;

std::wstring Environment(const wchar_t* name) {
    wchar_t value[MAX_PATH]{};
    const DWORD length = GetEnvironmentVariableW(name, value, MAX_PATH);
    return length && length < MAX_PATH ? std::wstring(value, length) : std::wstring{};
}

bool Set(const wchar_t* name) noexcept {
    wchar_t value[2]{};
    return GetEnvironmentVariableW(name, value, 2) != 0;
}

void Unhold() noexcept {
    if (State.held != INVALID_HANDLE_VALUE) CloseHandle(State.held);
    State.held = INVALID_HANDLE_VALUE;
}

void LoadOnce() {
    const std::wstring folder = Environment(L"ORDER1886_MFG_UNLOCKER_DIR");
    if (folder.empty()) return;
    const std::wstring frames = Environment(L"ORDER1886_FG");
    if ((frames != L"2" && frames != L"3") || Environment(L"ORDER1886_FG_PROVIDER") == L"fsr") {
        std::printf("MFG Unlocker: not loaded, DLSS Frame Generation 3x or 4x is not asked for\n");
        return;
    }
    if (Set(L"ORDER1886_DLSS_INT8_MODE") && Set(L"ORDER1886_DLSS_INT8_DIR")) {
        std::printf("MFG Unlocker: off, it is not used together with DLSS INT8\n");
        return;
    }
    if (Set(L"ORDER1886_NR_COMPAT_DIR")) {
        std::printf("MFG Unlocker: off, it is not used together with openNR\n");
        return;
    }
    if (folder.size() < 3 || folder[1] != L':') {
        std::printf("MFG Unlocker: off, ORDER1886_MFG_UNLOCKER_DIR is not an absolute folder\n");
        return;
    }
    if (const char* problem = order_hw::MfgProblem(order_hw::Gpus())) {
        std::printf("MFG Unlocker: off, %s\n", problem);
        return;
    }
    const std::wstring library = folder + L"\\MFGUnlocker.dll";
    State.held = CreateFileW(library.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0,
                             nullptr);
    if (State.held == INVALID_HANDLE_VALUE || order_ngx::FileHash(library) != Pin) {
        std::printf("MFG Unlocker: off, MFGUnlocker.dll is missing or is not the pinned file\n");
        Unhold();
        return;
    }
    State.module = LoadLibraryExW(library.c_str(), nullptr,
                                  LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
    if (!State.module) {
        std::printf("MFG Unlocker: off, MFGUnlocker.dll could not be loaded (Windows error %lu)\n",
                    GetLastError());
        Unhold();
        return;
    }
    std::printf("MFG Unlocker: community library loaded (unsigned, not from NVIDIA); 3x and 4x need "
                "its log to show DLSS-G patched\n");
}

// The unlocker's lines for one module: "... Loaded module: ... ngxCandidate=1 ngxPatched=1
// midpointPatched=1 ... path=C:\...\nvngx_dlssg.dll".
bool Has(const std::string& line, const char* text) { return line.find(text) != std::string::npos; }

// The unlocker writes RTXMFG-<program>-<id>.log beside the program, one per executable.
std::string OwnLog() {
    wchar_t program[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, program, MAX_PATH);
    if (!length || length >= MAX_PATH) return {};
    const std::wstring path(program, length);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    const std::wstring folder = path.substr(0, slash + 1);
    std::wstring stem = path.substr(slash + 1);
    stem = stem.substr(0, stem.find_last_of(L'.'));
    const std::string session = "Session: process " + std::to_string(GetCurrentProcessId()) + " started";
    WIN32_FIND_DATAW found{};
    const HANDLE search = FindFirstFileW((folder + L"RTXMFG-" + stem + L"-*.log").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return {};
    std::string log;
    do {
        if (std::wstring(found.cFileName).find(L".previous.") != std::wstring::npos) continue;
        const HANDLE file = CreateFileW((folder + found.cFileName).c_str(), GENERIC_READ,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                        OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) continue;
        std::string text;
        char part[65536];
        DWORD read{};
        while (text.size() < (8u << 20) && ReadFile(file, part, sizeof(part), &read, nullptr) && read)
            text.append(part, read);
        CloseHandle(file);
        if (text.find(session) != std::string::npos) log = std::move(text);
    } while (log.empty() && FindNextFileW(search, &found));
    FindClose(search);
    return log;
}

} // namespace

const char* Pin = UnlockerHash;

void Load() noexcept {
    if (State.done) return;
    State.done = true;
    try {
        LoadOnce();
    } catch (...) {
        std::printf("MFG Unlocker: off, the file could not be checked\n");
        Unhold();
    }
    std::fflush(stdout);
}

bool Loaded() noexcept { return State.module != nullptr; }

bool LogShowsPatched(const std::string& log, unsigned long process) noexcept {
    try {
        constexpr char Start[] = "Session: process ";
        const size_t session = log.rfind(Start);
        const std::string own = Start + std::to_string(process) + " started";
        if (session == std::string::npos || log.compare(session, own.size(), own) != 0) return false;
        std::map<std::string, bool> modules; // DLSS-G module path -> patched, the last line wins
        for (size_t start = session, end = 0; start < log.size(); start = end + 1) {
            end = std::min(log.find('\n', start), log.size());
            std::string line = log.substr(start, end - start);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            // What the unlocker says when 3x and 4x will not work: it outweighs everything else.
            if (Has(line, "held at 2X") || Has(line, "D157 midpoint fix rejected") ||
                Has(line, "D157 midpoint fix publication failed") || Has(line, "Ada admission deferred"))
                return false;
            const size_t path = line.find(" path=");
            if (!Has(line, "] Loaded module: ") || !Has(line, " ngxCandidate=1 ") || path == std::string::npos)
                continue;
            std::string module = line.substr(path + 6);
            std::transform(module.begin(), module.end(), module.begin(),
                           [](unsigned char c) { return char(std::tolower(c)); });
            modules[module] = Has(line, " ngxPatched=1 ") && Has(line, " midpointPatched=1 ");
        }
        return !modules.empty() && std::all_of(modules.begin(), modules.end(),
                                               [](const auto& entry) { return entry.second; });
    } catch (...) {
        return false;
    }
}

int Maximum(int reported, unsigned wait_ms) noexcept {
    if (!Loaded()) return reported;
    const char* reason = "NGX's own answer";
    bool unlocked = false;
    if (reported == 1) {
        wchar_t assume[3]{};
        if (GetEnvironmentVariableW(L"ORDER1886_MFG_UNLOCKER_ASSUME", assume, 3) == 1 && assume[0] == L'1') {
            unlocked = true;
            reason = "assumed by ORDER1886_MFG_UNLOCKER_ASSUME=1, experimental";
        } else {
            try {
                const ULONGLONG end = GetTickCount64() + wait_ms;
                for (;;) {
                    unlocked = LogShowsPatched(OwnLog(), GetCurrentProcessId());
                    if (unlocked || GetTickCount64() >= end) break;
                    Sleep(50);
                }
            } catch (...) {
                unlocked = false;
            }
            reason = unlocked ? "its log shows DLSS-G patched" : "its log does not show DLSS-G patched";
        }
    }
    const int used = order_hw::FrameCountMax(reported, unlocked);
    std::printf("MFG Unlocker: NGX reports at most %d generated frame(s), %d used (%s)\n", reported, used,
                reason);
    std::fflush(stdout);
    return used;
}

void ResetForTest() noexcept {
    if (State.module) FreeLibrary(State.module);
    Unhold();
    State = {};
}

} // namespace order_mfg
