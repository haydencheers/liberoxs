/*
 * PROJECT:     liberoxs (LiberNT's kernel in a macOS process)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     lxcon.exe: run a program in a pseudo-console whose text goes
 *              to and from the Mac terminal
 *
 * Under liberoxs, programs run in a VM and the host (a macOS process) is
 * outside Windows altogether. This program asks the host for the command to
 * run, starts it in a Windows pseudo-console, and passes the console's text
 * (with terminal escape codes) between the pseudo-console's pipes and the host,
 * which reads the Mac terminal's keys and writes to it. It calls the host with
 * `brk #0x5ec8`, which the host answers itself (liberoxs host/kcon.c); on
 * anything but liberoxs that instruction is a breakpoint.
 */

#include <windows.h>
#include <winreg.h>

#define HOST_WRITE   1
#define HOST_READ    2
#define HOST_SIZE    3
#define HOST_COMMAND 4
#define HOST_DONE    5
#define HOST_CORE    6

static LONG64 host(ULONG64 op, ULONG64 a, ULONG64 b, ULONG64 *second)
{
    register ULONG64 x0 __asm__("x0") = op;
    register ULONG64 x1 __asm__("x1") = a;
    register ULONG64 x2 __asm__("x2") = b;
    __asm__ volatile("brk #0x5ec8" : "+r"(x0), "+r"(x1) : "r"(x2) : "memory");
    if (second)
        *second = x1;
    return (LONG64)x0;
}

static void say(const char *text)
{
    host(HOST_WRITE, (ULONG64)text, lstrlenA(text), NULL);
}

static HANDLE OutputRead;

/* the pseudo-console's output, to the terminal, until the pipe closes */
static DWORD WINAPI Output(PVOID unused)
{
    static char buffer[16384];
    DWORD got;

    while (ReadFile(OutputRead, buffer, sizeof(buffer), &got, NULL) && got)
        host(HOST_WRITE, (ULONG64)buffer, got, NULL);
    return 0;
}

/* the host may keep the system volume as a file: write out what the file
 * system still holds in memory before the host stops */
static void FlushSystemVolume(void)
{
    WCHAR path[] = L"\\\\.\\X:";
    WCHAR windows[MAX_PATH];
    HANDLE volume;

    if (GetSystemWindowsDirectoryW(windows, MAX_PATH) && windows[0])
        path[4] = windows[0];
    volume = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         NULL, OPEN_EXISTING, 0, NULL);
    if (volume == INVALID_HANDLE_VALUE)
        return;
    FlushFileBuffers(volume);
    CloseHandle(volume);
}

/* a start without a logon (LIBEROXS_CORE): what winlogon makes for the session, the desktop, is not there yet */
static void MakeDesktop(void)
{
    typedef HWINSTA (WINAPI *StationFn)(LPCWSTR, DWORD, ACCESS_MASK, LPSECURITY_ATTRIBUTES);
    typedef BOOL (WINAPI *UseFn)(HANDLE);
    typedef BOOL (WINAPI *LogonFn)(DWORD, BOOL);
    typedef HDESK (WINAPI *DesktopFn)(LPCWSTR, LPCWSTR, DEVMODEW *, DWORD, ACCESS_MASK, LPSECURITY_ATTRIBUTES);
    HMODULE user32 = LoadLibraryW(L"user32.dll");
    SECURITY_ATTRIBUTES inherit = { sizeof(inherit), NULL, TRUE };
    HWINSTA station;
    HDESK desktop;

    /* no service manager will come: programs that want it would wait 3 minutes for this event (advapi32) before their error */
    CreateEventW(NULL, TRUE, TRUE, L"Global\\SvcctrlStartEvent_A3752DX");
    if (!user32)
        return;
    /* only the logon process may make the session's window station */
    ((LogonFn)(PVOID)GetProcAddress(user32, "RegisterLogonProcess"))(GetCurrentProcessId(), TRUE);
    station = ((StationFn)(PVOID)GetProcAddress(user32, "CreateWindowStationW"))(L"WinSta0", 0, MAXIMUM_ALLOWED, &inherit);
    if (!station || !((UseFn)(PVOID)GetProcAddress(user32, "SetProcessWindowStation"))(station))
        return;
    desktop = ((DesktopFn)(PVOID)GetProcAddress(user32, "CreateDesktopW"))(L"Default", NULL, NULL, 0, MAXIMUM_ALLOWED, &inherit);
    if (desktop)
    {
        ((UseFn)(PVOID)GetProcAddress(user32, "SetThreadDesktop"))(desktop);
        ((UseFn)(PVOID)GetProcAddress(user32, "SwitchDesktop"))(desktop);
    }
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous, LPWSTR line, int show)
{
    typedef HRESULT (WINAPI *CreateFn)(COORD, HANDLE, HANDLE, DWORD, HPCON *);
    typedef void (WINAPI *CloseFn)(HPCON);
    static WCHAR command[32768];    /* Windows' longest command line, and its 0 */
    static char keys[4096];
    HANDLE inputRead = NULL, inputWrite = NULL, outputWrite = NULL, reader;
    STARTUPINFOEXW startup = { { sizeof(startup) } };
    PROCESS_INFORMATION process = { 0 };
    HPCON pseudo = NULL;
    ULONG64 rows = 25;
    SIZE_T length = 0;
    DWORD code = 1, wrote;
    LONG64 given;
    COORD size;
    BOOL input = TRUE;
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    CreateFn create = (CreateFn)(PVOID)GetProcAddress(kernel32, "CreatePseudoConsole");
    CloseFn close = (CloseFn)(PVOID)GetProcAddress(kernel32, "ClosePseudoConsole");

    /* the host writes these buffers through the page tables: touch every page first */
    for (length = 0; length < ARRAYSIZE(command); length += 2048)
        command[length] = 0;
    length = 0;
    keys[0] = 0;
    if (host(HOST_CORE, 0, 0, NULL) == 1)
        MakeDesktop();
    size.X = (SHORT)host(HOST_SIZE, 0, 0, &rows);
    size.Y = (SHORT)rows;
    /* a Windows started ahead of time (LIBEROXS_STANDBY) waits here for its command */
    while ((given = host(HOST_COMMAND, (ULONG64)command, sizeof(command), NULL)) == -2)
        Sleep(5);
    switch (given)
    {
    case 0:
        lstrcpyW(command, L"cmd.exe");
        break;
    case -1:
        say("lxcon: the host could not give the command\r\n");
        goto done;
    }

    if (!create || !close)
    {
        say("lxcon: this Windows has no pseudo-console\r\n");
        goto done;
    }
    if (!CreatePipe(&inputRead, &inputWrite, NULL, 0) ||
        !CreatePipe(&OutputRead, &outputWrite, NULL, 0) ||
        FAILED(create(size, inputRead, outputWrite, 0, &pseudo)))
    {
        say("lxcon: could not create the pseudo-console\r\n");
        goto done;
    }
    CloseHandle(inputRead);
    CloseHandle(outputWrite);
    reader = CreateThread(NULL, 0, Output, NULL, 0, NULL);

    /* what the session manager gave us is from the last start: it reads its settings before it writes this one */
    {
        SYSTEM_INFO system;
        WCHAR number[2] = L"1";    /* 8 at most (liberoxs.c) */

        GetSystemInfo(&system);
        number[0] = (WCHAR)(L'0' + system.dwNumberOfProcessors);
        SetEnvironmentVariableW(L"NUMBER_OF_PROCESSORS", number);
    }

    InitializeProcThreadAttributeList(NULL, 1, 0, &length);
    startup.lpAttributeList = HeapAlloc(GetProcessHeap(), 0, length);
    if (!startup.lpAttributeList ||
        !InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &length) ||
        !UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                   pseudo, sizeof(pseudo), NULL, NULL) ||
        !CreateProcessW(NULL, command, NULL, NULL, FALSE, EXTENDED_STARTUPINFO_PRESENT,
                        NULL, NULL, &startup.StartupInfo, &process))
    {
        say("lxcon: could not start the program\r\n");
        goto done;
    }

    /* keys from the terminal to the program, until it exits */
    while (WaitForSingleObject(process.hProcess, 0) == WAIT_TIMEOUT)
    {
        LONG64 got = 0;

        if (input)
        {
            /* the host writes into the buffer directly, so its pages must be
             * there: a page never written yet is not (both ends: two pages) */
            ((volatile char *)keys)[0] = 0;
            ((volatile char *)keys)[sizeof(keys) - 1] = 0;
            got = host(HOST_READ, (ULONG64)keys, sizeof(keys), NULL);
        }
        if (got > 0)
            WriteFile(inputWrite, keys, (DWORD)got, &wrote, NULL);
        else
        {
            if (got < 0)
                input = FALSE;  /* the end of the input: the program decides */
            WaitForSingleObject(process.hProcess, 10);
        }
    }
    GetExitCodeProcess(process.hProcess, &code);

    /* the rest of the output, then the end */
    close(pseudo);
    pseudo = NULL;
    if (reader)
        WaitForSingleObject(reader, 5000);

done:
    /* The registry is written out some seconds after a change; the top key means all of it, now */
    RegFlushKey(HKEY_LOCAL_MACHINE);
    FlushSystemVolume();
    host(HOST_DONE, code, 0, NULL);
    return (int)code;
}
