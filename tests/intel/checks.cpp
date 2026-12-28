// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: what an Intel (x64 or x86) program needs, each checked on its own.
// tools/test-intel.sh builds and runs it; with a number, only that check.
#include <windows.h>
#include <stdio.h>
#include <string>
#include <vector>
#include <map>
#include <thread>
#include <mutex>
#include <atomic>
#include <stdexcept>
#include <algorithm>
#include <immintrin.h>
#include <math.h>
static int bad;
static void check(const char *n, bool ok) { printf("%-28s %s\n", n, ok ? "ok" : "FAILED"); fflush(stdout); if (!ok) bad++; }
static LONG CALLBACK veh(EXCEPTION_POINTERS *e)
{
    printf("  handler: code %lx at %p, address %p\n", e->ExceptionRecord->ExceptionCode, e->ExceptionRecord->ExceptionAddress, (void *)e->ExceptionRecord->ExceptionInformation[1]); fflush(stdout);
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    DWORD o; void *p = (void *)e->ExceptionRecord->ExceptionInformation[1];
    return VirtualProtect(p, 1, PAGE_READWRITE, &o) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}
__attribute__((target("avx2"))) static int avx2sum(const int *p)
{
    __m256i a = _mm256_add_epi32(_mm256_loadu_si256((const __m256i *)p), _mm256_set1_epi32(1));
    int r[8]; _mm256_storeu_si256((__m256i *)r, a); int s = 0; for (int v : r) s += v; return s;
}
static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l) { if (m == WM_APP) { PostQuitMessage(7); return 0; } return DefWindowProcA(h, m, w, l); }
static int only;
#define T(n) if (!only || only == n)
int main(int ac, char **av)
{
    if (ac > 1) only = atoi(av[1]);
    printf("%d-bit, loaded at %p\n", (int)sizeof(void *) * 8, (void *)GetModuleHandle(0));
    T(1) try { throw std::runtime_error("x"); } catch (const std::exception &e) { check("C++ exception", e.what()[0] == 'x'); }
    T(2) { std::map<std::string, int> m; for (int i = 0; i < 5000; i++) m[std::to_string(i)] = i; check("C++ containers", m["4321"] == 4321); }
    T(3) { std::atomic<int> n{0}; long k = 0; std::mutex mu; std::vector<std::thread> t;
      for (int i = 0; i < 8; i++) t.emplace_back([&] { for (int j = 0; j < 20000; j++) { n++; std::lock_guard<std::mutex> g(mu); k++; } });
      for (auto &x : t) x.join(); check("8 threads, locks", n == 160000 && k == 160000); }
    T(4) { static volatile int data, ready; int wrong = 0; /* x86 memory order */
      std::thread w([&] { for (int i = 1; i < 200000; i++) { data = i; ready = i; } });
      for (int last = 0; last < 199999;) { int r = ready, d = data; if (d < r) wrong++; last = r; } w.join(); check("memory order", wrong == 0); }
    T(5) { void *h = AddVectoredExceptionHandler(1, veh); volatile char *p = (volatile char *)VirtualAlloc(0, 4096, MEM_COMMIT, PAGE_NOACCESS); *p = 5; check("fault, fixed and resumed", *p == 5); RemoveVectoredExceptionHandler(h); }
    T(6) { unsigned char *p = (unsigned char *)VirtualAlloc(0, 4096, MEM_COMMIT, PAGE_EXECUTE_READWRITE); bool ok = true;
      for (int i = 1; i <= 50; i++) { unsigned char c[] = {0xb8, (unsigned char)i, 0, 0, 0, 0xc3}; memcpy(p, c, 6); FlushInstructionCache(GetCurrentProcess(), p, 6); ok &= ((int (*)())p)() == i; }
      check("code made and rewritten", ok); }
    T(7) { int v[8] = {1,2,3,4,5,6,7,8}; if (__builtin_cpu_supports("avx2")) check("AVX2", avx2sum(v) == 44); else printf("AVX2                         not offered\n"); }
    T(8) { volatile long double x = 2; check("x87 floating point", fabsl(sqrtl(x) * sqrtl(x) - 2) < 1e-15L); }
    T(9) { void *want = sizeof(void *) == 8 ? (void *)0x140000000ULL : (void *)0x10000000; void *p = VirtualAlloc(want, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); printf("memory at %p: %s (%lu)\n", want, p == want || GetModuleHandle(0) == want ? "yes" : "no", p ? 0 : GetLastError()); }
    T(10) { HMODULE u = LoadLibraryA("user32.dll"); WNDCLASSA c = {}; c.lpfnWndProc = wp; c.hInstance = GetModuleHandle(0); c.lpszClassName = "t"; RegisterClassA(&c);
      HWND h = CreateWindowA("t", "t", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 300, 200, 0, 0, c.hInstance, 0); PostMessageA(h, WM_APP, 0, 0); MSG m; while (GetMessageA(&m, 0, 0, 0) > 0) DispatchMessageA(&m); check("window and messages", u && h && m.wParam == 7); }
    T(11) { STARTUPINFOA s = {sizeof s}; PROCESS_INFORMATION p; char cmd[] = "cmd /c exit 9"; DWORD c = 0; if (CreateProcessA(0, cmd, 0, 0, 0, 0, 0, 0, &s, &p)) { WaitForSingleObject(p.hProcess, 15000); GetExitCodeProcess(p.hProcess, &c); } check("starts another program", c == 9); }
    T(12) { HANDLE h = HeapCreate(HEAP_CREATE_ENABLE_EXECUTE, 0, 0); bool ok = h != 0; /* .NET keeps its small pieces of code in one */
      for (int i = 1; ok && i <= 2000; i++) { unsigned char *p = (unsigned char *)HeapAlloc(h, 0, 64 + i % 700), c[] = {0xb8, (unsigned char)i, (unsigned char)(i >> 8), 0, 0, 0xc3}; if (!p) { ok = false; break; }
        memcpy(p, c, 6); FlushInstructionCache(GetCurrentProcess(), p, 6); ok &= ((int (*)())p)() == i; if (i % 3 == 0) HeapFree(h, 0, p); }
      check("code in a heap", ok && HeapDestroy(h)); }
    printf("%d failed\n", bad); return bad;
}
