// SPDX-License-Identifier: GPL-3.0-or-later
// where a program crashed: module+offset of the instruction and of what called it
#include <windows.h>
#include <stdio.h>
static void where(const char *what, void *at)
{
	HMODULE m = NULL; char name[MAX_PATH] = "?";
	GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (const char *)at, &m);
	if (m) GetModuleFileNameA(m, name, sizeof name);
	printf("%s %s+0x%llx\n", what, strrchr(name, '\\') ? strrchr(name, '\\') + 1 : name, (unsigned long long)((char *)at - (char *)m));
}
static LONG WINAPI crashed(EXCEPTION_POINTERS *e)
{
	EXCEPTION_RECORD *r = e->ExceptionRecord;
	if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION && r->ExceptionCode != EXCEPTION_ILLEGAL_INSTRUCTION) return EXCEPTION_CONTINUE_SEARCH;
	printf("CRASH %08lx, address %llx\n", r->ExceptionCode, r->NumberParameters > 1 ? (unsigned long long)r->ExceptionInformation[1] : 0);
	where(" at", r->ExceptionAddress);
#ifdef __aarch64__
	where(" lr", (void *)e->ContextRecord->Lr);
	CONTEXT c = *e->ContextRecord;	// the frames of what crashed, not only of this handler
	for (int n = 0; n < 40 && c.Pc; n++) {
		DWORD64 base; void *data; DWORD64 frame;
		where(" from", (void *)c.Pc);
		PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Pc, &base, NULL);
		if (!f) { if (c.Pc == c.Lr) break; c.Pc = c.Lr; continue; }
		RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Pc, f, &c, &data, &frame, NULL);
	}
#endif
	void *s[24]; int n = CaptureStackBackTrace(0, 24, s, NULL);
	for (int i = 0; i < n; i++) where(" by", s[i]);
	ExitProcess(3);
}
#define SAY_CRASHES() AddVectoredExceptionHandler(1, crashed)

// where each thread stands when nothing has happened for some seconds: set lively to something new now and then
#include <tlhelp32.h>
static volatile LONG lively;
static void stacks(void)
{
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); THREADENTRY32 t = { sizeof t };
	for (BOOL more = Thread32First(snap, &t); more; more = Thread32Next(snap, &t)) {
		if (t.th32OwnerProcessID != GetCurrentProcessId() || t.th32ThreadID == GetCurrentThreadId()) continue;
		HANDLE h = OpenThread(THREAD_ALL_ACCESS, FALSE, t.th32ThreadID); CONTEXT c = { .ContextFlags = CONTEXT_FULL };
		void *pc[32]; int n = 0;
		SuspendThread(h);
#ifdef __aarch64__
		if (GetThreadContext(h, &c)) while (n < 32 && c.Pc) {
			DWORD64 base; void *data; DWORD64 frame; pc[n++] = (void *)c.Pc;
			PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Pc, &base, NULL);
			if (!f) { if (c.Pc == c.Lr) break; c.Pc = c.Lr; continue; }
			RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Pc, f, &c, &data, &frame, NULL);
		}
#endif
		ResumeThread(h);
		printf("thread %lu\n", t.th32ThreadID);
		for (int i = 0; i < n; i++) where(" in", pc[i]);
	}
}
static DWORD WINAPI watchdog(void *a)
{
	for (LONG last = lively - 1; last != lively; Sleep(4000)) last = lively;
	puts("STUCK"); stacks(); ExitProcess(4);
}
#define WATCH() CreateThread(NULL, 0, watchdog, NULL, 0, NULL)
