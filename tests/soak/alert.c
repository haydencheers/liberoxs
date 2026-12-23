/* SPDX-License-Identifier: GPL-3.0-or-later */
/* threads that wake each other by id, start and end, get APCs, and wait on files, all at once */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <process.h>
typedef LONG (NTAPI *A)(HANDLE); typedef LONG (NTAPI *W)(PVOID, PLARGE_INTEGER); static A al; static W wt;
static volatile LONG sent, stop, turn[16], trips, born, apcs, bad; static HANDLE th[16]; static DWORD id[16]; static SRWLOCK l; static CONDITION_VARIABLE cv; static LONG shared, sum;
static void CALLBACK apc(ULONG_PTR p) { InterlockedIncrement(&apcs); }
static unsigned __stdcall ping(void *a) { int i = (int)(INT_PTR)a, o = i ^ 1; while (!stop) { while (!turn[i] && !stop) wt((PVOID)&turn[i], 0); if (stop) break; turn[i] = 0; InterlockedIncrement(&trips); turn[o] = 1; al((HANDLE)(ULONG_PTR)id[o]); } turn[o] = 1; al((HANDLE)(ULONG_PTR)id[o]); return 0; }
static unsigned __stdcall lock(void *a) { while (!stop) { AcquireSRWLockExclusive(&l); shared++; ReleaseSRWLockExclusive(&l); InterlockedIncrement(&sum); if (!(sum & 63)) SleepEx(0, 1); } return 0; }
static unsigned __stdcall child(void *a) { AcquireSRWLockExclusive(&l); shared++; ReleaseSRWLockExclusive(&l); InterlockedIncrement(&sum); InterlockedIncrement(&born); return 7; }
static unsigned __stdcall mother(void *a) { while (!stop) { HANDLE h[4]; for (int i = 0; i < 4; i++) h[i] = (HANDLE)_beginthreadex(0, 0, child, 0, 0, 0); if (WaitForMultipleObjects(4, h, 1, 10000)) { printf("CHILD STUCK\n"); fflush(stdout); bad++; } for (int i = 0; i < 4; i++) { DWORD c = 0; GetExitCodeThread(h[i], &c); if (c != 7) bad++; CloseHandle(h[i]); } } return 0; }
static unsigned __stdcall files(void *a) { char n[64], b[4096] = {0}; sprintf(n, "%s\\al%d.tmp", getenv("SystemDrive"), (int)(INT_PTR)a); HANDLE f = CreateFileA(n, GENERIC_READ | GENERIC_WRITE, 0, 0, CREATE_ALWAYS, FILE_FLAG_OVERLAPPED | FILE_FLAG_DELETE_ON_CLOSE, 0); HANDLE e = CreateEvent(0, 1, 0, 0); for (int k = 0; !stop; k++) { OVERLAPPED o = {0}; DWORD g; o.Offset = (k & 63) * 4096; o.hEvent = e; if (!WriteFile(f, b, 4096, 0, &o) && GetLastError() != ERROR_IO_PENDING) bad++; GetOverlappedResult(f, &o, &g, 1); if (sent - apcs < 50) { sent++; QueueUserAPC(apc, th[2], 0); } } return 0; }
int main(int c, char **v) { int s = c > 1 ? atoi(v[1]) : 20; HMODULE n = GetModuleHandleA("ntdll"); al = (A)GetProcAddress(n, "NtAlertThreadByThreadId"); wt = (W)GetProcAddress(n, "NtWaitForAlertByThreadId"); InitializeSRWLock(&l);
  unsigned (__stdcall *f[])(void *) = { ping, ping, lock, lock, mother, mother, files, ping, ping, ping }; int no[] = {0,1,2,3,4,5,6,8,9}; /* 8,9 pair */ unsigned (__stdcall *g[])(void*) = {ping,ping,lock,lock,mother,mother,files,ping,ping};
  for (int i = 0; i < 9; i++) { unsigned t; th[no[i]] = (HANDLE)_beginthreadex(0, 0, g[i], (void *)(INT_PTR)no[i], CREATE_SUSPENDED, &t); id[no[i]] = t; }
  for (int i = 0; i < 9; i++) ResumeThread(th[no[i]]);
  turn[0] = turn[8] = 1; al((HANDLE)(ULONG_PTR)id[0]); al((HANDLE)(ULONG_PTR)id[8]);
  LONG last = 0; for (int i = 0; i < s; i++) { Sleep(1000); if (trips == last) { printf("PING STUCK at %ld\n", trips); fflush(stdout); bad++; Sleep(30000); } last = trips; }
  stop = 1; for (int i = 0; i < 9; i++) if (WaitForSingleObject(th[no[i]], 10000)) { printf("THREAD %d STUCK\n", no[i]); fflush(stdout); bad++; }
  if (shared != sum) bad++; printf("alert: %ld round trips, %ld threads, %ld locked, %ld APCs, wrong %ld\n", trips, born, sum, apcs, bad); return bad != 0; }
