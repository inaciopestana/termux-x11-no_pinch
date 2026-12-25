/* Does what a presentation program does: puts a full screen window at the second monitor once it appears. */
#include <windows.h>
#include <stdio.h>
static int n, changed; static RECT last;
static BOOL CALLBACK mon(HMONITOR m, HDC d, LPRECT r, LPARAM p)
{
    MONITORINFOEXA i = { { sizeof(i) } }; GetMonitorInfoA(m, (MONITORINFO *)&i);
    printf("  monitor %d %s %ld,%ld %ldx%ld%s\n", ++n, i.szDevice, r->left, r->top, r->right - r->left, r->bottom - r->top, i.dwFlags & 1 ? " primary" : "");
    if (!(i.dwFlags & 1)) last = *r;
    return TRUE;
}
static LRESULT CALLBACK wp(HWND w, UINT m, WPARAM a, LPARAM b)
{
    if (m == WM_DISPLAYCHANGE) { printf("  WM_DISPLAYCHANGE %dx%d\n", LOWORD(b), HIWORD(b)); fflush(stdout); }
    return DefWindowProcA(w, m, a, b);
}
static int list(const char *t)
{
    n = 0; SetRectEmpty(&last);
    printf("%s: SM_CMONITORS %d, virtual %dx%d\n", t, GetSystemMetrics(SM_CMONITORS), GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN));
    EnumDisplayMonitors(0, 0, mon, 0); fflush(stdout); return n;
}
int main(void)
{
    WNDCLASSA c = { 0, wp, 0, 0, 0, 0, 0, (HBRUSH)(COLOR_HIGHLIGHT + 1), 0, "show" }; HWND w, s = 0; MSG m; DWORD t = GetTickCount(); RECT r; int count;
    RegisterClassA(&c);
    w = CreateWindowA("show", "presenter", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 300, 800, 600, 0, 0, 0, 0); count = list("start");
    while (GetTickCount() - t < 170000)
    {
        while (PeekMessageA(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageA(&m);
        Sleep(20);
        /* Wine sends WM_DISPLAYCHANGE only to the desktop window if the host changed something, so ask for it */
        if (!changed && GetSystemMetrics(SM_CMONITORS) != count) changed = GetTickCount();
        if (!changed || GetTickCount() - changed < 1500) continue;
        changed = 0; int now = list(count == 1 ? "after plugging" : "after unplugging");
        if (now == 2 && !s)
        {
            s = CreateWindowExA(WS_EX_TOPMOST, "show", "slides", WS_POPUP | WS_VISIBLE, last.left, last.top, last.right - last.left, last.bottom - last.top, w, 0, 0, 0);
            GetWindowRect(s, &r); printf("  slides window %ld,%ld %ldx%ld\n", r.left, r.top, r.right - r.left, r.bottom - r.top); fflush(stdout);
        }
        if (now == 1 && count == 2) break;
        count = now;
    }
    return 0;
}
