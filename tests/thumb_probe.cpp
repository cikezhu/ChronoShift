// Asks the shell for the picture Explorer would draw for a file (thumbnail plus
// whatever badge the shell composites) and saves it, so the corner badge can be
// inspected without opening a folder window.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shobjidl.h>
#include <shellapi.h>

#include <cstdio>
#include <string>
#include <vector>

namespace {

bool SaveBitmap(HBITMAP bitmap, const std::wstring& path)
{
    BITMAP info{};
    if (GetObjectW(bitmap, sizeof(info), &info) == 0) {
        return false;
    }
    const int width = info.bmWidth;
    const int height = info.bmHeight;

    BITMAPINFO dib{};
    dib.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    dib.bmiHeader.biWidth = width;
    dib.bmiHeader.biHeight = -height;
    dib.bmiHeader.biPlanes = 1;
    dib.bmiHeader.biBitCount = 32;
    dib.bmiHeader.biCompression = BI_RGB;

    std::vector<unsigned char> pixels(static_cast<std::size_t>(width) * height * 4);
    HDC screen = GetDC(nullptr);
    const int lines = GetDIBits(screen, bitmap, 0, static_cast<UINT>(height), pixels.data(), &dib,
                                DIB_RGB_COLORS);
    ReleaseDC(nullptr, screen);
    if (lines != height) {
        return false;
    }
    // Drop the alpha channel into a plain 24bpp BMP.
    const int rowBytes = ((width * 3 + 3) / 4) * 4;
    std::vector<unsigned char> rgb(static_cast<std::size_t>(rowBytes) * height, 0);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const unsigned char* source = &pixels[(static_cast<std::size_t>(y) * width + x) * 4];
            unsigned char* target = &rgb[static_cast<std::size_t>(y) * rowBytes + x * 3];
            target[0] = source[0];
            target[1] = source[1];
            target[2] = source[2];
        }
    }

    BITMAPFILEHEADER header{};
    header.bfType = 0x4D42;
    header.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    header.bfSize = header.bfOffBits + static_cast<DWORD>(rgb.size());
    BITMAPINFOHEADER fileInfo = dib.bmiHeader;
    fileInfo.biBitCount = 24;
    FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"wb") != 0 || file == nullptr) {
        return false;
    }
    std::fwrite(&header, sizeof(header), 1, file);
    std::fwrite(&fileInfo, sizeof(fileInfo), 1, file);
    std::fwrite(rgb.data(), rgb.size(), 1, file);
    std::fclose(file);
    return true;
}

} // namespace

// MinGW does not always export this one, so spell it out.
static const GUID kImageFactoryIid = {0xbcc18b79, 0xba16, 0x442f,
                                      {0x80, 0xc4, 0x8a, 0x59, 0xc3, 0x0c, 0x46, 0x3b}};

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) {
        std::wprintf(L"usage: ChronoShiftThumbProbe <file> [out.bmp]\n");
        return 2;
    }
    const std::wstring file = argv[1];
    const std::wstring output = argc > 2 ? argv[2] : L"thumb.bmp";

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IShellItemImageFactory* factory = nullptr;
    HRESULT hr = SHCreateItemFromParsingName(file.c_str(), nullptr, kImageFactoryIid,
                                            reinterpret_cast<void**>(&factory));
    if (FAILED(hr) || factory == nullptr) {
        std::wprintf(L"no factory: 0x%08lx\n", static_cast<unsigned long>(hr));
        CoUninitialize();
        return 3;
    }

    HBITMAP bitmap = nullptr;
    hr = factory->GetImage(SIZE{512, 512}, SIIGBF_BIGGERSIZEOK | SIIGBF_THUMBNAILONLY, &bitmap);
    if (FAILED(hr) || bitmap == nullptr) {
        std::wprintf(L"GetImage(thumbnail only) failed 0x%08lx, retrying without the flag\n",
                     static_cast<unsigned long>(hr));
        hr = factory->GetImage(SIZE{512, 512}, SIIGBF_BIGGERSIZEOK, &bitmap);
    }
    factory->Release();
    if (FAILED(hr) || bitmap == nullptr) {
        std::wprintf(L"no image: 0x%08lx\n", static_cast<unsigned long>(hr));
        CoUninitialize();
        return 4;
    }

    BITMAP info{};
    GetObjectW(bitmap, sizeof(info), &info);
    const bool saved = SaveBitmap(bitmap, output);
    DeleteObject(bitmap);
    CoUninitialize();
    std::wprintf(L"image %dx%d saved=%d -> %ls\n", info.bmWidth, info.bmHeight, saved ? 1 : 0,
                 output.c_str());
    return saved ? 0 : 5;
}
