// SPDX-License-Identifier: GPL-3.0-or-later
/* files.exe PATH...: puts these files on Windows' clipboard, as Explorer's Copy does (tests/files.py) */
#include <windows.h>
#include <shlobj.h>
int wmain(int n, WCHAR **v)
{
	SIZE_T room = 1;
	for (int i = 1; i < n; i++) room += wcslen(v[i]) + 1;
	HGLOBAL g = GlobalAlloc(GHND, sizeof(DROPFILES) + room * 2);
	DROPFILES *d = GlobalLock(g);
	d->pFiles = sizeof *d; d->fWide = TRUE;
	WCHAR *w = (WCHAR *)(d + 1);
	for (int i = 1; i < n; i++) { wcscpy(w, v[i]); w += wcslen(w) + 1; }
	GlobalUnlock(g);
	for (int i = 0; i < 50 && !OpenClipboard(NULL); i++) Sleep(20);
	EmptyClipboard();
	int bad = !SetClipboardData(CF_HDROP, g);
	CloseClipboard();
	return bad;
}
