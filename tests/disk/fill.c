/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fill.exe write|check|delete DIR GIB [THREADS]: files of known contents, one of them GIB large and the others 200 MiB, and their speed.
 * Every 8 bytes say which file and where they are, so anything read from the wrong place shows. */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <process.h>
#define PART (1u << 20)
static const char *what, *dir;
static int gib;
static volatile LONG wrong, next_file;
static volatile LONG64 bytes;
static unsigned __stdcall work(void *a)
{
	unsigned long long *b = VirtualAlloc(NULL, PART, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	for (;;) {
		LONG f = InterlockedIncrement(&next_file) - 1;
		if (f > gib * 5) return 0;	/* 0: the large one; then as much again in small ones */
		unsigned long long size = f ? 200ull << 20 : (unsigned long long)gib << 30;
		char name[MAX_PATH];
		sprintf(name, "%s\\fill%ld.bin", dir, f);
		if (!strcmp(what, "delete")) { if (!DeleteFileA(name)) { InterlockedIncrement(&wrong); printf("delete %s: %lu\n", name, GetLastError()); } continue; }
		int w = !strcmp(what, "write");
		HANDLE h = CreateFileA(name, w ? GENERIC_WRITE : GENERIC_READ, FILE_SHARE_READ, NULL, w ? CREATE_ALWAYS : OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
		if (h == INVALID_HANDLE_VALUE) { InterlockedIncrement(&wrong); printf("open %s: %lu\n", name, GetLastError()); continue; }
		for (unsigned long long at = 0; at < size; at += PART) {
			DWORD n = 0, i;
			if (w) for (i = 0; i < PART / 8; i++) b[i] = ((unsigned long long)(f + 1) << 48 | (at + i * 8)) * 0x9E3779B97F4A7C15ull;
			if (!(w ? WriteFile(h, b, PART, &n, NULL) : ReadFile(h, b, PART, &n, NULL)) || n != PART) {
				InterlockedIncrement(&wrong); printf("%s %s at %llu: %lu bytes, error %lu\n", what, name, at, n, GetLastError()); break; }
			if (!w) for (i = 0; i < PART / 8; i++) if (b[i] != ((unsigned long long)(f + 1) << 48 | (at + i * 8)) * 0x9E3779B97F4A7C15ull) {
				InterlockedIncrement(&wrong); printf("WRONG %s at %llu\n", name, at + i * 8); break; }
			InterlockedExchangeAdd64(&bytes, PART);
		}
		if (w && !FlushFileBuffers(h)) { InterlockedIncrement(&wrong); printf("flush %s: %lu\n", name, GetLastError()); }
		CloseHandle(h);
	}
}
int main(int c, char **v)
{
	int n = c > 4 ? atoi(v[4]) : 1;
	HANDLE t[16];
	if (c < 4 || n > 16) return 2;
	what = v[1]; dir = v[2]; gib = atoi(v[3]);
	CreateDirectoryA(dir, NULL);
	DWORD t0 = GetTickCount();
	for (int i = 0; i < n; i++) t[i] = (HANDLE)_beginthreadex(NULL, 0, work, NULL, 0, NULL);
	WaitForMultipleObjects(n, t, TRUE, INFINITE);
	DWORD ms = GetTickCount() - t0;
	printf("FILL %s %lld MiB in %lu ms, %lld MiB/s, wrong %ld\n", what, bytes >> 20, ms, ms ? (bytes >> 20) * 1000 / ms : 0, wrong);
	return wrong != 0;
}
