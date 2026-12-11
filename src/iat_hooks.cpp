#include "chronoshift/time_shift.h"
#include "MinHook.h"

#include <tlhelp32.h>
#include <winternl.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace chronoshift {
namespace {

constexpr std::uint64_t kFileTimeTicksPerDay = 864000000000ULL;
std::atomic<long long> g_shiftDays{0};
std::atomic<long long> g_shiftTicks{0};
std::atomic<long long> g_clockShiftTicks{0};
std::atomic<unsigned long long> g_frozenClockTicks{0};

// /returntime: once the deadline passes, every virtualized source reports real
// values again. Timed on QueryPerformanceCounter because GetTickCount itself may
// be virtualized.
std::atomic<unsigned long> g_restoreAfterSeconds{0};
std::atomic<unsigned long long> g_startMilliseconds{0};

unsigned long long NowMilliseconds() noexcept
{
    static LARGE_INTEGER frequency{};
    if (frequency.QuadPart == 0) {
        QueryPerformanceFrequency(&frequency);
    }
    if (frequency.QuadPart == 0) {
        return 0;
    }
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<unsigned long long>(counter.QuadPart * 1000ULL / frequency.QuadPart);
}

bool RestoreDeadlinePassed() noexcept
{
    const unsigned long seconds = g_restoreAfterSeconds.load(std::memory_order_acquire);
    if (seconds == 0) {
        return false;
    }
    const unsigned long long start = g_startMilliseconds.load(std::memory_order_acquire);
    if (start == 0) {
        return false;
    }
    return NowMilliseconds() - start >= static_cast<unsigned long long>(seconds) * 1000ULL;
}

long long ActiveShiftTicks() noexcept
{
    if (RestoreDeadlinePassed()) {
        return 0;
    }
    return g_shiftTicks.load(std::memory_order_acquire);
}

long long ActiveShiftDays() noexcept
{
    if (RestoreDeadlinePassed()) {
        return 0;
    }
    return g_shiftDays.load(std::memory_order_acquire);
}
std::atomic<bool> g_clockTicking{true};
std::atomic<bool> g_configured{false};
std::atomic<bool> g_installed{false};
std::atomic<bool> g_inlineInstalled{false};
std::atomic<unsigned long> g_patchedImportCount{0};
std::atomic_flag g_patchActive = ATOMIC_FLAG_INIT;

// Some Win32 file-time APIs are thin wrappers over NtQueryInformationFile. Once
// both layers are hooked, a single logical query would be shifted twice. The
// Win32 hooks raise this flag while the underlying call runs so the native hook
// knows the value was already handled on the way out.
thread_local int g_nativeShiftSuppressed = 0;

struct NativeShiftScope {
    NativeShiftScope() noexcept { ++g_nativeShiftSuppressed; }
    ~NativeShiftScope() noexcept { --g_nativeShiftSuppressed; }
    NativeShiftScope(const NativeShiftScope&) = delete;
    NativeShiftScope& operator=(const NativeShiftScope&) = delete;
};

// ---------------------------------------------------------------------------
// Diagnostic trace
//
// When CHRONOSHIFT_TRACE_FILE is set, every hooked entry point records one line
// per (API, calling module) pair. This answers "which time API does the target
// actually use" with evidence instead of guesswork.
// ---------------------------------------------------------------------------

constexpr int kTraceSlots = 128;
char g_traceKeys[kTraceSlots][96]{};
std::atomic<int> g_traceCount{0};

#if defined(_MSC_VER)
#define CHRONOSHIFT_RETURN_ADDRESS() _ReturnAddress()
#else
#define CHRONOSHIFT_RETURN_ADDRESS() __builtin_return_address(0)
#endif

const char* ModuleNameForAddress(void* caller) noexcept
{
    HMODULE owner = nullptr;
    if (caller == nullptr ||
        !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(caller), &owner) ||
        owner == nullptr) {
        return "?";
    }
    static char names[kTraceSlots][64]{};
    static HMODULE cached[kTraceSlots]{};
    static std::atomic<int> nextSlot{0};
    for (int i = 0; i < kTraceSlots; ++i) {
        if (cached[i] == owner) {
            return names[i];
        }
    }
    const int slot = nextSlot.fetch_add(1) % kTraceSlots;
    wchar_t path[MAX_PATH]{};
    char narrow[64]{};
    if (GetModuleFileNameW(owner, path, MAX_PATH) != 0) {
        const wchar_t* leaf = std::wcsrchr(path, L'\\');
        leaf = leaf == nullptr ? path : leaf + 1;
        WideCharToMultiByte(CP_UTF8, 0, leaf, -1, narrow, sizeof(narrow), nullptr, nullptr);
    }
    std::strncpy(names[slot], narrow[0] != '\0' ? narrow : "?", sizeof(names[slot]) - 1);
    cached[slot] = owner;
    return names[slot];
}

// Resolved once: forcing every hooked call through GetEnvironmentVariableW made
// the trace build unusable for hot APIs (NtQuerySystemInformation and friends).
// 0 = not yet probed, 1 = enabled, 2 = disabled.
std::atomic<int> g_traceState{0};
wchar_t g_tracePath[MAX_PATH]{};

bool TraceEnabled() noexcept
{
    const int state = g_traceState.load(std::memory_order_acquire);
    if (state != 0) {
        return state == 1;
    }
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetEnvironmentVariableW(L"CHRONOSHIFT_TRACE_FILE", path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        g_traceState.store(2, std::memory_order_release);
        return false;
    }
    std::wcsncpy(g_tracePath, path, MAX_PATH - 1);
    g_tracePath[MAX_PATH - 1] = L'\0';
    g_traceState.store(1, std::memory_order_release);
    return true;
}

void TraceHit(const char* api, void* caller) noexcept
{
    if (!TraceEnabled()) {
        return;
    }
    const wchar_t* path = g_tracePath;
    const char* module = ModuleNameForAddress(caller);

    char key[96]{};
    std::snprintf(key, sizeof(key), "%s|%s", api, module);
    const int count = g_traceCount.load(std::memory_order_acquire);
    for (int i = 0; i < count && i < kTraceSlots; ++i) {
        if (std::strcmp(g_traceKeys[i], key) == 0) {
            return; // already recorded
        }
    }
    if (count >= kTraceSlots) {
        return;
    }
    int expected = count;
    if (!g_traceCount.compare_exchange_strong(expected, count + 1)) {
        return;
    }
    std::strncpy(g_traceKeys[count], key, sizeof(g_traceKeys[count]) - 1);

    HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    char line[160]{};
    const int length = std::snprintf(line, sizeof(line), "%s|%s\n", api, module);
    DWORD written = 0;
    WriteFile(file, line, static_cast<DWORD>(length), &written, nullptr);
    CloseHandle(file);
}

using GetSystemTimeFn = VOID(WINAPI*)(LPSYSTEMTIME);
using GetLocalTimeFn = VOID(WINAPI*)(LPSYSTEMTIME);
using GetSystemTimeAsFileTimeFn = VOID(WINAPI*)(LPFILETIME);
using GetSystemTimePreciseAsFileTimeFn = VOID(WINAPI*)(LPFILETIME);
using NtQuerySystemTimeFn = NTSTATUS(NTAPI*)(PLARGE_INTEGER);
using NtQueryInformationFileFn = NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
using NtQueryDirectoryFileFn = NTSTATUS(NTAPI*)(HANDLE, HANDLE, PVOID, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS, BOOLEAN, PUNICODE_STRING, BOOLEAN);
// NtQueryDirectoryFileEx replaces the RestartScan flag with a QueryFlags ULONG.
using NtQueryDirectoryFileExFn = NTSTATUS(NTAPI*)(HANDLE, HANDLE, PVOID, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS, ULONG, PUNICODE_STRING);
// Path-based native attribute queries. Both take OBJECT_ATTRIBUTES first; the
// output buffer layout differs, so the parameters stay opaque here.
using NtQueryAttributesFileFn = NTSTATUS(NTAPI*)(PVOID, PVOID);
using NtQueryFullAttributesFileFn = NTSTATUS(NTAPI*)(PVOID, PVOID);
// _ftime/_ftime64 fill a timeb struct whose first field is a time_t second
// count. The tail differs between 32/64-bit CRTs, but only the leading time_t
// needs shifting, so the pointer stays untyped.
using FtimeFn = void(__cdecl*)(void*);
using RtlGetSystemTimePreciseFn = VOID(NTAPI*)(PLARGE_INTEGER);
using GetFileTimeFn = BOOL(WINAPI*)(HANDLE, LPFILETIME, LPFILETIME, LPFILETIME);
using GetFileAttributesExAFn = BOOL(WINAPI*)(LPCSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
using GetFileAttributesExWFn = BOOL(WINAPI*)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
using FindFirstFileAFn = HANDLE(WINAPI*)(LPCSTR, LPWIN32_FIND_DATAA);
using FindFirstFileWFn = HANDLE(WINAPI*)(LPCWSTR, LPWIN32_FIND_DATAW);
using FindFirstFileExAFn = HANDLE(WINAPI*)(LPCSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD);
using FindFirstFileExWFn = HANDLE(WINAPI*)(LPCWSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD);
using FindNextFileAFn = BOOL(WINAPI*)(HANDLE, LPWIN32_FIND_DATAA);
using FindNextFileWFn = BOOL(WINAPI*)(HANDLE, LPWIN32_FIND_DATAW);
using GetFileInformationByHandleFn = BOOL(WINAPI*)(HANDLE, LPBY_HANDLE_FILE_INFORMATION);
using GetFileInformationByHandleExFn = BOOL(WINAPI*)(HANDLE, FILE_INFO_BY_HANDLE_CLASS, LPVOID, DWORD);
using LoadLibraryAFn = HMODULE(WINAPI*)(LPCSTR);
using LoadLibraryWFn = HMODULE(WINAPI*)(LPCWSTR);
using LoadLibraryExAFn = HMODULE(WINAPI*)(LPCSTR, HANDLE, DWORD);
using LoadLibraryExWFn = HMODULE(WINAPI*)(LPCWSTR, HANDLE, DWORD);
using CreateProcessAFn = BOOL(WINAPI*)(LPCSTR, LPSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES,
                                       BOOL, DWORD, LPVOID, LPCSTR, LPSTARTUPINFOA, LPPROCESS_INFORMATION);
using CreateProcessWFn = BOOL(WINAPI*)(LPCWSTR, LPWSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES,
                                       BOOL, DWORD, LPVOID, LPCWSTR, LPSTARTUPINFOW, LPPROCESS_INFORMATION);
using GetTickCountFn = DWORD(WINAPI*)(VOID);
using GetTickCount64Fn = ULONGLONG(WINAPI*)(VOID);
using GetTimesFn = BOOL(WINAPI*)(HANDLE, LPFILETIME, LPFILETIME, LPFILETIME, LPFILETIME);
using NtQuerySystemInformationFn = NTSTATUS(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
using CrtTimeFn = std::int64_t(__cdecl*)(std::int64_t*);

GetSystemTimeFn g_realGetSystemTime = nullptr;
GetLocalTimeFn g_realGetLocalTime = nullptr;
GetSystemTimeAsFileTimeFn g_realGetSystemTimeAsFileTime = nullptr;
GetSystemTimePreciseAsFileTimeFn g_realGetSystemTimePreciseAsFileTime = nullptr;
NtQuerySystemTimeFn g_realNtQuerySystemTime = nullptr;
NtQueryInformationFileFn g_realNtQueryInformationFile = nullptr;
NtQueryDirectoryFileFn g_realNtQueryDirectoryFile = nullptr;
NtQueryDirectoryFileExFn g_realNtQueryDirectoryFileEx = nullptr;
NtQueryAttributesFileFn g_realNtQueryAttributesFile = nullptr;
NtQueryFullAttributesFileFn g_realNtQueryFullAttributesFile = nullptr;
FtimeFn g_realFtime = nullptr;
FtimeFn g_realFtime64 = nullptr;
// The CRT module the clock exports were resolved from; inline hooking has to
// target the same image, which is not always ucrtbase.dll.
HMODULE g_ucrtModule = nullptr;
RtlGetSystemTimePreciseFn g_realRtlGetSystemTimePrecise = nullptr;
GetFileTimeFn g_realGetFileTime = nullptr;
GetFileAttributesExAFn g_realGetFileAttributesExA = nullptr;
GetFileAttributesExWFn g_realGetFileAttributesExW = nullptr;
FindFirstFileAFn g_realFindFirstFileA = nullptr;
FindFirstFileWFn g_realFindFirstFileW = nullptr;
FindFirstFileExAFn g_realFindFirstFileExA = nullptr;
FindFirstFileExWFn g_realFindFirstFileExW = nullptr;
FindNextFileAFn g_realFindNextFileA = nullptr;
FindNextFileWFn g_realFindNextFileW = nullptr;
GetFileInformationByHandleFn g_realGetFileInformationByHandle = nullptr;
GetFileInformationByHandleExFn g_realGetFileInformationByHandleEx = nullptr;
LoadLibraryAFn g_realLoadLibraryA = nullptr;
LoadLibraryWFn g_realLoadLibraryW = nullptr;
LoadLibraryExAFn g_realLoadLibraryExA = nullptr;
LoadLibraryExWFn g_realLoadLibraryExW = nullptr;
CreateProcessAFn g_realCreateProcessA = nullptr;
CreateProcessWFn g_realCreateProcessW = nullptr;
GetTickCountFn g_realGetTickCount = nullptr;
GetTickCount64Fn g_realGetTickCount64 = nullptr;
GetTimesFn g_realGetProcessTimes = nullptr;
GetTimesFn g_realGetThreadTimes = nullptr;
NtQuerySystemInformationFn g_realNtQuerySystemInformation = nullptr;
CrtTimeFn g_realTime = nullptr;
CrtTimeFn g_realTime64 = nullptr;

// Monotonic counters are virtualized only on request: shifting them changes the
// meaning of timeouts and animations, so it stays an explicit opt-in.
std::atomic<bool> g_tickVirtual{false};

// Guards against the A-variant forwarding into the W-variant: one logical
// CreateProcess call must produce exactly one child injection.
thread_local int g_createProcessDepth = 0;

void ShiftFileTimeIfPresent(FILETIME* value) noexcept
{
    if (value != nullptr) {
        ShiftFileTime(value);
    }
}

void ShiftLargeInteger(LARGE_INTEGER* value) noexcept
{
    if (value == nullptr) {
        return;
    }
    FILETIME fileTime{};
    fileTime.dwLowDateTime = value->LowPart;
    fileTime.dwHighDateTime = static_cast<DWORD>(value->HighPart);
    ShiftFileTime(&fileTime);
    value->LowPart = fileTime.dwLowDateTime;
    value->HighPart = static_cast<LONG>(fileTime.dwHighDateTime);
}

void ShiftBasicInfo(FILE_BASIC_INFO* info) noexcept
{
    if (info == nullptr) {
        return;
    }
    ShiftLargeInteger(&info->CreationTime);
    ShiftLargeInteger(&info->LastAccessTime);
    ShiftLargeInteger(&info->LastWriteTime);
    ShiftLargeInteger(&info->ChangeTime);
}

void ShiftNativeBasicInfo(FILE_BASIC_INFORMATION* info) noexcept
{
    if (info == nullptr) {
        return;
    }
    ShiftLargeInteger(&info->CreationTime);
    ShiftLargeInteger(&info->LastAccessTime);
    ShiftLargeInteger(&info->LastWriteTime);
    ShiftLargeInteger(&info->ChangeTime);
}

void ShiftAttributeData(WIN32_FILE_ATTRIBUTE_DATA* data) noexcept
{
    if (data == nullptr) {
        return;
    }
    ShiftFileTime(&data->ftCreationTime);
    ShiftFileTime(&data->ftLastAccessTime);
    ShiftFileTime(&data->ftLastWriteTime);
}

void ShiftFindData(WIN32_FIND_DATAA* data) noexcept
{
    if (data == nullptr) {
        return;
    }
    ShiftFileTime(&data->ftCreationTime);
    ShiftFileTime(&data->ftLastAccessTime);
    ShiftFileTime(&data->ftLastWriteTime);
}

void ShiftFindData(WIN32_FIND_DATAW* data) noexcept
{
    if (data == nullptr) {
        return;
    }
    ShiftFileTime(&data->ftCreationTime);
    ShiftFileTime(&data->ftLastAccessTime);
    ShiftFileTime(&data->ftLastWriteTime);
}

// FILE_NETWORK_OPEN_INFORMATION as returned by NtQueryFullAttributesFile and
// NtQueryInformationFile(FileNetworkOpenInformation). Declared locally so the
// layout does not depend on which SDK headers are installed.
struct NativeNetworkOpenInfo {
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER AllocationSize;
    LARGE_INTEGER EndOfFile;
    ULONG FileAttributes;
};

void ShiftNativeNetworkOpenInfo(NativeNetworkOpenInfo* info) noexcept
{
    if (info == nullptr) {
        return;
    }
    ShiftLargeInteger(&info->CreationTime);
    ShiftLargeInteger(&info->LastAccessTime);
    ShiftLargeInteger(&info->LastWriteTime);
    ShiftLargeInteger(&info->ChangeTime);
}

// Directory enumeration records share one leading layout across
// FileDirectoryInformation / FileFullDirectoryInformation /
// FileBothDirectoryInformation / FileIdBothDirectoryInformation:
//   offset 0  NextEntryOffset
//   offset 8  CreationTime, 16 LastAccessTime, 24 LastWriteTime, 32 ChangeTime
//   offset 60 FileNameLength, name starts at 64
// FileNamesInformation has no timestamps and is skipped.
constexpr std::size_t kDirTimesOffset = 8;
constexpr std::size_t kDirRecordHeader = 64;

// FileNetworkOpenInfo lives in FILE_INFO_BY_HANDLE_CLASS but this SDK's headers
// stop before that entry, so the documented value is used directly.
constexpr int kFileNetworkOpenInfo = 26;

// SYSTEM_TIMEOFDAY_INFORMATION: BootTime at 0, CurrentTime at 8. Both are wall
// clock based, so they take the same shift and uptime stays consistent.
constexpr ULONG kSystemTimeOfDayInformation = 3;
constexpr std::size_t kTimeOfDayShiftedFields = 2;

bool DirectoryRecordsCarryTimes(FILE_INFORMATION_CLASS infoClass) noexcept
{
    switch (infoClass) {
    case FileDirectoryInformation:
    case FileFullDirectoryInformation:
    case FileBothDirectoryInformation:
    case FileIdBothDirectoryInformation:
        return true;
    default:
        return false;
    }
}

void ShiftRecordChain(void* buffer, ULONG length) noexcept
{
    if (buffer == nullptr || length < kDirRecordHeader) {
        return;
    }
    auto* base = static_cast<unsigned char*>(buffer);
    ULONG offset = 0;
    while (offset + kDirRecordHeader <= length) {
        unsigned char* record = base + offset;
        for (std::size_t i = 0; i < 4; ++i) {
            ShiftLargeInteger(reinterpret_cast<LARGE_INTEGER*>(record + kDirTimesOffset + i * 8));
        }
        const ULONG next = *reinterpret_cast<const ULONG*>(record);
        if (next == 0 || next < kDirRecordHeader || offset + next > length) {
            break;
        }
        offset += next;
    }
}

void ShiftDirectoryRecords(void* buffer, ULONG length, FILE_INFORMATION_CLASS infoClass) noexcept
{
    if (!DirectoryRecordsCarryTimes(infoClass)) {
        return;
    }
    ShiftRecordChain(buffer, length);
}

std::uint64_t FileTimeBits(const FILETIME& value) noexcept
{
    ULARGE_INTEGER bits{};
    bits.LowPart = value.dwLowDateTime;
    bits.HighPart = value.dwHighDateTime;
    return bits.QuadPart;
}

void BitsToFileTime(std::uint64_t bits, FILETIME* output) noexcept
{
    ULARGE_INTEGER value{};
    value.QuadPart = bits;
    output->dwLowDateTime = value.LowPart;
    output->dwHighDateTime = value.HighPart;
}

std::uint64_t VirtualClockNow() noexcept
{
    if (!g_clockTicking.load(std::memory_order_acquire)) {
        return g_frozenClockTicks.load(std::memory_order_acquire);
    }
    FILETIME realNow{};
    g_realGetSystemTimeAsFileTime(&realNow);
    const std::uint64_t current = FileTimeBits(realNow);
    const long long delta = RestoreDeadlinePassed() ? 0 : g_clockShiftTicks.load(std::memory_order_acquire);
    if (delta < 0) {
        const auto amount = static_cast<std::uint64_t>(-delta);
        return current < amount ? 0 : current - amount;
    }
    const auto amount = static_cast<std::uint64_t>(delta);
    return current > UINT64_MAX - amount ? UINT64_MAX : current + amount;
}

VOID WINAPI HookGetSystemTime(LPSYSTEMTIME output) noexcept
{
    TraceHit("GetSystemTime", CHRONOSHIFT_RETURN_ADDRESS());
    if (output == nullptr) return;
    FILETIME virtualNow{};
    BitsToFileTime(VirtualClockNow(), &virtualNow);
    FileTimeToSystemTime(&virtualNow, output);
}

VOID WINAPI HookGetLocalTime(LPSYSTEMTIME output) noexcept
{
    TraceHit("GetLocalTime", CHRONOSHIFT_RETURN_ADDRESS());
    if (output == nullptr) return;
    FILETIME virtualNow{};
    SYSTEMTIME utc{};
    BitsToFileTime(VirtualClockNow(), &virtualNow);
    if (FileTimeToSystemTime(&virtualNow, &utc)) {
        SystemTimeToTzSpecificLocalTime(nullptr, &utc, output);
    }
}

VOID WINAPI HookGetSystemTimeAsFileTime(LPFILETIME output) noexcept
{
    TraceHit("GetSystemTimeAsFileTime", CHRONOSHIFT_RETURN_ADDRESS());
    if (output != nullptr) BitsToFileTime(VirtualClockNow(), output);
}

VOID WINAPI HookGetSystemTimePreciseAsFileTime(LPFILETIME output) noexcept
{
    TraceHit("GetSystemTimePreciseAsFileTime", CHRONOSHIFT_RETURN_ADDRESS());
    if (output != nullptr) BitsToFileTime(VirtualClockNow(), output);
}

// Seconds since the Unix epoch, derived from the same virtual clock.
std::uint64_t VirtualUnixSeconds() noexcept
{
    constexpr std::uint64_t kEpochOffset = 116444736000000000ULL;
    const std::uint64_t virtualTicks = VirtualClockNow();
    if (virtualTicks <= kEpochOffset) {
        return 0;
    }
    return (virtualTicks - kEpochOffset) / 10000000ULL;
}

ULONGLONG VirtualTickCount64() noexcept
{
    const ULONGLONG real = g_realGetTickCount64 != nullptr ? g_realGetTickCount64() : 0;
    if (!g_tickVirtual.load(std::memory_order_acquire)) {
        return real;
    }
    const long long shiftTicks = RestoreDeadlinePassed() ? 0 : g_clockShiftTicks.load(std::memory_order_acquire);
    const long long shiftMillis = shiftTicks / 10000;
    if (shiftMillis >= 0) {
        return real + static_cast<ULONGLONG>(shiftMillis);
    }
    const ULONGLONG amount = static_cast<ULONGLONG>(-shiftMillis);
    return real > amount ? real - amount : 0;
}

DWORD WINAPI HookGetTickCount() noexcept
{
    TraceHit("GetTickCount", CHRONOSHIFT_RETURN_ADDRESS());
    return static_cast<DWORD>(VirtualTickCount64());
}

ULONGLONG WINAPI HookGetTickCount64() noexcept
{
    TraceHit("GetTickCount64", CHRONOSHIFT_RETURN_ADDRESS());
    return VirtualTickCount64();
}

// Process and thread creation times are absolute wall-clock instants. Once the
// clock is moved back they would sit in the future, so "now - creation" turns
// negative -- a classic "clock was tampered with" tell. Shift the two instants
// and leave the kernel/user durations alone (they are elapsed time, not dates).
BOOL WINAPI HookGetProcessTimes(HANDLE process, LPFILETIME creation, LPFILETIME exitTime,
                                LPFILETIME kernelTime, LPFILETIME userTime) noexcept
{
    TraceHit("GetProcessTimes", CHRONOSHIFT_RETURN_ADDRESS());
    BOOL ok = FALSE;
    {
        NativeShiftScope scope;
        ok = g_realGetProcessTimes(process, creation, exitTime, kernelTime, userTime);
    }
    if (ok) {
        ShiftFileTimeIfPresent(creation);
        ShiftFileTimeIfPresent(exitTime);
    }
    return ok;
}

BOOL WINAPI HookGetThreadTimes(HANDLE thread, LPFILETIME creation, LPFILETIME exitTime,
                               LPFILETIME kernelTime, LPFILETIME userTime) noexcept
{
    TraceHit("GetThreadTimes", CHRONOSHIFT_RETURN_ADDRESS());
    BOOL ok = FALSE;
    {
        NativeShiftScope scope;
        ok = g_realGetThreadTimes(thread, creation, exitTime, kernelTime, userTime);
    }
    if (ok) {
        ShiftFileTimeIfPresent(creation);
        ShiftFileTimeIfPresent(exitTime);
    }
    return ok;
}

// No trace here on purpose: this is one of the hottest ntdll exports and the
// only class we touch is SystemTimeOfDayInformation.
NTSTATUS NTAPI HookNtQuerySystemInformation(ULONG infoClass, PVOID buffer, ULONG length,
                                            PULONG returnedLength) noexcept
{
    const NTSTATUS status = g_realNtQuerySystemInformation(infoClass, buffer, length, returnedLength);
    if (status >= 0 && infoClass == kSystemTimeOfDayInformation && buffer != nullptr &&
        g_nativeShiftSuppressed == 0 &&
        length >= kTimeOfDayShiftedFields * sizeof(LARGE_INTEGER)) {
        auto* fields = static_cast<LARGE_INTEGER*>(buffer);
        for (std::size_t i = 0; i < kTimeOfDayShiftedFields; ++i) {
            ShiftLargeInteger(&fields[i]);
        }
    }
    return status;
}

std::int64_t __cdecl HookCrtTime(std::int64_t* output) noexcept
{
    TraceHit("time", CHRONOSHIFT_RETURN_ADDRESS());
    const auto value = static_cast<std::int64_t>(VirtualUnixSeconds());
    if (output != nullptr) {
        *output = value;
    }
    return value;
}


NTSTATUS NTAPI HookNtQuerySystemTime(PLARGE_INTEGER output) noexcept
{    TraceHit("NtQuerySystemTime", CHRONOSHIFT_RETURN_ADDRESS());
    if (output == nullptr) return static_cast<NTSTATUS>(0xC000000DL);
    output->QuadPart = static_cast<LONGLONG>(VirtualClockNow());
    return static_cast<NTSTATUS>(0);
}

NTSTATUS NTAPI HookNtQueryInformationFile(HANDLE file, PIO_STATUS_BLOCK io, PVOID output,
                                          ULONG size, FILE_INFORMATION_CLASS infoClass) noexcept
{
    TraceHit("NtQueryInformationFile", CHRONOSHIFT_RETURN_ADDRESS());
    const NTSTATUS status = g_realNtQueryInformationFile(file, io, output, size, infoClass);
    if (status >= 0 && output != nullptr && g_nativeShiftSuppressed == 0) {
        if (infoClass == FileBasicInformation && size >= sizeof(FILE_BASIC_INFORMATION)) {
            ShiftNativeBasicInfo(static_cast<FILE_BASIC_INFORMATION*>(output));
        } else if (infoClass == FileNetworkOpenInformation && size >= sizeof(NativeNetworkOpenInfo)) {
            ShiftNativeNetworkOpenInfo(static_cast<NativeNetworkOpenInfo*>(output));
        } else if (infoClass == FileAllInformation && size >= sizeof(FILE_BASIC_INFORMATION)) {
            // FILE_ALL_INFORMATION begins with FILE_BASIC_INFORMATION.
            ShiftNativeBasicInfo(static_cast<FILE_BASIC_INFORMATION*>(output));
        }
    }
    return status;
}

NTSTATUS NTAPI HookNtQueryAttributesFile(PVOID objectAttributes, PVOID basicInfo) noexcept
{
    TraceHit("NtQueryAttributesFile", CHRONOSHIFT_RETURN_ADDRESS());
    const NTSTATUS status = g_realNtQueryAttributesFile(objectAttributes, basicInfo);
    if (status >= 0 && basicInfo != nullptr && g_nativeShiftSuppressed == 0) {
        ShiftNativeBasicInfo(static_cast<FILE_BASIC_INFORMATION*>(basicInfo));
    }
    return status;
}

NTSTATUS NTAPI HookNtQueryFullAttributesFile(PVOID objectAttributes, PVOID networkOpenInfo) noexcept
{
    TraceHit("NtQueryFullAttributesFile", CHRONOSHIFT_RETURN_ADDRESS());
    const NTSTATUS status = g_realNtQueryFullAttributesFile(objectAttributes, networkOpenInfo);
    if (status >= 0 && networkOpenInfo != nullptr && g_nativeShiftSuppressed == 0) {
        ShiftNativeNetworkOpenInfo(static_cast<NativeNetworkOpenInfo*>(networkOpenInfo));
    }
    return status;
}

NTSTATUS NTAPI HookNtQueryDirectoryFile(HANDLE file, HANDLE event, PVOID apcRoutine, PVOID apcContext,
                                        PIO_STATUS_BLOCK io, PVOID buffer, ULONG length,
                                        FILE_INFORMATION_CLASS infoClass, BOOLEAN returnSingle,
                                        PUNICODE_STRING fileName, BOOLEAN restartScan) noexcept
{
    TraceHit("NtQueryDirectoryFile", CHRONOSHIFT_RETURN_ADDRESS());
    const NTSTATUS status = g_realNtQueryDirectoryFile(file, event, apcRoutine, apcContext, io, buffer,
                                                       length, infoClass, returnSingle, fileName, restartScan);
    if (status >= 0 && g_nativeShiftSuppressed == 0) {
        ShiftDirectoryRecords(buffer, length, infoClass);
    }
    return status;
}

NTSTATUS NTAPI HookNtQueryDirectoryFileEx(HANDLE file, HANDLE event, PVOID apcRoutine, PVOID apcContext,
                                          PIO_STATUS_BLOCK io, PVOID buffer, ULONG length,
                                          FILE_INFORMATION_CLASS infoClass, ULONG queryFlags,
                                          PUNICODE_STRING fileName) noexcept
{
    TraceHit("NtQueryDirectoryFileEx", CHRONOSHIFT_RETURN_ADDRESS());
    const NTSTATUS status = g_realNtQueryDirectoryFileEx(file, event, apcRoutine, apcContext, io, buffer,
                                                         length, infoClass, queryFlags, fileName);
    if (status >= 0 && g_nativeShiftSuppressed == 0) {
        ShiftDirectoryRecords(buffer, length, infoClass);
    }
    return status;
}

// _ftime/_ftime64 report "seconds since 1970" in their leading time_t, so the
// same whole-day offset applies. Only the time field is touched; millitm and
// the timezone/dst hints from the real call stay as Windows reported them.
void __cdecl HookFtimeShared(void* out, FtimeFn original, const char* name, void* caller) noexcept
{
    TraceHit(name, caller);
    if (original == nullptr) {
        return;
    }
    original(out);
    if (out == nullptr || g_nativeShiftSuppressed != 0) {
        return;
    }
    const long long seconds = ActiveShiftDays() * 86400LL;
    if (sizeof(void*) == 8) {
        *static_cast<std::int64_t*>(out) += seconds;
    } else {
        *static_cast<std::int32_t*>(out) += static_cast<std::int32_t>(seconds);
    }
}

void __cdecl HookFtime(void* out) noexcept
{
    HookFtimeShared(out, g_realFtime, "_ftime", CHRONOSHIFT_RETURN_ADDRESS());
}

void __cdecl HookFtime64(void* out) noexcept
{
    HookFtimeShared(out, g_realFtime64, "_ftime64", CHRONOSHIFT_RETURN_ADDRESS());
}

VOID NTAPI HookRtlGetSystemTimePrecise(PLARGE_INTEGER output) noexcept
{
    TraceHit("RtlGetSystemTimePrecise", CHRONOSHIFT_RETURN_ADDRESS());
    if (output != nullptr) {
        output->QuadPart = static_cast<LONGLONG>(VirtualClockNow());
    }
}

BOOL WINAPI HookGetFileTime(HANDLE file, LPFILETIME creation, LPFILETIME access, LPFILETIME write) noexcept
{
    TraceHit("GetFileTime", CHRONOSHIFT_RETURN_ADDRESS());
    BOOL ok = FALSE;
    {
        NativeShiftScope scope;
        ok = g_realGetFileTime(file, creation, access, write);
    }
    if (ok) {
        ShiftFileTimeIfPresent(creation);
        ShiftFileTimeIfPresent(access);
        ShiftFileTimeIfPresent(write);
    }
    return ok;
}

BOOL WINAPI HookGetFileAttributesExA(LPCSTR path, GET_FILEEX_INFO_LEVELS level, LPVOID output) noexcept
{
    // kernel32 resolves this through NtQueryFullAttributesFile / NtQueryAttributesFile,
    // both of which are hooked as well.
    BOOL ok = FALSE;
    {
        NativeShiftScope scope;
        ok = g_realGetFileAttributesExA(path, level, output);
    }
    if (ok && level == GetFileExInfoStandard) {
        ShiftAttributeData(static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(output));
    }
    return ok;
}

BOOL WINAPI HookGetFileAttributesExW(LPCWSTR path, GET_FILEEX_INFO_LEVELS level, LPVOID output) noexcept
{
    TraceHit("GetFileAttributesExW", CHRONOSHIFT_RETURN_ADDRESS());
    BOOL ok = FALSE;
    {
        NativeShiftScope scope;
        ok = g_realGetFileAttributesExW(path, level, output);
    }
    if (ok && level == GetFileExInfoStandard) {
        ShiftAttributeData(static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(output));
    }
    return ok;
}

HANDLE WINAPI HookFindFirstFileA(LPCSTR path, LPWIN32_FIND_DATAA data) noexcept
{
    // The real call walks NtQueryDirectoryFile internally; suppress the native
    // layer so one enumeration is shifted exactly once.
    HANDLE result = INVALID_HANDLE_VALUE;
    {
        NativeShiftScope scope;
        result = g_realFindFirstFileA(path, data);
    }
    if (result != INVALID_HANDLE_VALUE) {
        ShiftFindData(data);
    }
    return result;
}

HANDLE WINAPI HookFindFirstFileW(LPCWSTR path, LPWIN32_FIND_DATAW data) noexcept
{
    TraceHit("FindFirstFileW", CHRONOSHIFT_RETURN_ADDRESS());
    HANDLE result = INVALID_HANDLE_VALUE;
    {
        NativeShiftScope scope;
        result = g_realFindFirstFileW(path, data);
    }
    if (result != INVALID_HANDLE_VALUE) {
        ShiftFindData(data);
    }
    return result;
}

HANDLE WINAPI HookFindFirstFileExA(LPCSTR path, FINDEX_INFO_LEVELS infoLevel, LPVOID data,
                                   FINDEX_SEARCH_OPS searchOp, LPVOID filter, DWORD flags) noexcept
{
    HANDLE result = INVALID_HANDLE_VALUE;
    {
        NativeShiftScope scope;
        result = g_realFindFirstFileExA(path, infoLevel, data, searchOp, filter, flags);
    }
    if (result != INVALID_HANDLE_VALUE) {
        ShiftFindData(static_cast<WIN32_FIND_DATAA*>(data));
    }
    return result;
}

HANDLE WINAPI HookFindFirstFileExW(LPCWSTR path, FINDEX_INFO_LEVELS infoLevel, LPVOID data,
                                   FINDEX_SEARCH_OPS searchOp, LPVOID filter, DWORD flags) noexcept
{
    HANDLE result = INVALID_HANDLE_VALUE;
    {
        NativeShiftScope scope;
        result = g_realFindFirstFileExW(path, infoLevel, data, searchOp, filter, flags);
    }
    if (result != INVALID_HANDLE_VALUE) {
        ShiftFindData(static_cast<WIN32_FIND_DATAW*>(data));
    }
    return result;
}

BOOL WINAPI HookFindNextFileA(HANDLE search, LPWIN32_FIND_DATAA data) noexcept
{
    BOOL ok = FALSE;
    {
        NativeShiftScope scope;
        ok = g_realFindNextFileA(search, data);
    }
    if (ok) {
        ShiftFindData(data);
    }
    return ok;
}

BOOL WINAPI HookFindNextFileW(HANDLE search, LPWIN32_FIND_DATAW data) noexcept
{
    TraceHit("FindNextFileW", CHRONOSHIFT_RETURN_ADDRESS());
    BOOL ok = FALSE;
    {
        NativeShiftScope scope;
        ok = g_realFindNextFileW(search, data);
    }
    if (ok) {
        ShiftFindData(data);
    }
    return ok;
}

BOOL WINAPI HookGetFileInformationByHandle(HANDLE file, LPBY_HANDLE_FILE_INFORMATION info) noexcept
{
    TraceHit("GetFileInformationByHandle", CHRONOSHIFT_RETURN_ADDRESS());
    BOOL ok = FALSE;
    {
        NativeShiftScope scope;
        ok = g_realGetFileInformationByHandle(file, info);
    }
    if (ok && info != nullptr) {
        ShiftFileTime(&info->ftCreationTime);
        ShiftFileTime(&info->ftLastAccessTime);
        ShiftFileTime(&info->ftLastWriteTime);
    }
    return ok;
}

BOOL WINAPI HookGetFileInformationByHandleEx(HANDLE file, FILE_INFO_BY_HANDLE_CLASS infoClass,
                                              LPVOID output, DWORD size) noexcept
{
    TraceHit("GetFileInformationByHandleEx", CHRONOSHIFT_RETURN_ADDRESS());
    BOOL ok = FALSE;
    {
        NativeShiftScope scope;
        ok = g_realGetFileInformationByHandleEx(file, infoClass, output, size);
    }
    if (!ok || output == nullptr) {
        return ok;
    }
    // The same call also enumerates directories, and those records carry the
    // very timestamps an explorer-style view shows.
    switch (static_cast<int>(infoClass)) {
    case FileBasicInfo:
        if (size >= sizeof(FILE_BASIC_INFO)) {
            ShiftBasicInfo(static_cast<FILE_BASIC_INFO*>(output));
        }
        break;
    case FileIdBothDirectoryInfo:
    case FileIdBothDirectoryRestartInfo:
    case FileFullDirectoryInfo:
    case FileFullDirectoryRestartInfo:
    case FileIdExtdDirectoryInfo:
    case FileIdExtdDirectoryRestartInfo:
        ShiftRecordChain(output, size);
        break;
    case kFileNetworkOpenInfo:
        if (size >= sizeof(NativeNetworkOpenInfo)) {
            ShiftNativeNetworkOpenInfo(static_cast<NativeNetworkOpenInfo*>(output));
        }
        break;
    default:
        break;
    }
    return ok;
}

void PatchLoadedModules();

HMODULE WINAPI HookLoadLibraryA(LPCSTR path) noexcept
{
    HMODULE result = g_realLoadLibraryA(path);
    if (result != nullptr) {
        PatchLoadedModules();
    }
    return result;
}

HMODULE WINAPI HookLoadLibraryW(LPCWSTR path) noexcept
{
    HMODULE result = g_realLoadLibraryW(path);
    if (result != nullptr) {
        PatchLoadedModules();
    }
    return result;
}

HMODULE WINAPI HookLoadLibraryExA(LPCSTR path, HANDLE file, DWORD flags) noexcept
{
    HMODULE result = g_realLoadLibraryExA(path, file, flags);
    if (result != nullptr) {
        PatchLoadedModules();
    }
    return result;
}

HMODULE WINAPI HookLoadLibraryExW(LPCWSTR path, HANDLE file, DWORD flags) noexcept
{
    HMODULE result = g_realLoadLibraryExW(path, file, flags);
    if (result != nullptr) {
        PatchLoadedModules();
    }
    return result;
}

BOOL WINAPI HookCreateProcessW(LPCWSTR application, LPWSTR commandLine, LPSECURITY_ATTRIBUTES processAttributes,
                               LPSECURITY_ATTRIBUTES threadAttributes, BOOL inheritHandles, DWORD flags,
                               LPVOID environment, LPCWSTR currentDirectory, LPSTARTUPINFOW startup,
                               LPPROCESS_INFORMATION info) noexcept;

HMODULE SelfModule() noexcept
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&HookCreateProcessW), &self);
    return self;
}

// Runs inside the parent process after a child has been created. The child is
// suspended so nothing has executed yet; load our hook module there, call its
// initializer (which reads the inherited CHRONOSHIFT_* environment), then let
// the caller resume it.
bool InjectIntoChild(HANDLE process, DWORD processId) noexcept
{
    HMODULE self = SelfModule();
    if (self == nullptr) {
        return false;
    }
    wchar_t dllPath[MAX_PATH]{};
    if (GetModuleFileNameW(self, dllPath, MAX_PATH) == 0) {
        return false;
    }

    const std::size_t bytes = (std::wcslen(dllPath) + 1) * sizeof(wchar_t);
    LPVOID remotePath = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (remotePath == nullptr) {
        return false;
    }
    SIZE_T written = 0;
    bool ok = WriteProcessMemory(process, remotePath, dllPath, bytes, &written) && written == bytes;

    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    FARPROC loadLibrary = kernel == nullptr ? nullptr : GetProcAddress(kernel, "LoadLibraryW");
    if (ok && loadLibrary != nullptr) {
        HANDLE thread = CreateRemoteThread(process, nullptr, 0,
                                           reinterpret_cast<LPTHREAD_START_ROUTINE>(loadLibrary),
                                           remotePath, 0, nullptr);
        DWORD loadedModule = 0;
        ok = thread != nullptr && WaitForSingleObject(thread, 15000) == WAIT_OBJECT_0 &&
             GetExitCodeThread(thread, &loadedModule) && loadedModule != 0;
        if (thread != nullptr) {
            CloseHandle(thread);
        }
    } else {
        ok = false;
    }
    VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
    if (!ok) {
        return false;
    }

    HMODULE remoteModule = nullptr;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, processId);
    if (snapshot != INVALID_HANDLE_VALUE) {
        const wchar_t* leaf = std::wcsrchr(dllPath, L'\\');
        leaf = leaf == nullptr ? dllPath : leaf + 1;
        MODULEENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        if (Module32FirstW(snapshot, &entry)) {
            do {
                if (_wcsicmp(entry.szModule, leaf) == 0) {
                    remoteModule = entry.hModule;
                    break;
                }
                entry.dwSize = sizeof(entry);
            } while (Module32NextW(snapshot, &entry));
        }
        CloseHandle(snapshot);
    }
    if (remoteModule == nullptr) {
        return false;
    }

    FARPROC localInitialize = GetProcAddress(self, "ChronoShiftInitialize");
    if (localInitialize == nullptr) {
        return false;
    }
    const auto offset = reinterpret_cast<const unsigned char*>(localInitialize) -
                        reinterpret_cast<const unsigned char*>(self);
    auto remoteInitialize = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        reinterpret_cast<unsigned char*>(remoteModule) + offset);

    HANDLE thread = CreateRemoteThread(process, nullptr, 0, remoteInitialize, nullptr, 0, nullptr);
    DWORD initialized = 0;
    const bool inited = thread != nullptr && WaitForSingleObject(thread, 15000) == WAIT_OBJECT_0 &&
                        GetExitCodeThread(thread, &initialized) && initialized == 1;
    if (thread != nullptr) {
        CloseHandle(thread);
    }
    return inited;
}

void PrepareChild(LPPROCESS_INFORMATION info) noexcept
{
    if (info == nullptr || info->hProcess == nullptr) {
        return;
    }
    TraceHit("CreateProcess(child)", reinterpret_cast<void*>(&HookCreateProcessW));
    InjectIntoChild(info->hProcess, info->dwProcessId);
}

BOOL WINAPI HookCreateProcessW(LPCWSTR application, LPWSTR commandLine, LPSECURITY_ATTRIBUTES processAttributes,
                               LPSECURITY_ATTRIBUTES threadAttributes, BOOL inheritHandles, DWORD flags,
                               LPVOID environment, LPCWSTR currentDirectory, LPSTARTUPINFOW startup,
                               LPPROCESS_INFORMATION info) noexcept
{
    if (g_createProcessDepth > 0) {
        return g_realCreateProcessW(application, commandLine, processAttributes, threadAttributes,
                                    inheritHandles, flags, environment, currentDirectory, startup, info);
    }
    ++g_createProcessDepth;
    const bool callerSuspended = (flags & CREATE_SUSPENDED) != 0;
    const BOOL result = g_realCreateProcessW(application, commandLine, processAttributes, threadAttributes,
                                             inheritHandles, callerSuspended ? flags : (flags | CREATE_SUSPENDED),
                                             environment, currentDirectory, startup, info);
    if (result) {
        PrepareChild(info);
        if (!callerSuspended && info != nullptr) {
            ResumeThread(info->hThread);
        }
    }
    --g_createProcessDepth;
    return result;
}

BOOL WINAPI HookCreateProcessA(LPCSTR application, LPSTR commandLine, LPSECURITY_ATTRIBUTES processAttributes,
                               LPSECURITY_ATTRIBUTES threadAttributes, BOOL inheritHandles, DWORD flags,
                               LPVOID environment, LPCSTR currentDirectory, LPSTARTUPINFOA startup,
                               LPPROCESS_INFORMATION info) noexcept
{
    if (g_createProcessDepth > 0) {
        return g_realCreateProcessA(application, commandLine, processAttributes, threadAttributes,
                                    inheritHandles, flags, environment, currentDirectory, startup, info);
    }
    ++g_createProcessDepth;
    const bool callerSuspended = (flags & CREATE_SUSPENDED) != 0;
    const BOOL result = g_realCreateProcessA(application, commandLine, processAttributes, threadAttributes,
                                             inheritHandles, callerSuspended ? flags : (flags | CREATE_SUSPENDED),
                                             environment, currentDirectory, startup, info);
    if (result) {
        PrepareChild(info);
        if (!callerSuspended && info != nullptr) {
            ResumeThread(info->hThread);
        }
    }
    --g_createProcessDepth;
    return result;
}

struct HookEntry {
    const char* name;
    void* replacement;
};
HookEntry g_hooks[] = {
    {"GetSystemTime", reinterpret_cast<void*>(&HookGetSystemTime)},
    {"GetLocalTime", reinterpret_cast<void*>(&HookGetLocalTime)},
    {"GetSystemTimeAsFileTime", reinterpret_cast<void*>(&HookGetSystemTimeAsFileTime)},
    {"GetSystemTimePreciseAsFileTime", reinterpret_cast<void*>(&HookGetSystemTimePreciseAsFileTime)},
    {"GetFileTime", reinterpret_cast<void*>(&HookGetFileTime)},
    {"GetFileAttributesExA", reinterpret_cast<void*>(&HookGetFileAttributesExA)},
    {"GetFileAttributesExW", reinterpret_cast<void*>(&HookGetFileAttributesExW)},
    {"FindFirstFileA", reinterpret_cast<void*>(&HookFindFirstFileA)},
    {"FindFirstFileW", reinterpret_cast<void*>(&HookFindFirstFileW)},
    {"FindFirstFileExA", reinterpret_cast<void*>(&HookFindFirstFileExA)},
    {"FindFirstFileExW", reinterpret_cast<void*>(&HookFindFirstFileExW)},
    {"FindNextFileA", reinterpret_cast<void*>(&HookFindNextFileA)},
    {"FindNextFileW", reinterpret_cast<void*>(&HookFindNextFileW)},
    {"GetFileInformationByHandle", reinterpret_cast<void*>(&HookGetFileInformationByHandle)},
    {"GetFileInformationByHandleEx", reinterpret_cast<void*>(&HookGetFileInformationByHandleEx)},
    {"LoadLibraryA", reinterpret_cast<void*>(&HookLoadLibraryA)},
    {"LoadLibraryW", reinterpret_cast<void*>(&HookLoadLibraryW)},
    {"LoadLibraryExA", reinterpret_cast<void*>(&HookLoadLibraryExA)},
    {"LoadLibraryExW", reinterpret_cast<void*>(&HookLoadLibraryExW)},
    {"CreateProcessA", reinterpret_cast<void*>(&HookCreateProcessA)},
    {"CreateProcessW", reinterpret_cast<void*>(&HookCreateProcessW)},
    {"GetTickCount", reinterpret_cast<void*>(&HookGetTickCount)},
    {"GetTickCount64", reinterpret_cast<void*>(&HookGetTickCount64)},
    {"time", reinterpret_cast<void*>(&HookCrtTime)},
    {"_time64", reinterpret_cast<void*>(&HookCrtTime)},
    {"_ftime", reinterpret_cast<void*>(&HookFtime)},
    {"_ftime64", reinterpret_cast<void*>(&HookFtime64)},
    {"NtQueryAttributesFile", reinterpret_cast<void*>(&HookNtQueryAttributesFile)},
    {"NtQueryFullAttributesFile", reinterpret_cast<void*>(&HookNtQueryFullAttributesFile)},
    {"NtQueryDirectoryFile", reinterpret_cast<void*>(&HookNtQueryDirectoryFile)},
    {"NtQueryDirectoryFileEx", reinterpret_cast<void*>(&HookNtQueryDirectoryFileEx)},
    {"GetProcessTimes", reinterpret_cast<void*>(&HookGetProcessTimes)},
    {"GetThreadTimes", reinterpret_cast<void*>(&HookGetThreadTimes)},
    {"NtQuerySystemInformation", reinterpret_cast<void*>(&HookNtQuerySystemInformation)},
};

bool IsWindowsSystemModule(const wchar_t* modulePath) noexcept
{
    wchar_t windowsDirectory[MAX_PATH]{};
    const UINT length = GetWindowsDirectoryW(windowsDirectory, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return false;
    }

    const std::size_t rootLength = std::wcslen(windowsDirectory);
    if (_wcsnicmp(modulePath, windowsDirectory, rootLength) != 0) {
        return false;
    }
    return modulePath[rootLength] == L'\\' || modulePath[rootLength] == L'\0';
}

void PatchModule(HMODULE module) noexcept
{
    if (module == nullptr) {
        return;
    }

    auto* base = reinterpret_cast<unsigned char*>(module);
    auto* dosHeader = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dosHeader->e_magic != IMAGE_DOS_SIGNATURE) {
        return;
    }
    auto* ntHeaders = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dosHeader->e_lfanew);
    if (ntHeaders->Signature != IMAGE_NT_SIGNATURE) {
        return;
    }

    const IMAGE_DATA_DIRECTORY& importDirectory =
        ntHeaders->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (importDirectory.VirtualAddress == 0 || importDirectory.Size == 0) {
        return;
    }

    auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + importDirectory.VirtualAddress);
    for (; descriptor->Name != 0; ++descriptor) {
        if (descriptor->OriginalFirstThunk == 0 || descriptor->FirstThunk == 0) {
            continue;
        }
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + descriptor->OriginalFirstThunk);
        auto* addresses = reinterpret_cast<IMAGE_THUNK_DATA*>(base + descriptor->FirstThunk);

        for (; names->u1.AddressOfData != 0; ++names, ++addresses) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) {
                continue;
            }
            auto* importByName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            const char* importedName = reinterpret_cast<const char*>(importByName->Name);
            for (const HookEntry& hook : g_hooks) {
                if (std::strcmp(importedName, hook.name) != 0) {
                    continue;
                }

                auto* slot = reinterpret_cast<void* volatile*>(&addresses->u1.Function);
                if (*slot == hook.replacement) {
                    break;
                }
                DWORD previousProtection = 0;
                if (VirtualProtect(static_cast<void*>(&addresses->u1.Function), sizeof(void*),
                                   PAGE_READWRITE, &previousProtection)) {
                    *slot = hook.replacement;
                    g_patchedImportCount.fetch_add(1, std::memory_order_relaxed);
                    FlushInstructionCache(GetCurrentProcess(), static_cast<void*>(&addresses->u1.Function), sizeof(void*));
                    DWORD ignored = 0;
                    VirtualProtect(static_cast<void*>(&addresses->u1.Function), sizeof(void*),
                                   previousProtection, &ignored);
                }
                break;
            }
        }
    }
}

void PatchLoadedModules()
{
    if (g_patchActive.test_and_set(std::memory_order_acquire)) {
        return;
    }
    struct PatchGuard {
        ~PatchGuard() { g_patchActive.clear(std::memory_order_release); }
    } patchGuard;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snapshot == INVALID_HANDLE_VALUE) {
        return;
    }

    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Module32FirstW(snapshot, &entry)) {
        do {
            if (!IsWindowsSystemModule(entry.szExePath)) {
                PatchModule(entry.hModule);
            }
            entry.dwSize = sizeof(entry);
        } while (Module32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
}

template <typename Function>
Function Resolve(HMODULE module, const char* name) noexcept
{
    return reinterpret_cast<Function>(GetProcAddress(module, name));
}

template <typename Function>
bool CreateInlineHook(HMODULE module, const char* name, void* detour, Function& original) noexcept
{
    FARPROC target = module == nullptr ? nullptr : GetProcAddress(module, name);
    if (target == nullptr) {
        return false;
    }
    const auto targetBits = reinterpret_cast<std::uintptr_t>(target);
    LPVOID targetAddress = reinterpret_cast<LPVOID>(targetBits);
    LPVOID trampoline = nullptr;
    const MH_STATUS created = MH_CreateHook(targetAddress, detour, &trampoline);
    if (created == MH_ERROR_ALREADY_CREATED) {
        // kernel32 often forwards into kernelbase, so the same body can be
        // reached through two module names. Keep the existing original: writing
        // targetAddress over it would make the detour call itself forever.
        MH_EnableHook(targetAddress);
        return true;
    }
    if (created != MH_OK) {
        return false;
    }
    const auto originalBits = reinterpret_cast<std::uintptr_t>(trampoline != nullptr ? trampoline : targetAddress);
    original = reinterpret_cast<Function>(originalBits);
    const MH_STATUS enabled = MH_EnableHook(targetAddress);
    return enabled == MH_OK || enabled == MH_ERROR_ENABLED;
}

bool InitializeOriginals() noexcept
{
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (kernel32 == nullptr || ntdll == nullptr) {
        return false;
    }

    g_realGetSystemTime = Resolve<GetSystemTimeFn>(kernel32, "GetSystemTime");
    g_realGetLocalTime = Resolve<GetLocalTimeFn>(kernel32, "GetLocalTime");
    g_realGetSystemTimeAsFileTime = Resolve<GetSystemTimeAsFileTimeFn>(kernel32, "GetSystemTimeAsFileTime");
    g_realGetSystemTimePreciseAsFileTime = Resolve<GetSystemTimePreciseAsFileTimeFn>(kernel32, "GetSystemTimePreciseAsFileTime");
    g_realNtQuerySystemTime = Resolve<NtQuerySystemTimeFn>(ntdll, "NtQuerySystemTime");
    g_realNtQueryInformationFile = Resolve<NtQueryInformationFileFn>(ntdll, "NtQueryInformationFile");
    g_realNtQueryDirectoryFile = Resolve<NtQueryDirectoryFileFn>(ntdll, "NtQueryDirectoryFile");
    g_realRtlGetSystemTimePrecise = Resolve<RtlGetSystemTimePreciseFn>(ntdll, "RtlGetSystemTimePrecise");
    g_realGetFileTime = Resolve<GetFileTimeFn>(kernel32, "GetFileTime");
    g_realGetFileAttributesExA = Resolve<GetFileAttributesExAFn>(kernel32, "GetFileAttributesExA");
    g_realGetFileAttributesExW = Resolve<GetFileAttributesExWFn>(kernel32, "GetFileAttributesExW");
    g_realFindFirstFileA = Resolve<FindFirstFileAFn>(kernel32, "FindFirstFileA");
    g_realFindFirstFileW = Resolve<FindFirstFileWFn>(kernel32, "FindFirstFileW");
    g_realFindFirstFileExA = Resolve<FindFirstFileExAFn>(kernel32, "FindFirstFileExA");
    g_realFindFirstFileExW = Resolve<FindFirstFileExWFn>(kernel32, "FindFirstFileExW");
    g_realFindNextFileA = Resolve<FindNextFileAFn>(kernel32, "FindNextFileA");
    g_realFindNextFileW = Resolve<FindNextFileWFn>(kernel32, "FindNextFileW");
    g_realGetFileInformationByHandle = Resolve<GetFileInformationByHandleFn>(kernel32, "GetFileInformationByHandle");
    g_realGetFileInformationByHandleEx = Resolve<GetFileInformationByHandleExFn>(kernel32, "GetFileInformationByHandleEx");
    g_realLoadLibraryA = Resolve<LoadLibraryAFn>(kernel32, "LoadLibraryA");
    g_realLoadLibraryW = Resolve<LoadLibraryWFn>(kernel32, "LoadLibraryW");
    g_realLoadLibraryExA = Resolve<LoadLibraryExAFn>(kernel32, "LoadLibraryExA");
    g_realLoadLibraryExW = Resolve<LoadLibraryExWFn>(kernel32, "LoadLibraryExW");
    g_realCreateProcessA = Resolve<CreateProcessAFn>(kernel32, "CreateProcessA");
    g_realCreateProcessW = Resolve<CreateProcessWFn>(kernel32, "CreateProcessW");
    g_realGetTickCount = Resolve<GetTickCountFn>(kernel32, "GetTickCount");
    g_realGetTickCount64 = Resolve<GetTickCount64Fn>(kernel32, "GetTickCount64");
    g_realGetProcessTimes = Resolve<GetTimesFn>(kernel32, "GetProcessTimes");
    g_realGetThreadTimes = Resolve<GetTimesFn>(kernel32, "GetThreadTimes");
    g_realNtQuerySystemInformation = Resolve<NtQuerySystemInformationFn>(ntdll, "NtQuerySystemInformation");
    HMODULE ucrt = GetModuleHandleW(L"ucrtbase.dll");
    if (ucrt == nullptr) {
        ucrt = GetModuleHandleW(L"msvcrt.dll");
    }
    g_ucrtModule = ucrt;
    g_realTime = Resolve<CrtTimeFn>(ucrt, "time");
    g_realTime64 = Resolve<CrtTimeFn>(ucrt, "_time64");
    g_realFtime = Resolve<FtimeFn>(ucrt, "_ftime");
    g_realFtime64 = Resolve<FtimeFn>(ucrt, "_ftime64");

    if (ntdll != nullptr) {
        g_realNtQueryDirectoryFileEx = Resolve<NtQueryDirectoryFileExFn>(ntdll, "NtQueryDirectoryFileEx");
        g_realNtQueryAttributesFile = Resolve<NtQueryAttributesFileFn>(ntdll, "NtQueryAttributesFile");
        g_realNtQueryFullAttributesFile = Resolve<NtQueryFullAttributesFileFn>(ntdll, "NtQueryFullAttributesFile");
    }

    return g_realGetSystemTime && g_realGetLocalTime && g_realGetSystemTimeAsFileTime &&
           g_realGetSystemTimePreciseAsFileTime && g_realNtQuerySystemTime &&
           g_realNtQueryInformationFile && g_realNtQueryDirectoryFile &&
           g_realRtlGetSystemTimePrecise && g_realGetFileTime &&
           g_realGetFileAttributesExA && g_realGetFileAttributesExW &&
           g_realFindFirstFileA && g_realFindFirstFileW && g_realFindFirstFileExA &&
           g_realFindFirstFileExW && g_realFindNextFileA && g_realFindNextFileW &&
           g_realGetFileInformationByHandle && g_realGetFileInformationByHandleEx &&
           g_realLoadLibraryA && g_realLoadLibraryW && g_realLoadLibraryExA && g_realLoadLibraryExW;
}

} // namespace

bool ConfigureVirtualDateTime(int year, int month, int day, int hour, int minute,
                              int second, int millisecond, bool ticking) noexcept
{
    if (g_installed.load(std::memory_order_acquire) || year < 1601 || year > 9999 ||
        month < 1 || month > 12 || day < 1 || day > 31 || hour < 0 || hour > 23 ||
        minute < 0 || minute > 59 || second < 0 || second > 59 ||
        millisecond < 0 || millisecond > 999) return false;

    SYSTEMTIME requestedLocal{};
    requestedLocal.wYear = static_cast<WORD>(year);
    requestedLocal.wMonth = static_cast<WORD>(month);
    requestedLocal.wDay = static_cast<WORD>(day);
    requestedLocal.wHour = static_cast<WORD>(hour);
    requestedLocal.wMinute = static_cast<WORD>(minute);
    requestedLocal.wSecond = static_cast<WORD>(second);
    requestedLocal.wMilliseconds = static_cast<WORD>(millisecond);

    SYSTEMTIME requestedUtc{};
    if (!TzSpecificLocalTimeToSystemTime(nullptr, &requestedLocal, &requestedUtc)) return false;
    FILETIME requestedUtcFile{}, requestedLocalDate{}, actualLocalDate{}, actualUtcFile{};
    SYSTEMTIME requestedMidnight = requestedLocal;
    requestedMidnight.wHour = requestedMidnight.wMinute = requestedMidnight.wSecond = 0;
    requestedMidnight.wMilliseconds = 0;
    SYSTEMTIME actualLocal{};
    GetLocalTime(&actualLocal);
    actualLocal.wHour = actualLocal.wMinute = actualLocal.wSecond = 0;
    actualLocal.wMilliseconds = 0;
    SYSTEMTIME actualUtc{};
    GetSystemTime(&actualUtc);
    if (!SystemTimeToFileTime(&requestedUtc, &requestedUtcFile) ||
        !SystemTimeToFileTime(&requestedMidnight, &requestedLocalDate) ||
        !SystemTimeToFileTime(&actualLocal, &actualLocalDate) ||
        !SystemTimeToFileTime(&actualUtc, &actualUtcFile)) return false;

    const long long days = static_cast<long long>(FileTimeBits(requestedLocalDate) / kFileTimeTicksPerDay) -
                           static_cast<long long>(FileTimeBits(actualLocalDate) / kFileTimeTicksPerDay);
    const std::uint64_t requestedBits = FileTimeBits(requestedUtcFile);
    const std::uint64_t actualBits = FileTimeBits(actualUtcFile);
    const long long clockDelta = requestedBits >= actualBits
        ? static_cast<long long>(requestedBits - actualBits)
        : -static_cast<long long>(actualBits - requestedBits);
    g_shiftDays.store(days, std::memory_order_release);
    g_shiftTicks.store(days * static_cast<long long>(kFileTimeTicksPerDay), std::memory_order_release);
    g_clockShiftTicks.store(clockDelta, std::memory_order_release);
    g_frozenClockTicks.store(requestedBits, std::memory_order_release);
    g_clockTicking.store(ticking, std::memory_order_release);
    g_configured.store(true, std::memory_order_release);
    return true;
}

bool ConfigureVirtualDate(int year, int month, int day) noexcept
{
    SYSTEMTIME now{};
    GetLocalTime(&now);
    return ConfigureVirtualDateTime(year, month, day, now.wHour, now.wMinute,
                                    now.wSecond, now.wMilliseconds, true);
}

long long GetShiftDays() noexcept
{
    return ActiveShiftDays();
}

void SetRestoreAfterSeconds(unsigned long seconds) noexcept
{
    g_restoreAfterSeconds.store(seconds, std::memory_order_release);
    g_startMilliseconds.store(NowMilliseconds(), std::memory_order_release);
}

void EnableTickVirtualization(bool enabled) noexcept
{
    g_tickVirtual.store(enabled, std::memory_order_release);
}

unsigned long GetPatchedImportCount() noexcept
{
    return g_patchedImportCount.load(std::memory_order_relaxed);
}

void ShiftFileTime(FILETIME* value) noexcept
{
    if (value == nullptr) {
        return;
    }

    const long long signedShift = ActiveShiftTicks();
    if (signedShift == 0) {
        return;
    }

    ULARGE_INTEGER timestamp{};
    std::memcpy(&timestamp, value, sizeof(timestamp));
    // 0 means "no timestamp" to Windows (FindExInfoBasic leaves ftCreationTime
    // zero, some filesystems leave ChangeTime zero). Shifting it would invent a
    // bogus date instead of keeping the field empty.
    if (timestamp.QuadPart == 0) {
        return;
    }
    if (signedShift < 0) {
        const std::uint64_t amount = static_cast<std::uint64_t>(-signedShift);
        timestamp.QuadPart = timestamp.QuadPart < amount ? 0 : timestamp.QuadPart - amount;
    } else {
        const std::uint64_t amount = static_cast<std::uint64_t>(signedShift);
        timestamp.QuadPart = timestamp.QuadPart > UINT64_MAX - amount ? UINT64_MAX : timestamp.QuadPart + amount;
    }
    std::memcpy(value, &timestamp, sizeof(timestamp));
}

bool InstallFileTimeHooks() noexcept
{
    if (!g_configured.load(std::memory_order_acquire)) {
        return false;
    }
    if (g_installed.load(std::memory_order_acquire)) {
        return true;
    }
    if (!InitializeOriginals()) {
        return false;
    }

    // IAT patching covers normal imports. Inline hooks cover applications that
    // resolve APIs through GetProcAddress or call the ntdll layer directly.
    if (!g_inlineInstalled.load(std::memory_order_acquire)) {
        const MH_STATUS initialized = MH_Initialize();
        if (initialized != MH_OK && initialized != MH_ERROR_ALREADY_INITIALIZED) {
            return false;
        }
        HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        bool required = true;
        required = CreateInlineHook(kernel32, "GetSystemTime", reinterpret_cast<void*>(&HookGetSystemTime), g_realGetSystemTime) && required;
        required = CreateInlineHook(kernel32, "GetLocalTime", reinterpret_cast<void*>(&HookGetLocalTime), g_realGetLocalTime) && required;
        required = CreateInlineHook(kernel32, "GetSystemTimeAsFileTime", reinterpret_cast<void*>(&HookGetSystemTimeAsFileTime), g_realGetSystemTimeAsFileTime) && required;
        required = CreateInlineHook(kernel32, "GetSystemTimePreciseAsFileTime", reinterpret_cast<void*>(&HookGetSystemTimePreciseAsFileTime), g_realGetSystemTimePreciseAsFileTime) && required;
        required = CreateInlineHook(ntdll, "NtQuerySystemTime", reinterpret_cast<void*>(&HookNtQuerySystemTime), g_realNtQuerySystemTime) && required;
        required = CreateInlineHook(ntdll, "NtQueryInformationFile", reinterpret_cast<void*>(&HookNtQueryInformationFile), g_realNtQueryInformationFile) && required;
        required = CreateInlineHook(ntdll, "RtlGetSystemTimePrecise", reinterpret_cast<void*>(&HookRtlGetSystemTimePrecise), g_realRtlGetSystemTimePrecise) && required;
        if (!required) {
            MH_DisableHook(MH_ALL_HOOKS);
            MH_Uninitialize();
            return false;
        }
        // File APIs are also inline hooked so calls bypassing an import slot
        // still receive virtual timestamps.
        CreateInlineHook(kernel32, "GetFileTime", reinterpret_cast<void*>(&HookGetFileTime), g_realGetFileTime);
        CreateInlineHook(kernel32, "GetFileAttributesExW", reinterpret_cast<void*>(&HookGetFileAttributesExW), g_realGetFileAttributesExW);
        CreateInlineHook(kernel32, "GetFileInformationByHandle", reinterpret_cast<void*>(&HookGetFileInformationByHandle), g_realGetFileInformationByHandle);
        CreateInlineHook(kernel32, "GetFileInformationByHandleEx", reinterpret_cast<void*>(&HookGetFileInformationByHandleEx), g_realGetFileInformationByHandleEx);
        CreateInlineHook(kernel32, "CreateProcessW", reinterpret_cast<void*>(&HookCreateProcessW), g_realCreateProcessW);
        CreateInlineHook(kernel32, "CreateProcessA", reinterpret_cast<void*>(&HookCreateProcessA), g_realCreateProcessA);
        // Monotonic counters and the CRT clock are best-effort: some images do
        // not export them (or export an alias).
        if (g_realGetTickCount != nullptr) {
            CreateInlineHook(kernel32, "GetTickCount", reinterpret_cast<void*>(&HookGetTickCount), g_realGetTickCount);
        }
        if (g_realGetTickCount64 != nullptr) {
            CreateInlineHook(kernel32, "GetTickCount64", reinterpret_cast<void*>(&HookGetTickCount64), g_realGetTickCount64);
        }
        if (g_realTime != nullptr) {
            CreateInlineHook(g_ucrtModule, "time", reinterpret_cast<void*>(&HookCrtTime), g_realTime);
        }
        // Native path-based queries and directory enumeration. These are what a
        // program reaches for after bypassing kernel32, so they cost coverage
        // when absent -- but they are still optional at install time.
        CreateInlineHook(ntdll, "NtQueryDirectoryFile", reinterpret_cast<void*>(&HookNtQueryDirectoryFile), g_realNtQueryDirectoryFile);
        if (g_realNtQueryAttributesFile != nullptr) {
            CreateInlineHook(ntdll, "NtQueryAttributesFile", reinterpret_cast<void*>(&HookNtQueryAttributesFile), g_realNtQueryAttributesFile);
        }
        if (g_realNtQueryFullAttributesFile != nullptr) {
            CreateInlineHook(ntdll, "NtQueryFullAttributesFile", reinterpret_cast<void*>(&HookNtQueryFullAttributesFile), g_realNtQueryFullAttributesFile);
        }
        if (g_realNtQueryDirectoryFileEx != nullptr) {
            CreateInlineHook(ntdll, "NtQueryDirectoryFileEx", reinterpret_cast<void*>(&HookNtQueryDirectoryFileEx), g_realNtQueryDirectoryFileEx);
        }
        if (g_realFtime != nullptr) {
            CreateInlineHook(g_ucrtModule, "_ftime", reinterpret_cast<void*>(&HookFtime), g_realFtime);
        }
        if (g_realFtime64 != nullptr) {
            CreateInlineHook(g_ucrtModule, "_ftime64", reinterpret_cast<void*>(&HookFtime64), g_realFtime64);
        }
        if (g_realGetProcessTimes != nullptr) {
            CreateInlineHook(kernel32, "GetProcessTimes", reinterpret_cast<void*>(&HookGetProcessTimes), g_realGetProcessTimes);
        }
        if (g_realGetThreadTimes != nullptr) {
            CreateInlineHook(kernel32, "GetThreadTimes", reinterpret_cast<void*>(&HookGetThreadTimes), g_realGetThreadTimes);
        }
        if (g_realNtQuerySystemInformation != nullptr) {
            CreateInlineHook(ntdll, "NtQuerySystemInformation", reinterpret_cast<void*>(&HookNtQuerySystemInformation), g_realNtQuerySystemInformation);
        }
        // Some images import the clock straight from kernelbase, bypassing the
        // kernel32 thunk. Hooking the same body twice is a no-op now, so this is
        // safe when kernel32 already forwards to it.
        HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
        if (kernelbase != nullptr && kernelbase != kernel32) {
            CreateInlineHook(kernelbase, "GetLocalTime", reinterpret_cast<void*>(&HookGetLocalTime), g_realGetLocalTime);
            CreateInlineHook(kernelbase, "GetSystemTime", reinterpret_cast<void*>(&HookGetSystemTime), g_realGetSystemTime);
            CreateInlineHook(kernelbase, "GetSystemTimeAsFileTime", reinterpret_cast<void*>(&HookGetSystemTimeAsFileTime), g_realGetSystemTimeAsFileTime);
            CreateInlineHook(kernelbase, "GetSystemTimePreciseAsFileTime", reinterpret_cast<void*>(&HookGetSystemTimePreciseAsFileTime), g_realGetSystemTimePreciseAsFileTime);
            CreateInlineHook(kernelbase, "GetFileAttributesExW", reinterpret_cast<void*>(&HookGetFileAttributesExW), g_realGetFileAttributesExW);
            CreateInlineHook(kernelbase, "GetFileTime", reinterpret_cast<void*>(&HookGetFileTime), g_realGetFileTime);
        }
        g_inlineInstalled.store(true, std::memory_order_release);
    }

    PatchLoadedModules();
    g_installed.store(true, std::memory_order_release);
    return true;
}

} // namespace chronoshift
