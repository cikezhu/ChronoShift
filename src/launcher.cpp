// ChronoShift launcher.
//
// Responsibilities:
//   * GUI for choosing target program / virtual date-time / arguments.
//   * Launch the target suspended, inject the matching-bitness hook DLL,
//     initialize it, then resume.
//   * 32-bit targets are delegated to the x86 launcher build, because a 64-bit
//     process cannot inject into a 32-bit one.
//   * Save the configuration as a profile and create / manage desktop shortcuts
//     that reference the profile. Files dropped onto such a shortcut are
//     appended to the target program's arguments.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr int kProgramPath = 1001;
constexpr int kBrowseProgram = 1002;
constexpr int kVirtualDate = 1003;
constexpr int kVirtualTime = 1006;
constexpr int kTicking = 1009;
constexpr int kTickVirtual = 1012;
constexpr int kArguments = 1004;
constexpr int kWorkingDirectory = 1005;
constexpr int kStart = 1007;
constexpr int kStatus = 1008;
constexpr int kCreateShortcut = 1010;
constexpr int kManageShortcuts = 1011;
constexpr int kRunAsAdmin = 1016;
constexpr int kSetHandler = 1017;
constexpr int kRemoveHandler = 1018;
constexpr int kHandlerExtensions = 3001;
constexpr int kHandlerOnlyCandidate = 3002;
constexpr int kHandlerApplyButton = 3003;
constexpr int kHandlerRemoveButton = 3004;
constexpr int kHandlerResult = 3006;
constexpr int kHandlerSummary = 3007;
constexpr int kHandlerLoadButton = 3008;
constexpr int kHandlerIconButton = 3009;

constexpr int kConfigList = 1030;
constexpr int kSaveConfig = 1031;
constexpr int kNewConfig = 1032;
constexpr int kDeleteConfig = 1033;
constexpr int kTryRun = 1034;

// Product identity shown in the caption, the status line and the version
// resource. Keep the version here so a release bump is a single edit.
constexpr wchar_t kProductVersion[] = L"V1.0";
constexpr wchar_t kWindowTitle[] = L"ChronoShift V1.0";
// Same id the resource script uses for the application icon.
constexpr int kAppIcon = 101;

// One grid for the whole window, kept here so the control rectangles in
// WM_CREATE and the backgrounds painted in WM_PAINT cannot drift apart.
constexpr int kColumnLeft = 288;   // left edge of the label column
constexpr int kColumnRight = 356;  // labels are right aligned against this
constexpr int kFieldX = 372;       // every field starts here
constexpr int kFieldRight = 764;   // and ends here
constexpr int kHeaderHeight = 60;
constexpr int kSidebarWidth = 260;
constexpr int kBodyBottom = 416;
constexpr int kFooterTop = 416;
constexpr int kCanvasWidth = 800;
constexpr int kCanvasHeight = 516;

// Styled replacement for MessageBoxW: same arguments and return values, but
// painted with the console's colours instead of the 1995 dialog face.
int ShowMessageBox(HWND owner, const wchar_t* text, const wchar_t* caption, UINT flags);

HWND g_programPath = nullptr;
HWND g_virtualDate = nullptr;
HWND g_virtualTime = nullptr;
HWND g_ticking = nullptr;
HWND g_tickVirtual = nullptr;
HWND g_runAsAdmin = nullptr;
HWND g_arguments = nullptr;
HWND g_workingDirectory = nullptr;
HWND g_status = nullptr;

#ifdef _WIN64
constexpr bool kBuildIs64 = true;
constexpr wchar_t kThisHookDll[] = L"chronoshift_hook64.dll";
constexpr wchar_t kLauncherName[] = L"ChronoShift.exe";
constexpr wchar_t kHelperLauncher[] = L"ChronoShift32.exe";
#else
constexpr bool kBuildIs64 = false;
constexpr wchar_t kThisHookDll[] = L"chronoshift_hook32.dll";
constexpr wchar_t kLauncherName[] = L"ChronoShift32.exe";
constexpr wchar_t kHelperLauncher[] = L"ChronoShift32.exe";
#endif

struct LaunchConfig {
    std::wstring target;
    std::wstring date;
    std::wstring time;
    std::wstring arguments;
    std::wstring workingDirectory;
    bool ticking = true;
    bool tickVirtual = false;
    bool runAsAdmin = false;      // honoured by the shortcut only
    std::wstring shortcutPath;    // the .lnk this configuration owns
};

std::wstring WindowText(HWND control)
{
    if (control == nullptr) {
        return {};
    }
    // WM_GETTEXT instead of GetWindowTextW: for a same-process window
    // GetWindowText takes a fast path that reads the cached window text, which
    // can lag behind an edit control whose contents were pushed in through
    // WM_SETTEXT (for example by another process, or by a script). Asking the
    // control directly always reflects what is actually displayed.
    const LRESULT length = SendMessageW(control, WM_GETTEXTLENGTH, 0, 0);
    if (length <= 0) {
        return {};
    }
    std::wstring value(static_cast<std::size_t>(length) + 1, L'\0');
    const LRESULT copied = SendMessageW(control, WM_GETTEXT, length + 1,
                                        reinterpret_cast<LPARAM>(value.data()));
    if (copied <= 0) {
        return {};
    }
    value.resize(static_cast<std::size_t>(copied));
    return value;
}

void SetStatus(const wchar_t* text)
{
    if (g_status != nullptr) {
        SetWindowTextW(g_status, text);
    }
}

std::wstring ExeDirectory()
{
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return {};
    }
    std::wstring result(path, length);
    const std::size_t slash = result.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return {};
    }
    result.resize(slash);
    return result;
}

std::wstring SiblingPath(const wchar_t* leaf)
{
    const std::wstring directory = ExeDirectory();
    return directory.empty() ? std::wstring() : directory + L"\\" + leaf;
}

std::wstring QuoteArgument(const std::wstring& value)
{
    std::wstring result(1, L'"');
    std::size_t backslashes = 0;
    for (wchar_t ch : value) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            result.append(backslashes * 2 + 1, L'\\');
            result.push_back(L'"');
            backslashes = 0;
        } else {
            result.append(backslashes, L'\\');
            backslashes = 0;
            result.push_back(ch);
        }
    }
    result.append(backslashes * 2, L'\\');
    result.push_back(L'"');
    return result;
}

bool LooksLikeProgram(const std::wstring& path)
{
    const std::size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos) {
        return false;
    }
    const std::wstring extension = path.substr(dot);
    return _wcsicmp(extension.c_str(), L".exe") == 0 ||
           _wcsicmp(extension.c_str(), L".com") == 0 ||
           _wcsicmp(extension.c_str(), L".bat") == 0 ||
           _wcsicmp(extension.c_str(), L".cmd") == 0;
}

// ---------------------------------------------------------------------------
// Profiles
// ---------------------------------------------------------------------------

std::wstring AppDataDirectory()
{
    wchar_t roaming[MAX_PATH]{};
    if (SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, roaming) != S_OK) {
        return {};
    }
    std::wstring result = std::wstring(roaming) + L"\\ChronoShift";
    SHCreateDirectoryExW(nullptr, result.c_str(), nullptr);
    return result;
}

std::wstring ProfileDirectory()
{
    const std::wstring root = AppDataDirectory();
    if (root.empty()) {
        return {};
    }
    std::wstring result = root + L"\\Profiles";
    SHCreateDirectoryExW(nullptr, result.c_str(), nullptr);
    return result;
}

// Last settings the user actually launched with. Restored on startup so the
// window opens on the previous program / date / time instead of blanks.
std::wstring LastSessionPath()
{
    const std::wstring root = AppDataDirectory();
    return root.empty() ? std::wstring() : root + L"\\last-session.ini";
}

std::wstring SanitizeFileName(const std::wstring& name)
{
    std::wstring result;
    result.reserve(name.size());
    for (wchar_t ch : name) {
        if (wcschr(L"\\/:*?\"<>|", ch) != nullptr || ch < 32) {
            result.push_back(L'_');
        } else {
            result.push_back(ch);
        }
    }
    if (result.empty()) {
        result = L"profile";
    }
    return result;
}

std::wstring ProfilePathFor(const std::wstring& stem)
{
    const std::wstring directory = ProfileDirectory();
    if (directory.empty()) {
        return {};
    }
    return directory + L"\\" + SanitizeFileName(stem) + L".ini";
}

bool SaveProfile(const std::wstring& path, const LaunchConfig& config)
{
    const wchar_t* section = L"ChronoShift";
    return WritePrivateProfileStringW(section, L"Target", config.target.c_str(), path.c_str()) &&
           WritePrivateProfileStringW(section, L"Date", config.date.c_str(), path.c_str()) &&
           WritePrivateProfileStringW(section, L"Time", config.time.c_str(), path.c_str()) &&
           WritePrivateProfileStringW(section, L"Arguments", config.arguments.c_str(), path.c_str()) &&
           WritePrivateProfileStringW(section, L"WorkDir", config.workingDirectory.c_str(), path.c_str()) &&
           WritePrivateProfileStringW(section, L"Ticking", config.ticking ? L"1" : L"0", path.c_str()) &&
           WritePrivateProfileStringW(section, L"TickVirtual", config.tickVirtual ? L"1" : L"0", path.c_str()) &&
           WritePrivateProfileStringW(section, L"RunAsAdmin", config.runAsAdmin ? L"1" : L"0", path.c_str()) &&
           WritePrivateProfileStringW(section, L"Shortcut", config.shortcutPath.c_str(), path.c_str());
}

std::wstring ReadProfileString(const std::wstring& path, const wchar_t* key)
{
    wchar_t buffer[2048]{};
    GetPrivateProfileStringW(L"ChronoShift", key, L"", buffer, _countof(buffer), path.c_str());
    return std::wstring(buffer);
}

// One canonical spelling of a program path: backslashes only, no doubled
// separators ("D://Program" -> "D://Program"). INI files written by different
// tools disagree on this, and a mismatch silently hides every registration.
std::wstring NormalizeProgramPath(const std::wstring& path)
{
    std::wstring out;
    out.reserve(path.size());
    for (const wchar_t ch : path) {
        const wchar_t value = ch == L'/' ? L'\\' : ch;
        if (value == L'\\' && out.size() > 1 && out.back() == L'\\') {
            continue;
        }
        out.push_back(value);
    }
    return out;
}

bool LoadProfile(const std::wstring& path, LaunchConfig& config)
{
    config.target = NormalizeProgramPath(ReadProfileString(path, L"Target"));
    config.date = ReadProfileString(path, L"Date");
    config.time = ReadProfileString(path, L"Time");
    config.arguments = ReadProfileString(path, L"Arguments");
    config.workingDirectory = ReadProfileString(path, L"WorkDir");
    config.ticking = ReadProfileString(path, L"Ticking") != L"0";
    config.tickVirtual = ReadProfileString(path, L"TickVirtual") == L"1";
    config.runAsAdmin = ReadProfileString(path, L"RunAsAdmin") == L"1";
    config.shortcutPath = ReadProfileString(path, L"Shortcut");
    return !config.target.empty() && !config.date.empty() && !config.time.empty();
}

// ---------------------------------------------------------------------------
// Last session
// ---------------------------------------------------------------------------

void RememberSession(const LaunchConfig& config)
{
    const std::wstring path = LastSessionPath();
    if (path.empty() || config.target.empty()) {
        return;
    }
    SaveProfile(path, config);
}

bool RestoreSession(LaunchConfig& config)
{
    const std::wstring path = LastSessionPath();
    if (path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    return LoadProfile(path, config);
}

// The "open-with candidate only" switch belongs to the association panel, so it
// is remembered next to the launch settings.
void SaveAssociationOption(bool onlyCandidate)
{
    const std::wstring path = LastSessionPath();
    if (path.empty()) {
        return;
    }
    WritePrivateProfileStringW(L"Association", L"OnlyCandidate", onlyCandidate ? L"1" : L"0",
                               path.c_str());
}

bool LoadAssociationOption()
{
    const std::wstring path = LastSessionPath();
    if (path.empty()) {
        return false;
    }
    wchar_t buffer[8]{};
    GetPrivateProfileStringW(L"Association", L"OnlyCandidate", L"0", buffer, _countof(buffer),
                             path.c_str());
    return buffer[0] == L'1';
}

std::vector<std::wstring> ListProfiles()
{
    std::vector<std::wstring> result;
    const std::wstring directory = ProfileDirectory();
    if (directory.empty()) {
        return result;
    }
    WIN32_FIND_DATAW data{};
    HANDLE search = FindFirstFileW((directory + L"\\*.ini").c_str(), &data);
    if (search == INVALID_HANDLE_VALUE) {
        return result;
    }
    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            result.push_back(directory + L"\\" + data.cFileName);
        }
    } while (FindNextFileW(search, &data));
    FindClose(search);
    std::sort(result.begin(), result.end());
    return result;
}

// ---------------------------------------------------------------------------
// Environment block handed to the target process
// ---------------------------------------------------------------------------

std::vector<wchar_t> MakeEnvironment(const LaunchConfig& config,
                                     const std::vector<std::pair<std::wstring, std::wstring>>& extra)
{
    std::vector<std::wstring> entries;
    LPWCH block = GetEnvironmentStringsW();
    if (block == nullptr) {
        return {};
    }
    const wchar_t* keys[] = {L"CHRONOSHIFT_DATE=", L"CHRONOSHIFT_TIME=", L"CHRONOSHIFT_TICKING=",
                             L"CHRONOSHIFT_TICK=", L"CHRONOSHIFT_TARGET=", L"CHRONOSHIFT_ARGS=",
                             L"CHRONOSHIFT_WORKDIR="};
    for (const wchar_t* current = block; *current != L'\0'; current += wcslen(current) + 1) {
        bool managed = false;
        for (const wchar_t* key : keys) {
            if (_wcsnicmp(current, key, wcslen(key)) == 0) {
                managed = true;
                break;
            }
        }
        if (!managed) {
            entries.emplace_back(current);
        }
    }
    FreeEnvironmentStringsW(block);

    entries.emplace_back(std::wstring(keys[0]) + config.date);
    entries.emplace_back(std::wstring(keys[1]) + config.time);
    entries.emplace_back(std::wstring(keys[2]) + (config.ticking ? L"1" : L"0"));
    entries.emplace_back(std::wstring(L"CHRONOSHIFT_TICK=") + (config.tickVirtual ? L"1" : L"0"));
    for (const auto& pair : extra) {
        entries.emplace_back(pair.first + L"=" + pair.second);
    }

    std::sort(entries.begin(), entries.end(), [](const std::wstring& left, const std::wstring& right) {
        return _wcsicmp(left.c_str(), right.c_str()) < 0;
    });

    std::vector<wchar_t> result;
    for (const std::wstring& entry : entries) {
        result.insert(result.end(), entry.begin(), entry.end());
        result.push_back(L'\0');
    }
    result.push_back(L'\0');
    return result;
}

// ---------------------------------------------------------------------------
// Injection
// ---------------------------------------------------------------------------

HMODULE FindRemoteModule(DWORD processId, const wchar_t* moduleName)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, processId);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return nullptr;
    }
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    HMODULE result = nullptr;
    if (Module32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szModule, moduleName) == 0) {
                result = entry.hModule;
                break;
            }
            entry.dwSize = sizeof(entry);
        } while (Module32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return result;
}

bool RemoteAddressForLocalFunction(HANDLE process, DWORD processId, FARPROC localFunction,
                                   LPTHREAD_START_ROUTINE& remoteFunction)
{
    HMODULE localOwner = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(localFunction), &localOwner)) {
        return false;
    }

    wchar_t ownerPath[MAX_PATH]{};
    const DWORD pathLength = GetModuleFileNameW(localOwner, ownerPath, MAX_PATH);
    if (pathLength == 0 || pathLength >= MAX_PATH) {
        return false;
    }
    const std::wstring ownerFull(ownerPath, pathLength);
    const std::wstring ownerName = ownerFull.substr(ownerFull.find_last_of(L"\\/") + 1);
    HMODULE remoteOwner = FindRemoteModule(processId, ownerName.c_str());
    if (remoteOwner == nullptr) {
        return false;
    }

    const auto offset = reinterpret_cast<const unsigned char*>(localFunction) -
                        reinterpret_cast<const unsigned char*>(localOwner);
    remoteFunction = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        reinterpret_cast<unsigned char*>(remoteOwner) + offset);
    return true;
}

bool RunRemoteThread(HANDLE process, LPTHREAD_START_ROUTINE procedure, LPVOID argument,
                     DWORD& exitCode, std::wstring& error)
{
    HANDLE thread = CreateRemoteThread(process, nullptr, 0, procedure, argument, 0, nullptr);
    if (thread == nullptr) {
        error = L"无法在目标程序中启动初始化线程。请检查权限，并确认目标程序位数。";
        return false;
    }
    const DWORD waitResult = WaitForSingleObject(thread, 30000);
    if (waitResult != WAIT_OBJECT_0 || !GetExitCodeThread(thread, &exitCode)) {
        error = L"等待目标程序初始化超时或失败。";
        CloseHandle(thread);
        return false;
    }
    CloseHandle(thread);
    return true;
}

bool InjectHook(HANDLE process, DWORD processId, const std::wstring& dllPath, std::wstring& error)
{
    const std::size_t bytes = (dllPath.size() + 1) * sizeof(wchar_t);
    LPVOID remotePath = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (remotePath == nullptr) {
        error = L"无法为目标程序分配内存。请检查目标程序权限。";
        return false;
    }

    SIZE_T written = 0;
    if (!WriteProcessMemory(process, remotePath, dllPath.c_str(), bytes, &written) || written != bytes) {
        VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
        error = L"无法把 Hook 模块路径传入目标程序。";
        return false;
    }

    HMODULE localKernel = GetModuleHandleW(L"kernel32.dll");
    FARPROC localLoadLibrary = localKernel == nullptr ? nullptr : GetProcAddress(localKernel, "LoadLibraryW");
    if (localLoadLibrary == nullptr) {
        VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
        error = L"无法解析系统加载入口。";
        return false;
    }
    // Same-bitness system DLLs map at identical addresses, so the local entry
    // point is valid inside the suspended target.
    const auto remoteLoadLibrary = reinterpret_cast<LPTHREAD_START_ROUTINE>(localLoadLibrary);

    DWORD loadResult = 0;
    const bool loaded = RunRemoteThread(process, remoteLoadLibrary, remotePath, loadResult, error);
    VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
    if (!loaded || loadResult == 0) {
        if (error.empty()) {
            error = L"目标程序未能加载 Hook 模块。";
        }
        return false;
    }

    HMODULE localHook = LoadLibraryW(dllPath.c_str());
    FARPROC localInitialize = localHook == nullptr ? nullptr : GetProcAddress(localHook, "ChronoShiftInitialize");
    if (localInitialize == nullptr) {
        error = L"Hook 模块缺少初始化入口。";
        return false;
    }
    LPTHREAD_START_ROUTINE remoteInitialize = nullptr;
    if (!RemoteAddressForLocalFunction(process, processId, localInitialize, remoteInitialize)) {
        error = L"无法把 Hook 初始化入口映射到目标程序。";
        return false;
    }

    DWORD initializeResult = 0;
    if (!RunRemoteThread(process, remoteInitialize, nullptr, initializeResult, error)) {
        return false;
    }
    if (initializeResult != 1) {
        error = L"Hook 初始化失败。请确认目标日期有效，并检查目标程序权限。";
        return false;
    }
    return true;
}

// Launches the target inside this process's bitness.
bool LaunchHere(const LaunchConfig& config, std::wstring& error, DWORD& processId)
{
    DWORD binaryType = 0;
    if (!GetBinaryTypeW(config.target.c_str(), &binaryType)) {
        error = L"无法读取所选程序。";
        return false;
    }
    const bool targetIs64 = binaryType == SCS_64BIT_BINARY;
    if (!targetIs64 && binaryType != SCS_32BIT_BINARY) {
        error = L"请选择 32 位或 64 位 Windows 程序。";
        return false;
    }
    if (targetIs64 != kBuildIs64) {
        error = L"目标程序位数与当前启动器不一致。";
        return false;
    }

    const std::wstring dllPath = SiblingPath(kThisHookDll);
    if (GetFileAttributesW(dllPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        error = std::wstring(L"找不到 ") + kThisHookDll + L"。请把它与 ChronoShift 放在同一目录。";
        return false;
    }

    std::wstring workingDirectory = config.workingDirectory;
    if (workingDirectory.empty()) {
        const std::size_t slash = config.target.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            workingDirectory = config.target.substr(0, slash);
        }
    }

    std::wstring commandLine = QuoteArgument(config.target);
    if (!config.arguments.empty()) {
        commandLine.push_back(L' ');
        commandLine += config.arguments;
    }
    std::vector<wchar_t> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back(L'\0');

    std::vector<wchar_t> environment = MakeEnvironment(config, {});
    if (environment.empty()) {
        error = L"无法准备目标程序环境变量。";
        return false;
    }

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION processInfo{};
    const BOOL created = CreateProcessW(config.target.c_str(), mutableCommand.data(), nullptr, nullptr,
                                        FALSE, CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
                                        environment.data(),
                                        workingDirectory.empty() ? nullptr : workingDirectory.c_str(),
                                        &startup, &processInfo);
    if (!created) {
        error = L"无法创建目标程序。若目标程序需要管理员权限，请以相同权限运行 ChronoShift。";
        return false;
    }

    HANDLE process = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                                     PROCESS_VM_WRITE | PROCESS_VM_READ | PROCESS_TERMINATE | SYNCHRONIZE,
                                 FALSE, processInfo.dwProcessId);
    bool ready = process != nullptr && InjectHook(process, processInfo.dwProcessId, dllPath, error);
    if (ready && ResumeThread(processInfo.hThread) == static_cast<DWORD>(-1)) {
        ready = false;
        error = L"Hook 已安装，但无法恢复目标程序线程。";
    }

    if (!ready) {
        TerminateProcess(processInfo.hProcess, 1);
        if (process != nullptr) {
            CloseHandle(process);
        }
        CloseHandle(processInfo.hThread);
        CloseHandle(processInfo.hProcess);
        if (error.empty()) {
            error = L"无法打开目标程序进程。";
        }
        return false;
    }

    processId = processInfo.dwProcessId;
    CloseHandle(process);
    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);
    return true;
}

// 32-bit target from the 64-bit build: hand everything to the x86 launcher.
bool LaunchViaHelper(const LaunchConfig& config, std::wstring& error)
{
    const std::wstring helper = SiblingPath(kHelperLauncher);
    if (GetFileAttributesW(helper.c_str()) == INVALID_FILE_ATTRIBUTES) {
        error = std::wstring(L"找不到 ") + kHelperLauncher +
                L"。启动 32 位程序需要它，请保持发行包文件完整。";
        return false;
    }

    std::vector<std::pair<std::wstring, std::wstring>> extra = {
        {L"CHRONOSHIFT_TARGET", config.target},
        {L"CHRONOSHIFT_ARGS", config.arguments},
        {L"CHRONOSHIFT_WORKDIR", config.workingDirectory},
    };
    std::vector<wchar_t> environment = MakeEnvironment(config, extra);
    if (environment.empty()) {
        error = L"无法准备启动环境。";
        return false;
    }

    std::wstring commandLine = QuoteArgument(helper) + L" /run-from-env";
    std::vector<wchar_t> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back(L'\0');

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION processInfo{};
    if (!CreateProcessW(helper.c_str(), mutableCommand.data(), nullptr, nullptr, FALSE,
                        CREATE_UNICODE_ENVIRONMENT, environment.data(), nullptr, &startup, &processInfo)) {
        error = std::wstring(L"无法启动 32 位辅助组件（错误码 ") + std::to_wstring(GetLastError()) + L"）。";
        return false;
    }
    WaitForSingleObject(processInfo.hProcess, 30000);
    DWORD exitCode = 1;
    GetExitCodeProcess(processInfo.hProcess, &exitCode);
    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);
    if (exitCode != 0) {
        // The helper already showed the detailed message.
        error.clear();
        return false;
    }
    return true;
}

bool ValidateDate(const std::wstring& date, const std::wstring& time, std::wstring& message)
{
    int year = 0, month = 0, day = 0;
    if (date.size() != 10 || swscanf(date.c_str(), L"%d-%d-%d", &year, &month, &day) != 3) {
        message = L"日期格式应为 YYYY-MM-DD。";
        return false;
    }
    int hour = 0, minute = 0, second = 0;
    if (time.size() != 8 || swscanf(time.c_str(), L"%d:%d:%d", &hour, &minute, &second) != 3 ||
        hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) {
        message = L"时间格式应为 HH:MM:SS（24 小时制）。";
        return false;
    }

    SYSTEMTIME requested{};
    requested.wYear = static_cast<WORD>(year);
    requested.wMonth = static_cast<WORD>(month);
    requested.wDay = static_cast<WORD>(day);
    FILETIME checked{};
    SYSTEMTIME roundtrip{};
    if (year < 1601 || year > 9999 || month < 1 || month > 12 || day < 1 || day > 31 ||
        !SystemTimeToFileTime(&requested, &checked) || !FileTimeToSystemTime(&checked, &roundtrip) ||
        roundtrip.wYear != year || roundtrip.wMonth != month || roundtrip.wDay != day) {
        message = L"请输入有效日期，例如 2022-10-01。";
        return false;
    }
    return true;
}

bool DispatchLaunch(const LaunchConfig& config, std::wstring& error)
{
    DWORD binaryType = 0;
    if (!GetBinaryTypeW(config.target.c_str(), &binaryType)) {
        error = L"无法读取所选程序。";
        return false;
    }
    const bool targetIs64 = binaryType == SCS_64BIT_BINARY;

    if (targetIs64 == kBuildIs64) {
        DWORD processId = 0;
        return LaunchHere(config, error, processId);
    }
    if (kBuildIs64 && !targetIs64) {
        return LaunchViaHelper(config, error);
    }
    error = L"当前是 32 位版本，只能启动 32 位程序。";
    return false;
}

// ---------------------------------------------------------------------------
// Shortcuts
// ---------------------------------------------------------------------------

std::wstring DesktopDirectory()
{
    wchar_t path[MAX_PATH]{};
    if (SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, SHGFP_TYPE_CURRENT, path) != S_OK) {
        return {};
    }
    return path;
}

bool CreateShortcut(const std::wstring& shortcutPath, const std::wstring& profilePath,
                    const std::wstring& iconSource, const std::wstring& description,
                    std::wstring& error, bool runAsAdmin = false)
{
    IShellLinkW* link = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                  reinterpret_cast<void**>(&link));
    if (FAILED(hr) || link == nullptr) {
        error = L"无法创建快捷方式对象。";
        return false;
    }

    const std::wstring launcher = SiblingPath(kLauncherName);
    const std::wstring arguments = L"/profile " + QuoteArgument(profilePath);

    link->SetPath(launcher.c_str());
    link->SetArguments(arguments.c_str());
    link->SetWorkingDirectory(ExeDirectory().c_str());
    link->SetIconLocation(iconSource.c_str(), 0);
    link->SetDescription(description.c_str());

    // "Run as administrator" is stored in the link's extra data, not in the
    // target or the arguments.
    IShellLinkDataList* dataList = nullptr;
    if (SUCCEEDED(link->QueryInterface(IID_IShellLinkDataList,
                                       reinterpret_cast<void**>(&dataList))) &&
        dataList != nullptr) {
        DWORD flags = 0;
        if (SUCCEEDED(dataList->GetFlags(&flags))) {
            if (runAsAdmin) {
                flags |= SLDF_RUNAS_USER;
            } else {
                flags &= ~static_cast<DWORD>(SLDF_RUNAS_USER);
            }
            dataList->SetFlags(flags);
        }
        dataList->Release();
    }

    IPersistFile* file = nullptr;
    hr = link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&file));
    bool ok = false;
    if (SUCCEEDED(hr) && file != nullptr) {
        ok = SUCCEEDED(file->Save(shortcutPath.c_str(), TRUE));
        file->Release();
    }
    link->Release();
    if (!ok) {
        error = L"无法写入快捷方式文件。";
    }
    return ok;
}

// ---------------------------------------------------------------------------
// GUI
// ---------------------------------------------------------------------------

HFONT g_uiFont = nullptr;

// One font for the whole window keeps labels and controls on the same rhythm.
HFONT UiFont()
{
    if (g_uiFont == nullptr) {
        NONCLIENTMETRICSW metrics{};
        metrics.cbSize = sizeof(metrics);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0)) {
            g_uiFont = CreateFontIndirectW(&metrics.lfMessageFont);
        }
        if (g_uiFont == nullptr) {
            g_uiFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        }
    }
    return g_uiFont;
}

HWND AddControl(HWND parent, const wchar_t* className, const wchar_t* text, DWORD style,
                int x, int y, int width, int height, int id)
{
    HWND control = CreateWindowExW(0, className, text, WS_CHILD | WS_VISIBLE | style,
                                   x, y, width, height, parent,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                   GetModuleHandleW(nullptr), nullptr);
    if (control != nullptr) {
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(UiFont()), TRUE);
    }
    return control;
}

// Checkboxes are owner-drawn: the native themed box looks foreign next to the
// flat fields, and on classic themes it falls back to a 1990s square.
bool CheckedState(HWND box)
{
    return box != nullptr && GetWindowLongPtrW(box, GWLP_USERDATA) != 0;
}

void SetCheckedState(HWND box, bool checked)
{
    if (box == nullptr) {
        return;
    }
    SetWindowLongPtrW(box, GWLP_USERDATA, checked ? 1 : 0);
    InvalidateRect(box, nullptr, TRUE);
}

void ToggleCheckedState(HWND box)
{
    SetCheckedState(box, !CheckedState(box));
}

LaunchConfig ConfigFromWindow()
{
    LaunchConfig config;
    config.target = WindowText(g_programPath);

    SYSTEMTIME picked{};
    SendMessageW(g_virtualDate, DTM_GETSYSTEMTIME, 0, reinterpret_cast<LPARAM>(&picked));
    wchar_t date[32]{};
    _snwprintf_s(date, _countof(date), _TRUNCATE, L"%04u-%02u-%02u",
                 picked.wYear, picked.wMonth, picked.wDay);
    config.date = date;

    SendMessageW(g_virtualTime, DTM_GETSYSTEMTIME, 0, reinterpret_cast<LPARAM>(&picked));
    wchar_t time[32]{};
    _snwprintf_s(time, _countof(time), _TRUNCATE, L"%02u:%02u:%02u",
                 picked.wHour, picked.wMinute, picked.wSecond);
    config.time = time;

    config.ticking = CheckedState(g_ticking);
    config.tickVirtual = CheckedState(g_tickVirtual);
    config.arguments = WindowText(g_arguments);
    config.workingDirectory = WindowText(g_workingDirectory);
    return config;
}

void SetPickerFromStrings(HWND picker, const std::wstring& date, const std::wstring& time)
{
    SYSTEMTIME picked{};
    picked.wYear = 2021;
    picked.wMonth = 10;
    picked.wDay = 1;
    int year = 0, month = 0, day = 0;
    if (date.size() == 10 && swscanf(date.c_str(), L"%d-%d-%d", &year, &month, &day) == 3) {
        picked.wYear = static_cast<WORD>(year);
        picked.wMonth = static_cast<WORD>(month);
        picked.wDay = static_cast<WORD>(day);
    }
    int hour = 0, minute = 0, second = 0;
    if (time.size() == 8 && swscanf(time.c_str(), L"%d:%d:%d", &hour, &minute, &second) == 3) {
        picked.wHour = static_cast<WORD>(hour);
        picked.wMinute = static_cast<WORD>(minute);
        picked.wSecond = static_cast<WORD>(second);
    }
    SendMessageW(picker, DTM_SETSYSTEMTIME, GDT_VALID, reinterpret_cast<LPARAM>(&picked));
}

void ApplyConfigToWindow(const LaunchConfig& config)
{
    SetWindowTextW(g_programPath, config.target.c_str());
    SetPickerFromStrings(g_virtualDate, config.date, L"");
    SetPickerFromStrings(g_virtualTime, config.date, config.time);
    SetWindowTextW(g_arguments, config.arguments.c_str());
    SetWindowTextW(g_workingDirectory, config.workingDirectory.c_str());
    SetCheckedState(g_ticking, config.ticking);
    SetCheckedState(g_tickVirtual, config.tickVirtual);
}

void ShowError(HWND owner, const std::wstring& text)
{
    ShowMessageBox(owner, text.c_str(), L"ChronoShift", MB_OK | MB_ICONERROR);
}

void BrowseForProgram(HWND window)
{
    wchar_t path[MAX_PATH]{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = window;
    dialog.lpstrFilter = L"Windows 程序 (*.exe)\0*.exe\0所有文件 (*.*)\0*.*\0\0";
    dialog.lpstrFile = path;
    dialog.nMaxFile = MAX_PATH;
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&dialog)) {
        SetWindowTextW(g_programPath, path);
        if (WindowText(g_workingDirectory).empty()) {
            const std::wstring selected(path);
            const std::size_t slash = selected.find_last_of(L"\\/");
            if (slash != std::wstring::npos) {
                SetWindowTextW(g_workingDirectory, selected.substr(0, slash).c_str());
            }
        }
    }
}

// ---------------------------------------------------------------------------
// File association
//
// Double-clicking a ".xxx" file should route through ChronoShift, which then
// starts the target program with the saved date and passes the file as an
// argument:
//     "ChronoShift.exe" /profile "<ini>" "%1"
// Only HKCU is written, and the *default* handler is still chosen by the user in
// the system "open with" dialog: Windows 10+ rejects silent default changes.
// ---------------------------------------------------------------------------

bool WriteRegString(HKEY root, const std::wstring& subkey, const wchar_t* name, const std::wstring& value)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(root, subkey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const DWORD bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    const LSTATUS status = RegSetValueExW(key, name, 0, REG_SZ,
                                          reinterpret_cast<const BYTE*>(value.c_str()), bytes);
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}

bool WriteRegNone(HKEY root, const std::wstring& subkey, const wchar_t* name)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(root, subkey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const LSTATUS status = RegSetValueExW(key, name, 0, REG_NONE, nullptr, 0);
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}

std::wstring LowerExtension(const std::wstring& path)
{
    const std::size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || dot + 1 >= path.size()) {
        return {};
    }
    std::wstring extension = path.substr(dot);
    if (extension.find(L'\\') != std::wstring::npos || extension.find(L'/') != std::wstring::npos) {
        return {};
    }
    for (wchar_t& ch : extension) {
        ch = static_cast<wchar_t>(towlower(ch));
    }
    return extension;
}

bool PickSampleFile(HWND owner, const wchar_t* title, std::wstring& selected)
{
    wchar_t buffer[MAX_PATH]{};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrFilter = L"所有文件 (*.*)\0*.*\0\0";
    dialog.lpstrFile = buffer;
    dialog.nMaxFile = MAX_PATH;
    dialog.lpstrTitle = title;
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&dialog)) {
        return false;
    }
    selected.assign(buffer);
    return true;
}

// Resolves SHOpenWithDialog dynamically: the export does not exist before
// Windows 8 and this SDK may not declare it.
bool ShowOpenWithDialog(HWND owner, const std::wstring& extension, const std::wstring& progId)
{
    using SHOpenWithDialogFn = HRESULT(WINAPI*)(HWND, const void*);
    struct OpenAsInfo {
        const wchar_t* pcszFile;
        const wchar_t* pcszClass;
        unsigned long oaifInvocations;
        unsigned long dwFlags;
    };

    HMODULE shell32 = GetModuleHandleW(L"shell32.dll");
    if (shell32 == nullptr) {
        return false;
    }
    auto openWith = reinterpret_cast<SHOpenWithDialogFn>(GetProcAddress(shell32, "SHOpenWithDialog"));
    if (openWith == nullptr) {
        return false;
    }
    // OAIF_ALLOW_REGISTRATION | OAIF_REGISTER_EXT
    OpenAsInfo info{extension.c_str(), progId.c_str(), 1 | 2, 0};
    return SUCCEEDED(openWith(owner, &info));
}

std::vector<std::wstring> ParseExtensions(const std::wstring& text)
{
    std::vector<std::wstring> extensions;
    std::wstring current;
    auto flush = [&]() {
        if (current.empty()) {
            return;
        }
        for (wchar_t& ch : current) {
            ch = static_cast<wchar_t>(towlower(ch));
        }
        if (current.front() != L'.') {
            current.insert(current.begin(), L'.');
        }
        for (const std::wstring& existing : extensions) {
            if (existing == current) {
                current.clear();
                return;
            }
        }
        extensions.push_back(current);
        current.clear();
    };
    for (wchar_t ch : text) {
        if (ch == L',' || ch == L';' || ch == L' ' || ch == L'\t' || ch == L'\r' ||
            ch == L'\n' || ch == L'\x3001' || ch == L'\xFF0C') {
            flush();
        } else {
            current.push_back(ch);
        }
    }
    flush();
    return extensions;
}

// Explorer keeps per-extension icons in its icon cache and only drops them on
// an association change; even then an item already on screen can keep the old
// picture. Flush the notification and let the shell rebuild the cache file.
std::wstring ReadRegString(HKEY root, const std::wstring& subkey, const wchar_t* name)
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subkey.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return {};
    }
    wchar_t buffer[2048]{};
    DWORD bytes = static_cast<DWORD>(sizeof(buffer) - sizeof(wchar_t));
    DWORD type = 0;
    const LSTATUS status = RegQueryValueExW(key, name, nullptr, &type,
                                            reinterpret_cast<LPBYTE>(buffer), &bytes);
    RegCloseKey(key);
    if (status != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        return {};
    }
    if (bytes >= sizeof(buffer)) {
        bytes = sizeof(buffer) - sizeof(wchar_t);
    }
    buffer[bytes / sizeof(wchar_t)] = L'\0';
    return std::wstring(buffer);
}

void RefreshShellIcons()
{
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST | SHCNF_FLUSH, nullptr, nullptr);

    wchar_t system32[MAX_PATH]{};
    const UINT length = GetSystemDirectoryW(system32, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return;
    }
    const std::wstring tool = std::wstring(system32) + L"\\ie4uinit.exe";
    if (GetFileAttributesW(tool.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return;
    }
    std::wstring command = L"\"" + tool + L"\" -show";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION process{};
    if (CreateProcessW(tool.c_str(), command.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
}


// The only reliable way to get already-cached file icons redrawn: stop the
// shell, drop its icon cache, start it again. Everything the shell holds is
// re-created on start, so the new ProgID icons are picked up immediately.
void TerminateShellProcesses()
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return;
    }
    std::vector<HANDLE> processes;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
        if (_wcsicmp(entry.szExeFile, L"explorer.exe") != 0) {
            continue;
        }
        HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, entry.th32ProcessID);
        if (process != nullptr) {
            TerminateProcess(process, 0);
            processes.push_back(process);
        }
    }
    CloseHandle(snapshot);
    // The databases stay locked until the process really exits, so wait before
    // trying to delete anything.
    for (HANDLE process : processes) {
        WaitForSingleObject(process, 3000);
        CloseHandle(process);
    }
}

// One pass over the shell's icon and thumbnail databases. Returns how many
// files were actually removed; a locked file simply stays for the next pass.
int DeleteShellIconCaches()
{
    wchar_t localAppData[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) == 0) {
        return 0;
    }
    const std::wstring folder = std::wstring(localAppData) + L"\\Microsoft\\Windows\\Explorer";
    int removed = 0;
    for (const wchar_t* pattern : {L"\\iconcache_*.db", L"\\thumbcache_*.db", L"\\IconCache.db"}) {
        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileW((folder + pattern).c_str(), &data);
        if (find == INVALID_HANDLE_VALUE) {
            continue;
        }
        do {
            if (DeleteFileW((folder + L"\\" + data.cFileName).c_str())) {
                ++removed;
            }
        } while (FindNextFileW(find, &data));
        FindClose(find);
    }
    return removed;
}

void StartExplorer()
{
    wchar_t windows[MAX_PATH]{};
    if (GetWindowsDirectoryW(windows, MAX_PATH) == 0) {
        return;
    }
    const std::wstring command = std::wstring(windows) + L"\\explorer.exe";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (CreateProcessW(command.c_str(), const_cast<wchar_t*>(command.c_str()), nullptr, nullptr, FALSE, 0,
                       nullptr, nullptr, &startup, &process)) {
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
}

// Stops the shell, deletes its icon + thumbnail databases, starts it again.
//
// Both databases matter: the corner badge on a thumbnail is the file type icon
// baked into the cached thumbnail, so dropping only the icon cache leaves the
// old badge in place. Deletion is retried because Windows restarts the shell by
// itself and locks the files again as soon as it does.
// Rebuilds the cached thumbnail of every file under a folder, which is what
// actually redraws the small type badge in the corner.
int RefreshFolderThumbnails(const std::wstring& folder, int depth)
{
    if (depth > 4) {
        return 0;
    }
    int count = 0;
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW((folder + L"\\*").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return 0;
    }
    do {
        if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) {
            continue;
        }
        const std::wstring child = folder + L"\\" + data.cFileName;
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            count += RefreshFolderThumbnails(child, depth + 1);
            continue;
        }
        SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATH | SHCNF_FLUSH, child.c_str(), nullptr);
        ++count;
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return count;
}

int RemainingShellIconCaches()
{
    wchar_t localAppData[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) == 0) {
        return 0;
    }
    const std::wstring folder = std::wstring(localAppData) + L"\\Microsoft\\Windows\\Explorer";
    int remaining = 0;
    for (const wchar_t* pattern : {L"\\iconcache_*.db", L"\\thumbcache_*.db", L"\\IconCache.db"}) {
        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileW((folder + pattern).c_str(), &data);
        if (find == INVALID_HANDLE_VALUE) {
            continue;
        }
        do {
            ++remaining;
        } while (FindNextFileW(find, &data));
        FindClose(find);
    }
    return remaining;
}

int RestartExplorerAndRebuildIcons()
{
    const bool shellWasRunning = FindWindowW(L"Shell_TrayWnd", nullptr) != nullptr;

    // Windows restarts the shell within a few hundred milliseconds, and the
    // restarted shell maps the icon databases again, so deletion keeps losing
    // the race. AutoRestartShell is per-user and can be switched off briefly.
    const std::wstring winlogon = L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon";
    const std::wstring previousAutoRestart =
        ReadRegString(HKEY_CURRENT_USER, winlogon, L"AutoRestartShell");
    if (previousAutoRestart != L"0") {
        WriteRegString(HKEY_CURRENT_USER, winlogon, L"AutoRestartShell", L"0");
    }

    int removed = 0;
    for (int attempt = 0; attempt < 12 && RemainingShellIconCaches() > 0; ++attempt) {
        TerminateShellProcesses();
        const int pass = DeleteShellIconCaches();
        removed += pass;
        if (pass == 0) {
            Sleep(120);
        }
    }

    if (previousAutoRestart != L"0") {
        if (previousAutoRestart.empty()) {
            HKEY key = nullptr;
            if (RegOpenKeyExW(HKEY_CURRENT_USER, winlogon.c_str(), 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS) {
                RegDeleteValueW(key, L"AutoRestartShell");
                RegCloseKey(key);
            }
        } else {
            WriteRegString(HKEY_CURRENT_USER, winlogon, L"AutoRestartShell", previousAutoRestart);
        }
    }

    if (shellWasRunning || FindWindowW(L"Shell_TrayWnd", nullptr) == nullptr) {
        StartExplorer();
    }
    return removed;
}



void WriteRepairLog(const std::wstring& text)
{
    wchar_t temp[MAX_PATH]{};
    if (GetTempPathW(MAX_PATH, temp) == 0) {
        return;
    }
    const std::wstring path = std::wstring(temp) + L"chronoshift-fix-icons.log";
    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (bytes > 1) {
        std::string utf8(static_cast<std::size_t>(bytes), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, utf8.data(), bytes, nullptr, nullptr);
        utf8.resize(static_cast<std::size_t>(bytes - 1));
        utf8 += "\r\n";
        DWORD written = 0;
        WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    }
    CloseHandle(file);
}

// Killing Explorer also kills every process Explorer started (it puts its
// children in a job object), which would take this launcher down in the middle
// of the repair. So the repair runs in a detached process outside that job.
bool StartIconRepairWorker()
{
    wchar_t self[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, self, MAX_PATH) == 0) {
        return false;
    }
    std::wstring command = L"\"" + std::wstring(self) + L"\" /fix-icons-worker";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION process{};

    DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
    bool started = CreateProcessW(self, command.data(), nullptr, nullptr, FALSE,
                                  flags | CREATE_BREAKAWAY_FROM_JOB, nullptr, nullptr, &startup,
                                  &process) != FALSE;
    if (!started) {
        WriteRepairLog(L"parent: breakaway failed, error " + std::to_wstring(GetLastError()));
        // The job may forbid breaking away; try in-job and hope the shell's
        // restart does not land before the repair finishes.
        started = CreateProcessW(self, command.data(), nullptr, nullptr, FALSE, flags, nullptr,
                                 nullptr, &startup, &process) != FALSE;
        if (!started) {
            WriteRepairLog(L"parent: plain spawn failed, error " + std::to_wstring(GetLastError()));
        }
    }
    if (started) {
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
    return started;
}


// Detached worker: waits for the launcher to finish its UI update, then stops
// the shell, drops the icon and thumbnail databases and starts the shell again.
int RunIconRepairWorker()
{
    Sleep(600);
    const int removed = RestartExplorerAndRebuildIcons();
    WriteRepairLog(L"fix-icons: removed " + std::to_wstring(removed) + L" cache files");
    return 0;
}


// ---------------------------------------------------------------------------
// Per-extension handler copies
//
// The small badge Explorer draws on a thumbnail is the icon of the executable
// that opens the file, not the ProgID's DefaultIcon. So to keep the original
// program's badge, each extension gets its own copy of this launcher with that
// program's icon embedded, and the open command points at the copy.
// ---------------------------------------------------------------------------

struct IconReference {
    std::wstring path;
    int index = 0;
};

bool ParseIconReference(const std::wstring& value, IconReference& reference)
{
    if (value.empty()) {
        return false;
    }
    std::wstring path;
    std::wstring indexText;
    if (value.front() == L'"') {
        const std::size_t close = value.find(L'"', 1);
        if (close == std::wstring::npos) {
            return false;
        }
        path = value.substr(1, close - 1);
        const std::size_t comma = value.find(L',', close);
        if (comma != std::wstring::npos) {
            indexText = value.substr(comma + 1);
        }
    } else {
        const std::size_t comma = value.find_last_of(L',');
        path = comma == std::wstring::npos ? value : value.substr(0, comma);
        if (comma != std::wstring::npos) {
            indexText = value.substr(comma + 1);
        }
    }
    while (!path.empty() && iswspace(static_cast<wint_t>(path.back())) != 0) {
        path.pop_back();
    }
    while (!indexText.empty() && iswspace(static_cast<wint_t>(indexText.front())) != 0) {
        indexText.erase(indexText.begin());
    }

    wchar_t expanded[MAX_PATH * 2]{};
    if (!path.empty() && ExpandEnvironmentStringsW(path.c_str(), expanded, _countof(expanded)) > 0) {
        path = expanded;
    }
    reference.path = path;
    reference.index = indexText.empty() ? 0 : _wtoi(indexText.c_str());
    return !reference.path.empty() &&
           GetFileAttributesW(reference.path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// Serialises the icon at (path,index) into an .ico image, keeping the alpha
// channel of the source icon.
std::vector<unsigned char> BuildIcoImage(const IconReference& reference)
{
    HICON icon = nullptr;
    // Some DefaultIcon values point past the end of the file's icon list; fall
    // back to its first icon rather than giving up.
    for (const int index : {reference.index, 0}) {
        for (const int size : {128, 96, 64, 48, 32}) {
            HICON candidate = nullptr;
            if (PrivateExtractIconsW(reference.path.c_str(), index, size, size, &candidate, nullptr,
                                     1, 0) == 1 &&
                candidate != nullptr) {
                icon = candidate;
                break;
            }
        }
        if (icon != nullptr || index == 0) {
            break;
        }
    }
    if (icon == nullptr) {
        return {};
    }

    ICONINFO info{};
    if (!GetIconInfo(icon, &info)) {
        DestroyIcon(icon);
        return {};
    }
    BITMAP colour{};
    GetObjectW(info.hbmColor, sizeof(colour), &colour);
    const int width = colour.bmWidth;
    const int height = colour.bmHeight;
    if (width <= 0 || height <= 0 || width > 256 || height > 256) {
        DeleteObject(info.hbmColor);
        DeleteObject(info.hbmMask);
        DestroyIcon(icon);
        return {};
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    std::vector<unsigned char> pixels(static_cast<std::size_t>(width) * height * 4);
    HDC screen = GetDC(nullptr);
    const int lines = GetDIBits(screen, info.hbmColor, 0, static_cast<UINT>(height), pixels.data(),
                                &bmi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, screen);
    DeleteObject(info.hbmColor);
    DeleteObject(info.hbmMask);
    DestroyIcon(icon);
    if (lines != height) {
        return {};
    }

    const std::size_t xorSize = static_cast<std::size_t>(width) * height * 4;
    const std::size_t maskRow = ((width + 31) / 32) * 4;
    const std::size_t maskSize = maskRow * height;

    std::vector<unsigned char> image(sizeof(BITMAPINFOHEADER) + xorSize + maskSize, 0);
    auto* header = reinterpret_cast<BITMAPINFOHEADER*>(image.data());
    header->biSize = sizeof(BITMAPINFOHEADER);
    header->biWidth = width;
    header->biHeight = height * 2;
    header->biPlanes = 1;
    header->biBitCount = 32;
    header->biCompression = BI_RGB;
    header->biSizeImage = static_cast<DWORD>(xorSize + maskSize);
    // ICO stores the colour bitmap bottom-up.
    for (int y = 0; y < height; ++y) {
        std::memcpy(&image[sizeof(BITMAPINFOHEADER) + static_cast<std::size_t>(y) * width * 4],
                    &pixels[static_cast<std::size_t>(height - 1 - y) * width * 4],
                    static_cast<std::size_t>(width) * 4);
    }

    std::vector<unsigned char> ico(6 + 16 + image.size(), 0);
    ico[2] = 1;   // type: icon
    ico[4] = 1;   // one image
    unsigned char* entry = &ico[6];
    entry[0] = width >= 256 ? 0 : static_cast<unsigned char>(width);
    entry[1] = height >= 256 ? 0 : static_cast<unsigned char>(height);
    entry[4] = 1;    // planes
    entry[6] = 32;   // bpp
    const DWORD size = static_cast<DWORD>(image.size());
    std::memcpy(&entry[8], &size, sizeof(size));
    const DWORD offset = 6 + 16;
    std::memcpy(&entry[12], &offset, sizeof(offset));
    std::memcpy(&ico[22], image.data(), image.size());
    return ico;
}

bool EmbedIcon(const std::wstring& exePath, const std::vector<unsigned char>& ico)
{
    if (ico.size() < 22) {
        return false;
    }
    DWORD size = 0;
    DWORD offset = 0;
    std::memcpy(&size, &ico[14], sizeof(size));
    std::memcpy(&offset, &ico[18], sizeof(offset));
    if (offset + size > ico.size()) {
        return false;
    }

    HANDLE update = BeginUpdateResourceW(exePath.c_str(), FALSE);
    if (update == nullptr) {
        WriteRepairLog(L"embed: BeginUpdateResource failed " + std::to_wstring(GetLastError()));
        return false;
    }
    const WORD language = MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL);
    // Replacing an existing group is fine; deleting it first makes the update
    // handle fail afterwards, so the group is overwritten in place.
    const bool addedIcon =
        UpdateResourceW(update, RT_ICON, MAKEINTRESOURCEW(201), language,
                        const_cast<unsigned char*>(&ico[offset]), size) != FALSE;
    if (!addedIcon) {
        WriteRepairLog(L"embed: UpdateResource(icon) failed " + std::to_wstring(GetLastError()));
    }

    std::vector<unsigned char> group(6 + 14, 0);
    group[2] = 1;
    group[4] = 1;
    unsigned char* entry = &group[6];
    entry[0] = ico[6];
    entry[1] = ico[7];
    entry[4] = 1;
    entry[6] = 32;
    std::memcpy(&entry[8], &size, sizeof(size));
    const WORD id = 201;
    std::memcpy(&entry[12], &id, sizeof(id));
    const bool added = UpdateResourceW(update, RT_GROUP_ICON, MAKEINTRESOURCEW(101), language,
                                       group.data(), static_cast<DWORD>(group.size())) != FALSE;
    if (!added) {
        WriteRepairLog(L"embed: UpdateResource(group) failed " + std::to_wstring(GetLastError()));
    }
    const bool ended = EndUpdateResourceW(update, FALSE) != FALSE;
    if (!ended) {
        WriteRepairLog(L"embed: EndUpdateResource failed " + std::to_wstring(GetLastError()));
    }
    return ended && added;
}

// Creates (or refreshes) the per-extension launcher copy and returns its path.
std::wstring PrepareHandlerCopy(const std::wstring& extension, const std::wstring& iconValue,
                                const std::wstring& programTag = std::wstring())
{
    IconReference reference;
    if (!ParseIconReference(iconValue, reference)) {
        WriteRepairLog(L"handler: cannot parse icon value [" + iconValue + L"]");
        return {};
    }
    const std::vector<unsigned char> ico = BuildIcoImage(reference);
    if (ico.empty()) {
        WriteRepairLog(L"handler: cannot read icon " + reference.path + L"," +
                       std::to_wstring(reference.index));
        return {};
    }

    wchar_t self[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, self, MAX_PATH) == 0) {
        return {};
    }
    const std::wstring selfPath(self);
    const std::size_t slash = selfPath.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return {};
    }
    std::wstring tag = extension.substr(1);   // "3dm"
    for (wchar_t& ch : tag) {
        if (ch == L'.' || ch == L' ' || ch == L'\\' || ch == L'/') {
            ch = L'-';
        }
    }
    if (tag.empty()) {
        return {};
    }
    // The icon differs per program, so the copy must too.
    if (!programTag.empty()) {
        tag = programTag + L"-" + tag;
    }
    const std::wstring handler = selfPath.substr(0, slash) + L"\\ChronoShift-" + tag + L".exe";
    if (!CopyFileW(selfPath.c_str(), handler.c_str(), FALSE) &&
        GetFileAttributesW(handler.c_str()) == INVALID_FILE_ATTRIBUTES) {
        WriteRepairLog(L"handler: cannot copy to " + handler);
        return {};
    }
    if (!EmbedIcon(handler, ico)) {
        WriteRepairLog(L"handler: cannot embed icon into " + handler);
        DeleteFileW(handler.c_str());
        return {};
    }
    return handler;
}

std::wstring Lowered(std::wstring text)
{
    for (wchar_t& ch : text) {
        ch = static_cast<wchar_t>(towlower(ch));
    }
    return text;
}
std::wstring FileNameOf(const std::wstring& path)
{
    const std::size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

std::wstring LauncherPath()
{
    wchar_t self[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, self, MAX_PATH) == 0) {
        return {};
    }
    return self;
}

// Short, registry-safe name for a program: "Rhino.exe" -> "Rhino".
std::wstring ProgramTag(const std::wstring& target)
{
    std::wstring stem = FileNameOf(target);
    const std::size_t dot = stem.find_last_of(L'.');
    if (dot != std::wstring::npos) {
        stem = stem.substr(0, dot);
    }
    std::wstring tag;
    for (const wchar_t ch : stem) {
        if (iswalnum(static_cast<wint_t>(ch)) != 0 || ch == L'_') {
            tag.push_back(ch);
        }
    }
    return tag;
}

// Associations belong to a program, not just to a file type: two programs may
// each keep their own set of rules for the same extension, and the program
// selected in the main window decides which set is in force.
//   ProgID      "ChronoShift.Rhino.3dm"   (legacy: "ChronoShift.3dm")
//   handler exe "ChronoShift-Rhino-3dm.exe"
std::wstring ProgIdFor(const std::wstring& extension, const std::wstring&)
{
    // One ProgID per extension, deliberately. Windows stores the "always open
    // with this app" choice in a hash-protected UserChoice key that is bound to
    // the ProgID name; renaming the ProgID (to tag it with the program) makes
    // that choice silently invalid, and the next double-click opens the old
    // program instead. The program a type belongs to is recorded in the profile
    // the command points at, which is enough to switch rules by re-registering.
    return L"ChronoShift" + extension;
}

// "ChronoShift.Rhino.3dm" + ".3dm" -> "Rhino"; legacy entries give "".
std::wstring ProgramTagFromProgId(const std::wstring& progId, const std::wstring& extension)
{
    const std::wstring prefix = L"ChronoShift.";
    if (_wcsnicmp(progId.c_str(), prefix.c_str(), prefix.size()) != 0) {
        return {};
    }
    if (progId.size() <= prefix.size() + extension.size()) {
        return {};
    }
    std::wstring middle =
        progId.substr(prefix.size(), progId.size() - prefix.size() - extension.size());
    if (!middle.empty() && middle.back() == L'.') {
        middle.pop_back();
    }
    return middle;
}
// "Rhino 8 模型 (ChronoShift)" instead of a generic label, so the Type column
// still reads like the original association.
std::wstring TypeDescription(const std::wstring& extension)
{
    const std::wstring original = ReadRegString(HKEY_CLASSES_ROOT, extension, nullptr);
    std::wstring name;
    if (!original.empty() && Lowered(original).find(L"chronoshift") == std::wstring::npos) {
        name = ReadRegString(HKEY_CLASSES_ROOT, original, nullptr);
    }
    if (name.empty()) {
        return L"ChronoShift 虚拟时间打开";
    }
    return name + L" (ChronoShift)";
}

// Which program Windows will actually use for an extension is decided in a
// fixed order: the user's explicit choice (UserChoice), then the per-user
// "open with" history, and only then the per-user class default. Registering a
// ProgID alone therefore changes nothing the user can see - the file keeps the
// previous owner's icon and still opens with it. These two helpers claim the
// class default and put it back on unregister.
std::wstring UserChoiceProgId(const std::wstring& extension)
{
    return ReadRegString(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\" + extension +
            L"\\UserChoice",
        L"ProgId");
}

constexpr wchar_t kDefaultOwnerKey[] = L"Software\\ChronoShift\\DefaultOwner";

// Drops the "open with" MRU rank for an extension. The history itself is kept;
// without the rank the shell falls back to the class default, which is ours.
void ClearOpenWithRank(const std::wstring& extension)
{
    HKEY key = nullptr;
    const std::wstring path = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\" +
                              extension + L"\\OpenWithList";
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS) {
        RegDeleteValueW(key, L"MRUList");
        RegCloseKey(key);
    }
}

bool ClaimExtensionDefault(const std::wstring& extension, const std::wstring& progId)
{
    if (!UserChoiceProgId(extension).empty()) {
        // The user picked a program and Windows protects that record; claiming
        // the class default would be ignored anyway.
        return true;
    }
    const std::wstring key = L"Software\\Classes\\" + extension;
    const std::wstring previous = ReadRegString(HKEY_CURRENT_USER, key, nullptr);
    if (_wcsicmp(previous.c_str(), progId.c_str()) != 0) {
        if (!previous.empty() &&
            ReadRegString(HKEY_CURRENT_USER, kDefaultOwnerKey, extension.c_str()).empty()) {
            WriteRegString(HKEY_CURRENT_USER, kDefaultOwnerKey, extension.c_str(), previous);
        }
        ClearOpenWithRank(extension);
    }
    return WriteRegString(HKEY_CURRENT_USER, key, nullptr, progId);
}

void ReleaseExtensionDefault(const std::wstring& extension, const std::wstring& progId)
{
    const std::wstring key = L"Software\\Classes\\" + extension;
    if (_wcsicmp(ReadRegString(HKEY_CURRENT_USER, key, nullptr).c_str(), progId.c_str()) == 0) {
        const std::wstring previous =
            ReadRegString(HKEY_CURRENT_USER, kDefaultOwnerKey, extension.c_str());
        if (previous.empty()) {
            HKEY handle = nullptr;
            if (RegOpenKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, KEY_SET_VALUE, &handle) ==
                ERROR_SUCCESS) {
                RegDeleteValueW(handle, nullptr);
                RegCloseKey(handle);
            }
        } else {
            WriteRegString(HKEY_CURRENT_USER, key, nullptr, previous);
        }
    }
    HKEY handle = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kDefaultOwnerKey, 0, KEY_SET_VALUE, &handle) ==
        ERROR_SUCCESS) {
        RegDeleteValueW(handle, extension.c_str());
        RegCloseKey(handle);
    }
}

// Types the user already gave to another program. Windows protects that
// record, so the icon and the handler stay with the other program until the
// user changes it in the system window; say so instead of staying silent.
std::wstring DesktopTypesOwnedByOthers(const std::vector<std::wstring>& extensions)
{
    std::wstring list;
    for (const std::wstring& extension : extensions) {
        const std::wstring choice = UserChoiceProgId(extension);
        if (choice.empty() || Lowered(choice).find(L"chronoshift") != std::wstring::npos) {
            continue;
        }
        if (!list.empty()) {
            list += L" ";
        }
        list += extension;
    }
    return list;
}

bool RegisterExtension(const std::wstring& extension, const std::wstring& progId,
                       const std::wstring& launcher, const std::wstring& command,
                       const std::wstring& iconValue, bool& iconChanged)
{
    const std::wstring classes = L"Software\\Classes\\";
    const std::wstring icon = iconValue.empty() ? L"\"" + launcher + L"\",0" : iconValue;
    const std::wstring previousIcon =
        ReadRegString(HKEY_CURRENT_USER, classes + progId + L"\\DefaultIcon", nullptr);
    iconChanged = previousIcon != icon;
    bool ok = WriteRegString(HKEY_CURRENT_USER, classes + progId, nullptr, TypeDescription(extension));
    ok = WriteRegString(HKEY_CURRENT_USER, classes + progId + L"\\shell\\open\\command", nullptr, command) && ok;
    ok = WriteRegString(HKEY_CURRENT_USER, classes + progId + L"\\DefaultIcon", nullptr, icon) && ok;
    ok = WriteRegNone(HKEY_CURRENT_USER, classes + extension + L"\\OpenWithProgids", progId.c_str()) && ok;
    ok = ClaimExtensionDefault(extension, progId) && ok;
    return ok;
}

std::wstring HandlerCopyPath(const std::wstring& extension,
                             const std::wstring& programTag = std::wstring())
{
    const std::wstring self = LauncherPath();
    const std::size_t slash = self.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return {};
    }
    std::wstring tag = extension.size() > 1 ? extension.substr(1) : extension;
    for (wchar_t& ch : tag) {
        if (ch == L'.' || ch == L' ' || ch == L'\\' || ch == L'/') {
            ch = L'-';
        }
    }
    if (tag.empty()) {
        return {};
    }
    if (!programTag.empty()) {
        tag = programTag + L"-" + tag;
    }
    return self.substr(0, slash) + L"\\ChronoShift-" + tag + L".exe";
}

// Removes a key that is left holding nothing. Used so unregistering does not
// leave empty ".ext" shells behind: they make the type look half-registered and
// clutter "open with".
void PruneEmptyKey(HKEY root, const std::wstring& path)
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, path.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return;
    }
    DWORD subkeys = 0;
    DWORD values = 0;
    const LSTATUS status = RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, &subkeys, nullptr,
                                            nullptr, &values, nullptr, nullptr, nullptr, nullptr);
    RegCloseKey(key);
    if (status == ERROR_SUCCESS && subkeys == 0 && values == 0) {
        RegDeleteKeyW(root, path.c_str());
    }
}

// Drops one program from a "Open with" list, keeping MRUList consistent.
void RemoveOpenWithEntry(const std::wstring& keyPath, const std::wstring& exeName)
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, keyPath.c_str(), 0, KEY_READ | KEY_WRITE, &key) !=
        ERROR_SUCCESS) {
        return;
    }
    std::wstring mru = ReadRegString(HKEY_CURRENT_USER, keyPath, L"MRUList");
    for (DWORD index = 0;;) {
        wchar_t name[256]{};
        DWORD nameLength = static_cast<DWORD>(_countof(name));
        if (RegEnumValueW(key, index, name, &nameLength, nullptr, nullptr, nullptr, nullptr) !=
            ERROR_SUCCESS) {
            break;
        }
        wchar_t value[1024]{};
        DWORD valueLength = sizeof(value);
        DWORD type = 0;
        const bool matches =
            RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<LPBYTE>(value),
                             &valueLength) == ERROR_SUCCESS &&
            type == REG_SZ && _wcsicmp(value, exeName.c_str()) == 0;
        if (!matches) {
            ++index;
            continue;
        }
        RegDeleteValueW(key, name);
        // Deleting shifts the remaining values down, so the index stays put.
        const std::wstring letter(name, nameLength);
        const std::size_t at = mru.find(letter);
        if (at != std::wstring::npos) {
            mru.erase(at, letter.size());
            WriteRegString(HKEY_CURRENT_USER, keyPath, L"MRUList", mru);
        }
    }
    RegCloseKey(key);
}

// Removes every trace of our registration for one extension: the ProgID, the
// "open with" candidate entry, the per-extension launcher copy and the
// UserChoice key that made us the default handler.
//
// Returns true when we had taken over the extension's default handler. That
// case cannot be restored programmatically: UserChoice is hash-protected, so
// Windows only accepts it from its own "always use this app" flow. The caller
// tells the user to pick the original program once more.
bool UnregisterExtension(const std::wstring& extension, const std::wstring& progId)
{
    const std::wstring classes = L"Software\\Classes\\";
    RegDeleteTreeW(HKEY_CURRENT_USER, (classes + progId).c_str());

    ReleaseExtensionDefault(extension, progId);

    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, (classes + extension + L"\\OpenWithProgids").c_str(),
                      0, KEY_WRITE, &key) == ERROR_SUCCESS) {
        RegDeleteValueW(key, progId.c_str());
        RegCloseKey(key);
    }

    // An empty extension shell left behind looks half-registered, so drop it.
    PruneEmptyKey(HKEY_CURRENT_USER, classes + extension + L"\\OpenWithProgids");
    PruneEmptyKey(HKEY_CURRENT_USER, classes + extension);

    const std::wstring fileExts =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\" + extension;

    bool wasDefault = false;
    const std::wstring userChoice =
        ReadRegString(HKEY_CURRENT_USER, fileExts + L"\\UserChoice", L"ProgId");
    if (!userChoice.empty() && Lowered(userChoice).find(L"chronoshift") != std::wstring::npos) {
        RegDeleteTreeW(HKEY_CURRENT_USER, (fileExts + L"\\UserChoice").c_str());
        wasDefault = true;
    }

    RemoveOpenWithEntry(fileExts + L"\\OpenWithList", L"ChronoShift.exe");

    // Launcher copies are named "ChronoShift-<program>-<type>.exe" (or just
    // "ChronoShift-<type>.exe" for entries made before programs were tagged).
    // They are located by scanning, because the registry entry naming the
    // program has already been removed at this point.
    const std::wstring self = LauncherPath();
    const std::size_t slash = self.find_last_of(L"\\/");
    std::wstring extTag = extension.size() > 1 ? extension.substr(1) : extension;
    for (wchar_t& ch : extTag) {
        if (ch == L'.' || ch == L' ') {
            ch = L'-';
        }
    }
    if (slash != std::wstring::npos && !extTag.empty()) {
        const std::wstring folder = self.substr(0, slash);
        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileW((folder + L"\\ChronoShift-*").c_str(), &data);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                const std::wstring name(data.cFileName);
                if (name.size() <= 4 || _wcsicmp(name.c_str() + name.size() - 4, L".exe") != 0) {
                    continue;
                }
                const std::wstring stem = name.substr(0, name.size() - 4);
                if (stem.size() <= 12 || _wcsnicmp(stem.c_str(), L"ChronoShift-", 12) != 0) {
                    continue;
                }
                const std::wstring tail = stem.substr(12);
                const bool sameType =
                    _wcsicmp(tail.c_str(), extTag.c_str()) == 0 ||
                    (tail.size() > extTag.size() && tail[tail.size() - extTag.size() - 1] == L'-' &&
                     _wcsicmp(tail.c_str() + tail.size() - extTag.size(), extTag.c_str()) == 0);
                if (!sameType) {
                    continue;
                }
                RegDeleteTreeW(HKEY_CURRENT_USER, (classes + L"Applications\\" + name).c_str());
                DeleteFileW((folder + L"\\" + name).c_str());
                RemoveOpenWithEntry(fileExts + L"\\OpenWithList", name);
            } while (FindNextFileW(find, &data));
            FindClose(find);
        }
    }
    return wasDefault;
}




std::vector<std::wstring> EnumRegValueNames(HKEY root, const std::wstring& subkey)
{
    std::vector<std::wstring> names;
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, subkey.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return names;
    }
    for (DWORD index = 0;; ++index) {
        wchar_t name[512]{};
        DWORD length = static_cast<DWORD>(_countof(name));
        if (RegEnumValueW(key, index, name, &length, nullptr, nullptr, nullptr, nullptr) !=
            ERROR_SUCCESS) {
            break;
        }
        names.emplace_back(name, length);
    }
    RegCloseKey(key);
    return names;
}

// Every ProgID that could carry this extension's original icon, best first.
std::vector<std::wstring> OriginalProgIds(const std::wstring& extension)
{
    std::vector<std::wstring> result;
    auto push = [&result](const std::wstring& value) {
        if (!value.empty() && Lowered(value).find(L"chronoshift") == std::wstring::npos) {
            result.push_back(value);
        }
    };

    push(ReadRegString(HKEY_CLASSES_ROOT, extension, nullptr));
    for (const auto& name :
         EnumRegValueNames(HKEY_CLASSES_ROOT, extension + L"\\OpenWithProgids")) {
        push(name);
    }
    for (const auto& name : EnumRegValueNames(
             HKEY_CURRENT_USER, L"Software\\Classes\\" + extension + L"\\OpenWithProgids")) {
        push(name);
    }
    const std::wstring openWithList =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\" + extension +
        L"\\OpenWithList";
    for (const auto& name : EnumRegValueNames(HKEY_CURRENT_USER, openWithList)) {
        if (name == L"MRUList") {
            continue;
        }
        const std::wstring app = ReadRegString(HKEY_CURRENT_USER, openWithList, name.c_str());
        if (!app.empty()) {
            push(L"Applications\\" + app);
        }
    }
    return result;
}



// ---------------------------------------------------------------------------
// Configurations
//
// One .ini per configuration in %APPDATA%\ChronoShift\Profiles, named
// "<program>-<date>.ini". The file is the single source of truth: the launch
// settings, which file types this configuration owns, and the shortcut it
// created. Nothing else needs an index, the folder listing plus each file's
// [Assoc] section is enough to answer "who owns .stl".
// ---------------------------------------------------------------------------
struct AppProfile {
    std::wstring path;
    LaunchConfig config;
    std::vector<std::wstring> extensions;
};

std::wstring ReadIniString(const std::wstring& path, const wchar_t* section, const wchar_t* key)
{
    wchar_t buffer[4096]{};
    GetPrivateProfileStringW(section, key, L"", buffer, _countof(buffer), path.c_str());
    return std::wstring(buffer);
}

// "Rhino 7 · 2021-10-01" — what the list shows.
std::wstring ProfileTitle(const LaunchConfig& config)
{
    std::wstring name = FileNameOf(config.target);
    const std::size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos) {
        name = name.substr(0, dot);
    }
    if (name.empty()) {
        return L"（未选择程序）";
    }
    return name + L" / " + config.date;
}

std::vector<std::wstring> ReadProfileExtensions(const std::wstring& path)
{
    return ParseExtensions(ReadIniString(path, L"Assoc", L"Extensions"));
}

bool SaveProfileFile(const std::wstring& path, const AppProfile& profile)
{
    if (!SaveProfile(path, profile.config)) {
        return false;
    }
    std::wstring joined;
    for (const std::wstring& extension : profile.extensions) {
        if (!joined.empty()) {
            joined += L" ";
        }
        joined += extension;
    }
    // An empty value removes the key, which is what "no types" means.
    WritePrivateProfileStringW(L"Assoc", L"Extensions", joined.c_str(), path.c_str());
    return true;
}

bool LoadProfileFile(const std::wstring& path, AppProfile& profile)
{
    profile.path = path;
    if (!LoadProfile(path, profile.config)) {
        return false;
    }
    profile.extensions = ReadProfileExtensions(path);
    return true;
}

std::vector<std::wstring> ListProfilePaths()
{
    std::vector<std::wstring> result;
    const std::wstring directory = ProfileDirectory();
    if (directory.empty()) {
        return result;
    }
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW((directory + L"\\*.ini").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return result;
    }
    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            continue;
        }
        result.push_back(directory + L"\\" + data.cFileName);
    } while (FindNextFileW(find, &data));
    FindClose(find);
    std::sort(result.begin(), result.end());
    return result;
}

// Every saved configuration, grouped by program and newest date first.
std::vector<AppProfile> ListAppProfiles()
{
    std::vector<AppProfile> result;
    for (const std::wstring& path : ListProfilePaths()) {
        AppProfile profile;
        if (LoadProfileFile(path, profile)) {
            result.push_back(profile);
        }
    }
    std::sort(result.begin(), result.end(), [](const AppProfile& left, const AppProfile& right) {
        if (left.config.target != right.config.target) {
            return left.config.target < right.config.target;
        }
        return left.config.date > right.config.date;
    });
    return result;
}

// A free "<program>-<date>.ini", numbered when that name is taken.
std::wstring NewProfilePath(const LaunchConfig& config)
{
    const std::wstring directory = ProfileDirectory();
    if (directory.empty()) {
        return {};
    }
    std::wstring tag = ProgramTag(config.target);
    if (tag.empty()) {
        tag = L"config";
    }
    std::wstring date = config.date.empty() ? L"0000-00-00" : config.date;
    std::wstring base = tag + L"-" + date;
    std::wstring candidate = directory + L"\\" + base + L".ini";
    for (int index = 2; GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES; ++index) {
        candidate = directory + L"\\" + base + L"-" + std::to_wstring(index) + L".ini";
    }
    return candidate;
}

// Which configuration, if any, already owns this type.
const AppProfile* OwnerOfExtension(const std::vector<AppProfile>& profiles,
                                   const std::wstring& extension,
                                   const std::wstring& exceptPath)
{
    for (const AppProfile& profile : profiles) {
        if (!exceptPath.empty() && _wcsicmp(profile.path.c_str(), exceptPath.c_str()) == 0) {
            continue;
        }
        for (const std::wstring& owned : profile.extensions) {
            if (_wcsicmp(owned.c_str(), extension.c_str()) == 0) {
                return &profile;
            }
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Icon source override
//
// Which picture a file type should show is a judgement, not something the
// registry can answer on its own: a machine that once installed Magics owns the
// ".stl" ProgID, while the user may always have opened stl in Rhino. The
// override lets the user say it once, and it wins over every inferred source.
// It is kept outside Software\Classes so unregistering a type does not throw the
// choice away.
// ---------------------------------------------------------------------------
std::wstring IconOverrideKey()
{
    return L"Software\\ChronoShift\\Icons";
}

std::wstring ReadIconOverride(const std::wstring& extension)
{
    return ReadRegString(HKEY_CURRENT_USER, IconOverrideKey(), extension.c_str());
}

bool WriteIconOverride(const std::wstring& extension, const std::wstring& value)
{
    return WriteRegString(HKEY_CURRENT_USER, IconOverrideKey(), extension.c_str(), value);
}

bool DeleteIconOverride(const std::wstring& extension)
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, IconOverrideKey().c_str(), 0, KEY_SET_VALUE, &key) !=
        ERROR_SUCCESS) {
        return false;
    }
    const LSTATUS status = RegDeleteValueW(key, extension.c_str());
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}

// One selectable icon source, shown in the "icon source" window.
struct IconCandidate {
    std::wstring label;   // "Rhino 7 (Rhino.exe, 0)"
    std::wstring value;   // "\"...\Rhino.exe\",0"; empty means "automatic"
};

namespace {

// "\"C:/.../Rhino.exe/",9" -> "Rhino.exe, 9"
std::wstring DescribeIconValue(const std::wstring& value)
{
    if (value.empty()) {
        return {};
    }
    std::wstring path = value;
    std::wstring index;
    if (path.size() > 1 && path.front() == L'"') {
        const std::size_t close = path.find(L'"', 1);
        if (close != std::wstring::npos) {
            index = path.substr(close + 1);
            path = path.substr(1, close - 1);
            if (!index.empty() && index.front() == L',') {
                index.erase(index.begin());
            }
        }
    } else {
        const std::size_t comma = path.find_last_of(L',');
        if (comma != std::wstring::npos) {
            index = path.substr(comma + 1);
            path = path.substr(0, comma);
        }
    }
    std::wstring text = FileNameOf(path);
    text += L", ";
    text += index.empty() ? L"0" : index;
    return text;
}

std::wstring FriendlyName(const std::wstring& path)
{
    DWORD ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (size > 0) {
        std::vector<unsigned char> buffer(size);
        if (GetFileVersionInfoW(path.c_str(), 0, size, buffer.data())) {
            struct Translation {
                WORD language;
                WORD codePage;
            };
            Translation* translation = nullptr;
            UINT length = 0;
            if (VerQueryValueW(buffer.data(), L"\\VarFileInfo\\Translation",
                               reinterpret_cast<void**>(&translation), &length) &&
                length >= sizeof(Translation) && translation != nullptr) {
                wchar_t key[64]{};
                _snwprintf_s(key, _countof(key), _TRUNCATE,
                             L"\\StringFileInfo\\%04x%04x\\FileDescription",
                             translation->language, translation->codePage);
                wchar_t* description = nullptr;
                if (VerQueryValueW(buffer.data(), key, reinterpret_cast<void**>(&description),
                                   &length) &&
                    description != nullptr && length > 1) {
                    return description;
                }
            }
        }
    }
    return {};
}

}  // namespace

// Every icon this extension could reasonably inherit, best guess first.
std::vector<IconCandidate> IconSourceCandidates(const std::wstring& extension,
                                               const std::wstring& target)
{
    std::vector<IconCandidate> list;
    auto add = [&list](const std::wstring& value, const std::wstring& note) {
        if (value.empty()) {
            return;
        }
        for (const IconCandidate& existing : list) {
            if (_wcsicmp(existing.value.c_str(), value.c_str()) == 0) {
                return;
            }
        }
        IconCandidate candidate;
        candidate.value = value;
        // Absolute path of the source, needed for the friendly name.
        std::wstring path = value;
        if (path.size() > 1 && path.front() == L'"') {
            const std::size_t close = path.find(L'"', 1);
            path = close == std::wstring::npos ? path.substr(1) : path.substr(1, close - 1);
        } else {
            const std::size_t comma = path.find_last_of(L',');
            if (comma != std::wstring::npos) {
                path = path.substr(0, comma);
            }
        }
        wchar_t expanded[MAX_PATH * 2]{};
        if (ExpandEnvironmentStringsW(path.c_str(), expanded, _countof(expanded)) > 0) {
            path = expanded;
        }
        const std::wstring friendly = FriendlyName(path);
        candidate.label = friendly.empty() ? DescribeIconValue(value)
                                          : friendly + L" (" + DescribeIconValue(value) + L")";
        if (!note.empty()) {
            candidate.label += L"  " + note;
        }
        list.push_back(candidate);
    };

    // Explicit override, so it is obvious which one is in force.
    const std::wstring current = ReadIconOverride(extension);
    if (!current.empty()) {
        add(current, L"— 当前指定");
    }

    const std::wstring userChoice = ReadRegString(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\" + extension +
            L"\\UserChoice",
        L"ProgId");
    if (!userChoice.empty() && Lowered(userChoice).find(L"chronoshift") == std::wstring::npos) {
        add(ReadRegString(HKEY_CURRENT_USER, L"Software\\Classes\\" + userChoice + L"\\DefaultIcon",
                          nullptr),
            L"— 你为此外缀选定的默认程序");
        add(ReadRegString(HKEY_CLASSES_ROOT, userChoice + L"\\DefaultIcon", nullptr), L"");
    }

    add(ReadRegString(HKEY_CURRENT_USER, L"Software\\Classes\\" + extension + L"\\DefaultIcon",
                      nullptr),
        L"— 后缀级图标");
    add(ReadRegString(HKEY_CLASSES_ROOT, extension + L"\\DefaultIcon", nullptr), L"");

    const std::vector<std::wstring> progIds = OriginalProgIds(extension);
    for (const std::wstring& progId : progIds) {
        add(ReadRegString(HKEY_CURRENT_USER, L"Software\\Classes\\" + progId + L"\\DefaultIcon",
                          nullptr),
            L"— " + progId);
        add(ReadRegString(HKEY_CLASSES_ROOT, progId + L"\\DefaultIcon", nullptr), L"— " + progId);
    }

    // Programs that merely appear in "open with" still carry their own icon,
    // which is usually what the user means by "the original program".
    for (const std::wstring& progId : progIds) {
        if (_wcsnicmp(progId.c_str(), L"Applications\\", 13) != 0) {
            continue;
        }
        const std::wstring exe = progId.substr(13);
        wchar_t resolved[MAX_PATH * 2]{};
        DWORD length = _countof(resolved);
        std::wstring path = exe;
        if (SearchPathW(nullptr, exe.c_str(), nullptr, length, resolved, nullptr) > 0) {
            path = resolved;
        }
        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            add(L"\"" + path + L"\",0", L"— 打开方式列表里的程序");
        }
    }

    if (!target.empty()) {
        add(L"\"" + target + L"\",0", L"— 当前目标程序");
    }
    return list;
}

// Icon that Explorer should draw for the files we take over.
//
// A ProgID without a usable DefaultIcon shows up as the generic blank page,
// which looks broken next to the original app's icons. So before overwriting
// anything we inherit the icon of the handler that owns the extension today:
// the user's chosen default app first, then the extension-level icon, then the
// machine-wide view. The value is copied verbatim because it may carry an index
// (",3") or a resource id ("shell32.dll,-152").
std::wstring IconForExtension(const std::wstring& extension)
{
    const std::wstring override = ReadIconOverride(extension);
    if (!override.empty()) {
        return override;
    }

    const std::wstring userChoice = ReadRegString(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\" + extension +
            L"\\UserChoice",
        L"ProgId");
    const bool alreadyOurs =
        userChoice.size() >= 11 && _wcsnicmp(userChoice.c_str(), L"ChronoShift", 11) == 0;

    if (!userChoice.empty() && !alreadyOurs) {
        const std::wstring icon =
            ReadRegString(HKEY_CURRENT_USER, L"Software\\Classes\\" + userChoice + L"\\DefaultIcon", nullptr);
        if (!icon.empty()) {
            return icon;
        }
        const std::wstring machineIcon = ReadRegString(HKEY_CLASSES_ROOT, userChoice + L"\\DefaultIcon", nullptr);
        if (!machineIcon.empty()) {
            return machineIcon;
        }
    }

    const std::wstring extensionIcon =
        ReadRegString(HKEY_CURRENT_USER, L"Software\\Classes\\" + extension + L"\\DefaultIcon", nullptr);
    if (!extensionIcon.empty()) {
        return extensionIcon;
    }
    const std::wstring machineExtensionIcon = ReadRegString(HKEY_CLASSES_ROOT, extension + L"\\DefaultIcon", nullptr);
    if (!machineExtensionIcon.empty()) {
        return machineExtensionIcon;
    }

    // Each original ProgID can carry its own icon, which is how one program
    // shows a different picture for every format it owns.
    for (const std::wstring& progId : OriginalProgIds(extension)) {
        const std::wstring userIcon =
            ReadRegString(HKEY_CURRENT_USER, L"Software\\Classes\\" + progId + L"\\DefaultIcon", nullptr);
        if (!userIcon.empty()) {
            return userIcon;
        }
        const std::wstring machineIcon = ReadRegString(HKEY_CLASSES_ROOT, progId + L"\\DefaultIcon", nullptr);
        if (!machineIcon.empty()) {
            return machineIcon;
        }
    }
    return {};
}

// "\"C:/.../Rhino.exe/",9" -> path + index.
bool SplitIconValue(const std::wstring& value, std::wstring& path, int& index)
{
    if (value.empty()) {
        return false;
    }
    std::wstring rest = value;
    std::wstring indexText;
    if (rest.front() == L'"') {
        const std::size_t close = rest.find(L'"', 1);
        if (close == std::wstring::npos) {
            return false;
        }
        path = rest.substr(1, close - 1);
        rest = rest.substr(close + 1);
        if (!rest.empty() && rest.front() == L',') {
            indexText = rest.substr(1);
        }
    } else {
        const std::size_t comma = rest.find_last_of(L',');
        if (comma != std::wstring::npos) {
            path = rest.substr(0, comma);
            indexText = rest.substr(comma + 1);
        } else {
            path = rest;
        }
    }
    index = indexText.empty() ? 0 : _wtoi(indexText.c_str());
    wchar_t expanded[MAX_PATH * 2]{};
    if (!path.empty() && ExpandEnvironmentStringsW(path.c_str(), expanded, _countof(expanded)) > 0) {
        path = expanded;
    }
    return !path.empty();
}

bool SameProgram(const std::wstring& left, const std::wstring& right)
{
    if (left.empty() || right.empty()) {
        return false;
    }
    // The same executable is spelled with either separator depending on which
    // tool wrote the path, so compare it separator-insensitively.
    std::wstring a = left;
    std::wstring b = right;
    for (wchar_t& ch : a) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    for (wchar_t& ch : b) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    return _wcsicmp(NormalizeProgramPath(a).c_str(), NormalizeProgramPath(b).c_str()) == 0;
}

// The icon the chosen program itself declares for this extension, looked up in
// the extension's original ProgID chain. This is how one program shows a
// different picture per format ("Rhino 3-D Model" for .3dm, and so on).
std::wstring IconDeclaredByProgram(const std::wstring& extension, const std::wstring& target)
{
    if (target.empty()) {
        return {};
    }
    const std::wstring classes = L"Software\\Classes\\";
    for (const std::wstring& progId : OriginalProgIds(extension)) {
        // Entries we wrote ourselves say nothing about the original program.
        if (Lowered(progId).find(L"chronoshift") != std::wstring::npos) {
            continue;
        }
        for (const HKEY root : {HKEY_CURRENT_USER, HKEY_CLASSES_ROOT}) {
            const std::wstring key =
                (root == HKEY_CURRENT_USER ? classes : std::wstring()) + progId + L"\\DefaultIcon";
            const std::wstring icon = ReadRegString(root, key, nullptr);
            std::wstring path;
            int index = 0;
            if (SplitIconValue(icon, path, index) && SameProgram(path, target)) {
                return icon;
            }
        }
    }
    return {};
}

// The icon a program declares for formats it opens but does not own. Rhino, for
// one, publishes "Rhino7.Document.ThirdParty": its .stl and .igs files show that
// picture, not the bare application icon. Found by name so no vendor is hard
// coded in.
std::wstring IconFromThirdPartyDocumentType(const std::wstring& target)
{
    if (target.empty()) {
        return {};
    }
    HKEY classes = nullptr;
    if (RegOpenKeyExW(HKEY_CLASSES_ROOT, L"", 0, KEY_READ, &classes) != ERROR_SUCCESS) {
        return {};
    }
    std::wstring found;
    wchar_t name[256]{};
    for (DWORD index = 0;; ++index) {
        DWORD length = static_cast<DWORD>(_countof(name));
        if (RegEnumKeyExW(classes, index, name, &length, nullptr, nullptr, nullptr, nullptr) !=
            ERROR_SUCCESS) {
            break;
        }
        const std::wstring progId(name, length);
        if (Lowered(progId).find(L".document.thirdparty") == std::wstring::npos) {
            continue;
        }
        const std::wstring icon =
            ReadRegString(HKEY_CLASSES_ROOT, progId + L"\\DefaultIcon", nullptr);
        if (icon.empty()) {
            continue;
        }
        std::wstring path;
        int iconIndex = 0;
        if (SplitIconValue(icon, path, iconIndex) && SameProgram(path, target)) {
            found = icon;
            break;
        }
    }
    RegCloseKey(classes);
    return found;
}

// Icon value for a ProgID we are about to write.
//
// The program picked in the main window is the user's stated intent: the files
// are handed to that program, so its picture is what the type must show. First
// the icon that program declares for this very extension, then the program's
// own icon. Falling back to whatever other application happens to own the
// extension (Magics owning ".stl", for instance) is exactly what the user does
// not want, so that is only used when no program was picked at all.
std::wstring PickIconValue(const std::wstring& extension, const std::wstring& target)
{
    const std::wstring override = ReadIconOverride(extension);
    if (!override.empty()) {
        return override;
    }
    if (!target.empty()) {
        const std::wstring declared = IconDeclaredByProgram(extension, target);
        if (!declared.empty()) {
            return declared;
        }
        const std::wstring generic = IconFromThirdPartyDocumentType(target);
        if (!generic.empty()) {
            return generic;
        }
        // The program may handle this format through a generic "third party
        // document" type (Rhino does that for .stl and .igs). If the type is
        // already opened by the target, its icon is the one the user sees, so
        // keep it instead of dropping to the bare application icon.
        for (const wchar_t* owner : {L"UserChoice", L"Default"}) {
            std::wstring progId;
            if (owner == std::wstring(L"UserChoice")) {
                progId = ReadRegString(
                    HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\" +
                        extension + L"\\UserChoice",
                    L"ProgId");
            } else {
                progId = ReadRegString(HKEY_CURRENT_USER, L"Software\\Classes\\" + extension,
                                       nullptr);
            }
            if (progId.empty() || Lowered(progId).find(L"chronoshift") != std::wstring::npos) {
                continue;
            }
            const std::wstring icon =
                ReadRegString(HKEY_CLASSES_ROOT, progId + L"\\DefaultIcon", nullptr);
            std::wstring path;
            int index = 0;
            if (SplitIconValue(icon, path, index) && SameProgram(path, target)) {
                return icon;
            }
        }
        return L"\"" + target + L"\",0";
    }
    return IconForExtension(extension);
}

// Pulls the profile path out of
//     "ChronoShift.exe" /profile "<ini>" "%1"
std::wstring ProfilePathFromCommand(const std::wstring& command)
{
    const std::wstring lowered = Lowered(command);
    const std::wstring needle = L"/profile";
    const std::size_t at = lowered.find(needle);
    if (at == std::wstring::npos) {
        return {};
    }
    std::size_t index = at + needle.size();
    while (index < command.size() && iswspace(static_cast<wint_t>(command[index])) != 0) {
        ++index;
    }
    std::wstring value;
    if (index < command.size() && command[index] == L'"') {
        for (++index; index < command.size() && command[index] != L'"'; ++index) {
            value.push_back(command[index]);
        }
    } else {
        while (index < command.size() && iswspace(static_cast<wint_t>(command[index])) == 0) {
            value.push_back(command[index++]);
        }
    }
    return value;
}

// What is actually registered right now, read back from HKCU. This is what the
// association dialog shows on open, so a previous registration is never lost.
struct Registration {
    std::wstring extension;    // ".dwg"
    std::wstring progId;       // "ChronoShift.dwg"
    std::wstring command;
    std::wstring profilePath;
    std::wstring target;       // program this registration launches
};

// Registrations are tied to the program that was picked when they were made, so
// the dialog only ever shows the ones belonging to the program on screen. Pass
// an empty target to get every entry (used by the repair pass).
std::vector<Registration> ListRegistrations(const std::wstring& onlyTarget = std::wstring())
{
    std::vector<Registration> result;
    HKEY classes = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Classes", 0,
                      KEY_READ | KEY_ENUMERATE_SUB_KEYS, &classes) != ERROR_SUCCESS) {
        return result;
    }

    const std::wstring prefix = L"ChronoShift.";
    const std::wstring classesRoot = L"Software\\Classes\\";
    for (DWORD index = 0;; ++index) {
        wchar_t name[512]{};
        DWORD nameLength = static_cast<DWORD>(_countof(name));
        const LSTATUS status =
            RegEnumKeyExW(classes, index, name, &nameLength, nullptr, nullptr, nullptr, nullptr);
        if (status != ERROR_SUCCESS) {
            break;
        }
        const std::wstring progId(name, nameLength);
        if (progId.size() <= prefix.size() ||
            _wcsnicmp(progId.c_str(), prefix.c_str(), prefix.size()) != 0) {
            continue;
        }
        const std::wstring command =
            ReadRegString(HKEY_CURRENT_USER, classesRoot + progId + L"\\shell\\open\\command", nullptr);
        // Only count entries whose open command still points at us; leftovers
        // from other tools (or a moved install) would be misleading.
        if (command.empty() || Lowered(command).find(L"chronoshift") == std::wstring::npos) {
            continue;
        }
        Registration entry;
        entry.progId = progId;
        const std::wstring rest = progId.substr(prefix.size());
        const std::size_t lastDot = rest.find_last_of(L'.');
        entry.extension = L"." + (lastDot == std::wstring::npos ? rest : rest.substr(lastDot + 1));
        entry.command = command;
        entry.profilePath = ProfilePathFromCommand(command);
        LaunchConfig profile;
        if (!entry.profilePath.empty() && LoadProfile(entry.profilePath, profile)) {
            entry.target = profile.target;
        }
        if (!onlyTarget.empty() && !SameProgram(entry.target, onlyTarget)) {
            continue;
        }
        result.push_back(entry);
    }
    RegCloseKey(classes);

    std::sort(result.begin(), result.end(), [](const Registration& left, const Registration& right) {
        return left.extension < right.extension;
    });
    return result;
}

// Older builds pointed every ProgID at the launcher itself, which had no icon
// resource and therefore showed a blank page. Rewrite those entries once with
// the inherited icon, leaving any icon the user chose alone.


// Rewrites every registration whose command still names the old profile file.
void RepointProfilePath(const std::wstring& oldPath, const std::wstring& newPath)
{
    const std::wstring classes = L"Software\\Classes\\";
    bool changed = false;
    for (const Registration& entry : ListRegistrations()) {
        if (_wcsicmp(entry.profilePath.c_str(), oldPath.c_str()) != 0) {
            continue;
        }
        const std::size_t at = Lowered(entry.command).find(L"/profile");
        if (at == std::wstring::npos) {
            continue;
        }
        const std::wstring head = entry.command.substr(0, at);
        const std::wstring command = head + L"/profile \"" + newPath + L"\" \"%1\"";
        if (WriteRegString(HKEY_CURRENT_USER,
                           classes + entry.progId + L"\\shell\\open\\command", nullptr, command)) {
            changed = true;
        }
    }
    if (changed) {
        RefreshShellIcons();
    }
}

// Old builds kept one file per program ("Rhino.exe.ini"), which cannot express
// two configurations of the same program. Rename them to "<program>-<date>.ini"
// and keep every registration pointing at the file.
void MigrateLegacyProfiles()
{
    const std::wstring directory = ProfileDirectory();
    if (directory.empty()) {
        return;
    }

    // 1. One file per program -> "<program>-<date>.ini".
    for (const std::wstring& path : ListProfilePaths()) {
        LaunchConfig config;
        if (!LoadProfile(path, config)) {
            continue;
        }
        const std::wstring tag = ProgramTag(config.target);
        if (tag.empty()) {
            continue;
        }
        const std::wstring wanted = directory + L"\\" + tag + L"-" + config.date + L".ini";
        if (_wcsicmp(path.c_str(), wanted.c_str()) == 0) {
            continue;
        }
        if (GetFileAttributesW(wanted.c_str()) != INVALID_FILE_ATTRIBUTES) {
            continue;
        }
        if (!MoveFileExW(path.c_str(), wanted.c_str(), MOVEFILE_COPY_ALLOWED)) {
            continue;
        }
        RepointProfilePath(path, wanted);
    }

    // 2. Files written before the type list existed: recover it from the
    // registrations that point at them, so the console shows the truth.
    for (const std::wstring& path : ListProfilePaths()) {
        AppProfile profile;
        if (!LoadProfileFile(path, profile) || !profile.extensions.empty()) {
            continue;
        }
        for (const Registration& entry : ListRegistrations()) {
            if (SameProgram(entry.profilePath, path)) {
                profile.extensions.push_back(entry.extension);
            }
        }
        if (!profile.extensions.empty()) {
            std::sort(profile.extensions.begin(), profile.extensions.end());
            SaveProfileFile(path, profile);
        }
    }
}

void RepairRegisteredIcons()
{
    bool changed = false;
    for (const Registration& entry : ListRegistrations()) {
        LaunchConfig profile;
        std::wstring target;
        if (!entry.profilePath.empty() && LoadProfile(entry.profilePath, profile)) {
            target = profile.target;
        }

        // A per-extension copy of the launcher carries the original program's
        // icon, which is what Explorer draws in the corner of a thumbnail.
        const std::wstring iconValue = PickIconValue(entry.extension, target);
        // The copy is named after the program it launches, which is recorded in
        // the profile, not in the ProgID (one ProgID per extension, shared by
        // whichever program currently owns that type).
        std::wstring handler = PrepareHandlerCopy(entry.extension, iconValue, ProgramTag(target));
        const std::wstring command =
            L"\"" + (handler.empty() ? std::wstring(LauncherPath()) : handler) +
            L"\" /profile \"" + entry.profilePath + L"\" \"%1\"";

        if (!entry.profilePath.empty() && command != entry.command) {
            if (WriteRegString(HKEY_CURRENT_USER,
                               L"Software\\Classes\\" + entry.progId + L"\\shell\\open\\command",
                               nullptr, command)) {
                changed = true;
            }
        }

        // The ProgID belongs to us, so its icon is ours to refresh; the old
        // value is normally the very picture we wrote last time, which is not
        // recognisable as ours by looking at it.
        const std::wstring key = L"Software\\Classes\\" + entry.progId + L"\\DefaultIcon";
        const std::wstring current = ReadRegString(HKEY_CURRENT_USER, key, nullptr);
        if (!iconValue.empty() && iconValue != current) {
            if (WriteRegString(HKEY_CURRENT_USER, key, nullptr, iconValue)) {
                changed = true;
            }
        }
    }
    if (changed) {
        RefreshShellIcons();
    }
}


// ---------------------------------------------------------------------------
// File association dialog
//
// A small multi-suffix panel: type the extensions, choose whether to hand the
// user to the system "open with" dialog, then register or unregister them all at
// once. The command written for every suffix is
//     "ChronoShift.exe" /profile "<ini>" "%1"
// ---------------------------------------------------------------------------
const wchar_t kHandlerClass[] = L"ChronoShiftHandlerWindow";

std::vector<AppProfile> g_profiles;
int g_selectedProfile = -1;
bool g_dirty = false;
bool g_loading = false;
HWND g_configList = nullptr;
HWND g_assocSummary = nullptr;
HWND g_configTitle = nullptr;

struct HandlerDialog {
    HWND owner = nullptr;
    HWND extensions = nullptr;
    HWND onlyCandidate = nullptr;
    HWND result = nullptr;
    HWND summary = nullptr;
    HWND loadRegistered = nullptr;
    LaunchConfig config;      // snapshot taken on the main window's own call stack
    std::vector<Registration> registered;
};
HandlerDialog g_handler;
// Configuration being edited in the main window; the association dialog always
// works on this file.
std::wstring g_handlerProfilePath;

std::wstring HandlerExtensionText()
{
    const int length = GetWindowTextLengthW(g_handler.extensions);
    if (length <= 0) {
        return {};
    }
    std::wstring text(static_cast<std::size_t>(length) + 1, L'\0');
    GetWindowTextW(g_handler.extensions, text.data(), length + 1);
    text.resize(static_cast<std::size_t>(length));
    return text;
}

std::wstring JoinExtensions(const std::vector<std::wstring>& extensions)
{
    std::wstring joined;
    for (const std::wstring& extension : extensions) {
        if (!joined.empty()) {
            joined += L", ";
        }
        joined += extension;
    }
    return joined;
}

// The registered profile, if it still reads back.
bool RegisteredConfig(const Registration& entry, LaunchConfig& config)
{
    return !entry.profilePath.empty() && LoadProfile(entry.profilePath, config);
}

// Opens the panel on the real state: the extension box is filled from HKCU and
// the summary reports which configuration those extensions currently start.
// ---------------------------------------------------------------------------
// Flat drawing helpers
//
// The console is drawn by hand: rounded surfaces, a hairline border and one
// accent colour. Native controls keep their behaviour, only their background
// and frame are painted here.
// ---------------------------------------------------------------------------
namespace theme {

constexpr COLORREF Background = RGB(244, 244, 246);
constexpr COLORREF Panel = RGB(255, 255, 255);
constexpr COLORREF Sidebar = RGB(247, 247, 249);
constexpr COLORREF Border = RGB(214, 214, 220);
constexpr COLORREF Text = RGB(27, 27, 31);
constexpr COLORREF Label = RGB(96, 96, 104);
constexpr COLORREF Muted = RGB(140, 140, 147);
constexpr COLORREF Accent = RGB(47, 107, 246);
constexpr COLORREF AccentSoft = RGB(234, 240, 255);
constexpr COLORREF Hover = RGB(240, 240, 243);
constexpr COLORREF Field = RGB(246, 246, 248);
constexpr COLORREF FieldBorder = RGB(230, 230, 236);

}  // namespace theme

void FillSolid(HDC dc, const RECT& rect, COLORREF color)
{
    HBRUSH brush = CreateSolidBrush(color);
    FillRect(dc, &rect, brush);
    DeleteObject(brush);
}

void FillRound(HDC dc, const RECT& rect, int radius, COLORREF color, COLORREF border,
               int borderWidth = 1)
{
    HBRUSH brush = CreateSolidBrush(color);
    HPEN pen = CreatePen(PS_SOLID, borderWidth, border);
    HGDIOBJ oldBrush = SelectObject(dc, brush);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, radius, radius);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(brush);
    DeleteObject(pen);
}

// Draws text with the UI font, clipped to the given rect. `points` overrides the
// text size in points; 0 keeps the system message font.
void DrawTextIn(HDC dc, const std::wstring& text, RECT rect, COLORREF color, bool bold = false,
                UINT format = DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS,
                int points = 0)
{
    HFONT font = UiFont();
    HFONT use = font;
    if (bold || points > 0) {
        LOGFONTW info{};
        GetObjectW(font, sizeof(info), &info);
        if (points > 0) {
            info.lfHeight = -MulDiv(points, GetDeviceCaps(dc, LOGPIXELSY), 72);
        }
        info.lfWeight = bold ? FW_SEMIBOLD : FW_NORMAL;
        use = CreateFontIndirectW(&info);
    }
    HGDIOBJ old = SelectObject(dc, use);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    DrawTextW(dc, text.c_str(), -1, &rect, format);
    SelectObject(dc, old);
    if (use != font) {
        DeleteObject(use);
    }
}


std::wstring JoinedExtensions(const AppProfile& profile)
{
    if (profile.extensions.empty()) {
        return L"未绑定文件类型";
    }
    std::wstring text;
    for (const std::wstring& extension : profile.extensions) {
        if (!text.empty()) {
            text += L" ";
        }
        text += extension;
    }
    return text;
}

void DrawConfigItem(const DRAWITEMSTRUCT* item)
{
    if (item == nullptr || item->itemID == static_cast<UINT>(-1) ||
        item->itemID >= g_profiles.size()) {
        return;
    }
    FillSolid(item->hDC, item->rcItem, theme::Sidebar);
    const AppProfile& profile = g_profiles[item->itemID];

    RECT rect = item->rcItem;
    rect.left += 8;
    rect.right -= 8;
    rect.top += 3;
    rect.bottom -= 3;

    const bool selected = (item->itemState & ODS_SELECTED) != 0;
    if (selected) {
        FillRound(item->hDC, rect, 12, theme::AccentSoft, theme::AccentSoft);
        RECT bar{rect.left, rect.top + 10, rect.left + 3, rect.bottom - 10};
        FillSolid(item->hDC, bar, theme::Accent);
    }

    RECT title{rect.left + 14, rect.top + 3, rect.right - 8, rect.top + 23};
    DrawTextIn(item->hDC, ProfileTitle(profile.config), title, theme::Text, true,
               DT_LEFT | DT_SINGLELINE | DT_VCENTER, 10);

    RECT subtitle{rect.left + 14, rect.top + 21, rect.right - 8, rect.bottom - 1};
    DrawTextIn(item->hDC, JoinedExtensions(profile), subtitle, selected ? theme::Label : theme::Muted,
               false, DT_LEFT | DT_SINGLELINE | DT_VCENTER, 8);
}

// One label per row, right aligned in the fixed label column so the text sits
// shoulder to shoulder with the field it names.
void DrawRowLabel(HDC dc, const wchar_t* text, int top, int height, int right)
{
    RECT rect{right - 120, top, right, top + height};
    DrawTextIn(dc, text, rect, theme::Label, false, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
}

// A muted one-liner that belongs to the control on its left.
void DrawNote(HDC dc, const wchar_t* text, int x, int top, int right)
{
    RECT rect{x, top, right, top + 22};
    DrawTextIn(dc, text, rect, theme::Muted, false, DT_LEFT | DT_SINGLELINE | DT_VCENTER, 8);
}

void DrawCheckItem(const DRAWITEMSTRUCT* item)
{
    if (item == nullptr) {
        return;
    }
    wchar_t text[64]{};
    GetWindowTextW(item->hwndItem, text, _countof(text));

    // The button class has already filled the item with the dialog face colour.
    FillSolid(item->hDC, item->rcItem, theme::Panel);

    RECT area = item->rcItem;
    constexpr int side = 16;
    const int top = area.top + (area.bottom - area.top - side) / 2;
    RECT mark{area.left + 1, top, area.left + 1 + side, top + side};

    if (CheckedState(item->hwndItem)) {
        FillRound(item->hDC, mark, 4, theme::Accent, theme::Accent);
        HPEN pen = CreatePen(PS_SOLID, 2, RGB(255, 255, 255));
        HGDIOBJ old = SelectObject(item->hDC, pen);
        MoveToEx(item->hDC, mark.left + 4, mark.top + 8, nullptr);
        LineTo(item->hDC, mark.left + 7, mark.top + 11);
        LineTo(item->hDC, mark.left + 12, mark.top + 5);
        DeleteObject(SelectObject(item->hDC, old));
    } else {
        FillRound(item->hDC, mark, 4, theme::Panel, RGB(198, 198, 206));
    }

    RECT label{mark.right + 9, area.top, area.right, area.bottom};
    DrawTextIn(item->hDC, text, label, theme::Text);
    if ((item->itemState & ODS_FOCUS) != 0) {
        RECT focus = label;
        focus.left -= 2;
        DrawFocusRect(item->hDC, &focus);
    }
}

void DrawButtonItem(const DRAWITEMSTRUCT* item)
{
    if (item == nullptr) {
        return;
    }
    wchar_t text[64]{};
    GetWindowTextW(item->hwndItem, text, _countof(text));

    const bool primary = item->CtlID == kSaveConfig || item->CtlID == kHandlerApplyButton ||
                        item->CtlID == 4001;
    const bool pressed = (item->itemState & ODS_SELECTED) != 0;

    COLORREF fill = primary ? theme::Accent : theme::Panel;
    COLORREF border = primary ? theme::Accent : theme::Border;
    COLORREF textColour = primary ? RGB(255, 255, 255) : theme::Text;
    if (pressed) {
        fill = primary ? RGB(37, 92, 220) : theme::Hover;
    }
    if ((item->itemState & ODS_DISABLED) != 0) {
        fill = theme::Panel;
        textColour = theme::Muted;
    }

    FillRound(item->hDC, item->rcItem, 10, fill, border);
    DrawTextIn(item->hDC, text, item->rcItem, textColour, false,
               DT_CENTER | DT_SINGLELINE | DT_VCENTER);
}

void HandlerRefresh()
{
    g_handler.registered = ListRegistrations(g_handler.config.target);

    std::vector<std::wstring> extensions;
    for (const Registration& entry : g_handler.registered) {
        extensions.push_back(entry.extension);
    }
    SetWindowTextW(g_handler.extensions, JoinExtensions(extensions).c_str());

    std::wstring text = L"当前设置：" + (g_handler.config.target.empty()
                                            ? std::wstring(L"（未选择目标程序）")
                                            : FileNameOf(g_handler.config.target)) +
                        L" · " + g_handler.config.date + L" " + g_handler.config.time;
    if (g_handler.registered.empty()) {
        text += L"\n已登记扩展名：无";
    } else {
        LaunchConfig active;
        std::wstring activeText;
        for (const Registration& entry : g_handler.registered) {
            if (RegisteredConfig(entry, active)) {
                activeText = L"（启动 " + FileNameOf(active.target) + L" · " + active.date + L" " +
                             active.time + L"）";
                break;
            }
        }
        text += L"\n已登记扩展名 " + std::to_wstring(g_handler.registered.size()) + L" 个" + activeText;
    }
    SetWindowTextW(g_handler.summary, text.c_str());

    bool canLoad = false;
    for (const Registration& entry : g_handler.registered) {
        LaunchConfig probe;
        if (RegisteredConfig(entry, probe)) {
            canLoad = true;
            break;
        }
    }
    EnableWindow(g_handler.loadRegistered, canLoad ? TRUE : FALSE);
}

// Brings the configuration behind an existing registration back into the main
// window, so "what did I set up last time" can be inspected and edited.
void HandlerLoadRegistered(HWND dialog)
{
    LaunchConfig config;
    bool found = false;
    for (const Registration& entry : g_handler.registered) {
        if (RegisteredConfig(entry, config)) {
            found = true;
            break;
        }
    }
    if (!found) {
        SetWindowTextW(g_handler.result, L"已登记的扩展名没有可读取的启动配置。");
        return;
    }
    g_handler.config = config;
    if (g_handler.owner != nullptr && IsWindow(g_handler.owner)) {
        ApplyConfigToWindow(config);
    }
    HandlerRefresh();
    SetWindowTextW(g_handler.result, L"已载入登记时保存的启动配置。");
}

void HandlerApply(HWND dialog, bool remove)
{
    LaunchConfig config = g_handler.config;
    if (config.target.empty()) {
        SetWindowTextW(g_handler.result, L"请先在主窗口选择目标程序，再打开本窗口。");
        return;
    }
    std::wstring message;
    if (!ValidateDate(config.date, config.time, message)) {
        SetWindowTextW(g_handler.result, message.c_str());
        return;
    }

    std::vector<std::wstring> extensions = ParseExtensions(HandlerExtensionText());
    if (extensions.empty()) {
        SetWindowTextW(g_handler.result, L"请填写至少一个扩展名，例如 3dm 或 dwg,dxf。");
        return;
    }

    if (g_handlerProfilePath.empty()) {
        SetWindowTextW(g_handler.result,
                       L"请先在主窗口点“保存”，再设置文件关联。\n"
                       L"关联是配置的一部分，没有配置就没有地方记它。");
        return;
    }
    const std::wstring& profilePath = g_handlerProfilePath;

    // A file type belongs to exactly one configuration, otherwise two rules
    // would fight over it and the winner would be invisible to the user.
    if (!remove) {
        const std::vector<AppProfile> profiles = ListAppProfiles();
        for (const std::wstring& extension : extensions) {
            const AppProfile* owner = OwnerOfExtension(profiles, extension, profilePath);
            if (owner != nullptr) {
                SetWindowTextW(
                    g_handler.result,
                    (L"无法绑定 " + extension + L"：已由配置「" + ProfileTitle(owner->config) +
                     L"」声明。\n请先在左侧选中那条配置并移除该后缀，再回来绑定。")
                        .c_str());
                return;
            }
        }
    }

    // The type list lives in the configuration file, so it survives restarts and
    // is visible in the list even before the registry is read.
    AppProfile profile;
    if (!LoadProfileFile(profilePath, profile)) {
        profile.path = profilePath;
    }
    profile.config = config;
    std::vector<std::wstring> updated;
    if (remove) {
        for (const std::wstring& existing : profile.extensions) {
            bool dropping = false;
            for (const std::wstring& target : extensions) {
                if (_wcsicmp(existing.c_str(), target.c_str()) == 0) {
                    dropping = true;
                    break;
                }
            }
            if (!dropping) {
                updated.push_back(existing);
            }
        }
    } else {
        updated = profile.extensions;
        for (const std::wstring& extension : extensions) {
            bool known = false;
            for (const std::wstring& existing : updated) {
                if (_wcsicmp(existing.c_str(), extension.c_str()) == 0) {
                    known = true;
                    break;
                }
            }
            if (!known) {
                updated.push_back(extension);
            }
        }
    }
    std::sort(updated.begin(), updated.end());
    profile.extensions = updated;
    if (!SaveProfileFile(profilePath, profile)) {
        SetWindowTextW(g_handler.result, L"无法保存启动配置。");
        return;
    }

    wchar_t self[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, self, MAX_PATH) == 0) {
        SetWindowTextW(g_handler.result, L"无法定位 ChronoShift 自身路径。");
        return;
    }
    const std::wstring launcher(self);
    const std::wstring command = L"\"" + launcher + L"\" /profile \"" + profilePath + L"\" \"%1\"";

    // Editing a registration means the box is the full list. Any type that was
    // registered before and is gone now has to be taken out completely, or it
    // keeps opening through us: ProgID, launcher copy, "open with" entry and
    // the default-handler choice all have to go together.
    std::wstring droppedTypes;
    bool lostDefault = false;
    if (!remove) {
        for (const Registration& entry : ListRegistrations(config.target)) {
            bool keep = false;
            for (const std::wstring& extension : extensions) {
                if (_wcsicmp(entry.extension.c_str(), extension.c_str()) == 0) {
                    keep = true;
                    break;
                }
            }
            if (keep) {
                continue;
            }
            if (UnregisterExtension(entry.extension, entry.progId)) {
                lostDefault = true;
            }
            droppedTypes += entry.extension + L" ";
        }
    }

    const std::wstring tag = ProgramTag(config.target);
    int done = 0;
    bool iconsChanged = false;
    std::wstring failed;
    std::wstring applied;
    for (const std::wstring& extension : extensions) {
        const std::wstring progId = ProgIdFor(extension, config.target);
        if (remove) {
            // Every entry this program owns for the type has to go, including
            // ones written under the old naming scheme.
            std::vector<std::wstring> owned{progId};
            for (const Registration& entry : ListRegistrations()) {
                if (_wcsicmp(entry.extension.c_str(), extension.c_str()) == 0) {
                    owned.push_back(entry.progId);
                }
            }
            for (const std::wstring& id : owned) {
                if (UnregisterExtension(extension, id)) {
                    lostDefault = true;
                }
            }
            ++done;
        } else {
            // Re-registering a type replaces every older entry for it, so
            // "open with" never lists two ChronoShift rows for one extension.
            for (const Registration& entry : ListRegistrations()) {
                if (_wcsicmp(entry.extension.c_str(), extension.c_str()) == 0 &&
                    _wcsicmp(entry.progId.c_str(), progId.c_str()) != 0) {
                    UnregisterExtension(entry.extension, entry.progId);
                }
            }
            const std::wstring iconValue = PickIconValue(extension, config.target);
            std::wstring exe = PrepareHandlerCopy(extension, iconValue, tag);
            if (exe.empty()) {
                exe = launcher;
            }
            const std::wstring perTypeCommand =
                L"\"" + exe + L"\" /profile \"" + profilePath + L"\" \"%1\"";
            bool iconChanged = false;
            if (RegisterExtension(extension, progId, exe, perTypeCommand, iconValue, iconChanged)) {
                ++done;
                iconsChanged = iconsChanged || iconChanged;
            } else if (failed.empty()) {
                failed = extension;
            }
        }
        if (!applied.empty()) {
            applied += L" ";
        }
        applied += extension;
    }

    std::wstring summary;
    if (remove) {
        summary = L"已移除 " + std::to_wstring(done) + L" 个扩展名的登记：" + applied;
    } else if (!failed.empty()) {
        summary = L"部分扩展名写入失败（" + failed + L"），已成功 " + std::to_wstring(done) + L" 个。";
    } else {
        summary = L"已登记 " + std::to_wstring(done) + L" 个扩展名：" + applied;
        const std::wstring blocked = DesktopTypesOwnedByOthers(extensions);
        if (!blocked.empty()) {
            summary += L"\n" + blocked +
                       L" 由系统里已指定给其他程序，图标和默认打开方式仍跟着它；"
                       L"需在系统“打开方式”里为这些类型选择 ChronoShift 并勾选“始终使用”。";
        } else if (!CheckedState(g_handler.onlyCandidate)) {
            summary += L"\n请在弹出的系统对话框中选择 ChronoShift 并勾选“始终使用”。";
        }
    }
    if (!droppedTypes.empty()) {
        summary += L"\n已一并移除不再登记的扩展名：" + droppedTypes;
    }
    if (lostDefault) {
        summary += L"\n这些后缀原本默认由 ChronoShift 打开，已交还系统；"
                   L"若要改回原程序，右键文件 → 打开方式 → 选择其他应用 → 勾选“始终使用”。";
    }
    SetWindowTextW(g_handler.result, summary.c_str());
    if (done > 0) {
        RefreshShellIcons();
        // Explorer keeps icons of files it has already drawn, so a registry fix
        // is not always visible; offer the only reliable reset.
        const std::wstring question =
            (iconsChanged && !remove
                 ? std::wstring(L"扩展名已登记，图标也改成了原程序的图标。\n\n")
                 : std::wstring(L"登记已更新。\n\n")) +
            L"资源管理器会缓存文件图标，桌面上已有的文件可能仍显示旧图标。\n"
            L"是否现在重启资源管理器并重建图标缓存？（会关闭所有资源管理器窗口，任务栏随即恢复）";
        const int answer = ShowMessageBox(dialog, question.c_str(), L"ChronoShift V1.0",
                                       MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
        summary += answer == IDYES ? L"\n已重启资源管理器并重建图标缓存。"
                                   : L"\n若图标仍是旧的，按 F5 或稍后重启资源管理器。";
        if (answer == IDYES) {
            StartIconRepairWorker();
        }
        SetWindowTextW(g_handler.result, summary.c_str());
    }
    SaveAssociationOption(CheckedState(g_handler.onlyCandidate));

    if (!remove && !CheckedState(g_handler.onlyCandidate)) {
        // "Always use this app" is per extension and Windows only writes it from
        // its own dialog, so every type that is not ours yet gets asked once.
        for (const std::wstring& extension : extensions) {
            const std::wstring choice = ReadRegString(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\" +
                    extension + L"\\UserChoice",
                L"ProgId");
            if (!choice.empty() && Lowered(choice).find(L"chronoshift") != std::wstring::npos) {
                continue;
            }
            ShowOpenWithDialog(dialog, extension, ProgIdFor(extension, config.target));
        }
    }
    // Reflect the registry again: the box now shows what is really registered.
    HandlerRefresh();
    if (g_handler.owner != nullptr) {
        PostMessageW(g_handler.owner, WM_APP + 1, 0, 0);
    }
}

LRESULT CALLBACK HandlerProcedure(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message) {
    case WM_CREATE: {
        // Same grid as the console: 20px margins, a 56px header, muted labels
        // above their controls, actions in a footer separated by a hairline.
        g_handler.summary = AddControl(dialog, L"STATIC", L"", SS_LEFT, 20, 84, 500, 50,
                                       kHandlerSummary);
        g_handler.extensions = AddControl(dialog, L"EDIT", L"",
                                          ES_MULTILINE | ES_AUTOVSCROLL | WS_VSCROLL |
                                              ES_WANTRETURN,
                                          32, 182, 476, 100, kHandlerExtensions);
        g_handler.onlyCandidate =
            AddControl(dialog, L"BUTTON", L"仅登记为「打开方式」候选，不弹出系统对话框",
                       BS_OWNERDRAW | WS_TABSTOP, 20, 304, 400, 24, kHandlerOnlyCandidate);
        SetCheckedState(g_handler.onlyCandidate, LoadAssociationOption());
        g_handler.result = AddControl(dialog, L"STATIC", L"", SS_LEFT, 20, 356, 500, 56,
                                      kHandlerResult);
        AddControl(dialog, L"BUTTON", L"移除登记", BS_OWNERDRAW, 20, 428, 104, 30,
                   kHandlerRemoveButton);
        g_handler.loadRegistered = AddControl(dialog, L"BUTTON", L"载入已登记配置", BS_OWNERDRAW,
                                              132, 428, 116, 30, kHandlerLoadButton);
        AddControl(dialog, L"BUTTON", L"刷新图标", BS_OWNERDRAW, 256, 428, 88, 30,
                   kHandlerIconButton);
        AddControl(dialog, L"BUTTON", L"关闭", BS_OWNERDRAW, 356, 428, 72, 30, IDCANCEL);
        AddControl(dialog, L"BUTTON", L"登记", BS_OWNERDRAW, 436, 428, 84, 30,
                   kHandlerApplyButton);

        // Box and summary come from the registry, never from a blank default.
        HandlerRefresh();
        SetWindowTextW(g_handler.result,
                       g_handler.registered.empty()
                           ? L"填写扩展名后点“登记”。"
                           : L"已读取上次登记的扩展名，可直接修改后重新登记。");

        RECT needed{0, 0, 540, 476};
        AdjustWindowRectEx(&needed, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE,
                           WS_EX_DLGMODALFRAME);
        SetWindowPos(dialog, nullptr, 0, 0, needed.right - needed.left, needed.bottom - needed.top,
                     SWP_NOMOVE | SWP_NOZORDER);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_CTLCOLORSTATIC: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, theme::Text);
        static HBRUSH panel = CreateSolidBrush(theme::Panel);
        return reinterpret_cast<LRESULT>(panel);
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, theme::Text);
        SetBkColor(dc, theme::Field);
        static HBRUSH field = CreateSolidBrush(theme::Field);
        return reinterpret_cast<LRESULT>(field);
    }

    case WM_DRAWITEM: {
        auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (item == nullptr) {
            break;
        }
        if (item->CtlID == kHandlerOnlyCandidate) {
            DrawCheckItem(item);
        } else {
            DrawButtonItem(item);
        }
        return TRUE;
    }

    case WM_PAINT: {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(dialog, &paint);
        RECT client{};
        GetClientRect(dialog, &client);

        FillSolid(dc, client, theme::Panel);
        RECT topHair{0, 55, client.right, 56};
        FillSolid(dc, topHair, theme::Border);
        RECT bottomHair{0, 418, client.right, 419};
        FillSolid(dc, bottomHair, theme::Border);

        RECT title{20, 0, 320, 56};
        DrawTextIn(dc, L"绑定文件类型", title, theme::Text, true,
                   DT_LEFT | DT_SINGLELINE | DT_VCENTER, 13);
        RECT hint{client.right - 360, 0, client.right - 20, 56};
        DrawTextIn(dc, L"双击文件即用当前配置的虚拟时间打开", hint, theme::Muted, false,
                   DT_RIGHT | DT_SINGLELINE | DT_VCENTER, 8);

        RECT setupLabel{20, 64, 220, 82};
        DrawTextIn(dc, L"当前配置", setupLabel, theme::Muted, false,
                   DT_LEFT | DT_SINGLELINE | DT_VCENTER, 8);
        RECT extensionLabel{20, 150, 220, 168};
        DrawTextIn(dc, L"要绑定的扩展名", extensionLabel, theme::Muted, false,
                   DT_LEFT | DT_SINGLELINE | DT_VCENTER, 8);
        RECT formatHint{240, 150, client.right - 20, 168};
        DrawTextIn(dc, L"每行一个，也可用逗号、空格分隔", formatHint, theme::Muted, false,
                   DT_RIGHT | DT_SINGLELINE | DT_VCENTER, 8);
        RECT resultLabel{20, 338, 220, 354};
        DrawTextIn(dc, L"结果", resultLabel, theme::Muted, false,
                   DT_LEFT | DT_SINGLELINE | DT_VCENTER, 8);

        // The multi-line edit gets the same rounded field as the single-line
        // ones in the console.
        RECT field{20, 174, client.right - 20, 288};
        const bool focused = GetFocus() == g_handler.extensions;
        FillRound(dc, field, 12, theme::Field, focused ? theme::Accent : theme::FieldBorder,
                  focused ? 2 : 1);

        EndPaint(dialog, &paint);
        return 0;
    }

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case kHandlerApplyButton:
            HandlerApply(dialog, false);
            return 0;
        case kHandlerRemoveButton:
            HandlerApply(dialog, true);
            return 0;
        case kHandlerLoadButton:
            HandlerLoadRegistered(dialog);
            return 0;
        case kHandlerIconButton:
            SetWindowTextW(g_handler.result,
                           StartIconRepairWorker()
                               ? L"已在后台重建图标缓存：资源管理器会闪一下，几秒后角标就会换成原程序的图标。"
                               : L"无法启动图标刷新进程。");
            return 0;
        case kHandlerOnlyCandidate:
            ToggleCheckedState(g_handler.onlyCandidate);
            SaveAssociationOption(CheckedState(g_handler.onlyCandidate));
            InvalidateRect(dialog, nullptr, TRUE);
            return 0;
        case IDCANCEL:
            DestroyWindow(dialog);
            return 0;
        default:
            break;
        }
        break;
    case WM_CLOSE:
        DestroyWindow(dialog);
        return 0;
    case WM_DESTROY:
        g_handler.extensions = nullptr;
        g_handler.onlyCandidate = nullptr;
        g_handler.result = nullptr;
        g_handler.loadRegistered = nullptr;
        return 0;
    default:
        break;
    }
    // Real window procedure: unhandled messages (including WM_NCCREATE) must go
    // to DefWindowProc or CreateWindowEx fails with error 0.
    return DefWindowProcW(dialog, message, wParam, lParam);
}

void OpenHandlerDialog(HWND owner)
{
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.lpfnWndProc = HandlerProcedure;
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        windowClass.lpszClassName = kHandlerClass;
        if (RegisterClassExW(&windowClass) == 0) {
            wchar_t diagnostic[128]{};
            _snwprintf_s(diagnostic, _countof(diagnostic), _TRUNCATE,
                         L"注册文件关联窗口失败，错误码 %lu。", GetLastError());
            SetStatus(diagnostic);
            return;
        }
        registered = true;
    }

    // Take the snapshot here: this runs on the main window's own call stack, so
    // the controls have definitely been filled in.
    g_handler.config = ConfigFromWindow();
    g_handlerProfilePath =
        (g_selectedProfile >= 0 && g_selectedProfile < static_cast<int>(g_profiles.size()))
            ? g_profiles[g_selectedProfile].path
            : std::wstring();

    // Associations belong to a program: they decide what that program opens and
    // which icon it shows. Without one there is nothing to register, so the
    // window must not even open with an empty, misleading list.
    if (g_handler.config.target.empty()) {
        ShowMessageBox(owner,
                    L"请先选择目标程序，再设置文件关联。\n\n"
                    L"文件关联是跟这个程序绑定的：图标、打开时用的虚拟时间都取自它。\n"
                    L"若要清理之前登记过的关联，可在选定该程序后再打开本窗口移除。",
                    L"ChronoShift V1.0", MB_OK | MB_ICONINFORMATION);
        SetStatus(L"请先选择目标程序，再设置文件关联。");
        return;
    }

    HWND dialog = CreateWindowExW(WS_EX_DLGMODALFRAME, kHandlerClass, L"文件关联",
                                  WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
                                  CW_USEDEFAULT, CW_USEDEFAULT, 476, 380, owner, nullptr,
                                  GetModuleHandleW(nullptr), nullptr);
    if (dialog == nullptr) {
        wchar_t diagnostic[128]{};
        _snwprintf_s(diagnostic, _countof(diagnostic), _TRUNCATE,
                     L"无法创建文件关联窗口，错误码 %lu。", GetLastError());
        SetStatus(diagnostic);
        return;
    }
    g_handler.owner = owner;
    ShowWindow(dialog, SW_SHOW);
    UpdateWindow(dialog);
}

void SetFileHandlerFromWindow(HWND window)
{
    OpenHandlerDialog(window);
}

void StartFromWindow(HWND window)
{    LaunchConfig config = ConfigFromWindow();
    std::wstring message;
    if (config.target.empty()) {
        ShowMessageBox(window, L"请先选择要启动的程序。", L"ChronoShift", MB_OK | MB_ICONINFORMATION);
        return;
    }
    if (!ValidateDate(config.date, config.time, message)) {
        ShowMessageBox(window, message.c_str(), L"ChronoShift", MB_OK | MB_ICONWARNING);
        return;
    }

    SetStatus(L"正在启动并安装 Hook…");
    EnableWindow(GetDlgItem(window, kStart), FALSE);
    std::wstring error;
    const bool ok = DispatchLaunch(config, error);
    EnableWindow(GetDlgItem(window, kStart), TRUE);

    if (!ok) {
        SetStatus(L"启动失败。");
        if (!error.empty()) {
            ShowError(window, error);
        }
        return;
    }
    const std::wstring status = L"已启动；虚拟日期 " + config.date + L" " + config.time;
    SetStatus(status.c_str());
    RememberSession(config);
}

// Target programs that carry a requireAdministrator manifest can only be
// injected by an elevated launcher: a medium-integrity process cannot write into
// a high-integrity one. This relaunches ChronoShift itself through the "runas"
// verb with the current settings preserved, then that instance starts the target.
void RunAsAdminFromWindow(HWND window)
{
    LaunchConfig config = ConfigFromWindow();
    if (config.target.empty()) {
        ShowMessageBox(window, L"请先选择要启动的程序。", L"ChronoShift", MB_OK | MB_ICONINFORMATION);
        return;
    }
    std::wstring message;
    if (!ValidateDate(config.date, config.time, message)) {
        ShowMessageBox(window, message.c_str(), L"ChronoShift", MB_OK | MB_ICONWARNING);
        return;
    }

    const std::wstring stem = config.target.substr(config.target.find_last_of(L"\\/") + 1);
    const std::wstring profilePath = ProfilePathFor(stem);
    if (profilePath.empty() || !SaveProfile(profilePath, config)) {
        ShowError(window, L"无法保存启动配置。");
        return;
    }
    RememberSession(config);

    wchar_t self[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, self, MAX_PATH) == 0) {
        ShowError(window, L"无法定位 ChronoShift 自身路径。");
        return;
    }
    const std::wstring parameters = L"/profile \"" + profilePath + L"\"";

    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.lpVerb = L"runas";
    info.lpFile = self;
    info.lpParameters = parameters.c_str();
    info.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&info)) {
        const DWORD failure = GetLastError();
        if (failure == ERROR_CANCELLED) {
            SetStatus(L"已取消管理员授权，未启动程序。");
        } else {
            ShowError(window, L"无法以管理员身份启动。请确认系统允许提权。");
        }
        return;
    }
    if (info.hProcess != nullptr) {
        CloseHandle(info.hProcess);
    }
    SetStatus(L"已在管理员权限下启动目标程序。");
    PostMessageW(window, WM_CLOSE, 0, 0);
}

void CreateShortcutFromWindow(HWND window)
{    LaunchConfig config = ConfigFromWindow();
    std::wstring message;
    if (config.target.empty()) {
        ShowMessageBox(window, L"请先选择要启动的程序。", L"ChronoShift", MB_OK | MB_ICONINFORMATION);
        return;
    }
    if (!ValidateDate(config.date, config.time, message)) {
        ShowMessageBox(window, message.c_str(), L"ChronoShift", MB_OK | MB_ICONWARNING);
        return;
    }

    const std::wstring desktop = DesktopDirectory();
    if (desktop.empty()) {
        ShowError(window, L"无法定位桌面目录。");
        return;
    }

    const std::wstring stem = config.target.substr(config.target.find_last_of(L"\\/") + 1);
    const std::wstring profilePath = ProfilePathFor(stem);
    if (profilePath.empty() || !SaveProfile(profilePath, config)) {
        ShowError(window, L"无法保存启动配置。");
        return;
    }

    const std::wstring shortcutPath = desktop + L"\\" + SanitizeFileName(stem) + L" (" +
                                      config.date + L").lnk";
    RememberSession(config);
    std::wstring error;
    const std::wstring description = L"以虚拟日期 " + config.date + L" " + config.time + L" 启动 " + stem;
    if (!CreateShortcut(shortcutPath, profilePath, config.target, description, error)) {
        ShowError(window, error);
        return;
    }

    const std::wstring status = L"已创建桌面快捷方式：" + shortcutPath;
    SetStatus(status.c_str());
    const std::wstring body = L"快捷方式已创建：\n" + shortcutPath +
                              L"\n\n把文件拖到该快捷方式上，文件路径会作为参数传给目标程序。";
    ShowMessageBox(window, body.c_str(), L"ChronoShift", MB_OK | MB_ICONINFORMATION);
}

struct ManageState {
    HWND owner = nullptr;
    HWND list = nullptr;
    std::vector<std::wstring> profiles;
};

ManageState g_manage;

void RefreshProfileList()
{
    g_manage.profiles = ListProfiles();
    SendMessageW(g_manage.list, LB_RESETCONTENT, 0, 0);
    for (const std::wstring& path : g_manage.profiles) {
        std::wstring label = path.substr(path.find_last_of(L"\\/") + 1);
        LaunchConfig config;
        if (LoadProfile(path, config)) {
            label = FileNameOf(config.target) + L"  ·  " + config.date + L" " + config.time;
        }
        SendMessageW(g_manage.list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
    }
}

int SelectedProfileIndex()
{
    return static_cast<int>(SendMessageW(g_manage.list, LB_GETCURSEL, 0, 0));
}

void ManageEdit(HWND window)
{
    const int index = SelectedProfileIndex();
    if (index < 0) {
        ShowMessageBox(window, L"请先选择一个配置。", L"ChronoShift", MB_OK | MB_ICONINFORMATION);
        return;
    }
    LaunchConfig config;
    if (!LoadProfile(g_manage.profiles[static_cast<std::size_t>(index)], config)) {
        ShowMessageBox(window, L"无法读取该配置。", L"ChronoShift", MB_OK | MB_ICONERROR);
        return;
    }
    ApplyConfigToWindow(config);
    SetStatus(L"已载入所选配置，改完后点“创建桌面快捷方式”即可保存到同一个配置。");
    DestroyWindow(window);
}

void ManageRun(HWND window)
{
    const int index = SelectedProfileIndex();
    if (index < 0) {
        ShowMessageBox(window, L"请先选择一个配置。", L"ChronoShift", MB_OK | MB_ICONINFORMATION);
        return;
    }
    LaunchConfig config;
    if (!LoadProfile(g_manage.profiles[static_cast<std::size_t>(index)], config)) {
        ShowMessageBox(window, L"无法读取该配置。", L"ChronoShift", MB_OK | MB_ICONERROR);
        return;
    }
    std::wstring error;
    if (DispatchLaunch(config, error)) {
        if (g_manage.owner != nullptr && IsWindow(g_manage.owner)) {
            ApplyConfigToWindow(config);
        }
        RememberSession(config);
    } else if (!error.empty()) {
        ShowError(window, error);
    }
}

void ManageDelete(HWND window)
{
    const int index = SelectedProfileIndex();
    if (index < 0) {
        ShowMessageBox(window, L"请先选择一个配置。", L"ChronoShift", MB_OK | MB_ICONINFORMATION);
        return;
    }
    const std::wstring path = g_manage.profiles[static_cast<std::size_t>(index)];
    if (ShowMessageBox(window, L"删除该配置？对应的桌面快捷方式将失效。", L"ChronoShift",
                    MB_YESNO | MB_ICONQUESTION) != IDYES) {
        return;
    }
    DeleteFileW(path.c_str());
    RefreshProfileList();
}

LRESULT CALLBACK ManageProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message) {
    case WM_CREATE: {
        // Same 12px margin / 8px pitch rhythm as the rest of the tool: the
        // list and the button row share one right edge at x=474.
        constexpr int kEdge = 12;
        constexpr int kListWidth = 462;
        g_manage.list = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
                                        WS_CHILD | WS_VISIBLE | WS_BORDER | WS_VSCROLL | LBS_NOTIFY,
                                        kEdge, kEdge, kListWidth, 220, window,
                                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(2001)),
                                        GetModuleHandleW(nullptr), nullptr);
        SendMessageW(g_manage.list, WM_SETFONT,
                     reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), TRUE);
        constexpr int kButtonY = kEdge + 220 + 12;
        constexpr int kSmall = 70;
        AddControl(window, L"BUTTON", L"新建（用当前设置）", BS_PUSHBUTTON, kEdge, kButtonY,
                   150, 30, 2006);
        AddControl(window, L"BUTTON", L"编辑", BS_PUSHBUTTON, kEdge + 158, kButtonY, kSmall, 30, 2002);
        AddControl(window, L"BUTTON", L"启动", BS_PUSHBUTTON, kEdge + 236, kButtonY, kSmall, 30, 2003);
        AddControl(window, L"BUTTON", L"删除", BS_PUSHBUTTON, kEdge + 314, kButtonY, kSmall, 30, 2004);
        AddControl(window, L"BUTTON", L"关闭", BS_PUSHBUTTON, kEdge + 392, kButtonY, kSmall, 30, IDCANCEL);
        RefreshProfileList();
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case 2002:
            ManageEdit(window);
            return 0;
        case 2003:
        case 2005:
            ManageRun(window);
            return 0;
        case 2004:
            ManageDelete(window);
            return 0;
        case 2006:
            if (g_manage.owner != nullptr && IsWindow(g_manage.owner)) {
                CreateShortcutFromWindow(g_manage.owner);
                RefreshProfileList();
            }
            return 0;
        case IDCANCEL:
            DestroyWindow(window);
            return 0;
        default:
            break;
        }
        if (HIWORD(wParam) == LBN_DBLCLK) {
            ManageRun(window);
            return 0;
        }
        break;
    case WM_DESTROY:
        g_manage.list = nullptr;
        return 0;
    default:
        break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

void OpenManageWindow(HWND owner)
{
    g_manage.owner = owner;
    const wchar_t className[] = L"ChronoShiftManageWindow";
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW windowClass{};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.lpfnWndProc = ManageProcedure;
        windowClass.lpszClassName = className;
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        if (!RegisterClassExW(&windowClass)) {
            return;
        }
        registered = true;
    }

    HWND window = CreateWindowExW(0, className, L"管理快捷方式 / 启动配置",
                                  WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
                                  CW_USEDEFAULT, CW_USEDEFAULT, 500, 330, owner, nullptr,
                                  GetModuleHandleW(nullptr), nullptr);
    if (window != nullptr) {
        // Content is 486x286; let the frame add its own caption and borders so
        // the margins are exactly the 12px used inside.
        RECT needed{0, 0, 486, 286};
        AdjustWindowRectEx(&needed, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE, 0);
        SetWindowPos(window, nullptr, 0, 0, needed.right - needed.left, needed.bottom - needed.top,
                     SWP_NOMOVE | SWP_NOZORDER);
        ShowWindow(window, SW_SHOW);
        UpdateWindow(window);
    }
}


// ---------------------------------------------------------------------------
// Configuration console
//
// The window is an editor now, not a launcher: the left list holds saved
// configurations, the right side edits the selected one, and "save" is what
// produces the desktop shortcut and the file associations. Everyday use is
// those entries, not this window.
// ---------------------------------------------------------------------------

std::wstring ExtensionsText(const AppProfile& profile)
{
    if (profile.extensions.empty()) {
        return L"未绑定文件类型";
    }
    std::wstring text;
    for (const std::wstring& extension : profile.extensions) {
        if (!text.empty()) {
            text += L"    ";
        }
        text += extension;
    }
    return text;
}

void SetDirty(HWND window, bool dirty)
{
    g_dirty = dirty;
    const std::wstring title = kWindowTitle;
    SetWindowTextW(window, (dirty ? L"* " + title : title).c_str());
}

void RefreshConfigList(HWND window)
{
    g_profiles = ListAppProfiles();
    SendMessageW(g_configList, LB_RESETCONTENT, 0, 0);
    for (const AppProfile& profile : g_profiles) {
        const std::wstring label = ProfileTitle(profile.config);
        SendMessageW(g_configList, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
    }
    if (g_selectedProfile >= static_cast<int>(g_profiles.size())) {
        g_selectedProfile = -1;
    }
    if (g_selectedProfile >= 0) {
        SendMessageW(g_configList, LB_SETCURSEL, static_cast<WPARAM>(g_selectedProfile), 0);
    }
}

void ShowProfileInWindow(HWND window, int index)
{
    if (index < 0 || index >= static_cast<int>(g_profiles.size())) {
        return;
    }
    g_loading = true;
    g_selectedProfile = index;
    SendMessageW(g_configList, LB_SETCURSEL, static_cast<WPARAM>(index), 0);
    ApplyConfigToWindow(g_profiles[index].config);
    SetCheckedState(g_runAsAdmin, g_profiles[index].config.runAsAdmin);
    SetWindowTextW(g_assocSummary, ExtensionsText(g_profiles[index]).c_str());
    g_loading = false;
    SetDirty(window, false);
    const std::wstring status =
        std::wstring(L"已选中「") + ProfileTitle(g_profiles[index].config) + L"」，修改后点保存。";
    SetStatus(status.c_str());
}

// Desktop path plus a name that does not collide with an unrelated shortcut.
std::wstring ShortcutTargetFor(const LaunchConfig& config)
{
    if (!config.shortcutPath.empty() &&
        GetFileAttributesW(config.shortcutPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return config.shortcutPath;
    }
    wchar_t desktop[MAX_PATH]{};
    if (SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, SHGFP_TYPE_CURRENT, desktop) !=
        S_OK) {
        return {};
    }
    std::wstring name = FileNameOf(config.target);
    const std::size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos) {
        name = name.substr(0, dot);
    }
    if (name.empty()) {
        return {};
    }
    const std::wstring base = name + L" (" + config.date + L")";
    std::wstring candidate = std::wstring(desktop) + L"\\" + base + L".lnk";
    for (int index = 2; GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES; ++index) {
        candidate = std::wstring(desktop) + L"\\" + base + L" (" + std::to_wstring(index) + L").lnk";
    }
    return candidate;
}

// Registers the file types this configuration owns, with the icon of the
// program it launches.
bool ApplyProfileAssociations(const AppProfile& profile, std::wstring& message)
{
    if (profile.extensions.empty()) {
        return true;
    }
    const std::wstring tag = ProgramTag(profile.config.target);
    for (const std::wstring& extension : profile.extensions) {
        const std::wstring iconValue = PickIconValue(extension, profile.config.target);
        std::wstring exe = PrepareHandlerCopy(extension, iconValue, tag);
        if (exe.empty()) {
            exe = LauncherPath();
        }
        const std::wstring command =
            L"\"" + exe + L"\" /profile \"" + profile.path + L"\" \"%1\"";
        bool iconChanged = false;
        if (!RegisterExtension(extension, ProgIdFor(extension, profile.config.target), exe, command,
                               iconValue, iconChanged)) {
            message = L"部分扩展名写入失败：" + extension;
            return false;
        }
    }
    RefreshShellIcons();
    return true;
}

bool EnsureShortcut(AppProfile& profile, std::wstring& error)
{
    const std::wstring path = ShortcutTargetFor(profile.config);
    if (path.empty()) {
        error = L"无法定位桌面目录。";
        return false;
    }
    if (!CreateShortcut(path, profile.path, profile.config.target, ProfileTitle(profile.config),
                        error, profile.config.runAsAdmin)) {
        return false;
    }
    profile.config.shortcutPath = path;
    return SaveProfileFile(profile.path, profile);
}

bool SaveCurrentProfile(HWND window);
bool ConfirmSaveIfDirty(HWND window);

bool SaveCurrentProfile(HWND window)
{
    LaunchConfig config = ConfigFromWindow();
    config.runAsAdmin = CheckedState(g_runAsAdmin);

    if (config.target.empty()) {
        ShowMessageBox(window, L"请先选择要启动的程序。", L"ChronoShift V1.0",
                    MB_OK | MB_ICONINFORMATION);
        return false;
    }
    std::wstring message;
    if (!ValidateDate(config.date, config.time, message)) {
        ShowMessageBox(window, message.c_str(), L"ChronoShift V1.0", MB_OK | MB_ICONWARNING);
        return false;
    }

    AppProfile profile;
    if (g_selectedProfile >= 0 && g_selectedProfile < static_cast<int>(g_profiles.size())) {
        profile.path = g_profiles[g_selectedProfile].path;
        profile.extensions = g_profiles[g_selectedProfile].extensions;
    } else {
        profile.path = NewProfilePath(config);
        if (profile.path.empty()) {
            ShowMessageBox(window, L"无法创建配置文件。", L"ChronoShift V1.0", MB_OK | MB_ICONERROR);
            return false;
        }
    }
    profile.config = config;

    if (!SaveProfileFile(profile.path, profile)) {
        ShowMessageBox(window, L"无法保存配置。", L"ChronoShift V1.0", MB_OK | MB_ICONERROR);
        return false;
    }

    std::wstring warning;
    if (!EnsureShortcut(profile, message)) {
        warning = L"配置已保存，但桌面快捷方式创建失败：" + message;
    }

    message.clear();
    if (profile.config.runAsAdmin && !profile.extensions.empty()) {
        message = L"\n以管理员运行只对桌面快捷方式生效；双击文件启动的实例不会提权。";
    }
    ApplyProfileAssociations(profile, warning);

    const std::wstring target = profile.config.shortcutPath;
    int index = -1;
    RefreshConfigList(window);
    for (int i = 0; i < static_cast<int>(g_profiles.size()); ++i) {
        if (_wcsicmp(g_profiles[i].path.c_str(), profile.path.c_str()) == 0) {
            index = i;
            break;
        }
    }
    g_loading = true;
    if (index >= 0) {
        ShowProfileInWindow(window, index);
    } else {
        SetWindowTextW(g_assocSummary, ExtensionsText(profile).c_str());
    }
    g_loading = false;
    SetDirty(window, false);

    std::wstring status = warning.empty() ? L"已保存。" : warning + L"\n";
    if (!target.empty()) {
        status += L"桌面快捷方式：" + FileNameOf(target);
    }
    status += message;
    SetStatus(status.c_str());
    return warning.empty();
}

bool ConfirmSaveIfDirty(HWND window)
{
    if (!g_dirty) {
        return true;
    }
    const int answer = ShowMessageBox(window,
                                   L"配置有改动，是否保存？\n\n"
                                   L"保存会同时更新桌面快捷方式与文件关联。",
                                   L"ChronoShift V1.0",
                                   MB_YESNOCANCEL | MB_ICONQUESTION | MB_DEFBUTTON1);
    if (answer == IDCANCEL) {
        return false;
    }
    if (answer == IDYES) {
        return SaveCurrentProfile(window);
    }
    return true;
}

void NewBlankConfig(HWND window)
{
    if (!ConfirmSaveIfDirty(window)) {
        return;
    }
    g_loading = true;
    g_selectedProfile = -1;
    SendMessageW(g_configList, LB_SETCURSEL, static_cast<WPARAM>(-1), 0);
    LaunchConfig blank;
    blank.date = L"2021-10-01";
    blank.time = L"00:00:00";
    blank.ticking = true;
    ApplyConfigToWindow(blank);
    SetCheckedState(g_runAsAdmin, false);
    SetWindowTextW(g_assocSummary, L"未绑定文件类型");
    g_loading = false;
    SetDirty(window, false);
    SetFocus(g_programPath);
    SetStatus(L"新配置：选择程序、设定时间，然后点保存生成快捷方式与文件关联。");
}

void DeleteCurrentProfile(HWND window)
{
    if (g_selectedProfile < 0 || g_selectedProfile >= static_cast<int>(g_profiles.size())) {
        ShowMessageBox(window, L"请先在左侧选择要删除的配置。", L"ChronoShift V1.0",
                    MB_OK | MB_ICONINFORMATION);
        return;
    }
    const AppProfile profile = g_profiles[g_selectedProfile];
    const std::wstring question =
        L"删除配置「" + ProfileTitle(profile.config) + L"」？\n\n" +
        (profile.extensions.empty() ? std::wstring(L"该配置没有绑定文件类型。")
                                    : L"它绑定的文件类型（" + ExtensionsText(profile) +
                                          L"）会一并解除。");
    if (ShowMessageBox(window, question.c_str(), L"ChronoShift V1.0",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
        return;
    }

    for (const std::wstring& extension : profile.extensions) {
        UnregisterExtension(extension, ProgIdFor(extension, profile.config.target));
    }
    if (!profile.config.shortcutPath.empty() &&
        GetFileAttributesW(profile.config.shortcutPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (ShowMessageBox(window, L"同时删除它的桌面快捷方式？", L"ChronoShift V1.0",
                        MB_YESNO | MB_ICONQUESTION) == IDYES) {
            DeleteFileW(profile.config.shortcutPath.c_str());
        }
    }
    DeleteFileW(profile.path.c_str());
    RefreshShellIcons();

    g_selectedProfile = -1;
    RefreshConfigList(window);
    if (!g_profiles.empty()) {
        ShowProfileInWindow(window, 0);
    } else {
        NewBlankConfig(window);
    }
    SetStatus(L"已删除该配置。");
}


// ---------------------------------------------------------------------------
// Message dialog
//
// Every "are you sure" and every error used to be a stock MessageBox, which
// dropped a grey, square-cornered 1995 window into an otherwise flat tool.
// This one keeps the same call signature so call sites stay readable.
// ---------------------------------------------------------------------------
namespace message_dialog {

constexpr wchar_t kClassName[] = L"ChronoShiftMessageWindow";
constexpr int kPrimary = 4001;
constexpr int kSecondary = 4002;
constexpr int kTertiary = 4003;

struct State {
    std::wstring text;
    UINT flags = MB_OK;
    int result = IDOK;
    int height = 0;
    RECT textRect{};
    bool hasIcon = false;
};

State g_state;

bool IsPrimary(int id)
{
    return id == kPrimary;
}

const wchar_t* ButtonLabel(int id)
{
    const UINT type = g_state.flags & MB_TYPEMASK;
    const bool yesNo = type == MB_YESNO || type == MB_YESNOCANCEL;
    switch (id) {
    case kPrimary:
        return yesNo ? L"是" : L"确定";
    case kSecondary:
        return yesNo ? L"否" : L"取消";
    default:
        return L"取消";
    }
}

int PrimaryResult()
{
    const UINT type = g_state.flags & MB_TYPEMASK;
    return (type == MB_YESNO || type == MB_YESNOCANCEL) ? IDYES : IDOK;
}

int SecondaryResult()
{
    const UINT type = g_state.flags & MB_TYPEMASK;
    return (type == MB_YESNO || type == MB_YESNOCANCEL) ? IDNO : IDCANCEL;
}

void PaintIcon(HDC dc, const RECT& box)
{
    COLORREF fill = theme::AccentSoft;
    COLORREF mark = theme::Accent;
    const wchar_t* glyph = L"i";
    if ((g_state.flags & MB_ICONERROR) != 0) {
        fill = RGB(253, 235, 236);
        mark = RGB(200, 55, 65);
        glyph = L"!";
    } else if ((g_state.flags & MB_ICONWARNING) != 0) {
        fill = RGB(255, 246, 228);
        mark = RGB(186, 122, 20);
        glyph = L"!";
    } else if ((g_state.flags & MB_ICONQUESTION) != 0) {
        fill = RGB(236, 240, 255);
        mark = theme::Accent;
        glyph = L"?";
    }
    FillRound(dc, box, 8, fill, fill);
    RECT text = box;
    DrawTextIn(dc, glyph, text, mark, true, DT_CENTER | DT_SINGLELINE | DT_VCENTER, 11);
}

LRESULT CALLBACK Procedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(window, &paint);
        RECT client{};
        GetClientRect(window, &client);

        FillSolid(dc, client, theme::Panel);
        RECT divider{20, client.bottom - 50, client.right - 20, client.bottom - 49};
        FillSolid(dc, divider, RGB(236, 236, 240));

        if (g_state.hasIcon) {
            RECT badge{20, 20, 48, 48};
            PaintIcon(dc, badge);
        }
        DrawTextIn(dc, g_state.text, g_state.textRect, theme::Text, false,
                   DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
        EndPaint(window, &paint);
        return 0;
    }
    case WM_DRAWITEM: {
        auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (item == nullptr) {
            break;
        }
        DrawButtonItem(item);
        return TRUE;
    }
    case WM_COMMAND: {
        const int id = LOWORD(wParam);
        if (id == kPrimary) {
            g_state.result = PrimaryResult();
        } else if (id == kSecondary) {
            g_state.result = SecondaryResult();
        } else if (id == kTertiary || id == IDCANCEL) {
            g_state.result = IDCANCEL;
        } else {
            break;
        }
        DestroyWindow(window);
        return 0;
    }
    case WM_CLOSE:
        g_state.result = ((g_state.flags & MB_TYPEMASK) == MB_YESNO ||
                          (g_state.flags & MB_TYPEMASK) == MB_YESNOCANCEL)
                             ? IDNO
                             : IDCANCEL;
        DestroyWindow(window);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

void Register()
{
    static bool registered = false;
    if (registered) {
        return;
    }
    WNDCLASSEXW info{};
    info.cbSize = sizeof(info);
    info.lpfnWndProc = Procedure;
    info.hInstance = GetModuleHandleW(nullptr);
    info.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    info.hbrBackground = nullptr;
    info.lpszClassName = kClassName;
    RegisterClassExW(&info);
    registered = true;
}

}  // namespace message_dialog

int ShowMessageBox(HWND owner, const wchar_t* text, const wchar_t* caption, UINT flags)
{
    using namespace message_dialog;
    if (text == nullptr) {
        return IDOK;
    }

    g_state.text = text;
    g_state.flags = flags;
    g_state.result = IDOK;
    g_state.hasIcon = (flags & (MB_ICONERROR | MB_ICONWARNING | MB_ICONINFORMATION |
                                MB_ICONQUESTION)) != 0;

    // Measure the body text so the window fits it instead of guessing.
    constexpr int kMaxTextWidth = 400;
    constexpr int kIconColumn = 42;
    HDC screen = GetDC(nullptr);
    HDC measure = CreateCompatibleDC(screen);
    HFONT font = UiFont();
    HGDIOBJ oldFont = SelectObject(measure, font);
    RECT body{0, 0, kMaxTextWidth, 0};
    DrawTextW(measure, g_state.text.c_str(), -1, &body, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(measure, oldFont);
    DeleteDC(measure);
    ReleaseDC(nullptr, screen);

    const int textWidth = body.right - body.left;
    const int textHeight = body.bottom - body.top;

    const UINT type = flags & MB_TYPEMASK;
    int buttonCount = 1;
    if (type == MB_OKCANCEL || type == MB_YESNO) {
        buttonCount = 2;
    } else if (type == MB_YESNOCANCEL) {
        buttonCount = 3;
    }
    constexpr int kButtonWidth = 80;
    constexpr int kButtonGap = 8;
    const int buttonsWidth = buttonCount * kButtonWidth + (buttonCount - 1) * kButtonGap;

    const int left = 20 + (g_state.hasIcon ? kIconColumn : 0);
    int clientWidth = left + textWidth + 20;
    clientWidth = (std::max)(clientWidth, buttonsWidth + 40);
    clientWidth = (std::max)(clientWidth, 340);
    const int textTop = 20;
    const int clientHeight = textTop + (std::max)(textHeight, g_state.hasIcon ? 28 : 0) + 18 + 30 + 20;

    g_state.textRect = RECT{left, textTop, left + textWidth + 4, textTop + textHeight};

    Register();
    RECT frame{0, 0, clientWidth, clientHeight};
    AdjustWindowRectEx(&frame, WS_POPUP | WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_DLGMODALFRAME);
    const int frameWidth = frame.right - frame.left;
    const int frameHeight = frame.bottom - frame.top;

    // Centred on the owner when there is one, otherwise on the work area.
    RECT anchor{};
    if (owner != nullptr && IsWindow(owner)) {
        GetWindowRect(owner, &anchor);
    } else {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &anchor, 0);
    }
    const int x = anchor.left + ((anchor.right - anchor.left) - frameWidth) / 2;
    const int y = anchor.top + ((anchor.bottom - anchor.top) - frameHeight) / 2;

    HWND dialog = CreateWindowExW(WS_EX_DLGMODALFRAME, kClassName,
                                  caption != nullptr ? caption : kWindowTitle,
                                  WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, frameWidth,
                                  frameHeight, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (dialog == nullptr) {
        return ::MessageBoxW(owner, text, caption, flags);
    }

    const int buttonY = clientHeight - 20 - 30;
    int buttonX = clientWidth - 20 - buttonsWidth;
    const int ids[3] = {kPrimary, kSecondary, kTertiary};
    for (int index = 0; index < buttonCount; ++index) {
        AddControl(dialog, L"BUTTON", ButtonLabel(ids[index]), BS_OWNERDRAW | WS_TABSTOP, buttonX,
                   buttonY, kButtonWidth, 30, ids[index]);
        buttonX += kButtonWidth + kButtonGap;
    }

    if (owner != nullptr && IsWindow(owner)) {
        EnableWindow(owner, FALSE);
    }
    ShowWindow(dialog, SW_SHOW);
    SetForegroundWindow(dialog);
    SetFocus(dialog);

    MSG msg{};
    while (IsWindow(dialog) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && (msg.hwnd == dialog || IsChild(dialog, msg.hwnd))) {
            const bool escape = msg.wParam == VK_ESCAPE;
            const bool enter = msg.wParam == VK_RETURN;
            if (escape) {
                PostMessageW(dialog, WM_COMMAND, static_cast<WPARAM>(IDCANCEL), 0);
                continue;
            }
            if (enter) {
                PostMessageW(dialog, WM_COMMAND, static_cast<WPARAM>(kPrimary), 0);
                continue;
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (owner != nullptr && IsWindow(owner)) {
        EnableWindow(owner, TRUE);
        SetActiveWindow(owner);
    }
    return g_state.result;
}

LRESULT CALLBACK WindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message) {
    case WM_CREATE: {
        // Canvas 760x500: 60px header, 260px sidebar, 36px gutter on the right.
        // Every field starts at kFieldX and ends at kFieldRight; the label
        // column is right aligned against kColumnRight, so labels touch fields.
        g_configList = AddControl(window, L"LISTBOX", L"",
                                  WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT |
                                      LBS_OWNERDRAWFIXED | LBS_HASSTRINGS,
                                  16, 92, 228, 316, kConfigList);

        g_programPath = AddControl(window, L"EDIT", L"", ES_AUTOHSCROLL, 388, 88, 262, 16,
                                   kProgramPath);
        AddControl(window, L"BUTTON", L"浏览", BS_OWNERDRAW, kFieldRight - 88, 85, 88, 30,
                   kBrowseProgram);

        g_virtualDate = AddControl(window, L"SysDateTimePick32", L"", DTS_SHORTDATEFORMAT, 380, 130,
                                   180, 28, kVirtualDate);
        g_virtualTime = AddControl(window, L"SysDateTimePick32", L"", DTS_TIMEFORMAT, 576, 130, 112,
                                   28, kVirtualTime);

        g_arguments = AddControl(window, L"EDIT", L"", ES_AUTOHSCROLL, 388, 176, 362, 16,
                                 kArguments);
        g_workingDirectory = AddControl(window, L"EDIT", L"", ES_AUTOHSCROLL, 388, 220, 362, 16,
                                        kWorkingDirectory);

        // Three option rows, each checkbox followed by its own muted note.
        g_ticking = AddControl(window, L"BUTTON", L"时间继续走动", BS_OWNERDRAW | WS_TABSTOP, kFieldX, 258,
                               136, 24, kTicking);
        g_tickVirtual = AddControl(window, L"BUTTON", L"虚拟化计时器", BS_OWNERDRAW | WS_TABSTOP, kFieldX, 288,
                                   136, 24, kTickVirtual);
        g_runAsAdmin = AddControl(window, L"BUTTON", L"以管理员身份运行", BS_OWNERDRAW | WS_TABSTOP, kFieldX,
                                  318, 136, 24, kRunAsAdmin);

        g_assocSummary = AddControl(window, L"STATIC", L"未绑定文件类型",
                                    SS_LEFTNOWORDWRAP | SS_CENTERIMAGE, kFieldX, 358, 304, 30,
                                    0);
        AddControl(window, L"BUTTON", L"编辑", BS_OWNERDRAW, kFieldRight - 76, 359, 76, 30,
                   kSetHandler);

        constexpr int kButtonsY = 430;
        AddControl(window, L"BUTTON", L"保存", BS_OWNERDRAW, 20, kButtonsY, 92, 30, kSaveConfig);
        AddControl(window, L"BUTTON", L"新建", BS_OWNERDRAW, 120, kButtonsY, 76, 30, kNewConfig);
        AddControl(window, L"BUTTON", L"删除", BS_OWNERDRAW, 204, kButtonsY, 76, 30,
                   kDeleteConfig);
        AddControl(window, L"BUTTON", L"试运行", BS_OWNERDRAW, kFieldRight - 76, kButtonsY, 76, 30,
                   kTryRun);

        g_status = AddControl(window, L"STATIC", L"", SS_LEFT | SS_CENTERIMAGE, 20, 468, 596, 24,
                              kStatus);

        RECT needed{0, 0, kCanvasWidth, kCanvasHeight};
        AdjustWindowRectEx(&needed, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                           FALSE, WS_EX_ACCEPTFILES);
        SetWindowPos(window, nullptr, 0, 0, needed.right - needed.left, needed.bottom - needed.top,
                     SWP_NOMOVE | SWP_NOZORDER);

        DragAcceptFiles(window, TRUE);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_CTLCOLORLISTBOX: {
        // The list paints its own items; the empty area below them still needs
        // the sidebar colour, otherwise it shows up as a white block.
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetBkColor(dc, theme::Sidebar);
        static HBRUSH sidebar = CreateSolidBrush(theme::Sidebar);
        return reinterpret_cast<LRESULT>(sidebar);
    }
    case WM_CTLCOLORSTATIC: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, theme::Text);
        static HBRUSH panel = CreateSolidBrush(theme::Panel);
        return reinterpret_cast<LRESULT>(panel);
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, theme::Text);
        SetBkColor(dc, theme::Field);
        static HBRUSH field = CreateSolidBrush(theme::Field);
        return reinterpret_cast<LRESULT>(field);
    }

    case WM_MEASUREITEM: {
        auto* item = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
        if (item != nullptr && item->CtlID == kConfigList) {
            item->itemHeight = 44;
            return TRUE;
        }
        break;
    }

    case WM_DRAWITEM: {
        auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (item == nullptr) {
            break;
        }
        if (item->CtlID == kConfigList) {
            DrawConfigItem(item);
        } else if (item->CtlID == kTicking || item->CtlID == kTickVirtual ||
                   item->CtlID == kRunAsAdmin) {
            DrawCheckItem(item);
        } else {
            DrawButtonItem(item);
        }
        return TRUE;
    }

    case WM_PAINT: {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(window, &paint);
        RECT client{};
        GetClientRect(window, &client);

        FillSolid(dc, client, theme::Background);
        RECT header{0, 0, client.right, kHeaderHeight};
        FillSolid(dc, header, theme::Panel);
        RECT sidebar{0, kHeaderHeight, kSidebarWidth, kBodyBottom};
        FillSolid(dc, sidebar, theme::Sidebar);
        RECT panel{kSidebarWidth, kHeaderHeight, client.right, kBodyBottom};
        FillSolid(dc, panel, theme::Panel);
        RECT footer{0, kFooterTop, client.right, client.bottom};
        FillSolid(dc, footer, theme::Panel);

        RECT topHair{0, kHeaderHeight - 1, client.right, kHeaderHeight};
        FillSolid(dc, topHair, theme::Border);
        RECT bottomHair{0, kBodyBottom - 1, client.right, kBodyBottom};
        FillSolid(dc, bottomHair, theme::Border);
        RECT sideHair{kSidebarWidth - 1, kHeaderHeight, kSidebarWidth, kBodyBottom};
        FillSolid(dc, sideHair, theme::Border);

        // The window caption already carries the product name and version, so the
        // header states the page the user is looking at instead of repeating it.
        RECT title{24, 0, 220, kHeaderHeight};
        DrawTextIn(dc, L"配置台", title, theme::Text, true, DT_LEFT | DT_SINGLELINE | DT_VCENTER,
                   13);
        RECT hint{client.right - 400, 0, client.right - 24, kHeaderHeight};
        DrawTextIn(dc, L"保存后自动生成快捷方式与文件关联", hint, theme::Muted, false,
                   DT_RIGHT | DT_SINGLELINE | DT_VCENTER, 8);

        RECT sidebarTitle{20, 68, 232, 90};
        DrawTextIn(dc, L"已保存的配置", sidebarTitle, theme::Muted, false,
                   DT_LEFT | DT_SINGLELINE | DT_VCENTER, 8);

        // Row labels live in the paint pass, not in STATIC controls, so they can
        // be muted and right aligned without fighting WM_CTLCOLORSTATIC.
        DrawRowLabel(dc, L"程序", 84, 32, kColumnRight);
        DrawRowLabel(dc, L"虚拟时间", 128, 32, kColumnRight);
        DrawRowLabel(dc, L"启动参数", 172, 32, kColumnRight);
        DrawRowLabel(dc, L"工作目录", 216, 32, kColumnRight);
        DrawRowLabel(dc, L"运行选项", 258, 24, kColumnRight);
        DrawRowLabel(dc, L"文件类型", 358, 30, kColumnRight);

        // Notes sit immediately after their checkbox, in a lighter weight, so
        // each explanation reads as part of the control it describes.
        DrawNote(dc, L"· 启动后时钟按真实速度前进", 520, 258, kFieldRight);
        DrawNote(dc, L"· 计时器读数同步偏移", 520, 288, kFieldRight);
        DrawNote(dc, L"· 仅对桌面快捷方式生效", 520, 318, kFieldRight);
        DrawNote(dc, L"双击已绑定的类型，就会用这套虚拟时间打开。", 372, 390, 640);

        // A hairline between the run options and the file associations keeps the
        // two groups from reading as one long list.
        RECT divider{kColumnLeft, 350, kFieldRight, 351};
        FillSolid(dc, divider, RGB(236, 236, 240));

        struct FieldBox {
            RECT rect;
            HWND control;
        };
        const FieldBox boxes[] = {
            {{kFieldX, 84, kFieldRight - 100, 116}, g_programPath},
            {{372, 128, 568, 160}, g_virtualDate},
            {{568, 128, 696, 160}, g_virtualTime},
            {{kFieldX, 172, kFieldRight, 204}, g_arguments},
            {{kFieldX, 216, kFieldRight, 248}, g_workingDirectory},
        };
        for (const FieldBox& box : boxes) {
            if (box.control == nullptr) {
                continue;
            }
            const bool focused = GetFocus() == box.control;
            FillRound(dc, box.rect, 12, theme::Field,
                      focused ? theme::Accent : theme::FieldBorder, focused ? 2 : 1);
        }
        EndPaint(window, &paint);
        return 0;
    }

    case WM_COMMAND: {
        const int id = LOWORD(wParam);
        const int code = HIWORD(wParam);

        switch (id) {
        case kBrowseProgram:
            if (code == BN_CLICKED) {
                BrowseForProgram(window);
                if (!g_loading) {
                    SetDirty(window, true);
                }
            }
            return 0;
        case kSaveConfig:
            SaveCurrentProfile(window);
            return 0;
        case kNewConfig:
            NewBlankConfig(window);
            return 0;
        case kDeleteConfig:
            DeleteCurrentProfile(window);
            return 0;
        case kTryRun:
            StartFromWindow(window);
            return 0;
        case kSetHandler:
            SetFileHandlerFromWindow(window);
            return 0;
        case kRunAsAdmin:
            ToggleCheckedState(g_runAsAdmin);
            if (!g_loading) {
                SetDirty(window, true);
            }
            return 0;
        case kTicking:
            ToggleCheckedState(g_ticking);
            if (!g_loading) {
                SetDirty(window, true);
            }
            return 0;
        case kTickVirtual:
            ToggleCheckedState(g_tickVirtual);
            if (!g_loading) {
                SetDirty(window, true);
            }
            return 0;
        case kConfigList:
            if (code == LBN_SELCHANGE) {
                const int selection = static_cast<int>(SendMessageW(g_configList, LB_GETCURSEL, 0, 0));
                if (selection >= 0 && selection != g_selectedProfile) {
                    if (!ConfirmSaveIfDirty(window)) {
                        SendMessageW(g_configList, LB_SETCURSEL,
                                     static_cast<WPARAM>(g_selectedProfile), 0);
                        return 0;
                    }
                    ShowProfileInWindow(window, selection);
                }
            }
            return 0;
        default:
            break;
        }

        if (code == EN_CHANGE && !g_loading &&
            (id == kProgramPath || id == kArguments || id == kWorkingDirectory)) {
            SetDirty(window, true);
            return 0;
        }
        if (code == EN_SETFOCUS || code == EN_KILLFOCUS) {
            InvalidateRect(window, nullptr, TRUE);
            return 0;
        }
        break;
    }
    case WM_APP + 1: {
        // The association dialog changed what a configuration owns.
        RefreshConfigList(window);
        if (g_selectedProfile >= 0 && g_selectedProfile < static_cast<int>(g_profiles.size())) {
            SetWindowTextW(g_assocSummary, ExtensionsText(g_profiles[g_selectedProfile]).c_str());
        }
        return 0;
    }
    case WM_NOTIFY: {
        const NMHDR* header = reinterpret_cast<NMHDR*>(lParam);
        if (header != nullptr && header->code == DTN_DATETIMECHANGE && !g_loading) {
            SetDirty(window, true);
        }
        break;
    }
    case WM_DROPFILES: {
        HDROP drop = reinterpret_cast<HDROP>(wParam);
        const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        std::vector<std::wstring> paths;
        for (UINT index = 0; index < count; ++index) {
            wchar_t path[MAX_PATH]{};
            if (DragQueryFileW(drop, index, path, MAX_PATH) != 0) {
                paths.emplace_back(path);
            }
        }
        DragFinish(drop);

        LaunchConfig config = ConfigFromWindow();
        // A single dropped program fills the target field, the way dragging an
        // .exe onto the main window works in RunAsDate. Anything else is treated
        // as a file argument for the already selected program.
        if (paths.size() == 1 && config.target.empty() && LooksLikeProgram(paths[0])) {
            config.target = paths[0];
            ApplyConfigToWindow(config);
            SetDirty(window, true);
            SetStatus(L"已选中拖入的程序，设定日期后点保存。");
            return 0;
        }
        for (const std::wstring& path : paths) {
            if (!config.arguments.empty()) {
                config.arguments.push_back(L' ');
            }
            config.arguments += QuoteArgument(path);
        }
        ApplyConfigToWindow(config);
        if (!paths.empty() && !config.target.empty()) {
            std::wstring message;
            if (ValidateDate(config.date, config.time, message)) {
                std::wstring error;
                if (DispatchLaunch(config, error)) {
                    RememberSession(config);
                } else if (!error.empty()) {
                    ShowError(window, error);
                }
            }
        }
        return 0;
    }
    case WM_CLOSE:
        if (!ConfirmSaveIfDirty(window)) {
            return 0;
        }
        DestroyWindow(window);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

bool ConfigFromEnvironment(LaunchConfig& config)
{
    wchar_t target[MAX_PATH]{};
    wchar_t date[64]{};
    wchar_t time[64]{};
    wchar_t ticking[8]{};
    if (GetEnvironmentVariableW(L"CHRONOSHIFT_TARGET", target, MAX_PATH) == 0 ||
        GetEnvironmentVariableW(L"CHRONOSHIFT_DATE", date, _countof(date)) == 0 ||
        GetEnvironmentVariableW(L"CHRONOSHIFT_TIME", time, _countof(time)) == 0) {
        return false;
    }
    config.target = target;
    config.date = date;
    config.time = time;
    wchar_t buffer[2048]{};
    if (GetEnvironmentVariableW(L"CHRONOSHIFT_ARGS", buffer, _countof(buffer)) > 0) {
        config.arguments = buffer;
    }
    if (GetEnvironmentVariableW(L"CHRONOSHIFT_WORKDIR", buffer, _countof(buffer)) > 0) {
        config.workingDirectory = buffer;
    }
    config.ticking = GetEnvironmentVariableW(L"CHRONOSHIFT_TICKING", ticking, _countof(ticking)) == 0 ||
                     ticking[0] != L'0';
    wchar_t tickVirtual[8]{};
    config.tickVirtual = GetEnvironmentVariableW(L"CHRONOSHIFT_TICK", tickVirtual, _countof(tickVirtual)) != 0 &&
                         tickVirtual[0] == L'1';
    return true;
}

int RunHelperMode()
{
    LaunchConfig config;
    if (!ConfigFromEnvironment(config)) {
        ShowMessageBox(nullptr, L"辅助组件缺少启动参数。", L"ChronoShift", MB_OK | MB_ICONERROR);
        return 2;
    }
    std::wstring error;
    DWORD processId = 0;
    if (!LaunchHere(config, error, processId)) {
        ShowError(nullptr, error);
        return 1;
    }
    return 0;
}

// /shortcut <profile.ini> <shortcut.lnk>: create a shortcut non-interactively.
// Used by automated verification and by "send to" style integrations.
int RunShortcutMode(const std::wstring& profilePath, const std::wstring& shortcutPath)
{
    LaunchConfig config;
    if (!LoadProfile(profilePath, config)) {
        std::fwprintf(stderr, L"shortcut: cannot read profile %ls\n", profilePath.c_str());
        return 2;
    }
    const std::wstring stem = config.target.substr(config.target.find_last_of(L"\\/") + 1);
    const std::wstring description = L"以虚拟日期 " + config.date + L" " + config.time + L" 启动 " + stem;
    std::wstring error;
    if (!CreateShortcut(shortcutPath, profilePath, config.target, description, error)) {
        std::fwprintf(stderr, L"shortcut: %ls\n", error.c_str());
        return 1;
    }
    return 0;
}

// /associate <target.exe> <date> <time> <ext1,ext2,...>
// Same registration the dialog performs, but scriptable: useful for batch setup
// and for verifying the registry work without driving the GUI.

// ---------------------------------------------------------------------------
// Engine commands used by the UI
//
// The UI owns the configuration files; the engine owns everything that touches
// Windows: registry associations, per-type launcher copies and shortcuts.
// ---------------------------------------------------------------------------

// Registers (or unregisters) the file types listed in <profile>'s [Assoc]
// section. Idempotent, so the UI can call it after every save.
int RunSyncAssociations(const std::wstring& profilePath, bool remove)
{
    LaunchConfig config;
    if (!LoadProfile(profilePath, config)) {
        WriteRepairLog(L"sync-assoc: cannot read " + profilePath);
        return 2;
    }
    const std::vector<std::wstring> extensions = ReadProfileExtensions(profilePath);
    if (extensions.empty()) {
        return 0;
    }
    const std::wstring tag = ProgramTag(config.target);
    int done = 0;
    for (const std::wstring& extension : extensions) {
        const std::wstring progId = ProgIdFor(extension, config.target);
        if (remove) {
            UnregisterExtension(extension, progId);
            ++done;
            continue;
        }
        const std::wstring iconValue = PickIconValue(extension, config.target);
        std::wstring exe = PrepareHandlerCopy(extension, iconValue, tag);
        if (exe.empty()) {
            exe = LauncherPath();
        }
        const std::wstring command =
            L"\"" + exe + L"\" /profile \"" + profilePath + L"\" \"%1\"";
        bool iconChanged = false;
        if (RegisterExtension(extension, progId, exe, command, iconValue, iconChanged)) {
            ++done;
        }
    }
    RefreshShellIcons();
    WriteRepairLog(L"sync-assoc: " + std::to_wstring(done) + L"/" +
                   std::to_wstring(extensions.size()) + L" for " + profilePath);
    return done == static_cast<int>(extensions.size()) ? 0 : 1;
}

// Creates or refreshes the desktop shortcut this profile owns and stores its
// path back into the file.
int RunMakeShortcut(const std::wstring& profilePath)
{
    AppProfile profile;
    if (!LoadProfileFile(profilePath, profile)) {
        return 2;
    }
    std::wstring error;
    if (!EnsureShortcut(profile, error)) {
        WriteRepairLog(L"shortcut: " + error);
        return 1;
    }
    WriteRepairLog(L"shortcut: " + profile.config.shortcutPath);
    return 0;
}

int RunRemoveShortcut(const std::wstring& profilePath)
{
    AppProfile profile;
    if (!LoadProfileFile(profilePath, profile)) {
        return 2;
    }
    if (!profile.config.shortcutPath.empty()) {
        DeleteFileW(profile.config.shortcutPath.c_str());
    }
    LaunchConfig cleared = profile.config;
    cleared.shortcutPath.clear();
    SaveProfile(profilePath, cleared);
    return 0;
}

int RunAssociateMode(const std::wstring& target, const std::wstring& date,
                     const std::wstring& time, const std::wstring& extensionList, bool remove)
{
    std::vector<std::wstring> extensions = ParseExtensions(extensionList);
    if (extensions.empty()) {
        std::fwprintf(stderr, L"associate: no extensions given\n");
        return 2;
    }

    if (!remove) {
        if (target.empty()) {
            std::fwprintf(stderr, L"associate: missing target program\n");
            return 2;
        }
        std::wstring message;
        if (!ValidateDate(date, time, message)) {
            std::fwprintf(stderr, L"associate: %ls\n", message.c_str());
            return 2;
        }
    }

    wchar_t self[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, self, MAX_PATH) == 0) {
        std::fwprintf(stderr, L"associate: cannot resolve own path\n");
        return 2;
    }
    const std::wstring launcher(self);

    std::wstring profilePath;
    if (!remove) {
        LaunchConfig config;
        config.target = target;
        config.date = date;
        config.time = time;
        config.ticking = true;

        const std::wstring stem = target.substr(target.find_last_of(L"\\/") + 1);
        profilePath = ProfilePathFor(stem);
        if (profilePath.empty() || !SaveProfile(profilePath, config)) {
            std::fwprintf(stderr, L"associate: cannot save profile\n");
            return 2;
        }
    }

    const std::wstring tag = ProgramTag(target);
    int done = 0;
    bool iconsChanged = false;
    for (const std::wstring& extension : extensions) {
        const std::wstring progId = ProgIdFor(extension, target);
        if (remove) {
            std::vector<std::wstring> owned{progId};
            for (const Registration& entry : ListRegistrations()) {
                if (_wcsicmp(entry.extension.c_str(), extension.c_str()) == 0) {
                    owned.push_back(entry.progId);
                }
            }
            for (const std::wstring& id : owned) {
                UnregisterExtension(extension, id);
            }
            std::wprintf(L"%ls: removed\n", extension.c_str());
            ++done;
        } else {
            for (const Registration& entry : ListRegistrations()) {
                if (_wcsicmp(entry.extension.c_str(), extension.c_str()) == 0 &&
                    _wcsicmp(entry.progId.c_str(), progId.c_str()) != 0) {
                    UnregisterExtension(entry.extension, entry.progId);
                }
            }
            const std::wstring iconValue = PickIconValue(extension, target);
            std::wstring exe = PrepareHandlerCopy(extension, iconValue, tag);
            if (exe.empty()) {
                exe = launcher;
            }
            const std::wstring perTypeCommand =
                L"\"" + exe + L"\" /profile \"" + profilePath + L"\" \"%1\"";
            bool iconChanged = false;
            if (RegisterExtension(extension, progId, exe, perTypeCommand, iconValue, iconChanged)) {
                std::wprintf(L"%ls: registered -> %ls\n", extension.c_str(), perTypeCommand.c_str());
                iconsChanged = iconsChanged || iconChanged;
                ++done;
            } else {
                std::wprintf(L"%ls: FAILED\n", extension.c_str());
            }
        }
    }
    std::wprintf(L"done %d/%zu (iconsChanged=%d)\n", done, extensions.size(), iconsChanged ? 1 : 0);
    RefreshShellIcons();
    return done == static_cast<int>(extensions.size()) ? 0 : 1;
}

int RunProfileMode(const std::wstring& profilePath, const std::vector<std::wstring>& dropped)
{    LaunchConfig config;
    if (!LoadProfile(profilePath, config)) {
        ShowMessageBox(nullptr, L"无法读取快捷方式指向的配置。", L"ChronoShift", MB_OK | MB_ICONERROR);
        return 2;
    }
    for (const std::wstring& path : dropped) {
        if (!config.arguments.empty()) {
            config.arguments.push_back(L' ');
        }
        config.arguments += QuoteArgument(path);
    }
    std::wstring message;
    if (!ValidateDate(config.date, config.time, message)) {
        ShowMessageBox(nullptr, message.c_str(), L"ChronoShift", MB_OK | MB_ICONERROR);
        return 3;
    }
    std::wstring error;
    if (!DispatchLaunch(config, error)) {
        if (!error.empty()) {
            ShowError(nullptr, error);
        }
        return 1;
    }
    // Deliberately not remembered: opening a file through an association or a
    // shortcut must not overwrite the settings the user last chose in the GUI.

    // Dropped files get their thumbnail rebuilt, which redraws the small type
    // badge in the corner with the icon this association now uses.
    for (const std::wstring& path : dropped) {
        SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATH | SHCNF_FLUSH, path.c_str(), nullptr);
    }
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand)
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    // This is a GUI-subsystem binary; attach to the launching console so the
    // /associate and /unassociate reporting is visible.
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* stream = nullptr;
        freopen_s(&stream, "CONOUT$", "w", stdout);
    }

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> arguments;
    if (argv != nullptr) {
        for (int index = 1; index < argc; ++index) {
            arguments.emplace_back(argv[index]);
        }
        LocalFree(argv);
    }

    if (!arguments.empty() && arguments[0] == L"/run-from-env") {
        const int result = RunHelperMode();
        CoUninitialize();
        return result;
    }
    if (arguments.size() >= 2 && arguments[0] == L"/sync-assoc") {
        const int result = RunSyncAssociations(arguments[1], false);
        CoUninitialize();
        return result;
    }
    if (arguments.size() >= 2 && arguments[0] == L"/remove-assoc") {
        const int result = RunSyncAssociations(arguments[1], true);
        CoUninitialize();
        return result;
    }
    if (arguments.size() >= 2 && arguments[0] == L"/make-shortcut") {
        const int result = RunMakeShortcut(arguments[1]);
        CoUninitialize();
        return result;
    }
    if (arguments.size() >= 2 && arguments[0] == L"/remove-shortcut") {
        const int result = RunRemoveShortcut(arguments[1]);
        CoUninitialize();
        return result;
    }
    if (arguments.size() >= 2 && arguments[0] == L"/profile") {
        const std::vector<std::wstring> dropped(arguments.begin() + 2, arguments.end());
        const int result = RunProfileMode(arguments[1], dropped);
        CoUninitialize();
        return result;
    }
    if (arguments.size() >= 3 && arguments[0] == L"/shortcut") {
        const int result = RunShortcutMode(arguments[1], arguments[2]);
        CoUninitialize();
        return result;
    }
    if (arguments.size() >= 5 && arguments[0] == L"/associate") {
        const int result = RunAssociateMode(arguments[1], arguments[2], arguments[3], arguments[4], false);
        CoUninitialize();
        return result;
    }
    if (!arguments.empty() && arguments[0] == L"/list-regs") {
        // Diagnostics: what the association dialog is going to show.
        for (const Registration& entry : ListRegistrations()) {
            WriteRepairLog(entry.progId + L" | ext=" + entry.extension + L" | target=" +
                           entry.target + L" | filter=" + arguments[1] +
                           L" | keep=" +
                           (arguments.size() > 1 && !arguments[1].empty() &&
                                    !SameProgram(entry.target, arguments[1])
                                ? L"0"
                                : L"1"));
        }
        WriteRepairLog(L"list-regs: done");
        CoUninitialize();
        return 0;
    }
    if (arguments.size() >= 3 && arguments[0] == L"/icon-source") {
        // Lets the user pin the picture for one type, e.g. when the program is
        // right but it has no dedicated icon for that format:
        //   ChronoShift.exe /icon-source .stl "D://...//Rhino.exe",0
        //   ChronoShift.exe /icon-source .stl -        (back to automatic)
        const std::wstring extension = arguments[1];
        const bool cleared = arguments[2] == L"-";
        if (cleared) {
            DeleteIconOverride(extension);
        } else {
            WriteIconOverride(extension, arguments[2]);
        }
        RepairRegisteredIcons();
        WriteRepairLog(std::wstring(L"icon-source: ") + extension +
                       (cleared ? L" -> automatic" : L" -> " + arguments[2]));
        CoUninitialize();
        return 0;
    }
    if (!arguments.empty() && arguments[0] == L"/fix-icons-worker") {
        CoUninitialize();
        return RunIconRepairWorker();
    }
    if (arguments.size() >= 2 && arguments[0] == L"/fix-icons" && arguments[1] != L"-") {
        // Optional folder argument: refresh those files' thumbnails instead of
        // touching the shell's caches.
        RepairRegisteredIcons();
        const int count = RefreshFolderThumbnails(arguments[1], 0);
        WriteRepairLog(L"refresh folder: " + arguments[1] + L" -> " + std::to_wstring(count) + L" files");
        return 0;
    }
    if (!arguments.empty() && arguments[0] == L"/fix-icons") {
        // Rebuilds Explorer's icon cache; used by the dialog button and by hand
        // when an old icon (usually the badge on a thumbnail) is still painted.
        RepairRegisteredIcons();
        const bool started = StartIconRepairWorker();
        CoUninitialize();
        return started ? 0 : 1;
    }
    if (arguments.size() >= 2 && arguments[0] == L"/unassociate") {
        const int result = RunAssociateMode(L"", L"", L"", arguments[1], true);
        CoUninitialize();
        return result;
    }

    // Test hook: lets an automated run fill the program field without relying on
    // keyboard focus, which a background process cannot obtain.
    std::wstring fillTarget;
    if (arguments.size() >= 2 && arguments[0] == L"/fill") {
        fillTarget = arguments[1];
    }

    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES | ICC_DATE_CLASSES};
    InitCommonControlsEx(&controls);

    // Extensions registered by an older build point at the launcher, which used
    // to have no icon; give them the original program's icon instead.
    RepairRegisteredIcons();

    const wchar_t className[] = L"ChronoShiftMainWindow";
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.hInstance = instance;
    windowClass.lpfnWndProc = WindowProcedure;
    windowClass.lpszClassName = className;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(kAppIcon), IMAGE_ICON,
                                                      GetSystemMetrics(SM_CXICON),
                                                      GetSystemMetrics(SM_CYICON), LR_SHARED));
    windowClass.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(kAppIcon), IMAGE_ICON,
                                                        GetSystemMetrics(SM_CXSMICON),
                                                        GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    if (!RegisterClassExW(&windowClass)) {
        ShowMessageBox(nullptr, L"无法注册主窗口。", L"ChronoShift", MB_OK | MB_ICONERROR);
        return 1;
    }

    // One-off: older builds stored a single file per program, which cannot hold
    // two configurations of the same program.
    MigrateLegacyProfiles();

    HWND window = CreateWindowExW(WS_EX_ACCEPTFILES, className, kWindowTitle,
                                  WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                                  CW_USEDEFAULT, CW_USEDEFAULT, 664, 442, nullptr, nullptr, instance, nullptr);
    if (window == nullptr) {
        ShowMessageBox(nullptr, L"无法创建主窗口。", L"ChronoShift", MB_OK | MB_ICONERROR);
        return 1;
    }
    ShowWindow(window, showCommand);
    UpdateWindow(window);

    HWND datePicker = GetDlgItem(window, kVirtualDate);
    HWND timePicker = GetDlgItem(window, kVirtualTime);
    SendMessageW(datePicker, DTM_SETFORMATW, 0, reinterpret_cast<LPARAM>(L"yyyy-MM-dd"));
    SendMessageW(timePicker, DTM_SETFORMATW, 0, reinterpret_cast<LPARAM>(L"HH:mm:ss"));

    // Open on the state the user left behind; fall back to 2021-10-01 00:00:00.
    LaunchConfig restored;
    const bool restoredOk = RestoreSession(restored);
    if (restoredOk) {
        ApplyConfigToWindow(restored);
    } else {
        SetPickerFromStrings(datePicker, L"2021-10-01", L"");
        SetPickerFromStrings(timePicker, L"2021-10-01", L"00:00:00");
    }
    InvalidateRect(datePicker, nullptr, TRUE);
    InvalidateRect(timePicker, nullptr, TRUE);
    // Configurations are the source of truth now; last-session is only what an
    // unsaved draft looks like on the very first run.
    RefreshConfigList(window);
    if (!g_profiles.empty()) {
        ShowProfileInWindow(window, 0);
    } else {
        SetDirty(window, false);
        SetWindowTextW(g_assocSummary, L"未绑定文件类型");
        SetStatus(restoredOk
                      ? L"这还是一份未保存的草稿：点保存会生成配置、桌面快捷方式与文件关联。"
                      : L"选择程序、设定虚拟时间，点保存生成桌面快捷方式与文件关联。");
    }

    if (!fillTarget.empty()) {
        SetWindowTextW(GetDlgItem(window, kProgramPath), fillTarget.c_str());
    }

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    CoUninitialize();
    return static_cast<int>(message.wParam);
}
