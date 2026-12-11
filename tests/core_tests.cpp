#include "chronoshift/time_shift.h"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdint>

namespace {
constexpr std::int64_t ticksPerDay = 864000000000LL;
std::uint64_t Bits(const FILETIME& value)
{
    std::uint64_t result{};
    std::memcpy(&result, &value, sizeof(result));
    return result;
}
FILETIME Make(std::uint64_t value)
{
    FILETIME result{};
    std::memcpy(&result, &value, sizeof(result));
    return result;
}
}

int wmain()
{
    using namespace std::chrono;
    int failures = 0;
    const auto check = [&](bool success, const char* name) {
        std::printf("%s: %s\n", name, success ? "PASS" : "FAIL");
        failures += success ? 0 : 1;
    };
    check(!chronoshift::InstallFileTimeHooks(), "reject installation before configuration");
    check(!chronoshift::ConfigureVirtualDate(2023, 2, 29), "reject invalid leap day");
    check(!chronoshift::ConfigureVirtualDate(2022, 13, 1), "reject invalid month");
    check(!chronoshift::ConfigureVirtualDate(1600, 12, 31), "reject pre-FILETIME date");

    SYSTEMTIME now{};
    GetLocalTime(&now);
    const sys_days today = year{now.wYear}/month{now.wMonth}/day{now.wDay};
    const sys_days targets[] = {today - days{1531}, today, today + days{7},
                                sys_days{year{2024}/February/29}};
    for (sys_days target : targets) {
        const year_month_day calendar{target};
        check(chronoshift::ConfigureVirtualDate(int(calendar.year()),
              unsigned(calendar.month()), unsigned(calendar.day())), "configure calendar target");
        const auto expectedDays = (target - today).count();
        check(chronoshift::GetShiftDays() == expectedDays, "exact calendar-day difference");
        // Stable timestamps well within FILETIME range, including subsecond ticks.
        constexpr std::uint64_t original = 133000000000000123ULL;
        constexpr std::uint64_t separation = 987654321ULL;
        FILETIME first = Make(original);
        FILETIME second = Make(original + separation);
        chronoshift::ShiftFileTime(&first);
        chronoshift::ShiftFileTime(&second);
        const auto expected = static_cast<std::uint64_t>(
            static_cast<std::int64_t>(original) + expectedDays * ticksPerDay);
        check(Bits(first) == expected, "exact offset including subsecond precision");
        check(Bits(second) - Bits(first) == separation, "preserve order and interval");
        chronoshift::ShiftFileTime(nullptr);
    }
    std::printf("Failures: %d\n", failures);
    return failures == 0 ? 0 : 1;
}
