/* SPDX-License-Identifier: GPL-3.0-or-later */
/* lx.exe [contexts [blobs]]: \\.\LxGpu alone: contexts opened and closed, memory shared, looked at and given back */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "lxgpu.h"
static BOOL call(HANDLE h, DWORD code, void *in, DWORD n, void *out, DWORD m) { OVERLAPPED o = { 0 }; DWORD g; return DeviceIoControl(h, code, in, n, out, m, &g, &o); }
int main(int argc, char **argv)
{
	int contexts = argc > 1 ? atoi(argv[1]) : 10, blobs = argc > 2 ? atoi(argv[2]) : 100, bad = 0;
	setvbuf(stdout, NULL, _IONBF, 0);
	for (int c = 0; c < contexts; c++) {
		DWORD t = GetTickCount();
		HANDLE h = CreateFileA("\\\\.\\LxGpu", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
		struct lxgpu_init i;
		if (h == INVALID_HANDLE_VALUE) { printf("FAILED open %lu\n", GetLastError()); return 1; }
		if (!call(h, LXGPU_INIT, NULL, 0, &i, sizeof i)) { printf("FAILED init %lu\n", GetLastError()); return 1; }
		DWORD ready = GetTickCount() - t;
		for (int b = 0; b < blobs; b++) {
			union { struct lxgpu_create in; struct lxgpu_created out; } a = { .in = { 0, 65536 * (1 + b % 7), 1, 1 } };
			unsigned words = (unsigned)a.in.size / 4;
			if (!call(h, LXGPU_CREATE, &a, sizeof a.in, &a, sizeof a.out)) { printf("FAILED create %lu\n", GetLastError()); return 1; }
			unsigned *p = (unsigned *)(uintptr_t)a.out.address;
			for (unsigned w = 0; w < words; w += 512) { bad += p[w] != 0; p[w] = w + 1; }
			for (unsigned w = 0; w < words; w += 512) bad += p[w] != w + 1;
			if (b % 3) call(h, LXGPU_UNREF, &a.out.resource, 4, NULL, 0);
		}
		struct lxgpu_wait w = { ((const struct lxgpu_status *)(uintptr_t)i.status)->count, 0, 200000 };
		DWORD s = GetTickCount();
		call(h, LXGPU_WAIT, &w, sizeof w, NULL, 0);
		printf("context %d: ready after %lu ms, %d blobs in %lu ms, a wait of 20 ms took %lu, %d wrong\n", c, ready, blobs, s - t - ready, GetTickCount() - s, bad);
		CloseHandle(h);
	}
	printf("%s\n", bad ? "FAILED" : "ok");
	return bad != 0;
}
