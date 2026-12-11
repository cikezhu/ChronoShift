// End-to-end check for the profile / shortcut launch path:
//   launcher.exe /profile <ini> "<dropped file>" ...
// must start the target with the virtual clock applied and the dropped file
// appended to the target's command line.

#include <windows.h>

#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

namespace {
std::wstring Join(const std::wstring& directory, const wchar_t* leaf)
{
    return directory + L"\\" + leaf;
}

std::wstring DirectoryOf(const wchar_t* modulePath)
{
    std::wstring result(modulePath);
    result.resize(result.find_last_of(L"\\/"));
    return result;
}

std::wstring Quote(const std::wstring& value)
{
    return L"\"" + value + L"\"";
}

std::wstring ReadAll(const std::wstring& path, bool& ok)
{
    ok = false;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return {};
    }
    std::wstring content;
    wchar_t buffer[2048]{};
    DWORD read = 0;
    bool first = true;
    while (ReadFile(file, buffer, sizeof(buffer), &read, nullptr) && read > 0) {
        std::size_t count = read / sizeof(wchar_t);
        const wchar_t* data = buffer;
        if (first && count > 0 && buffer[0] == 0xFEFF) {
            data += 1;
            count -= 1;
        }
        first = false;
        content.append(data, count);
    }
    CloseHandle(file);
    ok = !content.empty();
    return content;
}
}

int wmain(int argc, wchar_t** argv)
{
    wchar_t self[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, self, MAX_PATH) == 0) {
        return 2;
    }
    const std::wstring directory = DirectoryOf(self);

#ifdef _WIN64
    const wchar_t* launcherName = L"ChronoShift.exe";
    const wchar_t* targetName = L"ChronoShiftArgDump64.exe";
#else
    const wchar_t* launcherName = L"ChronoShift32.exe";
    const wchar_t* targetName = L"ChronoShiftArgDump32.exe";
#endif

    // Optional first argument: an explicit launcher to exercise (delegation test).
    const std::wstring launcher = argc > 1 ? argv[1] : Join(directory, launcherName);
    const std::wstring target = Join(directory, targetName);
    if (GetFileAttributesW(launcher.c_str()) == INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::wprintf(L"launcher smoke: missing files: %ls / %ls\n", launcher.c_str(), target.c_str());
        return 2;
    }

    wchar_t tempPath[MAX_PATH]{};
    if (GetTempPathW(MAX_PATH, tempPath) == 0) {
        return 2;
    }
    const std::wstring profilePath = Join(tempPath, L"chronoshift-smoke.ini");
    const std::wstring outputPath = Join(tempPath, L"chronoshift-smoke-out.txt");
    DeleteFileW(outputPath.c_str());

    const std::wstring date = L"2021-06-15";
    const std::wstring time = L"09:08:07";
    WritePrivateProfileStringW(L"ChronoShift", L"Target", target.c_str(), profilePath.c_str());
    WritePrivateProfileStringW(L"ChronoShift", L"Date", date.c_str(), profilePath.c_str());
    WritePrivateProfileStringW(L"ChronoShift", L"Time", time.c_str(), profilePath.c_str());
    WritePrivateProfileStringW(L"ChronoShift", L"Arguments", L"-base", profilePath.c_str());
    WritePrivateProfileStringW(L"ChronoShift", L"WorkDir", directory.c_str(), profilePath.c_str());
    WritePrivateProfileStringW(L"ChronoShift", L"Ticking", L"0", profilePath.c_str());

    SetEnvironmentVariableW(L"CHRONOSHIFT_ARGS_OUT", outputPath.c_str());
    // Also verify the hook follows into a child process the target spawns.
    SetEnvironmentVariableW(L"CHRONOSHIFT_SPAWN_CHILD", L"1");

    // A dropped file path containing a space exercises the quoting path.
    const std::wstring dropped = L"C:\\temp folder\\dropped file.3dm";
    const std::wstring commandLine = Quote(launcher) + L" /profile " + Quote(profilePath) + L" " +
                                     Quote(dropped);
    std::vector<wchar_t> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back(L'\0');

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION processInfo{};
    if (!CreateProcessW(launcher.c_str(), mutableCommand.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        directory.c_str(), &startup, &processInfo)) {
        std::wprintf(L"launcher smoke: CreateProcess failed: %lu\n", GetLastError());
        DeleteFileW(profilePath.c_str());
        return 3;
    }
    const DWORD waited = WaitForSingleObject(processInfo.hProcess, 30000);
    DWORD exitCode = 1;
    if (waited == WAIT_OBJECT_0) {
        GetExitCodeProcess(processInfo.hProcess, &exitCode);
    }
    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);
    DeleteFileW(profilePath.c_str());

    // The target runs asynchronously; poll briefly for its output file.
    bool seen = false;
    std::wstring content;
    for (int attempt = 0; attempt < 100 && !seen; ++attempt) {
        Sleep(50);
        bool ok = false;
        content = ReadAll(outputPath, ok);
        seen = ok && !content.empty();
    }

    const bool clockOk = seen && content.find(L"2021-06-15 09:08:07") != std::wstring::npos;
    const bool baseArgOk = seen && content.find(L"-base") != std::wstring::npos;
    const bool droppedOk = seen && content.find(L"dropped file.3dm") != std::wstring::npos;

    // Child spawned by the target must also see the virtual clock.
    bool childSeen = false;
    std::wstring childContent;
    for (int attempt = 0; attempt < 100 && !childSeen; ++attempt) {
        Sleep(50);
        bool ok = false;
        childContent = ReadAll(outputPath + L".child", ok);
        childSeen = ok && !childContent.empty();
    }
    const bool childClockOk = childSeen && childContent.find(L"2021-06-15 09:08:07") != std::wstring::npos;

    std::wprintf(L"launcher smoke: exit=%lu clock=%ls baseArgument=%ls droppedArgument=%ls childClock=%ls\n",
                 exitCode, clockOk ? L"PASS" : L"FAIL", baseArgOk ? L"PASS" : L"FAIL",
                 droppedOk ? L"PASS" : L"FAIL", childClockOk ? L"PASS" : L"FAIL");
    if (!(clockOk && baseArgOk && droppedOk && childClockOk)) {
        std::wprintf(L"--- target output ---\n%ls\n--- child output ---\n%ls\n--- end ---\n",
                     content.c_str(), childContent.c_str());
    }
    DeleteFileW(outputPath.c_str());
    DeleteFileW((outputPath + L".child").c_str());
    return exitCode == 0 && clockOk && baseArgOk && droppedOk && childClockOk ? 0 : 1;
}
