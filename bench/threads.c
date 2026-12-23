// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: does work shared by threads get faster with more processors, and stay right?
//   threads.exe [threads] [ms per test] [test number]
// Each test: the same work by 1 thread, then by N at once; the rate of all together.
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static volatile LONG go, stop;
static LONG64 done[64];
static int which;
static CRITICAL_SECTION cs;
static LONG64 guarded;
static volatile LONG64 counted;
static long bad;
static char temp[MAX_PATH], sysdir[MAX_PATH];

static void wrong(int line)
{
	if (InterlockedIncrement(&bad) == 1) { printf("line %d: error %lu\n", line, GetLastError()); fflush(stdout); }
}

static void page(int line, int me, LONG64 round, void *at, LONG64 was, LONG64 now)
{
	if (InterlockedIncrement(&bad) > 12) return;
	printf("line %d t%d r%lld %p: t%d p%d r%lld now %llx cpu %lu\n", line, me + 1, round, at,
		(int)(was >> 56), (int)(was >> 40) & 0xFFFF, was & 0xFFFFFFFFFF, now, GetCurrentProcessorNumber());
	fflush(stdout);
}

static void work(int me, LONG64 *n)
{
	char path[MAX_PATH];
	unsigned x = 12345 + (unsigned)me;
	switch (which) {
	case 0: for (int i = 0; i < 100000; i++) x = x * 1103515245 + 12345; *(volatile unsigned *)&x = x; break;	/* only arithmetic */
	case 1: GetFileAttributesW(L"C:\\"); break;		/* a system call */
	case 2: {	/* memory: get it, touch it, check it, give it back */
		unsigned char *p = VirtualAlloc(NULL, 1 << 20, MEM_COMMIT, PAGE_READWRITE);
		if (!p) { wrong(__LINE__); break; }
		/* each page gets its thread, its number and the round: a wrong one says where it came from */
		for (int i = 0; i < 1 << 20; i += 4096) {
			LONG64 *q = (LONG64 *)(p + i), was = *q;
			if (was) page(__LINE__, me, *n, p + i, was, *q);
			*q = (LONG64)(me + 1) << 56 | (LONG64)(i >> 12) << 40 | (*n & 0xFFFFFFFFFF);
		}
		for (int i = 0; i < 1 << 20; i += 4096) {
			LONG64 *q = (LONG64 *)(p + i), was = *q;
			if (was != ((LONG64)(me + 1) << 56 | (LONG64)(i >> 12) << 40 | (*n & 0xFFFFFFFFFF))) page(__LINE__, me, *n, p + i, was, *q);
		}
		VirtualFree(p, 0, MEM_RELEASE);
		break; }
	case 3: EnterCriticalSection(&cs); guarded++; LeaveCriticalSection(&cs); InterlockedIncrement64(&counted); break;
	case 4: {	/* a file of its own, written, read back, deleted */
		static __thread char a[65536], b[65536];
		DWORD k;
		sprintf(path, "%s\\t%d.tmp", temp, me);
		memset(a, (int)(*n & 127) + me, sizeof a);
		HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, NULL);
		if (h == INVALID_HANDLE_VALUE) { wrong(__LINE__); break; }
		if (!WriteFile(h, a, sizeof a, &k, NULL) || k != sizeof a) wrong(__LINE__);
		SetFilePointer(h, 0, NULL, FILE_BEGIN);
		if (!ReadFile(h, b, sizeof b, &k, NULL) || k != sizeof b || memcmp(a, b, sizeof a)) wrong(__LINE__);
		CloseHandle(h);
		break; }
	case 5: {	/* another program, from start to end */
		STARTUPINFOA si = { .cb = sizeof si };
		PROCESS_INFORMATION pi;
		char cmd[MAX_PATH + 20];
		sprintf(cmd, "%s\\hostname.exe", sysdir);
		si.dwFlags = STARTF_USESTDHANDLES;
		if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, DETACHED_PROCESS, NULL, NULL, &si, &pi)) { wrong(__LINE__); break; }
		WaitForSingleObject(pi.hProcess, INFINITE);
		CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
		break; }
	}
	++*n;
}
static DWORD WINAPI worker(void *arg)
{
	int me = (int)(INT_PTR)arg;
	LONG64 n = 0;
	while (!go) Sleep(0);
	while (!stop) work(me, &n);
	done[me] = n;
	return 0;
}

int main(int argc, char **argv)
{
	int only = argc > 3 ? atoi(argv[3]) : -1;	/* one test only */
	int threads = argc > 1 ? atoi(argv[1]) : 2, ms = argc > 2 ? atoi(argv[2]) : 1500;
	static const char *const names[] = { "arithmetic", "system calls", "memory (MB)", "one lock", "files (64 KB)", "programs" };
	LARGE_INTEGER f, a, b;
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	GetSystemDirectoryA(sysdir, sizeof sysdir);
	strcpy(temp, sysdir);
	*strrchr(temp, '\\') = 0;
	strcat(temp, "\\Temp");
	CreateDirectoryA(temp, NULL);
	QueryPerformanceFrequency(&f);
	InitializeCriticalSection(&cs);
	printf("processors %lu, threads %d\n", (unsigned long)si.dwNumberOfProcessors, threads);
	for (which = 0; which < 6; which++) {
		double rate[2];
		if (only >= 0 && which != only) continue;
		for (int k = 0; k < 2; k++) {
			int nt = k ? threads : 1;
			HANDLE h[64];
			go = stop = 0; guarded = counted = 0;
			for (int i = 0; i < nt; i++) h[i] = CreateThread(NULL, 0, worker, (void *)(INT_PTR)i, 0, NULL);
			QueryPerformanceCounter(&a);
			go = 1;
			Sleep((DWORD)ms);
			stop = 1;
			WaitForMultipleObjects((DWORD)nt, h, TRUE, INFINITE);
			QueryPerformanceCounter(&b);
			LONG64 all = 0;
			for (int i = 0; i < nt; i++) { all += done[i]; CloseHandle(h[i]); }
			if (which == 3 && (guarded != all || counted != all)) bad++;
			rate[k] = (double)all * (double)f.QuadPart / (double)(b.QuadPart - a.QuadPart);
		}
		printf("%-14s one %10.0f/s   all %10.0f/s   x %.2f\n", names[which], rate[0], rate[1], rate[1] / rate[0]);
		fflush(stdout);
	}
	printf("wrong results: %ld\n", bad);
	return bad != 0;
}
