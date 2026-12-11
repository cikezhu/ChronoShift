#include "chronoshift/time_shift.h"

#include <cstdlib>
#include <cwchar>
#include <iterator>

extern "C" __declspec(dllexport) DWORD WINAPI ChronoShiftInitialize(LPVOID)
{
    wchar_t dateValue[64]{};
    wchar_t timeValue[64]{};
    wchar_t tickingValue[8]{};
    const DWORD dateLength = GetEnvironmentVariableW(L"CHRONOSHIFT_DATE", dateValue, static_cast<DWORD>(std::size(dateValue)));
    const DWORD timeLength = GetEnvironmentVariableW(L"CHRONOSHIFT_TIME", timeValue, static_cast<DWORD>(std::size(timeValue)));
    const DWORD tickingLength = GetEnvironmentVariableW(L"CHRONOSHIFT_TICKING", tickingValue, static_cast<DWORD>(std::size(tickingValue)));
    if (dateLength == 0 || dateLength >= std::size(dateValue) ||
        timeLength == 0 || timeLength >= std::size(timeValue) ||
        tickingLength == 0 || tickingLength >= std::size(tickingValue)) return 0;

    int year = 0, month = 0, day = 0;
    int hour = 0, minute = 0, second = 0, millisecond = 0;
    if (swscanf(dateValue, L"%d-%d-%d", &year, &month, &day) != 3) return 0;
    // The GUI uses HH:MM:SS; accept an optional .mmm fraction for callers that
    // need sub-second precision.
    if (swscanf(timeValue, L"%d:%d:%d.%d", &hour, &minute, &second, &millisecond) != 4 &&
        swscanf(timeValue, L"%d:%d:%d", &hour, &minute, &second) != 3) return 0;
    const bool ticking = tickingValue[0] == L'1';
    wchar_t tickValue[8]{};
    const DWORD tickLength = GetEnvironmentVariableW(L"CHRONOSHIFT_TICK", tickValue, static_cast<DWORD>(std::size(tickValue)));
    const bool virtualizeTicks = tickLength != 0 && tickLength < std::size(tickValue) && tickValue[0] == L'1';
    if (!chronoshift::ConfigureVirtualDateTime(year, month, day, hour, minute,
                                               second, millisecond, ticking)) return 0;
    chronoshift::EnableTickVirtualization(virtualizeTicks);
    // Optional: drop back to the real clock N seconds after the target starts.
    wchar_t returnValue[16]{};
    const DWORD returnLength = GetEnvironmentVariableW(L"CHRONOSHIFT_RETURN_AFTER", returnValue, static_cast<DWORD>(std::size(returnValue)));
    if (returnLength != 0 && returnLength < std::size(returnValue)) {
        const long seconds = wcstol(returnValue, nullptr, 10);
        if (seconds > 0) {
            chronoshift::SetRestoreAfterSeconds(static_cast<unsigned long>(seconds));
        }
    }
    return chronoshift::InstallFileTimeHooks() ? 1 : 0;
}
