// SPDX-License-Identifier: GPL-3.0-or-later
// A window whose cursor inverts what is under it (AND 1, XOR 1), as old programs' text cursors: a cross of 32 x 32.
#include <windows.h>
static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM a, LPARAM b)
{
	if (m == WM_DESTROY) PostQuitMessage(0);
	return DefWindowProcW(w, m, a, b);
}
int WINAPI wWinMain(HINSTANCE me, HINSTANCE before, LPWSTR line, int show)
{
	BYTE and[128], xor[128] = { 0 };
	(void)before; (void)line;
	memset(and, 0xFF, sizeof and);
	for (int i = 4; i < 28; i++) {
		xor[i * 4 + 2] |= 0x80;
		xor[16 * 4 + i / 8] |= 0x80 >> i % 8;
	}
	WNDCLASSW c = { .lpfnWndProc = proc, .hInstance = me, .lpszClassName = L"cursors", .hbrBackground = (HBRUSH)(COLOR_WINDOW + 1) };
	c.hCursor = CreateCursor(me, 16, 16, 32, 32, and, xor);
	RegisterClassW(&c);
	HWND w = CreateWindowW(L"cursors", L"Cursors", WS_OVERLAPPEDWINDOW, 100, 100, 1600, 1200, 0, 0, me, 0);
	ShowWindow(w, show);
	MSG m;
	while (GetMessageW(&m, 0, 0, 0) > 0) DispatchMessageW(&m);
	return 0;
}
