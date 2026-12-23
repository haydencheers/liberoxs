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
 * `brk #0x5ec8`, which the host answers itself (liberoxs host/kterm.c); on
 * anything but liberoxs that instruction is a breakpoint.
 *
 * Several Mac terminals can use one Windows, each with an lxcon of its own:
 * `lxcon -t NUMBER`. Terminal 0 is the one Windows was started from; without a
 * desktop, whose lxagent does it, its lxcon starts those of the others.
 */

#include <windows.h>
#include <winreg.h>
#include <winternl.h>

#define HOST_CORE    6
#define HOST_WRITE   33
#define HOST_READ    34
#define HOST_SIZE    35
#define HOST_COMMAND 36
#define HOST_DONE    37
#define HOST_NEW     39

static ULONG64 Terminal;

static LONG64 host(ULONG64 op, ULONG64 a, ULONG64 b, ULONG64 *second)
{
    register ULONG64 x0 __asm__("x0") = op;
    register ULONG64 x1 __asm__("x1") = a;
    register ULONG64 x2 __asm__("x2") = b;
    register ULONG64 x3 __asm__("x3") = Terminal;
    __asm__ volatile("brk #0x5ec8" : "+r"(x0), "+r"(x1) : "r"(x2), "r"(x3) : "memory");
    if (second)
        *second = x1;
    return (LONG64)x0;
}

/* a terminal that is held up (Ctrl+S, a pager) takes nothing for a while */
static void Write(const char *text, DWORD bytes)
{
    while (bytes)
    {
        LONG64 taken = host(HOST_WRITE, (ULONG64)text, bytes, NULL);

        if (taken < 0)
            return;
        if (!taken)
            Sleep(5);
        text += taken;
        bytes -= (DWORD)taken;
    }
}

static void say(const char *text)
{
    Write(text, lstrlenA(text));
}

/* terminals that joined and need their lxcon (terminal 0 only) */
static void StartOthers(void)
{
    WCHAR program[MAX_PATH], line[MAX_PATH + 16];
    LONG64 number;

    while ((number = host(HOST_NEW, 0, 0, NULL)) > 0)
    {
        STARTUPINFOW startup = { sizeof(startup) };
        PROCESS_INFORMATION process;

        GetModuleFileNameW(NULL, program, MAX_PATH);
        lstrcpyW(line, L"lxcon.exe -t 00");
        line[13] = (WCHAR)(L'0' + number / 10);
        line[14] = (WCHAR)(L'0' + number % 10);
        if (CreateProcessW(program, line, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process))
        {
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
        }
    }
}

static HANDLE OutputRead;

/* the pseudo-console's output, to the terminal, until the pipe closes */
static DWORD WINAPI Output(PVOID unused)
{
    static char buffer[16384];
    DWORD got;

    while (ReadFile(OutputRead, buffer, sizeof(buffer), &got, NULL) && got)
        Write(buffer, got);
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
    typedef HRESULT (WINAPI *ResizeFn)(HPCON, COORD);
    typedef LONG (NTAPI *OpenFn)(PHANDLE, ACCESS_MASK, OBJECT_ATTRIBUTES *);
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
    BOOL input = TRUE, left = FALSE;
    HANDLE wait[2] = { NULL, NULL };
    WCHAR name[] = L"\\LiberoxsConsole0";
    UNICODE_STRING string;
    OBJECT_ATTRIBUTES attributes;
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    CreateFn create = (CreateFn)(PVOID)GetProcAddress(kernel32, "CreatePseudoConsole");
    CloseFn close = (CloseFn)(PVOID)GetProcAddress(kernel32, "ClosePseudoConsole");
    ResizeFn resize = (ResizeFn)(PVOID)GetProcAddress(kernel32, "ResizePseudoConsole");
    OpenFn open = (OpenFn)(PVOID)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtOpenEvent");

    while (*line == L' ')
        line++;
    if (line[0] == L'-' && line[1] == L't')
        for (line += 2; *line; line++)
            if (*line >= L'0' && *line <= L'9')
                Terminal = Terminal * 10 + (*line - L'0');
    /* the host sets this event when there are keys, a new size or another terminal */
    if (Terminal < 16)
        name[ARRAYSIZE(name) - 2] = L"0123456789ABCDEF"[Terminal];
    string.Buffer = name;
    string.Length = sizeof(name) - sizeof(WCHAR);
    string.MaximumLength = sizeof(name);
    InitializeObjectAttributes(&attributes, &string, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!open || open(&wait[1], SYNCHRONIZE, &attributes) < 0)
        wait[1] = NULL;

    /* the host writes these buffers through the page tables: touch every page first */
    for (length = 0; length < ARRAYSIZE(command); length += 2048)
        command[length] = 0;
    length = 0;
    keys[0] = 0;
    if (!Terminal && host(HOST_CORE, 0, 0, NULL) == 1)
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
    wait[0] = process.hProcess;
    for (;;)
    {
        LONG64 got = 0;
        COORD now;

        now.X = (SHORT)host(HOST_SIZE, 0, 0, &rows);
        now.Y = (SHORT)rows;
        if (resize && now.X > 0 && now.Y > 0 && (now.X != size.X || now.Y != size.Y))
        {
            size = now;
            resize(pseudo, size);
        }
        if (!Terminal)
            StartOthers();
        do
        {
            /* the host writes into the buffer directly, so its pages must be
             * there: a page never written yet is not (both ends: two pages) */
            ((volatile char *)keys)[0] = 0;
            ((volatile char *)keys)[sizeof(keys) - 1] = 0;
            got = input ? host(HOST_READ, (ULONG64)keys, sizeof(keys), NULL) : 0;
            if (got > 0 && !WriteFile(inputWrite, keys, (DWORD)got, &wrote, NULL))
                got = 0;
        } while (got > 0);
        if (got == -2)
        {
            /* the terminal was closed: so is the console, and what runs in it is told */
            left = TRUE;
            close(pseudo);
            pseudo = NULL;
            if (WaitForSingleObject(process.hProcess, 5000) == WAIT_TIMEOUT)
                TerminateProcess(process.hProcess, 1);
            break;
        }
        if (got < 0)
        {
            /* the end of the input: a console has only Ctrl+Z for that, and cmd.exe its own word */
            const char *end = lstrcmpiW(command, L"cmd.exe") ? "\x1a\r" : "exit\r";

            input = FALSE;
            WriteFile(inputWrite, end, lstrlenA(end), &wrote, NULL);
        }
        /* the time limit is for a page of the buffer that went away just then */
        if (WaitForMultipleObjects(wait[1] ? 2 : 1, wait, FALSE, wait[1] ? 1000 : 10) == WAIT_OBJECT_0)
            break;
    }
    GetExitCodeProcess(process.hProcess, &code);

    /* the rest of the output, then the end */
    if (!left)
        close(pseudo);
    pseudo = NULL;
    if (reader)
        WaitForSingleObject(reader, 5000);

done:
    /* The registry is written out some seconds after a change; the top key means all of it, now */
    if (!Terminal)
    {
        RegFlushKey(HKEY_LOCAL_MACHINE);
        FlushSystemVolume();
    }
    while (host(HOST_DONE, code, 0, NULL) == 1)
    {
        /* other terminals are still there: Windows ends after the last */
        StartOthers();
        if (!wait[1] || WaitForSingleObject(wait[1], 1000) == WAIT_FAILED)
            Sleep(100);
        RegFlushKey(HKEY_LOCAL_MACHINE);
        FlushSystemVolume();
    }
    return (int)code;
}
