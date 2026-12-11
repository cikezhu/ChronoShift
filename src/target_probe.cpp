// Injected verification target.
//
// The probe must not use a "resolve the real API through GetProcAddress" baseline:
// now that the hook layer installs inline hooks, GetProcAddress also returns the
// hooked entry point, so that trick no longer yields an unshifted reference.
//
// Instead the probe stamps a temporary file with a known timestamp through
// SetFileTime (a write path the hook does not transform) and asserts that every
// read path returns exactly that known value plus the configured day offset.

#include <windows.h>
#include <winternl.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cwchar>
#include <iterator>
#include <string>
#include <vector>

namespace {
constexpr std::int64_t kTicksPerDay = 864000000000LL;

std::int64_t Bits(const FILETIME& value)
{
    ULARGE_INTEGER bits{};
    bits.LowPart = value.dwLowDateTime;
    bits.HighPart = value.dwHighDateTime;
    return static_cast<std::int64_t>(bits.QuadPart);
}

bool Matches(const LARGE_INTEGER& observed, std::int64_t expected)
{
    LARGE_INTEGER copy = observed;
    return static_cast<std::int64_t>(copy.QuadPart) == expected;
}

bool CheckTriplet(const FILETIME& creation, const FILETIME& access, const FILETIME& write,
                  std::int64_t expected)
{
    return Bits(creation) == expected && Bits(access) == expected && Bits(write) == expected;
}

bool ReadEnvInt(const wchar_t* name, long long& value)
{
    wchar_t buffer[64]{};
    const DWORD length = GetEnvironmentVariableW(name, buffer, static_cast<DWORD>(std::size(buffer)));
    if (length == 0 || length >= std::size(buffer)) {
        return false;
    }
    wchar_t* end = nullptr;
    value = std::wcstoll(buffer, &end, 10);
    return end != nullptr && *end == L'\0';
}
}

int wmain()
{
    wchar_t dateValue[64]{};
    wchar_t timeValue[64]{};
    if (GetEnvironmentVariableW(L"CHRONOSHIFT_DATE", dateValue, 64) == 0 ||
        GetEnvironmentVariableW(L"CHRONOSHIFT_TIME", timeValue, 64) == 0) {
        std::printf("probe: missing virtual date/time\n");
        return 2;
    }

    int year = 0, month = 0, day = 0;
    int hour = 0, minute = 0, second = 0, millisecond = 0;
    if (swscanf(dateValue, L"%d-%d-%d", &year, &month, &day) != 3) {
        return 2;
    }
    if (swscanf(timeValue, L"%d:%d:%d.%d", &hour, &minute, &second, &millisecond) != 4 &&
        swscanf(timeValue, L"%d:%d:%d", &hour, &minute, &second) != 3) {
        return 2;
    }

    long long offsetDays = 0;
    if (!ReadEnvInt(L"CHRONOSHIFT_EXPECT_OFFSET_DAYS", offsetDays)) {
        std::printf("probe: missing expected offset\n");
        return 2;
    }

    SYSTEMTIME expectedLocal{};
    expectedLocal.wYear = static_cast<WORD>(year);
    expectedLocal.wMonth = static_cast<WORD>(month);
    expectedLocal.wDay = static_cast<WORD>(day);
    expectedLocal.wHour = static_cast<WORD>(hour);
    expectedLocal.wMinute = static_cast<WORD>(minute);
    expectedLocal.wSecond = static_cast<WORD>(second);
    expectedLocal.wMilliseconds = static_cast<WORD>(millisecond);

    SYSTEMTIME observedLocal{};
    GetLocalTime(&observedLocal);
    const bool systemOk = observedLocal.wYear == expectedLocal.wYear &&
                          observedLocal.wMonth == expectedLocal.wMonth &&
                          observedLocal.wDay == expectedLocal.wDay &&
                          observedLocal.wHour == expectedLocal.wHour &&
                          observedLocal.wMinute == expectedLocal.wMinute &&
                          observedLocal.wSecond == expectedLocal.wSecond;

    FILETIME expectedUtc{};
    SYSTEMTIME expectedUtcTime{};
    const bool expectedBuilt = TzSpecificLocalTimeToSystemTime(nullptr, &expectedLocal, &expectedUtcTime) &&
                               SystemTimeToFileTime(&expectedUtcTime, &expectedUtc);
    FILETIME observedSystemFileTime{};
    GetSystemTimeAsFileTime(&observedSystemFileTime);
    const bool systemFileTimeOk = expectedBuilt && Bits(observedSystemFileTime) == Bits(expectedUtc);

    // CRT time() must agree with the same virtual instant.
    constexpr std::int64_t kEpochOffset = 116444736000000000LL;
    const std::int64_t expectedEpoch = expectedBuilt ? (Bits(expectedUtc) - kEpochOffset) / 10000000LL : 0;
    const std::int64_t observedEpoch = static_cast<std::int64_t>(std::time(nullptr));
    const bool crtTimeOk = expectedBuilt && observedEpoch == expectedEpoch;

    // Known baseline: 2019-05-06 07:08:09 UTC. SetFileTime writes it verbatim.
    SYSTEMTIME knownTime{};
    knownTime.wYear = 2019;
    knownTime.wMonth = 5;
    knownTime.wDay = 6;
    knownTime.wHour = 7;
    knownTime.wMinute = 8;
    knownTime.wSecond = 9;
    FILETIME baseline{};
    if (!SystemTimeToFileTime(&knownTime, &baseline)) {
        return 3;
    }
    const std::int64_t expectedShifted = Bits(baseline) + offsetDays * kTicksPerDay;

    wchar_t tempPath[MAX_PATH]{};
    wchar_t tempName[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH, tempPath) || !GetTempFileNameW(tempPath, L"csp", 0, tempName)) {
        return 4;
    }
    HANDLE file = CreateFileW(tempName, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        DeleteFileW(tempName);
        return 5;
    }
    if (!SetFileTime(file, &baseline, &baseline, &baseline)) {
        CloseHandle(file);
        DeleteFileW(tempName);
        return 6;
    }

    FILETIME c{}, a{}, w{};
    const bool handleOk = GetFileTime(file, &c, &a, &w) && CheckTriplet(c, a, w, expectedShifted);

    BY_HANDLE_FILE_INFORMATION handleInfo{};
    const bool handleInfoOk = GetFileInformationByHandle(file, &handleInfo) &&
        CheckTriplet(handleInfo.ftCreationTime, handleInfo.ftLastAccessTime,
                     handleInfo.ftLastWriteTime, expectedShifted);

    FILE_BASIC_INFO basicInfo{};
    const bool basicOk = GetFileInformationByHandleEx(file, FileBasicInfo, &basicInfo,
                                                      sizeof(basicInfo)) &&
        Matches(basicInfo.CreationTime, expectedShifted) &&
        Matches(basicInfo.LastAccessTime, expectedShifted) &&
        Matches(basicInfo.LastWriteTime, expectedShifted);

    CloseHandle(file);

    WIN32_FILE_ATTRIBUTE_DATA attr{};
    const bool attrOk = GetFileAttributesExW(tempName, GetFileExInfoStandard, &attr) &&
        CheckTriplet(attr.ftCreationTime, attr.ftLastAccessTime, attr.ftLastWriteTime, expectedShifted);

    WIN32_FIND_DATAW findData{};
    HANDLE search = FindFirstFileW(tempName, &findData);
    const bool findOk = search != INVALID_HANDLE_VALUE &&
        CheckTriplet(findData.ftCreationTime, findData.ftLastAccessTime, findData.ftLastWriteTime,
                     expectedShifted);
    if (search != INVALID_HANDLE_VALUE) {
        FindClose(search);
    }

    WIN32_FIND_DATAW findExData{};
    HANDLE searchEx = FindFirstFileExW(tempName, FindExInfoStandard, &findExData,
                                       FindExSearchNameMatch, nullptr, 0);
    const bool findExOk = searchEx != INVALID_HANDLE_VALUE &&
        CheckTriplet(findExData.ftCreationTime, findExData.ftLastAccessTime,
                     findExData.ftLastWriteTime, expectedShifted);
    if (searchEx != INVALID_HANDLE_VALUE) {
        FindClose(searchEx);
    }

    // Native path query: the route a program takes after bypassing kernel32.
    bool nativeAttrOk = false;
    {
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        using ToNtPathFn = BOOLEAN(NTAPI*)(PCWSTR, PUNICODE_STRING, PWSTR*, PVOID);
        using NtQueryAttributesFn = NTSTATUS(NTAPI*)(PVOID, PVOID);
        auto toNtPath = nt ? reinterpret_cast<ToNtPathFn>(GetProcAddress(nt, "RtlDosPathNameToNtPathName_U")) : nullptr;
        auto queryAttrs = nt ? reinterpret_cast<NtQueryAttributesFn>(GetProcAddress(nt, "NtQueryAttributesFile")) : nullptr;
        if (toNtPath != nullptr && queryAttrs != nullptr) {
            UNICODE_STRING ntPath{};
            if (toNtPath(tempName, &ntPath, nullptr, nullptr)) {
                OBJECT_ATTRIBUTES attributes{};
                attributes.Length = sizeof(attributes);
                attributes.ObjectName = &ntPath;
                attributes.Attributes = OBJ_CASE_INSENSITIVE;
                FILE_BASIC_INFORMATION info{};
                if (queryAttrs(&attributes, &info) >= 0) {
                    nativeAttrOk = Matches(info.CreationTime, expectedShifted) &&
                                   Matches(info.LastAccessTime, expectedShifted) &&
                                   Matches(info.LastWriteTime, expectedShifted);
                }
            }
        }
    }

    // Native directory enumeration: timestamps live inside opaque records.
    bool nativeDirOk = false;
    {
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        using NtQueryDirFn = NTSTATUS(NTAPI*)(HANDLE, HANDLE, PVOID, PVOID, PIO_STATUS_BLOCK,
                                              PVOID, ULONG, FILE_INFORMATION_CLASS, BOOLEAN,
                                              PUNICODE_STRING, BOOLEAN);
        auto queryDir = nt ? reinterpret_cast<NtQueryDirFn>(GetProcAddress(nt, "NtQueryDirectoryFile")) : nullptr;
        std::wstring directory(tempName);
        const std::size_t slash = directory.find_last_of(L"\\/");
        if (queryDir != nullptr && slash != std::wstring::npos) {
            const std::wstring leaf = directory.substr(slash + 1);
            directory.resize(slash);
            HANDLE dirHandle = CreateFileW(directory.c_str(), FILE_LIST_DIRECTORY,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (dirHandle != INVALID_HANDLE_VALUE) {
                std::vector<unsigned char> buffer(65536);
                IO_STATUS_BLOCK ioStatus{};
                UNICODE_STRING mask{};
                mask.Buffer = const_cast<PWSTR>(leaf.c_str());
                mask.Length = static_cast<USHORT>(leaf.size() * sizeof(wchar_t));
                mask.MaximumLength = mask.Length;
                // FileDirectoryInformation: times at 8/16/24, FileNameLength at 60,
                // name at 64 -- a simple, stable layout for verification.
                const NTSTATUS status = queryDir(dirHandle, nullptr, nullptr, nullptr, &ioStatus,
                                                 buffer.data(), static_cast<ULONG>(buffer.size()),
                                                 FileDirectoryInformation, FALSE, &mask, TRUE);
                if (status >= 0) {
                    std::size_t offset = 0;
                    const std::size_t available = static_cast<std::size_t>(ioStatus.Information);
                    while (offset + 64 <= available) {
                        const unsigned char* record = buffer.data() + offset;
                        const ULONG next = *reinterpret_cast<const ULONG*>(record);
                        const ULONG nameLength = *reinterpret_cast<const ULONG*>(record + 60);
                        const std::size_t chars = nameLength / sizeof(wchar_t);
                        if (chars == leaf.size() &&
                            _wcsnicmp(reinterpret_cast<const wchar_t*>(record + 64), leaf.c_str(), chars) == 0) {
                            nativeDirOk =
                                Matches(*reinterpret_cast<const LARGE_INTEGER*>(record + 8), expectedShifted) &&
                                Matches(*reinterpret_cast<const LARGE_INTEGER*>(record + 16), expectedShifted) &&
                                Matches(*reinterpret_cast<const LARGE_INTEGER*>(record + 24), expectedShifted);
                            break;
                        }
                        if (next == 0) {
                            break;
                        }
                        offset += next;
                    }
                }
                CloseHandle(dirHandle);
            }
        }
    }

    // Handle-based directory enumeration: explorer-style listings read times
    // through this call instead of FindFirstFile.
    bool handleExDirOk = false;
    {
        std::wstring directory(tempName);
        const std::size_t slash = directory.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            const std::wstring leaf = directory.substr(slash + 1);
            directory.resize(slash);
            HANDLE dirHandle = CreateFileW(directory.c_str(), FILE_LIST_DIRECTORY,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (dirHandle != INVALID_HANDLE_VALUE) {
                std::vector<unsigned char> buffer(65536);
                // FileFullDirectoryInfo: times at 8/16/24, FileNameLength at 60,
                // EaSize at 64, name at 68.
                if (GetFileInformationByHandleEx(dirHandle, FileFullDirectoryInfo, buffer.data(),
                                                 static_cast<DWORD>(buffer.size()))) {
                    std::size_t offset = 0;
                    while (offset + 68 <= buffer.size()) {
                        const unsigned char* record = buffer.data() + offset;
                        const ULONG next = *reinterpret_cast<const ULONG*>(record);
                        const ULONG nameLength = *reinterpret_cast<const ULONG*>(record + 60);
                        const std::size_t chars = nameLength / sizeof(wchar_t);
                        if (chars == leaf.size() &&
                            _wcsnicmp(reinterpret_cast<const wchar_t*>(record + 68), leaf.c_str(), chars) == 0) {
                            handleExDirOk =
                                Matches(*reinterpret_cast<const LARGE_INTEGER*>(record + 8), expectedShifted) &&
                                Matches(*reinterpret_cast<const LARGE_INTEGER*>(record + 16), expectedShifted) &&
                                Matches(*reinterpret_cast<const LARGE_INTEGER*>(record + 24), expectedShifted);
                            break;
                        }
                        if (next == 0) {
                            break;
                        }
                        offset += next;
                    }
                }
                CloseHandle(dirHandle);
            }
        }
    }

    // Clock consistency: the creation instant must land on the virtual timeline,
    // not on the real one. A frozen clock can sit slightly earlier than the
    // process start, so compare against a day-scale tolerance instead of "<= now".
    bool processTimesOk = false;
    {
        FILETIME creation{}, exitTime{}, kernelTime{}, userTime{};
        FILETIME virtualNow{};
        GetSystemTimeAsFileTime(&virtualNow);
        if (GetProcessTimes(GetCurrentProcess(), &creation, &exitTime, &kernelTime, &userTime)) {
            const std::int64_t delta = Bits(creation) - Bits(virtualNow);
            const std::int64_t magnitude = delta < 0 ? -delta : delta;
            processTimesOk = Bits(creation) != 0 && magnitude < 2 * kTicksPerDay;
        }
    }

    DeleteFileW(tempName);

    std::printf("injected probe (offset %lld days): clock=%s systemfiletime=%s crt_time=%s GetFileTime=%s "
                "handleinfo=%s basicinfo=%s attributes=%s enumeration=%s findex=%s nativeattr=%s nativedir=%s "
                "handleexdir=%s processtimes=%s\n",
        offsetDays,
        systemOk ? "PASS" : "FAIL",
        systemFileTimeOk ? "PASS" : "FAIL",
        crtTimeOk ? "PASS" : "FAIL",
        handleOk ? "PASS" : "FAIL",
        handleInfoOk ? "PASS" : "FAIL",
        basicOk ? "PASS" : "FAIL",
        attrOk ? "PASS" : "FAIL",
        findOk ? "PASS" : "FAIL",
        findExOk ? "PASS" : "FAIL",
        nativeAttrOk ? "PASS" : "FAIL",
        nativeDirOk ? "PASS" : "FAIL",
        handleExDirOk ? "PASS" : "FAIL",
        processTimesOk ? "PASS" : "FAIL");

    return systemOk && systemFileTimeOk && crtTimeOk && handleOk && handleInfoOk && basicOk &&
           attrOk && findOk && findExOk && nativeAttrOk && nativeDirOk && handleExDirOk &&
           processTimesOk ? 0 : 1;
}
