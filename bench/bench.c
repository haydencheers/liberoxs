// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: how long everyday things take. The same program runs on liberoxs
// and on LiberNT in QEMU (tools/bench.sh). No C library, so it is small
// enough to stand in for a file of the image. Each line: name, time for one, unit.
#include <windows.h>
#include <winternl.h>

NTSTATUS NTAPI NtQueryInformationThread(HANDLE, THREADINFOCLASS, PVOID, ULONG, PULONG);
static HANDLE out, file;
static LARGE_INTEGER freq;
static char drive[8] = "X:\\";
static char buf[1 << 20];

static double now(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (double)t.QuadPart * 1e6 / (double)freq.QuadPart; }
static void say(const char *s)
{
    DWORD n, l = lstrlenA(s);
    if (out && out != INVALID_HANDLE_VALUE) WriteFile(out, s, l, &n, NULL);
    if (file != INVALID_HANDLE_VALUE) { WriteFile(file, s, l, &n, NULL); FlushFileBuffers(file); }
}
static void result(const char *name, double us, const char *unit)
{
    char b[160];
    ULONGLONG k = (ULONGLONG)(us * 1000 + 0.5);
    wsprintfA(b, "RESULT %s %u.%03u %s\r\n", name, (unsigned)(k / 1000), (unsigned)(k % 1000), unit);
    say(b);
}
/* once first (loading and starting what it needs), then until 300 ms have gone; microseconds for one.
 * -only=NAME runs just that one, for 20 s: to look at with a profiler */
static const char *only;
static double span = 300000;
#define TIME(name, per, ...) if (!only || !lstrcmpA(only, name)) do { double t0 = now(), t; unsigned long n = 0; \
    __VA_ARGS__; if ((t = now()) - t0 > 50000) result(name "_first", (t - t0) / (per), "us"); t0 = now(); \
    do { __VA_ARGS__; n++; } while ((t = now()) - t0 < span); result(name, (t - t0) / n / (per), "us"); } while (0)

static volatile ULONGLONG sink;
static void cpu(void) { ULONGLONG x = 88172645463325252ULL; for (int i = 0; i < 1000000; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; } sink = x; }
static HANDLE ev[2];
static volatile LONG stop;
static DWORD WINAPI ponger(void *p) { (void)p; for (;;) { WaitForSingleObject(ev[0], INFINITE); if (stop) return 0; SetEvent(ev[1]); } }
static DWORD WINAPI nothing(void *p) { (void)p; return 0; }

static BOOL spawn(const char *args, PROCESS_INFORMATION *pi, HANDLE in, HANDLE o)
{
    char me[MAX_PATH], cmd[MAX_PATH + 40];
    STARTUPINFOA si = { sizeof si };
    GetModuleFileNameA(NULL, me, MAX_PATH);
    wsprintfA(cmd, "\"%s\" %s", me, args);
    if (in) { si.dwFlags = STARTF_USESTDHANDLES; si.hStdInput = in; si.hStdOutput = o; si.hStdError = o; }
    return CreateProcessA(NULL, cmd, NULL, NULL, in != NULL, DETACHED_PROCESS, NULL, NULL, &si, pi);
}
static void path(char *b, const char *name) { wsprintfA(b, "%s%s", drive, name); }

static void small_file(int i)
{
    char p[64], n[32]; DWORD d; HANDLE h;
    wsprintfA(n, "bench%d.tmp", i & 63); path(p, n);
    h = CreateFileA(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    WriteFile(h, buf, 4096, &d, NULL); CloseHandle(h);
    h = CreateFileA(p, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    ReadFile(h, buf, 4096, &d, NULL); CloseHandle(h);
    DeleteFileA(p);
}

void mainCRTStartup(void)
{
    char *args = GetCommandLineA(), p[64];
    DWORD d; HANDLE h; PROCESS_INFORMATION pi; int i = 0;

    for (char *a = args; *a; a++) {
        if (a[0] == '-' && a[1] == 'n' && a[2] == 'o') ExitProcess(0);      /* "-nothing": a program that ends at once */
        if (a[0] == '-' && a[1] == 'e' && a[2] == 'c') {                    /* "-echo": send each byte back */
            HANDLE in = GetStdHandle(STD_INPUT_HANDLE), o = GetStdHandle(STD_OUTPUT_HANDLE); char c;
            while (ReadFile(in, &c, 1, &d, NULL) && d) WriteFile(o, &c, 1, &d, NULL);
            ExitProcess(0);
        }
    }
    for (char *a = args; *a; a++) if (a[0] == '-' && a[1] == 'o' && a[5] == '=') { only = a + 6; span = 20e6; }
    QueryPerformanceFrequency(&freq);
    out = GetStdHandle(STD_OUTPUT_HANDLE);
    GetWindowsDirectoryA(p, sizeof p); drive[0] = p[0];
    path(p, "bench.txt");
    file = CreateFileA(p, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL);
    for (int k = 0; k < 16; k++) say("................................................................\r\n"); /* too long to live inside NTFS' own records, so the disk image has it in one piece */
    DWORD up = 40000;                                                                   /* the rest of start-up is over */
    for (char *a = args; *a; a++) if (a[0] == '-' && a[1] == 'q') up = 8000;            /* -quick: a terminal's start-up is short */
    if (!only) Sleep(GetTickCount() < up ? up - GetTickCount() : 0);

    TIME("cpu_1M_steps", 1, cpu());
    {
        char *m = VirtualAlloc(NULL, 32 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        for (int k = 0; k < 32 << 20; k += 4096) m[k] = 1;
        TIME("copy_16MB", 1, { ULONGLONG *a = (ULONGLONG *)m, *b = (ULONGLONG *)(m + (16 << 20)); for (int k = 0; k < (16 << 20) / 8; k++) ((volatile ULONGLONG *)b)[k] = a[k]; });
        VirtualFree(m, 0, MEM_RELEASE);
    }
    TIME("system_call", 100, for (int k = 0; k < 100; k++) { ULONG l; THREADINFOCLASS c = (THREADINFOCLASS)0; char ti[48]; NtQueryInformationThread(GetCurrentThread(), c, ti, sizeof ti, &l); });
    TIME("page_first_touch", 1024, { char *m = VirtualAlloc(NULL, 4 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); for (int k = 0; k < 4 << 20; k += 4096) m[k] = 1; VirtualFree(m, 0, MEM_RELEASE); });
    TIME("alloc_free_64K", 1, { char *m = VirtualAlloc(NULL, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); m[0] = 1; VirtualFree(m, 0, MEM_RELEASE); });
    ev[0] = CreateEventA(NULL, FALSE, FALSE, NULL); ev[1] = CreateEventA(NULL, FALSE, FALSE, NULL);
    h = CreateThread(NULL, 0, ponger, NULL, 0, NULL);
    TIME("thread_round_trip", 10, for (int k = 0; k < 10; k++) { SetEvent(ev[0]); WaitForSingleObject(ev[1], INFINITE); });
    stop = 1; SetEvent(ev[0]); WaitForSingleObject(h, INFINITE);
    TIME("thread_start_end", 1, { HANDLE t = CreateThread(NULL, 0, nothing, NULL, 0, NULL); WaitForSingleObject(t, INFINITE); CloseHandle(t); });
    {
        SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE }; HANDLE r1, w1, r2, w2; char c = 'x';
        CreatePipe(&r1, &w1, &sa, 0); CreatePipe(&r2, &w2, &sa, 0);
        SetHandleInformation(w1, HANDLE_FLAG_INHERIT, 0); SetHandleInformation(r2, HANDLE_FLAG_INHERIT, 0);
        if (spawn("-echo", &pi, r1, w2)) {
            CloseHandle(r1); CloseHandle(w2);
            WriteFile(w1, &c, 1, &d, NULL); ReadFile(r2, &c, 1, &d, NULL);
            TIME("process_round_trip", 10, for (int k = 0; k < 10; k++) { WriteFile(w1, &c, 1, &d, NULL); ReadFile(r2, &c, 1, &d, NULL); });
            CloseHandle(w1); WaitForSingleObject(pi.hProcess, 5000);
        }
    }
    TIME("program_start_end", 1, if (spawn("-nothing", &pi, NULL, NULL)) { WaitForSingleObject(pi.hProcess, INFINITE); CloseHandle(pi.hThread); CloseHandle(pi.hProcess); });
    TIME("small_file_cycle", 1, small_file(i++));
    path(p, "bench.big");
    h = CreateFileA(p, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, NULL);
    TIME("write_16MB_flush", 1, { SetFilePointer(h, 0, NULL, FILE_BEGIN); for (int k = 0; k < 16; k++) WriteFile(h, buf, 1 << 20, &d, NULL); FlushFileBuffers(h); });
    TIME("read_16MB_cached", 1, { SetFilePointer(h, 0, NULL, FILE_BEGIN); for (int k = 0; k < 16; k++) ReadFile(h, buf, 1 << 20, &d, NULL); });
    CloseHandle(h);
    TIME("list_system32", 1, { WIN32_FIND_DATAA f; char q[80]; GetSystemDirectoryA(q, 60); lstrcatA(q, "\\*"); HANDLE s = FindFirstFileA(q, &f); while (FindNextFileA(s, &f)) ; FindClose(s); });
    TIME("registry_read", 1, { HKEY k; char v[128]; d = sizeof v; RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0, KEY_READ, &k); RegQueryValueExA(k, "ProductName", NULL, NULL, (BYTE *)v, &d); RegCloseKey(k); });
    {
        HDC s = GetDC(NULL), m = CreateCompatibleDC(s); HBITMAP b = CreateCompatibleBitmap(s, 800, 600); RECT r = { 0, 0, 800, 600 };
        SelectObject(m, b);
        TIME("draw_text_line", 10, { for (int k = 0; k < 10; k++) TextOutA(m, 5, k * 20, "The quick brown fox jumps over the lazy dog", 43); GdiFlush(); });
        TIME("fill_800x600", 1, { FillRect(m, &r, (HBRUSH)GetStockObject(WHITE_BRUSH)); GdiFlush(); });
        TIME("copy_800x600_to_screen", 1, { BitBlt(s, 0, 0, 800, 600, m, 0, 0, SRCCOPY); GdiFlush(); });
        TIME("window_create_destroy", 1, DestroyWindow(CreateWindowA("STATIC", "x", WS_POPUP | WS_VISIBLE, 0, 0, 200, 100, NULL, NULL, NULL, NULL)));
    }
    say("BENCH end\r\n");
    CloseHandle(file);
    ExitProcess(0);
}
/* the compiler may ask for these */
void *memset(void *d, int c, size_t n) { volatile char *p = d; while (n--) *p++ = (char)c; return d; }
void *memcpy(void *d, const void *s, size_t n) { volatile char *p = d; const char *q = s; while (n--) *p++ = *q++; return d; }
