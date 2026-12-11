#include "chronoshift/time_shift.h"

#include <cstdio>
#include <cwchar>

namespace {

bool MatchesShift(FILETIME original, const FILETIME& observed)
{
    chronoshift::ShiftFileTime(&original);
    return original.dwLowDateTime == observed.dwLowDateTime &&
           original.dwHighDateTime == observed.dwHighDateTime;
}

bool MatchesShift(LARGE_INTEGER original, const FILETIME& observed)
{
    FILETIME value{};
    value.dwLowDateTime = original.LowPart;
    value.dwHighDateTime = static_cast<DWORD>(original.HighPart);
    return MatchesShift(value, observed);
}

bool CheckThreeTimes(const FILETIME& creation, const FILETIME& access, const FILETIME& write,
                     const FILETIME& expectedCreation, const FILETIME& expectedAccess,
                     const FILETIME& expectedWrite)
{
    return MatchesShift(expectedCreation, creation) && MatchesShift(expectedAccess, access) &&
           MatchesShift(expectedWrite, write);
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc != 2) {
        std::fwprintf(stderr, L"Usage: hook_demo.exe YYYY-MM-DD\n");
        return 2;
    }

    int year = 0;
    int month = 0;
    int day = 0;
    if (swscanf(argv[1], L"%d-%d-%d", &year, &month, &day) != 3 ||
        !chronoshift::ConfigureVirtualDate(year, month, day)) {
        std::fwprintf(stderr, L"Invalid virtual date.\n");
        return 2;
    }

    wchar_t tempDirectory[MAX_PATH]{};
    wchar_t tempPath[MAX_PATH]{};
    if (GetTempPathW(MAX_PATH, tempDirectory) == 0 ||
        GetTempFileNameW(tempDirectory, L"csh", 0, tempPath) == 0) {
        std::fwprintf(stderr, L"Could not create a temporary test file (error %lu).\n", GetLastError());
        return 1;
    }

    HANDLE file = CreateFileW(tempPath, GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        DeleteFileW(tempPath);
        std::fwprintf(stderr, L"Could not open the temporary test file (error %lu).\n", GetLastError());
        return 1;
    }

    SYSTEMTIME originalLocalTime{};
    GetLocalTime(&originalLocalTime);
    FILETIME originalCreation{};
    FILETIME originalAccess{};
    FILETIME originalWrite{};
    BY_HANDLE_FILE_INFORMATION originalHandleInfo{};
    FILE_BASIC_INFO originalBasicInfo{};
    if (!GetFileTime(file, &originalCreation, &originalAccess, &originalWrite) ||
        !GetFileInformationByHandle(file, &originalHandleInfo) ||
        !GetFileInformationByHandleEx(file, FileBasicInfo, &originalBasicInfo, sizeof(originalBasicInfo))) {
        CloseHandle(file);
        DeleteFileW(tempPath);
        std::fwprintf(stderr, L"Could not read original file times (error %lu).\n", GetLastError());
        return 1;
    }

    if (!chronoshift::InstallFileTimeHooks()) {
        CloseHandle(file);
        DeleteFileW(tempPath);
        std::fwprintf(stderr, L"Could not install in-process IAT hooks.\n");
        return 1;
    }

    FILETIME observedCreation{};
    FILETIME observedAccess{};
    FILETIME observedWrite{};
    BY_HANDLE_FILE_INFORMATION observedHandleInfo{};
    FILE_BASIC_INFO observedBasicInfo{};
    WIN32_FILE_ATTRIBUTE_DATA observedAttributeData{};
    WIN32_FIND_DATAW observedFindData{};
    WIN32_FIND_DATAW observedFindExData{};

    SYSTEMTIME virtualLocalTime{};
    GetLocalTime(&virtualLocalTime);
    const bool localTimeOk = virtualLocalTime.wYear == year && virtualLocalTime.wMonth == month &&
        virtualLocalTime.wDay == day && virtualLocalTime.wHour == originalLocalTime.wHour &&
        virtualLocalTime.wMinute == originalLocalTime.wMinute && virtualLocalTime.wSecond == originalLocalTime.wSecond;

    const bool handleTimeOk = GetFileTime(file, &observedCreation, &observedAccess, &observedWrite) &&
        CheckThreeTimes(observedCreation, observedAccess, observedWrite,
                        originalCreation, originalAccess, originalWrite);
    const bool handleInfoOk = GetFileInformationByHandle(file, &observedHandleInfo) &&
        CheckThreeTimes(observedHandleInfo.ftCreationTime, observedHandleInfo.ftLastAccessTime,
                        observedHandleInfo.ftLastWriteTime, originalHandleInfo.ftCreationTime,
                        originalHandleInfo.ftLastAccessTime, originalHandleInfo.ftLastWriteTime);
    const bool basicInfoOk = GetFileInformationByHandleEx(file, FileBasicInfo, &observedBasicInfo,
                                                          sizeof(observedBasicInfo)) &&
        MatchesShift(originalBasicInfo.CreationTime, *reinterpret_cast<FILETIME*>(&observedBasicInfo.CreationTime)) &&
        MatchesShift(originalBasicInfo.LastAccessTime, *reinterpret_cast<FILETIME*>(&observedBasicInfo.LastAccessTime)) &&
        MatchesShift(originalBasicInfo.LastWriteTime, *reinterpret_cast<FILETIME*>(&observedBasicInfo.LastWriteTime));
    const bool attributeOk = GetFileAttributesExW(tempPath, GetFileExInfoStandard, &observedAttributeData) &&
        CheckThreeTimes(observedAttributeData.ftCreationTime, observedAttributeData.ftLastAccessTime,
                        observedAttributeData.ftLastWriteTime, originalCreation, originalAccess, originalWrite);

    HANDLE find = FindFirstFileW(tempPath, &observedFindData);
    const bool findOk = find != INVALID_HANDLE_VALUE &&
        CheckThreeTimes(observedFindData.ftCreationTime, observedFindData.ftLastAccessTime,
                        observedFindData.ftLastWriteTime, originalCreation, originalAccess, originalWrite);
    if (find != INVALID_HANDLE_VALUE) {
        FindClose(find);
    }

    HANDLE findEx = FindFirstFileExW(tempPath, FindExInfoStandard, &observedFindExData,
                                     FindExSearchNameMatch, nullptr, 0);
    const bool findExOk = findEx != INVALID_HANDLE_VALUE &&
        CheckThreeTimes(observedFindExData.ftCreationTime, observedFindExData.ftLastAccessTime,
                        observedFindExData.ftLastWriteTime, originalCreation, originalAccess, originalWrite);
    if (findEx != INVALID_HANDLE_VALUE) {
        FindClose(findEx);
    }

    std::printf("Configured date offset: %lld days\n", chronoshift::GetShiftDays());
    std::printf("Patched import slots: %lu\n", chronoshift::GetPatchedImportCount());
    std::printf("GetLocalTime: %s (observed %04u-%02u-%02u, expected %04d-%02d-%02d)\n",
        localTimeOk ? "PASS" : "FAIL", virtualLocalTime.wYear, virtualLocalTime.wMonth,
        virtualLocalTime.wDay, year, month, day);
    std::printf("GetFileTime: %s\n", handleTimeOk ? "PASS" : "FAIL");
    std::printf("GetFileInformationByHandle: %s\n", handleInfoOk ? "PASS" : "FAIL");
    std::printf("GetFileInformationByHandleEx(FileBasicInfo): %s\n", basicInfoOk ? "PASS" : "FAIL");
    std::printf("GetFileAttributesExW: %s\n", attributeOk ? "PASS" : "FAIL");
    std::printf("FindFirstFileW: %s\n", findOk ? "PASS" : "FAIL");
    std::printf("FindFirstFileExW: %s\n", findExOk ? "PASS" : "FAIL");

    CloseHandle(file);
    DeleteFileW(tempPath);
    return localTimeOk && handleTimeOk && handleInfoOk && basicInfoOk && attributeOk && findOk && findExOk ? 0 : 1;
}
