#include <windows.h>
#include <stdio.h>
static int n; static RECT last;
static BOOL CALLBACK mon(HMONITOR m, HDC d, LPRECT r, LPARAM p) { MONITORINFOEXA i = { { sizeof(i) } }; GetMonitorInfoA(m, (MONITORINFO *)&i); printf("  monitor %d %s %ld,%ld %ldx%ld%s\n", ++n, i.szDevice, r->left, r->top, r->right - r->left, r->bottom - r->top, i.dwFlags & 1 ? " primary" : ""); if (!(i.dwFlags & 1)) last = *r; return TRUE; }
static LRESULT CALLBACK wp(HWND w, UINT m, WPARAM a, LPARAM b) { if (m == WM_DISPLAYCHANGE) printf("  WM_DISPLAYCHANGE %dx%d\n", LOWORD(b), HIWORD(b)); return DefWindowProcA(w, m, a, b); }
static void list(const char *t) { n = 0; SetRectEmpty(&last); printf("%s: SM_CMONITORS %d, virtual %dx%d\n", t, GetSystemMetrics(SM_CMONITORS), GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN)); EnumDisplayMonitors(0, 0, mon, 0); fflush(stdout); }
int main(void)
{
    WNDCLASSA c = { 0, wp, 0, 0, 0, 0, 0, (HBRUSH)(COLOR_HIGHLIGHT + 1), 0, "show" }; HWND w, s; MSG m; DWORD t = GetTickCount(); int step = 0; RECT r; RegisterClassA(&c);
    w = CreateWindowA("show", "presenter", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 800, 600, 0, 0, 0, 0); list("start");
    while (GetTickCount() - t < 62000)
    {
        while (PeekMessageA(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(20);
        if (step == 0 && GetTickCount() - t > 25000) { step = 1; list("after plugging"); if (!IsRectEmpty(&last)) { s = CreateWindowExA(WS_EX_TOPMOST, "show", "slides", WS_POPUP | WS_VISIBLE, last.left, last.top, last.right - last.left, last.bottom - last.top, w, 0, 0, 0); GetWindowRect(s, &r); printf("  slides window %ld,%ld %ldx%ld\n", r.left, r.top, r.right - r.left, r.bottom - r.top); fflush(stdout); } }
        if (step == 1 && GetTickCount() - t > 55000) { step = 2; list("after unplugging"); }
    }
    return 0;
}
