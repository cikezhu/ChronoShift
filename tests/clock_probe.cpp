// Minimal clock reporter used for A/B comparison between launchers.
// Writes the values it observes next to the executable as <name>.txt.
#include <windows.h>

#include <cstdio>
#include <cwchar>

int wmain()
{
    wchar_t path[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, path, MAX_PATH) == 0) {
        return 1;
    }
    wchar_t* dot = std::wcsrchr(path, L'.');
    if (dot != nullptr) {
        std::wcscpy(dot, L".txt");
    }

    FILE* out = nullptr;
    if (_wfopen_s(&out, path, L"w, ccs=UTF-8") != 0 || out == nullptr) {
        return 1;
    }

    SYSTEMTIME local{};
    SYSTEMTIME utc{};
    GetLocalTime(&local);
    GetSystemTime(&utc);

    FILETIME nowFileTime{};
    GetSystemTimeAsFileTime(&nowFileTime);
    ULARGE_INTEGER nowBits{};
    nowBits.LowPart = nowFileTime.dwLowDateTime;
    nowBits.HighPart = nowFileTime.dwHighDateTime;

    FILETIME creation{}, exitTime{}, kernelTime{}, userTime{};
    ULARGE_INTEGER creationBits{};
    if (GetProcessTimes(GetCurrentProcess(), &creation, &exitTime, &kernelTime, &userTime)) {
        creationBits.LowPart = creation.dwLowDateTime;
        creationBits.HighPart = creation.dwHighDateTime;
    }

    std::fwprintf(out, L"LocalTime=%04u-%02u-%02u %02u:%02u:%02u\n",
                  local.wYear, local.wMonth, local.wDay, local.wHour, local.wMinute, local.wSecond);
    std::fwprintf(out, L"SystemTime=%04u-%02u-%02u %02u:%02u:%02u\n",
                  utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute, utc.wSecond);
    std::fwprintf(out, L"SystemTimeAsFileTime=%llu\n", static_cast<unsigned long long>(nowBits.QuadPart));
    std::fwprintf(out, L"ProcessCreation=%llu\n", static_cast<unsigned long long>(creationBits.QuadPart));
    std::fclose(out);
    return 0;
}
