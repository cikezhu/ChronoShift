#include <windows.h>
#include <tlhelp32.h>

#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

namespace {
HMODULE FindRemoteModule(DWORD processId, const wchar_t* name)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, processId);
    if (snapshot == INVALID_HANDLE_VALUE) return nullptr;
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    HMODULE result = nullptr;
    if (Module32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szModule, name) == 0) {
                result = entry.hModule;
                break;
            }
            entry.dwSize = sizeof(entry);
        } while (Module32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return result;
}

bool RemoteAddress(HANDLE process, DWORD processId, FARPROC localAddress,
                   LPTHREAD_START_ROUTINE& remoteAddress)
{
    HMODULE localOwner = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(localAddress), &localOwner)) return false;
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(localOwner, path, MAX_PATH);
    if (!length || length >= MAX_PATH) return false;
    const wchar_t* baseName = wcsrchr(path, L'\\');
    baseName = baseName ? baseName + 1 : path;
    HMODULE remoteOwner = FindRemoteModule(processId, baseName);
    if (!remoteOwner) return false;
    const auto offset = reinterpret_cast<const unsigned char*>(localAddress) -
                        reinterpret_cast<const unsigned char*>(localOwner);
    remoteAddress = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        reinterpret_cast<unsigned char*>(remoteOwner) + offset);
    return process != nullptr;
}

bool CallRemote(HANDLE process, LPTHREAD_START_ROUTINE address, LPVOID argument, DWORD& result)
{
    HANDLE thread = CreateRemoteThread(process, nullptr, 0, address, argument, 0, nullptr);
    if (!thread) return false;
    const bool ok = WaitForSingleObject(thread, 30000) == WAIT_OBJECT_0 && GetExitCodeThread(thread, &result);
    CloseHandle(thread);
    return ok;
}

std::wstring Join(const std::wstring& directory, const wchar_t* leaf)
{
    return directory + L"\\" + leaf;
}

bool Is64BitTarget(const std::wstring& path)
{
    DWORD type = 0;
    return GetBinaryTypeW(path.c_str(), &type) && type == SCS_64BIT_BINARY;
}
}

int wmain(int argc, wchar_t** argv)
{
    wchar_t self[MAX_PATH]{};
    const DWORD selfLength = GetModuleFileNameW(nullptr, self, MAX_PATH);
    if (!selfLength || selfLength >= MAX_PATH) return 2;
    std::wstring directory(self, selfLength);
    directory.resize(directory.find_last_of(L"\\/"));

    const std::wstring target = argc > 1 ? argv[1] : Join(directory, L"ChronoShiftProbe.exe");
    const std::wstring dll = Join(directory, Is64BitTarget(target) ? L"chronoshift_hook64.dll" : L"chronoshift_hook32.dll");
    if (GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::fwprintf(stderr, L"Missing test executable or Hook DLL: %s / %s\n", target.c_str(), dll.c_str());
        return 2;
    }

    SYSTEMTIME now{};
    GetLocalTime(&now);
    SYSTEMTIME virtualDate = now;
    if (virtualDate.wYear > 2022) virtualDate.wYear = 2022;
    virtualDate.wMonth = 10;
    virtualDate.wDay = 1;
    wchar_t date[32]{};
    _snwprintf_s(date, _countof(date), _TRUNCATE, L"%04u-%02u-%02u",
                 virtualDate.wYear, virtualDate.wMonth, virtualDate.wDay);

    wchar_t oldDate[64]{}, oldTime[64]{}, oldTicking[8]{}, oldOffset[64]{};
    const DWORD oldLength = GetEnvironmentVariableW(L"CHRONOSHIFT_DATE", oldDate, _countof(oldDate));
    const DWORD oldTimeLength = GetEnvironmentVariableW(L"CHRONOSHIFT_TIME", oldTime, _countof(oldTime));
    const DWORD oldTickingLength = GetEnvironmentVariableW(L"CHRONOSHIFT_TICKING", oldTicking, _countof(oldTicking));
    const DWORD oldOffsetLength = GetEnvironmentVariableW(L"CHRONOSHIFT_EXPECT_OFFSET_DAYS", oldOffset, _countof(oldOffset));

    // Whole-day offset exactly as the hook computes it: virtual local midnight
    // minus today's local midnight, in 24h units.
    SYSTEMTIME realMidnight = now;
    realMidnight.wHour = realMidnight.wMinute = realMidnight.wSecond = 0;
    realMidnight.wMilliseconds = 0;
    SYSTEMTIME virtualMidnight = virtualDate;
    virtualMidnight.wHour = virtualMidnight.wMinute = virtualMidnight.wSecond = 0;
    virtualMidnight.wMilliseconds = 0;
    FILETIME realDay{}, virtualDay{};
    if (!SystemTimeToFileTime(&realMidnight, &realDay) ||
        !SystemTimeToFileTime(&virtualMidnight, &virtualDay)) {
        std::fwprintf(stderr, L"Failed to compute expected offset.\n");
        return 3;
    }
    ULARGE_INTEGER realBits{}, virtualBits{};
    realBits.LowPart = realDay.dwLowDateTime;
    realBits.HighPart = realDay.dwHighDateTime;
    virtualBits.LowPart = virtualDay.dwLowDateTime;
    virtualBits.HighPart = virtualDay.dwHighDateTime;
    const long long offsetDays = static_cast<long long>(virtualBits.QuadPart / 864000000000ULL) -
                                 static_cast<long long>(realBits.QuadPart / 864000000000ULL);
    wchar_t offsetValue[32]{};
    _snwprintf_s(offsetValue, _countof(offsetValue), _TRUNCATE, L"%lld", offsetDays);

    SetEnvironmentVariableW(L"CHRONOSHIFT_DATE", date);
    SetEnvironmentVariableW(L"CHRONOSHIFT_TIME", L"12:34:56.000");
    SetEnvironmentVariableW(L"CHRONOSHIFT_TICKING", L"0");
    SetEnvironmentVariableW(L"CHRONOSHIFT_EXPECT_OFFSET_DAYS", offsetValue);

    std::wstring command = L"\"" + target + L"\"";
    std::vector<wchar_t> mutableCommand(command.begin(), command.end());
    mutableCommand.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    const BOOL created = CreateProcessW(target.c_str(), mutableCommand.data(), nullptr, nullptr, FALSE,
        CREATE_SUSPENDED, nullptr, directory.c_str(), &startup, &child);

    if (oldLength) SetEnvironmentVariableW(L"CHRONOSHIFT_DATE", oldDate);
    else SetEnvironmentVariableW(L"CHRONOSHIFT_DATE", nullptr);
    if (oldTimeLength) SetEnvironmentVariableW(L"CHRONOSHIFT_TIME", oldTime);
    else SetEnvironmentVariableW(L"CHRONOSHIFT_TIME", nullptr);
    if (oldTickingLength) SetEnvironmentVariableW(L"CHRONOSHIFT_TICKING", oldTicking);
    else SetEnvironmentVariableW(L"CHRONOSHIFT_TICKING", nullptr);
    if (oldOffsetLength) SetEnvironmentVariableW(L"CHRONOSHIFT_EXPECT_OFFSET_DAYS", oldOffset);
    else SetEnvironmentVariableW(L"CHRONOSHIFT_EXPECT_OFFSET_DAYS", nullptr);
    if (!created) {
        std::fwprintf(stderr, L"CreateProcess failed: %lu\n", GetLastError());
        return 3;
    }

    const std::size_t bytes = (dll.size() + 1) * sizeof(wchar_t);
    LPVOID remotePath = VirtualAllocEx(child.hProcess, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    SIZE_T written = 0;
    bool ok = remotePath && WriteProcessMemory(child.hProcess, remotePath, dll.c_str(), bytes, &written) && written == bytes;
    const wchar_t* failedStage = ok ? L"" : L"remote path allocation/write";
    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    FARPROC localLoad = kernel ? GetProcAddress(kernel, "LoadLibraryW") : nullptr;
    LPTHREAD_START_ROUTINE remoteLoad = reinterpret_cast<LPTHREAD_START_ROUTINE>(localLoad);
    if (ok && !localLoad) { ok = false; failedStage = L"resolve LoadLibraryW"; }
    DWORD loaded = 0;
    if (ok) { ok = CallRemote(child.hProcess, remoteLoad, remotePath, loaded) && loaded != 0; if (!ok) failedStage = L"remote LoadLibraryW"; }
    if (remotePath) VirtualFreeEx(child.hProcess, remotePath, 0, MEM_RELEASE);

    HMODULE localDll = ok ? LoadLibraryW(dll.c_str()) : nullptr;
    FARPROC localInit = localDll ? GetProcAddress(localDll, "ChronoShiftInitialize") : nullptr;
    LPTHREAD_START_ROUTINE remoteInit = nullptr;
    if (ok) { ok = localInit && RemoteAddress(child.hProcess, child.dwProcessId, localInit, remoteInit); if (!ok) failedStage = L"resolve remote initializer"; }
    DWORD initialized = 0;
    if (ok) { ok = CallRemote(child.hProcess, remoteInit, nullptr, initialized) && initialized == 1; if (!ok) failedStage = L"remote initializer"; }

    if (!ok) {
        std::fwprintf(stderr, L"Hook injection/initialization failed at %ls: %lu\n", failedStage, GetLastError());
        TerminateProcess(child.hProcess, 10);
    } else if (ResumeThread(child.hThread) == static_cast<DWORD>(-1)) {
        std::fwprintf(stderr, L"ResumeThread failed: %lu\n", GetLastError());
        TerminateProcess(child.hProcess, 11);
        ok = false;
    }

    DWORD exitCode = 1;
    if (ok && WaitForSingleObject(child.hProcess, 30000) == WAIT_OBJECT_0) {
        GetExitCodeProcess(child.hProcess, &exitCode);
    } else if (ok) {
        std::fwprintf(stderr, L"Probe process timed out.\n");
        TerminateProcess(child.hProcess, 12);
        ok = false;
    }
    if (localDll) FreeLibrary(localDll);
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    std::wprintf(L"Injected process test: %ls (target date %ls, child exit %lu)\n",
                 ok && exitCode == 0 ? L"PASS" : L"FAIL", date, exitCode);
    return ok && exitCode == 0 ? 0 : 1;
}
