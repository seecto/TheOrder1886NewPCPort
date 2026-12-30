#include "int8.h"
#include "hw_route.h"
#include "ngx_session.h"
#include <cstdio>
#include <string>
#include <vector>

namespace order_int8 {
namespace {

// dlssg_for_sm86 0.4.3-bugfix2, as installed by the launcher's runtime manager (version.dll of the
// archive is kept under the name dlssg_sm86.dll).
constexpr Member Package[] = {
    {L"dlssg_sm86.dll", "898190fe1521027cd6b3a2a881a2558a993be7dbf9c94ec90c6128e36f634a56"},
    {L"dlssg_sm86\\backend\\sm86_backend.dll", "2e73ff16db16cf75bd9aecfdbe918520c112db4595572602bab0be311e472fdb"},
    {L"dlssg_sm86\\kernels\\fg_kernels.dll", "1b98a185873edefbfac0fbc2874b1da85289b84c963d340f87c7cc5e7eaff7b3"},
    {L"dlssg_sm86\\runtime\\nvngx_dlssg.dll", "cadee1aa6db3907babdc3285da2aebc4553d92b89c38ba3eae8abd8bba1bea72"},
    {L"dlssg_sm86\\sr\\nvngx_dlss.dll", "858ccff96360c3098db9264cd6f13d04a027e09b6ce7ad5bbc297570e824b4f2"},
    {L"dlssg_sm86\\sr\\sr_kernels.dll", "da77fb2ee39137145545511b68a179c85942b32615ddc615dcc4807a9c48801c"},
    {L"dlssg_sm86\\rr\\nvngx_dlssd.dll", "8be37e0da7a04852a84e45315f7d231ca59a3c3c71f6b4ea9680e883966b3cbf"},
    {L"dlssg_sm86\\rr\\rr_kernels.dll", "66450c1e516c8341323adb95eb4b872b8165ee6bec0edc0c7919368c94d4cc7a"},
    {L"THIRD_PARTY_NOTICES.txt", "4963071aad4988b4b2323a35eb36ae0fbb23faba3d50be03cf0d85313f5206b9"},
};

struct {
    bool done{};
    bool decided{};         ///< the package's log has said whether it takes this GPU
    unsigned preset{};
    HMODULE module{};
    std::wstring log;       ///< the package's own log
    LONGLONG log_start{};   ///< its length before the package was loaded
    std::string mode;
    std::vector<HANDLE> held; ///< keeps the checked files from being replaced
} State;

std::wstring Environment(const wchar_t* name) {
    wchar_t value[MAX_PATH]{};
    const DWORD length = GetEnvironmentVariableW(name, value, MAX_PATH);
    return length && length < MAX_PATH ? std::wstring(value, length) : std::wstring{};
}

void Unhold() noexcept {
    for (const HANDLE file : State.held) CloseHandle(file);
    State.held.clear();
}

// Every member present with its pinned hash, held against writing from before it is read.
bool Verify(const std::wstring& folder) {
    for (std::size_t n = 0; n < MemberCount; ++n) {
        const std::wstring path = folder + L"\\" + Members[n].name;
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                        OPEN_EXISTING, 0, nullptr);
        if (file != INVALID_HANDLE_VALUE) State.held.push_back(file);
        if (file == INVALID_HANDLE_VALUE || order_ngx::FileHash(path) != Members[n].sha256) {
            std::printf("DLSS INT8: off, %ls is missing or is not the pinned file\n", Members[n].name);
            return false;
        }
    }
    return true;
}

LONGLONG Length(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return 0;
    return (static_cast<LONGLONG>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}

// What this run added to the package's log.
std::string Appended() {
    const HANDLE file = CreateFileW(State.log.c_str(), GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER size{}, start{};
    std::string text;
    if (GetFileSizeEx(file, &size)) {
        // A shorter log was started afresh.
        start.QuadPart = size.QuadPart < State.log_start ? 0 : State.log_start;
        const LONGLONG wanted = size.QuadPart - start.QuadPart;
        DWORD read = 0;
        if (wanted > 0 && wanted <= (4 << 20) && SetFilePointerEx(file, start, nullptr, FILE_BEGIN)) {
            text.resize(static_cast<std::size_t>(wanted));
            if (!ReadFile(file, text.data(), DWORD(text.size()), &read, nullptr)) read = 0;
            text.resize(read);
        }
    }
    CloseHandle(file);
    return text;
}

// Takes the package's decision once its log has it; a refusal ends the forced preset.
void CheckGate() {
    if (!State.module || State.decided) return;
    std::string reason;
    const Gate gate = ReadGate(Appended(), reason);
    if (gate == Gate::Unknown) return;
    State.decided = true;
    if (gate == Gate::Refused) {
        State.preset = 0;
        std::printf("DLSS INT8: off, the package declined this GPU (%s); DLSS keeps its usual preset\n",
                    reason.empty() ? "no reason given" : reason.c_str());
    } else {
        std::printf("DLSS INT8: community package loaded (unsigned, not from NVIDIA), mode %s, DLSS "
                    "preset %c, its frame generation off\n", State.mode.c_str(), State.mode[0]);
    }
    std::fflush(stdout);
}

// Frame generation off; only super resolution uses the package.
bool WriteIni(const std::wstring& folder, const std::string& mode) {
    const std::string text = "; Written by The Order 1886 (order1886_dlss.dll)\r\n"
                             "[General]\r\nEnabled=0\r\n\r\n"
                             "[SuperResolution]\r\nMode=" + mode + "\r\n\r\n"
                             "[Logging]\r\nLevel=2\r\nDirectory=dlssg_sm86\\logs\r\n";
    const HANDLE file = CreateFileW((folder + L"\\dlssg_sm86.ini").c_str(), GENERIC_WRITE, 0, nullptr,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written{};
    const bool okay = WriteFile(file, text.data(), DWORD(text.size()), &written, nullptr) &&
                      written == text.size();
    CloseHandle(file);
    return okay;
}

void LoadOnce() {
    const std::wstring folder = Environment(L"ORDER1886_DLSS_INT8_DIR");
    const std::wstring wide_mode = Environment(L"ORDER1886_DLSS_INT8_MODE");
    if (folder.empty() || wide_mode.empty()) return;
    std::string mode;
    for (const char* known : {"M-INT8", "L-INT8", "M-FP16", "L-FP16"})
        if (wide_mode == std::wstring(known, known + std::char_traits<char>::length(known))) mode = known;
    if (mode.empty()) {
        std::printf("DLSS INT8: off, ORDER1886_DLSS_INT8_MODE is not M-INT8, L-INT8, M-FP16 or L-FP16\n");
        return;
    }
    if (folder.size() < 3 || folder[1] != L':') {
        std::printf("DLSS INT8: off, ORDER1886_DLSS_INT8_DIR is not an absolute folder\n");
        return;
    }
    const bool force = Environment(L"ORDER1886_DLSS_INT8_FORCE") == L"1";
    if (const char* problem = order_hw::Int8Problem(order_hw::Gpus(), force)) {
        std::printf("DLSS INT8: off, %s\n", problem);
        return;
    }
    if (!Verify(folder)) {
        Unhold();
        return;
    }
    if (!WriteIni(folder, mode)) {
        std::printf("DLSS INT8: off, dlssg_sm86.ini cannot be written beside the package\n");
        Unhold();
        return;
    }
    State.log = folder + L"\\dlssg_sm86\\logs\\dlssg_sm86.log";
    State.log_start = Length(State.log);
    State.mode = mode;
    State.module = LoadLibraryExW((folder + L"\\" + Members[0].name).c_str(), nullptr,
                                  LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
    if (!State.module) {
        std::printf("DLSS INT8: off, dlssg_sm86.dll could not be loaded (Windows error %lu)\n",
                    GetLastError());
        Unhold();
        return;
    }
    State.preset = mode[0] == 'L' ? unsigned(NVSDK_NGX_DLSS_Hint_Render_Preset_L)
                                  : unsigned(NVSDK_NGX_DLSS_Hint_Render_Preset_M);
    CheckGate();
    if (!State.decided)
        std::printf("DLSS INT8: community package (unsigned, not from NVIDIA) in the process, mode %s, "
                    "preset %c asked for; its check of this GPU has not reported yet\n",
                    mode.c_str(), mode[0]);
}

} // namespace

const Member* Members = Package;
std::size_t MemberCount = sizeof(Package) / sizeof(Package[0]);

void Load() noexcept {
    if (State.done) return;
    State.done = true;
    try {
        LoadOnce();
    } catch (...) {
        std::printf("DLSS INT8: off, the package could not be checked\n");
        Unhold();
    }
    std::fflush(stdout);
}

unsigned Preset() noexcept {
    try {
        CheckGate();
    } catch (...) {
    }
    return State.preset;
}

bool Loaded() noexcept { return State.module != nullptr; }

Gate ReadGate(const std::string& log, std::string& reason) {
    reason.clear();
    const auto at = log.rfind("\"event\":\"sr_gate\"");
    if (at == std::string::npos) return Gate::Unknown;
    const auto begin = log.rfind('\n', at);
    const auto end = log.find('\n', at);
    // A line still being written is read again later.
    if (end == std::string::npos) return Gate::Unknown;
    const std::size_t from = begin == std::string::npos ? 0 : begin;
    const auto line = log.substr(from, end - from);
    const std::string key = "\"reason\":\"";
    if (const auto value = line.find(key); value != std::string::npos) {
        const auto close = line.find('"', value + key.size());
        if (close != std::string::npos) reason = line.substr(value + key.size(), close - value - key.size());
    }
    if (line.find("\"allowed\":false") != std::string::npos) return Gate::Refused;
    if (line.find("\"allowed\":true") != std::string::npos) return Gate::Allowed;
    return Gate::Unknown;
}

void ResetForTest() noexcept {
    if (State.module) FreeLibrary(State.module);
    Unhold();
    State = {};
}

} // namespace order_int8
