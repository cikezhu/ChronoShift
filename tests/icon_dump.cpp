// Dumps one icon out of an executable as a BMP, for visual verification of the
// icons embedded into the per-type launcher copies. Verification helper only,
// not shipped.

#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

namespace {

std::wstring Text(int value)
{
    wchar_t buffer[32]{};
    _snwprintf_s(buffer, _countof(buffer), _TRUNCATE, L"%d", value);
    return buffer;
}

bool SaveIcon(HICON icon, const std::wstring& path, int size)
{
    if (icon == nullptr) {
        return false;
    }
    HDC screen = GetDC(nullptr);
    HDC memory = CreateCompatibleDC(screen);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = size;
    info.bmiHeader.biHeight = -size;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 24;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(memory, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ previous = SelectObject(memory, bitmap);
    RECT rect{0, 0, size, size};
    HBRUSH background = CreateSolidBrush(RGB(120, 120, 120));
    FillRect(memory, &rect, background);
    DeleteObject(background);
    DrawIconEx(memory, 0, 0, icon, size, size, 0, nullptr, DI_NORMAL);

    const int rowBytes = ((size * 3 + 3) / 4) * 4;
    std::vector<unsigned char> pixels(static_cast<std::size_t>(rowBytes) * size, 0);
    GetDIBits(memory, bitmap, 0, static_cast<UINT>(size), pixels.data(), &info, DIB_RGB_COLORS);
    SelectObject(memory, previous);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);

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

}  // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) {
        std::wprintf(L"usage: ChronoShiftIconDump <exe> [iconIndex] [size]\n");
        return 2;
    }
    const std::wstring exe = argv[1];
    const int index = argc > 2 ? _wtoi(argv[2]) : 0;
    const int size = argc > 3 ? _wtoi(argv[3]) : 96;

    HICON large = nullptr;
    HICON small = nullptr;
    const UINT count = ExtractIconExW(exe.c_str(), index, &large, &small, 1);
    if (count == 0 || (large == nullptr && small == nullptr)) {
        std::wprintf(L"%ls: no icon at %d\n", exe.c_str(), index);
        return 1;
    }

    const std::wstring stem = exe.substr(exe.find_last_of(L"\\/") + 1);
    const std::wstring out = stem + L"-" + Text(index) + L".bmp";
    const bool saved = SaveIcon(large != nullptr ? large : small, out, size);
    if (large != nullptr) {
        DestroyIcon(large);
    }
    if (small != nullptr) {
        DestroyIcon(small);
    }
    std::wprintf(L"%ls icon %d -> %ls %ls\n", stem.c_str(), index, out.c_str(),
                 saved ? L"ok" : L"FAILED");
    return saved ? 0 : 3;
}
