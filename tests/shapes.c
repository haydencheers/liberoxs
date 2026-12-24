/* SPDX-License-Identifier: GPL-3.0-or-later
 * Four windows that are not plain rectangles, for `--app` (docs/architecture.md): half see-through, a colour key
 * (a hole in the middle), an alpha for each pixel (a fading disc), and a region (an ellipse).
 *   aarch64-w64-mingw32-clang -O2 -Wall -mwindows -municode -o build/apps/shapes.exe tests/shapes.c -lgdi32 */
#include <windows.h>

static LRESULT CALLBACK procedure(HWND w, UINT m, WPARAM a, LPARAM b)
{
	if (m == WM_PAINT) {
		PAINTSTRUCT p;
		RECT r, hole;
		HDC d = BeginPaint(w, &p);
		GetClientRect(w, &r);
		HBRUSH red = CreateSolidBrush(RGB(230, 60, 60)), key = CreateSolidBrush(RGB(255, 0, 255));
		FillRect(d, &r, red);
		SetRect(&hole, r.right / 4, r.bottom / 4, r.right * 3 / 4, r.bottom * 3 / 4);
		if (GetWindowLongPtrW(w, GWLP_USERDATA)) FillRect(d, &hole, key);
		DeleteObject(red);
		DeleteObject(key);
		EndPaint(w, &p);
		return 0;
	}
	if (m == WM_DESTROY) PostQuitMessage(0);
	return DefWindowProcW(w, m, a, b);
}

static HWND make(const WCHAR *title, int x, DWORD layered)
{
	return CreateWindowExW(layered, L"shapes", title, WS_POPUP, x, 100, 300, 300, NULL, NULL, NULL, NULL);
}

int WINAPI wWinMain(HINSTANCE i, HINSTANCE p, LPWSTR c, int s)
{
	WNDCLASSW k = { .lpfnWndProc = procedure, .hInstance = i, .lpszClassName = L"shapes", .hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW) };
	MSG m;
	RegisterClassW(&k);
	HWND half = make(L"Half", 100, WS_EX_LAYERED), key = make(L"Key", 450, WS_EX_LAYERED), disc = make(L"Disc", 800, WS_EX_LAYERED), region = make(L"Region", 1150, 0);
	SetLayeredWindowAttributes(half, 0, 128, LWA_ALPHA);
	SetWindowLongPtrW(key, GWLP_USERDATA, 1);
	SetLayeredWindowAttributes(key, RGB(255, 0, 255), 255, LWA_COLORKEY);
	SetWindowRgn(region, CreateEllipticRgn(0, 0, 300, 300), TRUE);

	BITMAPINFO b = { .bmiHeader = { sizeof(BITMAPINFOHEADER), 300, -300, 1, 32, BI_RGB } };
	DWORD *bits;
	HDC d = CreateCompatibleDC(NULL);
	SelectObject(d, CreateDIBSection(d, &b, DIB_RGB_COLORS, (void **)&bits, NULL, 0));
	for (int y = 0; y < 300; y++) for (int x = 0; x < 300; x++) {
		int away = (x - 150) * (x - 150) + (y - 150) * (y - 150), a = away >= 22500 ? 0 : 255 - away * 255 / 22500;
		bits[y * 300 + x] = (DWORD)a << 24 | (DWORD)a;	/* blue, multiplied in */
	}
	SIZE size = { 300, 300 };
	POINT from = { 0, 0 };
	BLENDFUNCTION blend = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
	UpdateLayeredWindow(disc, NULL, NULL, &size, d, &from, 0, &blend, ULW_ALPHA);
	HWND all[] = { half, key, disc, region };
	for (int n = 0; n < 4; n++) { ShowWindow(all[n], SW_SHOW); UpdateWindow(all[n]); }
	while (GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
	(void)p; (void)c; (void)s;
	return 0;
}
