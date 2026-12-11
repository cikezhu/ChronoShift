#pragma once

#ifndef _WIN32
#error ChronoShift requires Windows.
#endif

#include <windows.h>

namespace chronoshift {

// Configure the target local date/time. File timestamps receive the fixed whole-day
// offset; system-clock APIs either freeze at the selected instant or continue ticking.
[[nodiscard]] bool ConfigureVirtualDateTime(int year, int month, int day,
                                            int hour, int minute, int second,
                                            int millisecond, bool ticking) noexcept;
[[nodiscard]] bool ConfigureVirtualDate(int year, int month, int day) noexcept;

// Virtualize monotonic counters (GetTickCount / GetTickCount64) by the same
// offset as the wall clock. Off by default: shifting uptime changes the meaning
// of timeouts, animations and elapsed-time logic.
void EnableTickVirtualization(bool enabled) noexcept;

// Drop every virtualized time source back to real values N seconds after the
// target process starts (RunAsDate's /returntime). Zero means "never restore".
void SetRestoreAfterSeconds(unsigned long seconds) noexcept;

// Install IAT hooks in modules already loaded in the current process. Calls to
// LoadLibrary/LoadLibraryEx are also hooked to patch subsequently loaded modules.
// This is intentionally opt-in and does not inject into or alter other processes.
[[nodiscard]] bool InstallFileTimeHooks() noexcept;

[[nodiscard]] long long GetShiftDays() noexcept;

// Number of import address slots successfully replaced by the current hook installation.
[[nodiscard]] unsigned long GetPatchedImportCount() noexcept;

// Apply the configured offset to a FILETIME value. This is also exposed for
// callers that want to verify results in a test harness.
void ShiftFileTime(FILETIME* value) noexcept;

} // namespace chronoshift
