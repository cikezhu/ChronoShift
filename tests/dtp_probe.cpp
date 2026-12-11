// Isolation check: does SysDateTimePick32 work in this environment at all?
#include <windows.h>
#include <commctrl.h>
#include <cstdio>

int main()
{
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_DATE_CLASSES | ICC_STANDARD_CLASSES};
    const BOOL initOk = InitCommonControlsEx(&icc);
    std::printf("InitCommonControlsEx=%d err=%lu\n", initOk, GetLastError());

    HWND parent = CreateWindowExW(0, L"STATIC", L"host", WS_OVERLAPPEDWINDOW,
                                  0, 0, 400, 300, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    std::printf("parent=%p err=%lu\n", (void*)parent, GetLastError());

    HWND picker = CreateWindowExW(0, L"SysDateTimePick32", L"",
                                  WS_CHILD | WS_VISIBLE | WS_BORDER | DTS_SHORTDATEFORMAT,
                                  10, 10, 160, 28, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    std::printf("picker=%p err=%lu\n", (void*)picker, GetLastError());

    SendMessageW(picker, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), TRUE);

    SYSTEMTIME st{};
    st.wYear = 2021; st.wMonth = 10; st.wDay = 1;
    const LRESULT setResult = SendMessageW(picker, DTM_SETSYSTEMTIME, GDT_VALID,
                                           reinterpret_cast<LPARAM>(&st));
    std::printf("DTM_SETSYSTEMTIME=%lld\n", (long long)setResult);

    SYSTEMTIME read{};
    const LRESULT getResult = SendMessageW(picker, DTM_GETSYSTEMTIME, 0,
                                           reinterpret_cast<LPARAM>(&read));
    std::printf("DTM_GETSYSTEMTIME=%lld -> %u-%u-%u\n", (long long)getResult,
                read.wYear, read.wMonth, read.wDay);

    wchar_t text[128]{};
    GetWindowTextW(picker, text, 128);
    std::printf("text=%ls\n", text);
    return 0;
}
