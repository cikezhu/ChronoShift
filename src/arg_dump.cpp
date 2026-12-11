// Tiny verification target used by the launcher end-to-end test.
//   1. Writes the virtual clock it observes plus its full command line.
//   2. When CHRONOSHIFT_SPAWN_CHILD=1, spawns itself with --child so the test can
//      verify that the injected hook also follows into child processes.

#include <windows.h>

#include <string>

namespace {
std::wstring OutputPath()
{
    wchar_t outputPath[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"CHRONOSHIFT_ARGS_OUT", outputPath, MAX_PATH) == 0) {
        return {};
    }
    return outputPath;
}

bool WriteReport(const std::wstring& path, bool childMarker)
{
    SYSTEMTIME now{};
    GetLocalTime(&now);

    wchar_t stamp[64]{};
    _snwprintf_s(stamp, _countof(stamp), _TRUNCATE, L"%04u-%02u-%02u %02u:%02u:%02u",
                 now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);

    std::wstring text = stamp;
    text += L"\n";
    text += GetCommandLineW();
    text += L"\n";
    text += childMarker ? L"role=child\n" : L"role=parent\n";

    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    const WORD bom = 0xFEFF;
    DWORD written = 0;
    BOOL ok = WriteFile(file, &bom, sizeof(bom), &written, nullptr) && written == sizeof(bom);
    const DWORD bytes = static_cast<DWORD>(text.size() * sizeof(wchar_t));
    ok = ok && WriteFile(file, text.c_str(), bytes, &written, nullptr) && written == bytes;
    CloseHandle(file);
    return ok == TRUE;
}

bool IsChildInvocation()
{
    return std::wstring(GetCommandLineW()).find(L"--child") != std::wstring::npos;
}
}

int wmain()
{
    const std::wstring outputPath = OutputPath();
    if (outputPath.empty()) {
        return 2;
    }

    if (IsChildInvocation()) {
        return WriteReport(outputPath + L".child", true) ? 0 : 4;
    }

    if (!WriteReport(outputPath, false)) {
        return 3;
    }

    wchar_t spawnChild[8]{};
    if (GetEnvironmentVariableW(L"CHRONOSHIFT_SPAWN_CHILD", spawnChild, _countof(spawnChild)) == 0 ||
        spawnChild[0] != L'1') {
        return 0;
    }

    wchar_t self[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, self, MAX_PATH) == 0) {
        return 5;
    }
    std::wstring mutableCommand = L"\"" + std::wstring(self) + L"\" --child";

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(self, mutableCommand.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                        &startup, &child)) {
        return 6;
    }
    WaitForSingleObject(child.hProcess, 20000);
    DWORD exitCode = 1;
    GetExitCodeProcess(child.hProcess, &exitCode);
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    return exitCode;
}
