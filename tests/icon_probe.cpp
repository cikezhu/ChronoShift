// Asks the shell which icon it resolves for a file extension, so we can tell a
// stale icon cache apart from a wrong registry entry.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>

#include <cstdio>
#include <string>


namespace {
void PrintIconHash(const wchar_t* label, HICON icon)
{
    if (icon == nullptr) {
        std::wprintf(L"%ls: <none>\n", label);
        return;
    }
    const int size = 16;
    HDC screen = GetDC(nullptr);
    HDC memory = CreateCompatibleDC(screen);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = size;
    info.bmiHeader.biHeight = -size;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(memory, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ previous = SelectObject(memory, bitmap);
    DrawIconEx(memory, 0, 0, icon, size, size, 0, nullptr, DI_NORMAL);
    unsigned long long hash = 1469598103934665603ull;
    const auto* bytes = static_cast<const unsigned char*>(bits);
    for (int index = 0; index < size * size * 4; ++index) {
        hash = (hash ^ bytes[index]) * 1099511628211ull;
    }
    SelectObject(memory, previous);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    std::wprintf(L"%ls: %016llx\n", label, hash);
}
void SaveIconToBmp(HICON icon, const wchar_t* path)
{
    if (icon == nullptr) {
        return;
    }
    const int size = 64;
    HDC screen = GetDC(nullptr);
    HDC memory = CreateCompatibleDC(screen);
    HBITMAP bitmap = CreateCompatibleBitmap(screen, size, size);
    HGDIOBJ previous = SelectObject(memory, bitmap);
    RECT rect{0, 0, size, size};
    HBRUSH background = CreateSolidBrush(RGB(96, 96, 96));
    FillRect(memory, &rect, background);
    DeleteObject(background);
    DrawIconEx(memory, 0, 0, icon, size, size, 0, nullptr, DI_NORMAL);

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = size;
    info.bmiHeader.biHeight = -size;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 24;
    info.bmiHeader.biCompression = BI_RGB;
    const int rowBytes = size * 3 + (4 - (size * 3) % 4) % 4;
    std::string pixels(static_cast<std::size_t>(rowBytes) * size, 0);
    GetDIBits(memory, bitmap, 0, size, pixels.data(), &info, DIB_RGB_COLORS);

    SelectObject(memory, previous);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);

    BITMAPFILEHEADER header{};
    header.bfType = 0x4D42;
    header.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    header.bfSize = header.bfOffBits + static_cast<DWORD>(pixels.size());
    FILE* file = nullptr;
    if (_wfopen_s(&file, path, L"wb") == 0 && file != nullptr) {
        std::fwrite(&header, sizeof(header), 1, file);
        std::fwrite(&info.bmiHeader, sizeof(info.bmiHeader), 1, file);
        std::fwrite(pixels.data(), pixels.size(), 1, file);
        std::fclose(file);
    }
}
}

int wmain(int argc, wchar_t** argv)
{
    const std::wstring argument = argc > 1 ? argv[1] : L".3dm";
    const bool realFile = GetFileAttributesW(argument.c_str()) != INVALID_FILE_ATTRIBUTES;
    const std::wstring probe = realFile ? argument : L"chronoshift-probe" + argument;
    const std::wstring extension = realFile ? argument.substr(argument.find_last_of(L'.'))
                                            : argument;

    SHFILEINFOW info{};
    const DWORD_PTR result = SHGetFileInfoW(probe.c_str(), FILE_ATTRIBUTE_NORMAL, &info, sizeof(info),
                                            SHGFI_ICONLOCATION |
                                                (realFile ? 0 : SHGFI_USEFILEATTRIBUTES));
    std::wprintf(L"exists=%d\n", GetFileAttributesW(L"D:////Program Files////Rhino 7////System////Rhino.exe") != INVALID_FILE_ATTRIBUTES);
    std::wprintf(L"SHGetFileInfo=0x%llx iconFile=[%ls] iconIndex=%d attributes=0x%lx\n",
                 static_cast<unsigned long long>(result), info.szDisplayName, info.iIcon,
                 info.dwAttributes);

    SHFILEINFOW drawn{};
    if (SHGetFileInfoW(probe.c_str(), FILE_ATTRIBUTE_NORMAL, &drawn, sizeof(drawn),
                       SHGFI_ICON | SHGFI_LARGEICON | (realFile ? 0 : SHGFI_USEFILEATTRIBUTES)) != 0) {
        SaveIconToBmp(drawn.hIcon, L"icon-probe.bmp");
        DestroyIcon(drawn.hIcon);
        std::wprintf(L"icon drawn to icon-probe.bmp\n");
    }

    // Reference icons straight out of the target executable.
    const wchar_t* rhino = L"D:////Program Files////Rhino 7////System////Rhino.exe";
    HICON large{};
    HICON small{};
    const UINT count = ExtractIconExW(rhino, -1, nullptr, nullptr, 0);
    std::wprintf(L"Rhino.exe icons=%u\n", count);
    if (ExtractIconExW(rhino, 0, &large, &small, 1) > 0) {
        SaveIconToBmp(large, L"icon-rhino-0.bmp");
        DestroyIcon(large);
        if (small) DestroyIcon(small);
    }
    if (count > 9 && ExtractIconExW(rhino, 9, &large, &small, 1) > 0) {
        SaveIconToBmp(large, L"icon-rhino-9.bmp");
        DestroyIcon(large);
        if (small) DestroyIcon(small);
    }

    SHFILEINFOW smallInfo{};
    if (SHGetFileInfoW(probe.c_str(), FILE_ATTRIBUTE_NORMAL, &smallInfo, sizeof(smallInfo),
                       SHGFI_ICON | SHGFI_SMALLICON | (realFile ? 0 : SHGFI_USEFILEATTRIBUTES)) != 0) {
        PrintIconHash(L"shell small .3dm", smallInfo.hIcon);
        DestroyIcon(smallInfo.hIcon);
    }
    {
        HICON icon16{};
        if (ExtractIconExW(rhino, 0, nullptr, &icon16, 1) > 0 && icon16 != nullptr) {
            PrintIconHash(L"rhino 0 small", icon16);
            DestroyIcon(icon16);
        }
        HICON self16{};
        wchar_t selfPath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
        std::wstring launcher(selfPath);
        const std::size_t cut = launcher.find_last_of(L"\\/");
        launcher = launcher.substr(0, cut) + L"\\ChronoShift.exe";
        if (ExtractIconExW(launcher.c_str(), 0, nullptr, &self16, 1) > 0 && self16 != nullptr) {
            PrintIconHash(L"chronoshift small", self16);
            DestroyIcon(self16);
        }
    }

    std::wstring progId(256, L'\0');
    DWORD length = static_cast<DWORD>(progId.size() * sizeof(wchar_t));
    if (SUCCEEDED(AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_FRIENDLYAPPNAME, extension.c_str(), nullptr,
                                    progId.data(), &length))) {
        progId.resize(length == 0 ? 0 : length - 1);
        std::wprintf(L"friendlyAppName=[%ls]\n", progId.c_str());
    } else {
        std::wprintf(L"friendlyAppName=<none>\n");
    }

    std::wstring command(2048, L'\0');
    length = static_cast<DWORD>(command.size() * sizeof(wchar_t));
    if (SUCCEEDED(AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_COMMAND, extension.c_str(), L"open",
                                    command.data(), &length))) {
        command.resize(length == 0 ? 0 : length - 1);
        std::wprintf(L"command=[%ls]\n", command.c_str());
    } else {
        std::wprintf(L"command=<none>\n");
    }
    return 0;
}
