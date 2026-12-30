// A stand-in for dlssg_sm86.dll, our own code: on load it reads the ini beside itself, which must
// therefore exist by then, and leaves what it read in FAKE_INT8_INI.
#include <windows.h>
#include <cwchar>

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
    wchar_t* separator = length && length < MAX_PATH ? std::wcsrchr(path, L'\\') : nullptr;
    char text[1024] = "no ini";
    if (separator && separator - path + 16 < MAX_PATH) {
        wcscpy_s(separator + 1, MAX_PATH - (separator + 1 - path), L"dlssg_sm86.ini");
        const HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0,
                                        nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            DWORD read = 0;
            if (ReadFile(file, text, sizeof(text) - 1, &read, nullptr)) text[read] = 0;
            CloseHandle(file);
        }
    }
    SetEnvironmentVariableA("FAKE_INT8_INI", text);
    // FAKE_INT8_GATE: the line the package appends to its log when it has looked at the GPU.
    char line[512]{};
    const DWORD size = GetEnvironmentVariableA("FAKE_INT8_GATE", line, sizeof(line) - 1);
    if (size && size < sizeof(line) - 1 && separator && separator - path + 40 < MAX_PATH) {
        const auto rest = MAX_PATH - (separator + 1 - path);
        wcscpy_s(separator + 1, rest, L"dlssg_sm86\\logs");
        CreateDirectoryW(path, nullptr);
        wcscpy_s(separator + 1, rest, L"dlssg_sm86\\logs\\dlssg_sm86.log");
        const HANDLE log = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0,
                                       nullptr);
        if (log != INVALID_HANDLE_VALUE) {
            line[size] = '\n';
            DWORD written = 0;
            WriteFile(log, line, size + 1, &written, nullptr);
            CloseHandle(log);
        }
    }
    return TRUE;
}
