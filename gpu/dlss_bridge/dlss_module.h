// Which DLSS super resolution file NGX actually loaded. The NVIDIA driver's DLSS override makes NGX
// load its own copy from NGX\models\dlss in place of ours, and may name its own render preset.
#pragma once
#include <windows.h>
#include <tlhelp32.h>
#include <cwctype>
#include <string>
#include <vector>

namespace order_ngx {

struct DlssModule {
    std::wstring path; ///< empty when no loaded module is recognised
    bool overridden;   ///< the driver's override copy is loaded
};

inline DlssModule FindDlss(const std::vector<std::wstring>& modules) {
    std::wstring ours;
    for (const auto& path : modules) {
        std::wstring lower = path;
        for (auto& c : lower) c = static_cast<wchar_t>(std::towlower(c));
        if (lower.find(L"\\ngx\\models\\dlss\\") != std::wstring::npos) return {path, true};
        const auto name = lower.substr(lower.find_last_of(L'\\') + 1);
        if (name == L"nvngx_dlss.dll") ours += (ours.empty() ? L"" : L", ") + path;
    }
    return {ours, false};
}

inline std::vector<std::wstring> LoadedModules() {
    std::vector<std::wstring> modules;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return modules;
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Module32FirstW(snapshot, &entry); more; more = Module32NextW(snapshot, &entry))
        modules.emplace_back(entry.szExePath);
    CloseHandle(snapshot);
    return modules;
}

} // namespace order_ngx
