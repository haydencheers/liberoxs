// SPDX-License-Identifier: GPL-3.0-or-later
/* Windows that come, move, overlap, are minimised and go by themselves, for `tools/liberoxs --app`
 * (LIBEROXS_WINDOWS=1): what the Mac shows is printed by lxview (LIBEROXS_VIEW_SCRIPT="SECONDS windows FOLDER"). */
#include <windows.h>
static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM a, LPARAM b)
{
	if (m == WM_PAINT) {
		PAINTSTRUCT p; RECT r; WCHAR t[40];
		HDC d = BeginPaint(w, &p);
		GetClientRect(w, &r); GetWindowTextW(w, t, 40);
		HBRUSH c = CreateSolidBrush((COLORREF)GetWindowLongPtrW(w, GWLP_USERDATA));
		FillRect(d, &r, c); DeleteObject(c);
		DrawTextW(d, t, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
		EndPaint(w, &p);
		return 0;
	}
	return DefWindowProcW(w, m, a, b);
}
static HWND make(const WCHAR *t, DWORD style, DWORD more, COLORREF c, int x, int y, int cx, int cy)
{
	HWND w = CreateWindowExW(more, L"lxwindows", t, style, x, y, cx, cy, NULL, NULL, NULL, NULL);
	SetWindowLongPtrW(w, GWLP_USERDATA, c);
	ShowWindow(w, more & WS_EX_NOACTIVATE ? SW_SHOWNOACTIVATE : SW_SHOW); UpdateWindow(w);
	return w;
}
static void run(DWORD ms)
{
	DWORD end = GetTickCount() + ms; MSG m;
	while ((LONG)(end - GetTickCount()) > 0) {
		MsgWaitForMultipleObjects(0, NULL, FALSE, 20, QS_ALLINPUT);
		while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
	}
}
int WINAPI WinMain(HINSTANCE i, HINSTANCE p, LPSTR a, int s)
{
	WNDCLASSW c = { .lpfnWndProc = proc, .lpszClassName = L"lxwindows", .hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW) };
	(void)i; (void)p; (void)s;
	RegisterClassW(&c);
	HWND one = make(L"One", WS_OVERLAPPEDWINDOW, 0, RGB(120, 190, 255), 200, 200, 700, 500);
	HWND two = make(L"Two", WS_OVERLAPPEDWINDOW, 0, RGB(255, 200, 120), 600, 450, 700, 500);
	if (*a) WinExec(a, SW_SHOW);	/* a second program beside this one */
	run(3000);	/* 1: Two over One */
	HWND tip = make(L"Tip", WS_POPUP | WS_BORDER, WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, RGB(255, 255, 160), 700, 550, 300, 120);
	SetWindowPos(one, NULL, 300, 150, 700, 500, SWP_NOZORDER | SWP_NOACTIVATE);
	run(3000);	/* 2: a tip over Two, One moved */
	DestroyWindow(tip);
	ShowWindow(two, SW_MINIMIZE);
	run(3000);	/* 3: Two minimised, One in front */
	ShowWindow(two, SW_RESTORE);
	SetForegroundWindow(two);
	run(3000);	/* 4: back */
	DestroyWindow(two);
	run(3000);	/* 5: One alone */
	return 0;
}
