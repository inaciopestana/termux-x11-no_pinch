/* the two windows of PowerPoint's slide show: the slide (popup) and the presenter view (maximized popup without a caption) */
#include <windows.h>
#include <stdio.h>
static RECT r[2]; static int n;
static BOOL CALLBACK mon(HMONITOR m, HDC d, LPRECT q, LPARAM p) { if (n < 2) r[n++] = *q; return TRUE; }
static LRESULT CALLBACK wp(HWND w, UINT m, WPARAM a, LPARAM b) { if (m == WM_ERASEBKGND) { RECT c; HBRUSH h = CreateSolidBrush((COLORREF)GetWindowLongPtrA(w, GWLP_USERDATA)); GetClientRect(w, &c); FillRect((HDC)a, &c, h); DeleteObject(h); return 1; } return DefWindowProcA(w, m, a, b); }
static void pump(int ms) { MSG m; DWORD t = GetTickCount(); while (GetTickCount() - t < ms) { while (PeekMessageA(&m, 0, 0, 0, PM_REMOVE)) DispatchMessageA(&m); Sleep(10); } }
static void say(const char *t, HWND w) { RECT q; GetWindowRect(w, &q); printf("%s: %ld,%ld %ldx%ld style %lx\n", t, q.left, q.top, q.right - q.left, q.bottom - q.top, GetWindowLongA(w, GWL_STYLE)); fflush(stdout); }
int main(int c, char **v)
{
    int slide = c > 1 ? atoi(v[1]) : 1, pres = !slide; WNDCLASSA k = { 0, wp, 0, 0, 0, 0, 0, 0, 0, "screenClass" }; HWND a, b, f; SetProcessDPIAware(); RegisterClassA(&k); EnumDisplayMonitors(0, 0, mon, 0);
    f = CreateWindowA("screenClass", "main", WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_MAXIMIZE, 0, 0, 900, 600, 0, 0, 0, 0); SetWindowLongPtrA(f, GWLP_USERDATA, RGB(200,200,200)); pump(1500);
    a = CreateWindowA("screenClass", "slide", WS_POPUP | WS_CLIPSIBLINGS | WS_CLIPCHILDREN, r[slide].left, r[slide].top, r[slide].right - r[slide].left, r[slide].bottom - r[slide].top, 0, 0, 0, 0); SetWindowLongPtrA(a, GWLP_USERDATA, RGB(200,0,60)); ShowWindow(a, SW_SHOW); pump(300);
    b = CreateWindowA("screenClass", "presenter", WS_POPUP | WS_MAXIMIZEBOX | WS_MINIMIZEBOX | WS_CLIPSIBLINGS | WS_CLIPCHILDREN, r[pres].left, r[pres].top, r[pres].right - r[pres].left, r[pres].bottom - r[pres].top, 0, 0, 0, 0); SetWindowLongPtrA(b, GWLP_USERDATA, RGB(60,0,160)); say("presenter before", b); ShowWindow(b, SW_SHOWMAXIMIZED); say("presenter shown", b); pump(3000);
    say("slide", a); say("presenter", b); pump(c > 2 ? atoi(v[2]) * 1000 : 3000); return 0;
}
