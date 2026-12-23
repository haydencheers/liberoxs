/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pairs of threads wake each other by address while others make new code all the time (the emulator has to translate it, under its own locks) */
#include <windows.h>
#include <stdio.h>
#include <process.h>
static volatile LONG stop, turn[8], trips[4], made, bad;
static unsigned __stdcall ping(void *a) { int i = (int)(INT_PTR)a, o = i ^ 1; LONG z; while (!stop) { while (!turn[i] && !stop) { z = 0; WaitOnAddress(&turn[i], &z, 4, INFINITE); } turn[i] = 0; InterlockedIncrement(&trips[i / 2]); InterlockedExchange(&turn[o], 1); WakeByAddressSingle((void *)&turn[o]); } InterlockedExchange(&turn[o], 1); WakeByAddressSingle((void *)&turn[o]); return 0; }
static unsigned __stdcall code(void *a) { unsigned n = 0; while (!stop) { unsigned char *p = VirtualAlloc(0, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE); for (int k = 0; k < 4000; k++) { unsigned char *q = p + k * 16; q[0] = 0xb8; *(unsigned *)(q + 1) = n + k; q[5] = 0xc3; } FlushInstructionCache(GetCurrentProcess(), p, 65536); for (int k = 0; k < 4000; k++) if (((unsigned (*)(void))(p + k * 16))() != n + k) bad++; n += 4000; InterlockedAdd(&made, 4000); VirtualFree(p, 0, MEM_RELEASE); } return 0; }
int main(int c, char **v) { int s = c > 1 ? atoi(v[1]) : 25; HANDLE h[11]; for (int i = 0; i < 8; i++) h[i] = (HANDLE)_beginthreadex(0, 0, ping, (void *)(INT_PTR)i, 0, 0); for (int i = 8; i < 11; i++) h[i] = (HANDLE)_beginthreadex(0, 0, code, 0, 0, 0);
 for (int i = 0; i < 8; i += 2) { InterlockedExchange(&turn[i], 1); WakeByAddressSingle((void *)&turn[i]); }
 LONG last[4] = {0}; int still[4] = {0}; for (int i = 0; i < s; i++) { Sleep(1000); for (int k = 0; k < 4; k++) { still[k] = trips[k] == last[k] ? still[k] + 1 : 0; last[k] = trips[k]; if (still[k] == 4) { printf("jit: pair %d STUCK after %ld trips, second %d\n", k, trips[k], i - 3); fflush(stdout); bad++; } } }
 stop = 1; for (int i = 0; i < 8; i++) { InterlockedExchange(&turn[i], 1); WakeByAddressAll((void *)&turn[i]); } WaitForMultipleObjects(11, h, 1, 5000);
 printf("jit: trips %ld %ld %ld %ld, %ld pieces of code, wrong %ld\n", trips[0], trips[1], trips[2], trips[3], made, bad); fflush(stdout); ExitProcess(bad != 0); }
