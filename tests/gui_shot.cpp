// Visual check helper: starts the launcher, captures the main window and the
// file-association window to BMP files, and prints the text of every control in
// the association window. Used to verify layout and the registry read-back
// without a human clicking around.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

namespace {

std::wstring DirectoryOf(const wchar_t* modulePath)
{
    std::wstring result(modulePath);
    const std::size_t slash = result.find_last_of(L"\\/");
    result.resize(slash == std::wstring::npos ? result.size() : slash);
    return result;
}

bool SaveAsBmp(HWND window, const std::wstring& path)
{
    RECT rect{};
    if (!GetWindowRect(window, &rect)) {
        return false;
    }
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) {
        return false;
    }

    HDC screen = GetDC(nullptr);
    HDC memory = CreateCompatibleDC(screen);
    HBITMAP bitmap = CreateCompatibleBitmap(screen, width, height);
    HGDIOBJ previous = SelectObject(memory, bitmap);
    const BOOL copied = BitBlt(memory, 0, 0, width, height, screen, rect.left, rect.top, SRCCOPY);

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;   // top-down
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 24;
    info.bmiHeader.biCompression = BI_RGB;

    const int rowBytes = ((width * 3 + 3) / 4) * 4;
    std::vector<unsigned char> pixels(static_cast<std::size_t>(rowBytes) * height);
    const int scanned = GetDIBits(memory, bitmap, 0, static_cast<UINT>(height), pixels.data(), &info,
                                  DIB_RGB_COLORS);

    SelectObject(memory, previous);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    if (!copied || scanned != height) {
        return false;
    }

    BITMAPFILEHEADER header{};
    header.bfType = 0x4D42;
    header.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    header.bfSize = header.bfOffBits + static_cast<DWORD>(pixels.size());

    FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"wb") != 0 || file == nullptr) {
        return false;
    }
    std::fwrite(&header, sizeof(header), 1, file);
    std::fwrite(&info.bmiHeader, sizeof(info.bmiHeader), 1, file);
    std::fwrite(pixels.data(), pixels.size(), 1, file);
    std::fclose(file);
    return true;
}

std::wstring TextOf(HWND control)
{
    const int length = GetWindowTextLengthW(control);
    if (length <= 0) {
        return {};
    }
    std::wstring text(static_cast<std::size_t>(length) + 1, L'\0');
    GetWindowTextW(control, text.data(), length + 1);
    text.resize(static_cast<std::size_t>(length));
    return text;
}

struct FindContext {
    HWND found;
    const std::wstring* needle;
};

BOOL CALLBACK FindChildProc(HWND child, LPARAM param)
{
    auto* context = reinterpret_cast<FindContext*>(param);
    if (TextOf(child).find(*context->needle) != std::wstring::npos) {
        context->found = child;
        return FALSE;
    }
    return TRUE;
}

HWND FindChildByText(HWND parent, const std::wstring& needle)
{
    FindContext context{nullptr, &needle};
    EnumChildWindows(parent, FindChildProc, reinterpret_cast<LPARAM>(&context));
    return context.found;
}

struct WindowSearch {
    const wchar_t* className;
    const wchar_t* titlePart;
    HWND found;
};

BOOL CALLBACK FindWindowProc(HWND window, LPARAM param)
{
    auto* context = reinterpret_cast<WindowSearch*>(param);
    wchar_t className[128]{};
    GetClassNameW(window, className, 128);
    if (_wcsicmp(className, context->className) != 0) {
        return TRUE;
    }
    wchar_t title[512]{};
    GetWindowTextW(window, title, 512);
    if (context->titlePart != nullptr && wcsstr(title, context->titlePart) == nullptr) {
        return TRUE;
    }
    context->found = window;
    return FALSE;
}

BOOL CALLBACK DumpChildProc(HWND child, LPARAM)
{
    const std::wstring text = TextOf(child);
    if (!text.empty()) {
        wchar_t className[64]{};
        GetClassNameW(child, className, 64);
        RECT rect{};
        GetWindowRect(child, &rect);
        std::wprintf(L"[%ls] y=%ld..%ld h=%ld %ls\n", className, rect.top, rect.bottom,
                     rect.bottom - rect.top, text.c_str());
    }
    return TRUE;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc > 2 && _wcsicmp(argv[1], L"folder") == 0) {
        // Opens a folder in Explorer and captures it, so we can see the icon
        // Explorer really draws for a file of the associated type.
        ShellExecuteW(nullptr, L"open", L"explorer.exe", argv[2], nullptr, SW_SHOWNORMAL);
        std::wstring path(argv[2]);
        const std::size_t cut = path.find_last_of(L"\\/");
        const std::wstring leaf = cut == std::wstring::npos ? path : path.substr(cut + 1);
        HWND folder = nullptr;
        WindowSearch search{L"CabinetWClass", leaf.c_str(), nullptr};
        for (int attempt = 0; attempt < 60 && folder == nullptr; ++attempt) {
            Sleep(200);
            EnumWindows(FindWindowProc, reinterpret_cast<LPARAM>(&search));
            folder = search.found;
        }
        if (folder == nullptr) {
            std::wprintf(L"folder: no Explorer window\n");
            return 3;
        }
        Sleep(1200);
        SetWindowPos(folder, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SwitchToThisWindow(folder, TRUE);
        SetForegroundWindow(folder);
        Sleep(1200);
        // Ctrl+Shift+2 switches Explorer to "Large icons" so the thumbnail and
        // its corner badge are visible.
        keybd_event(VK_CONTROL, 0, 0, 0);
        keybd_event(VK_SHIFT, 0, 0, 0);
        keybd_event('2', 0, 0, 0);
        keybd_event('2', 0, KEYEVENTF_KEYUP, 0);
        keybd_event(VK_SHIFT, 0, KEYEVENTF_KEYUP, 0);
        keybd_event(VK_CONTROL, 0, KEYEVENTF_KEYUP, 0);
        Sleep(500);
        keybd_event(VK_F5, 0, 0, 0);
        keybd_event(VK_F5, 0, KEYEVENTF_KEYUP, 0);
        Sleep(4000);
        const bool saved = SaveAsBmp(folder, L"folder.bmp");
        std::wprintf(L"folder -> %d\n", saved ? 1 : 0);
        PostMessageW(folder, WM_CLOSE, 0, 0);
        return saved ? 0 : 4;
    }

    if (argc > 1 && _wcsicmp(argv[1], L"desktop") == 0) {
        // Full desktop capture, used to check how Explorer actually draws icons.
        HDC screen = GetDC(nullptr);
        const int width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        const int height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        const int left = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int top = GetSystemMetrics(SM_YVIRTUALSCREEN);
        HDC memory = CreateCompatibleDC(screen);
        HBITMAP bitmap = CreateCompatibleBitmap(screen, width, height);
        HGDIOBJ previous = SelectObject(memory, bitmap);
        BitBlt(memory, 0, 0, width, height, screen, left, top, SRCCOPY);

        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = width;
        info.bmiHeader.biHeight = -height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 24;
        info.bmiHeader.biCompression = BI_RGB;
        const int rowBytes = ((width * 3 + 3) / 4) * 4;
        std::vector<unsigned char> pixels(static_cast<std::size_t>(rowBytes) * height);
        GetDIBits(memory, bitmap, 0, static_cast<UINT>(height), pixels.data(), &info, DIB_RGB_COLORS);
        SelectObject(memory, previous);
        DeleteObject(bitmap);
        DeleteDC(memory);
        ReleaseDC(nullptr, screen);

        BITMAPFILEHEADER header{};
        header.bfType = 0x4D42;
        header.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
        header.bfSize = header.bfOffBits + static_cast<DWORD>(pixels.size());
        FILE* file = nullptr;
        if (_wfopen_s(&file, L"desktop.bmp", L"wb") != 0 || file == nullptr) {
            return 3;
        }
        std::fwrite(&header, sizeof(header), 1, file);
        std::fwrite(&info.bmiHeader, sizeof(info.bmiHeader), 1, file);
        std::fwrite(pixels.data(), pixels.size(), 1, file);
        std::fclose(file);
        std::wprintf(L"desktop %dx%d -> desktop.bmp\n", width, height);
        return 0;
    }

    wchar_t self[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, self, MAX_PATH) == 0) {
        return 2;
    }
    const std::wstring directory = DirectoryOf(self);
    const std::wstring launcher = argc > 1 ? argv[1] : directory + L"\\ChronoShift.exe";
    const std::wstring outputDirectory = argc > 2 ? argv[2] : directory;

    std::wstring commandLine = L"\"" + launcher + L"\"";
    std::vector<wchar_t> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(launcher.c_str(), mutableCommand.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        directory.c_str(), &startup, &process)) {
        std::wprintf(L"gui shot: cannot start launcher (%lu)\n", GetLastError());
        return 2;
    }

    HWND main = nullptr;
    for (int attempt = 0; attempt < 100 && main == nullptr; ++attempt) {
        Sleep(100);
        main = FindWindowW(L"ChronoShiftMainWindow", nullptr);
    }
    if (main == nullptr) {
        std::wprintf(L"gui shot: main window never appeared\n");
        TerminateProcess(process.hProcess, 1);
        return 3;
    }
    Sleep(600);
    // The capture is a BitBlt of the screen, so the window has to be uncovered.
    ShowWindow(main, SW_RESTORE);
    SetWindowPos(main, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(main);
    BringWindowToTop(main);
    Sleep(700);

    RECT mainClient{};
    GetClientRect(main, &mainClient);
    RECT mainFrame{};
    GetWindowRect(main, &mainFrame);
    std::wprintf(L"main client=%ldx%ld window=%ldx%ld origin=(%ld,%ld)\n", mainClient.right,
                 mainClient.bottom, mainFrame.right - mainFrame.left,
                 mainFrame.bottom - mainFrame.top, mainFrame.left, mainFrame.top);
    EnumChildWindows(main, DumpChildProc, 0);
    const std::wstring mainShot = outputDirectory + L"\\shot-main.bmp";
    std::wprintf(L"main window %dx%d -> %ls\n", 0, 0, SaveAsBmp(main, mainShot) ? mainShot.c_str() : L"FAILED");

    HWND handlerButton = FindChildByText(main, L"文件关联");
    if (handlerButton == nullptr) {
        std::wprintf(L"gui shot: association button not found\n");
    } else {
        SendMessageW(handlerButton, BM_CLICK, 0, 0);
        HWND dialog = nullptr;
        for (int attempt = 0; attempt < 50 && dialog == nullptr; ++attempt) {
            Sleep(100);
            dialog = FindWindowW(L"ChronoShiftHandlerWindow", nullptr);
        }
        if (dialog == nullptr) {
            std::wprintf(L"gui shot: association window never appeared\n");
        } else {
            Sleep(400);
            SetWindowPos(dialog, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
            SetForegroundWindow(dialog);
            Sleep(700);
            RECT client{};
            GetClientRect(dialog, &client);
            RECT frame{};
            GetWindowRect(dialog, &frame);
            std::wprintf(L"assoc client=%ldx%ld window=%ldx%ld\n", client.right, client.bottom,
                         frame.right - frame.left, frame.bottom - frame.top);
            const std::wstring assocShot = outputDirectory + L"\\shot-assoc.bmp";
            std::wprintf(L"association window -> %ls\n",
                         SaveAsBmp(dialog, assocShot) ? assocShot.c_str() : L"FAILED");
            EnumChildWindows(dialog, DumpChildProc, 0);
            PostMessageW(dialog, WM_CLOSE, 0, 0);
        }
    }

    // Manage-shortcuts window: shows the saved profiles found on disk.
    HWND manageButton = FindChildByText(main, L"快捷方式");
    if (manageButton != nullptr) {
        SendMessageW(manageButton, BM_CLICK, 0, 0);
        HWND manage = nullptr;
        for (int attempt = 0; attempt < 50 && manage == nullptr; ++attempt) {
            Sleep(100);
            manage = FindWindowW(L"ChronoShiftManageWindow", nullptr);
        }
        if (manage != nullptr) {
            Sleep(400);
            SetWindowPos(manage, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
            SetForegroundWindow(manage);
            Sleep(600);
            const std::wstring manageShot = outputDirectory + L"\\shot-manage.bmp";
            std::wprintf(L"manage window -> %ls\n",
                         SaveAsBmp(manage, manageShot) ? manageShot.c_str() : L"FAILED");
            EnumChildWindows(manage, DumpChildProc, 0);
            PostMessageW(manage, WM_CLOSE, 0, 0);
        } else {
            std::wprintf(L"gui shot: manage window never appeared\n");
        }
    }

    SetWindowPos(main, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    PostMessageW(main, WM_CLOSE, 0, 0);
    WaitForSingleObject(process.hProcess, 5000);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return 0;
}
