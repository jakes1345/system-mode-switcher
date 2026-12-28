// Stand-in for a background app. How it reacts to being closed depends on what the file is called.
#include <windows.h>
#include <string>

static bool has(const wchar_t* w)
{
    wchar_t p[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return std::wstring(p).find(w) != std::wstring::npos;
}

static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == WM_CLOSE && has(L"tray-app")) { ShowWindow(w, SW_HIDE); return 0; }  // like Discord
    if (m == WM_CLOSE && has(L"save-app")) return 0;                             // "Save changes?" still up
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(w, m, wp, lp);
}

int WINAPI wWinMain(HINSTANCE i, HINSTANCE, LPWSTR, int)
{
    WNDCLASSW c{};
    c.lpfnWndProc = proc;
    c.hInstance = i;
    c.lpszClassName = L"CitadelDummy";
    RegisterClassW(&c);
    HWND w = CreateWindowW(L"CitadelDummy", L"dummy", WS_OVERLAPPEDWINDOW, 50, 50, 300, 200, nullptr, nullptr, i, nullptr);
    if (!has(L"hidden-app")) ShowWindow(w, SW_SHOW);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
    return 0;
}
