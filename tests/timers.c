// SPDX-License-Identifier: GPL-3.0-or-later
/* Window timers under liberoxs, where the window manager's master timer sleeps until one is due
 * (LiberNT patch 0051). timers.exe: prints each check, exit code = how many failed. */
#include <windows.h>
#include <stdio.h>
static int bad;
static DWORD at[400]; static int n;
static DWORD now(void) { LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f); return (DWORD)(c.QuadPart * 1000 / f.QuadPart); }
static void run(DWORD ms, UINT id)	/* messages for that long, noting when timer id comes */
{
	DWORD end = now() + ms; MSG m; n = 0;
	while ((LONG)(end - now()) > 0) {
		MsgWaitForMultipleObjects(0, NULL, FALSE, end - now(), QS_ALLINPUT);
		while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
			if (m.message == WM_TIMER && m.wParam == id && n < 400) at[n++] = now();
			DispatchMessageW(&m);
		}
	}
}
static void check(const char *what, int ok, int a, int b) { bad += !ok; printf("%-46s %s (%d, %d)\n", what, ok ? "ok" : "FAILED", a, b); fflush(stdout); }
int main(void)
{
	HWND w = CreateWindowW(L"STATIC", L"timers", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 50, 50, 300, 200, NULL, NULL, NULL, NULL);
	DWORD t; UINT rates[] = { 10, 50, 100, 500 };
	run(1500, 0);
	for (int i = 0; i < 4; i++) {
		char s[60]; UINT r = rates[i]; DWORD ms = r * 20 < 2000 ? 2000 : r * 8;
		t = now(); SetTimer(w, 7, r, NULL); run(ms, 7); KillTimer(w, 7);
		int want = ms / r, first = n ? (int)(at[0] - t) : -1;
		sprintf(s, "every %u ms: count, the first after", r);
		check(s, n >= (r == 10 ? want / 3 : want * 3 / 5) && n <= want + 2 && first >= (int)r - 20 && first <= (int)r + 60, n, first);
	}
	Sleep(1200);	/* the master timer sleeps long now */
	t = now(); SetTimer(w, 7, 30, NULL); run(400, 7); check("a short one after a long rest: first after", n && at[0] - t < 90, n ? at[0] - t : -1, n);
	SetTimer(w, 7, 5000, NULL); run(700, 7); t = now(); SetTimer(w, 7, 300, NULL); run(600, 7);
	check("5000 made 300 after 700 ms: first after", n && at[0] - t >= 280 && at[0] - t < 380, n ? at[0] - t : -1, n);
	SetTimer(w, 7, 400, NULL); SetTimer(w, 8, 60, NULL); run(1300, 7); check("400 ms next to one of 60 ms: count", n == 3 || n == 2, n, 0);
	KillTimer(w, 7); KillTimer(w, 8); run(500, 7); check("none after KillTimer", n == 0, n, 0);
	UINT_PTR id = SetTimer(NULL, 0, 200, NULL); run(1100, (UINT)id); check("without a window, 200 ms: count", n >= 3 && n <= 5, n, 0);
	printf("%d failed\n", bad); return bad;
}
