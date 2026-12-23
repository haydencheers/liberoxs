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
#include <userenv.h>
#include <winternl.h>

#define HOST_CORE    6
#define HOST_WRITE   33
#define HOST_READ    34
#define HOST_SIZE    35
#define HOST_COMMAND 36
#define HOST_DONE    37
#define HOST_USER    38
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

/*
 * Who the program runs as. This process is SYSTEM where nobody is logged on. If Windows
 * logs its user on by itself (AutoAdminLogon, which its setup sets for an account without
 * a password), so does this; else the program is SYSTEM's too, unless the Mac's user
 * asked for a logon (--login), which wants the password typed. None is ever tried unasked.
 */
#define USER_SYSTEM 1
#define USER_LOGIN  2

static HANDLE Token, Profile;
static LPVOID Environment;
static WCHAR Home[MAX_PATH];

static BOOL IsSystem(void)
{
    BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    HANDLE token;
    DWORD length;
    BOOL result;

    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return FALSE;
    result = GetTokenInformation(token, TokenUser, user, sizeof(user), &length) &&
             IsWellKnownSid(((TOKEN_USER *)user)->User.Sid, WinLocalSystemSid);
    CloseHandle(token);
    return result;
}

static BOOL WinlogonValue(LPCWSTR name, WCHAR *value, DWORD characters)
{
    DWORD type, bytes = (characters - 1) * sizeof(WCHAR);
    HKEY key;
    LONG status;

    ZeroMemory(value, characters * sizeof(WCHAR));
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon", 0, KEY_READ, &key))
        return FALSE;
    status = RegQueryValueExW(key, name, NULL, &type, (BYTE *)value, &bytes);
    RegCloseKey(key);
    return !status && type == REG_SZ && value[0];
}

/* a line typed at the terminal, not shown; FALSE: given up */
static BOOL TypeSecret(HANDLE event, WCHAR *text, int characters)
{
    static char key[8192];  /* the host writes at both ends */
    char bytes[512];
    int n = 0, i;

    for (;;)
    {
        LONG64 got;

        ((volatile char *)key)[0] = 0;
        ((volatile char *)key)[sizeof(key) - 1] = 0;
        got = host(HOST_READ, (ULONG64)key, sizeof(key), NULL);
        if (got < 0)
            return FALSE;
        for (i = 0; i < got; i++)
        {
            if (key[i] == '\r' || key[i] == '\n')
            {
                say("\r\n");
                bytes[n] = 0;
                i = MultiByteToWideChar(CP_UTF8, 0, bytes, -1, text, characters);
                SecureZeroMemory(bytes, sizeof(bytes));
                SecureZeroMemory(key, sizeof(key));
                return i > 0;
            }
            if (key[i] == 3)
                return FALSE;
            if (key[i] == 8 || key[i] == 127)
            {
                while (n && (bytes[--n] & 0xC0) == 0x80)
                    ;
            }
            else if ((BYTE)key[i] >= ' ' && n < (int)sizeof(bytes) - 1)
                bytes[n++] = key[i];
        }
        if (!got)
            WaitForSingleObject(event, 100);
    }
}

/* the user's programs may use the session's screen and keyboard as SYSTEM's do */
static void ShareObject(HANDLE object, PSID sid, ACCESS_MASK mask, BOOL (WINAPI *get)(HANDLE, PSECURITY_INFORMATION, PSECURITY_DESCRIPTOR, DWORD, LPDWORD),
                        BOOL (WINAPI *set)(HANDLE, PSECURITY_INFORMATION, PSECURITY_DESCRIPTOR))
{
    SECURITY_INFORMATION which = DACL_SECURITY_INFORMATION;
    SECURITY_DESCRIPTOR descriptor;
    BYTE old[4096];
    ACL_SIZE_INFORMATION size = { 0 };
    BOOL present = FALSE, defaulted;
    PACL dacl = NULL, wider;
    DWORD length;
    LPVOID ace;

    if (!object || !get(object, &which, old, sizeof(old), &length) ||
        !GetSecurityDescriptorDacl(old, &present, &dacl, &defaulted) || !present || !dacl ||
        !GetAclInformation(dacl, &size, sizeof(size), AclSizeInformation))
        return;     /* no list: open to all */
    length = size.AclBytesInUse + sizeof(ACCESS_ALLOWED_ACE) + GetLengthSid(sid);
    wider = HeapAlloc(GetProcessHeap(), 0, length);
    if (!wider)
        return;
    InitializeAcl(wider, length, ACL_REVISION);
    if ((!size.AceCount || (GetAce(dacl, 0, &ace) &&
                            AddAce(wider, ACL_REVISION, MAXDWORD, ace, size.AclBytesInUse - sizeof(ACL)))) &&
        AddAccessAllowedAceEx(wider, ACL_REVISION, 0, mask, sid) &&
        InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) &&
        SetSecurityDescriptorDacl(&descriptor, TRUE, wider, FALSE))
        set(object, &which, &descriptor);
    HeapFree(GetProcessHeap(), 0, wider);
}

static void ShareDesktop(void)
{
    typedef HANDLE (WINAPI *StationFn)(void);
    typedef HANDLE (WINAPI *DesktopFn)(DWORD);
    BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    HMODULE user32 = LoadLibraryW(L"user32.dll");
    PVOID get, set;
    DWORD length;

    if (!user32 || !GetTokenInformation(Token, TokenUser, user, sizeof(user), &length))
        return;
    get = (PVOID)GetProcAddress(user32, "GetUserObjectSecurity");
    set = (PVOID)GetProcAddress(user32, "SetUserObjectSecurity");
    ShareObject(((StationFn)(PVOID)GetProcAddress(user32, "GetProcessWindowStation"))(), ((TOKEN_USER *)user)->User.Sid, 0x000F037F, get, set);
    ShareObject(((DesktopFn)(PVOID)GetProcAddress(user32, "GetThreadDesktop"))(GetCurrentThreadId()), ((TOKEN_USER *)user)->User.Sid, 0x000F01FF, get, set);
}

/* FALSE: say why and do not start the program */
static BOOL LogOn(HANDLE event, BOOL interactive)
{
    typedef BOOL (WINAPI *LoadFn)(HANDLE, PROFILEINFOW *);
    typedef BOOL (WINAPI *BlockFn)(LPVOID *, HANDLE, BOOL);
    typedef BOOL (WINAPI *HomeFn)(HANDLE, LPWSTR, LPDWORD);
    WCHAR name[257], domain[257], secret[257], automatic[8];
    PROFILEINFOW profile = { sizeof(profile), PI_NOUI };
    LONG64 who = host(HOST_USER, 0, 0, NULL);
    DWORD length = MAX_PATH;
    HMODULE userenv;
    BOOL ok;

    if ((who != 0 && who != USER_LOGIN) || !IsSystem())
        return TRUE;
    if (!WinlogonValue(L"DefaultUserName", name, ARRAYSIZE(name)))
    {
        if (who == USER_LOGIN)
            say("lxcon: this Windows has no user yet; open its desktop once (--desktop)\r\n");
        return who != USER_LOGIN;
    }
    if (!WinlogonValue(L"DefaultDomainName", domain, ARRAYSIZE(domain)))
        lstrcpyW(domain, L".");
    ok = WinlogonValue(L"AutoAdminLogon", automatic, ARRAYSIZE(automatic)) && automatic[0] == L'1';
    if (who == USER_LOGIN && !ok)
    {
        char text[800];

        WideCharToMultiByte(CP_UTF8, 0, name, -1, text, sizeof(text), NULL, NULL);
        say("Password for ");
        say(text);
        say(": ");
        if (!TypeSecret(event, secret, ARRAYSIZE(secret)))
        {
            say("\r\n");
            return FALSE;
        }
    }
    else if (!ok)
    {
        if (interactive)
            say("lxcon: this terminal is SYSTEM's: Windows' user has a password (--login asks for it)\r\n");
        return TRUE;
    }
    else
        WinlogonValue(L"DefaultPassword", secret, ARRAYSIZE(secret));
    ok = LogonUserW(name, domain, secret, LOGON32_LOGON_INTERACTIVE, LOGON32_PROVIDER_DEFAULT, &Token);
    SecureZeroMemory(secret, sizeof(secret));
    if (!ok)
    {
        Token = NULL;
        if (who == USER_LOGIN)
            say("lxcon: Windows did not accept that\r\n");
        else if (interactive)
            say("lxcon: this terminal is SYSTEM's: Windows could not log its user on\r\n");
        return who != USER_LOGIN;
    }
    ShareDesktop();
    userenv = LoadLibraryW(L"userenv.dll");
    if (!userenv)
        return TRUE;
    profile.lpUserName = name;
    if (((LoadFn)(PVOID)GetProcAddress(userenv, "LoadUserProfileW"))(Token, &profile))
        Profile = profile.hProfile;
    if (!((BlockFn)(PVOID)GetProcAddress(userenv, "CreateEnvironmentBlock"))(&Environment, Token, FALSE))
        Environment = NULL;
    if (!((HomeFn)(PVOID)GetProcAddress(userenv, "GetUserProfileDirectoryW"))(Token, Home, &length))
        Home[0] = 0;
    return TRUE;
}

static void LogOff(void)
{
    typedef BOOL (WINAPI *UnloadFn)(HANDLE, HANDLE);
    HMODULE userenv = GetModuleHandleW(L"userenv.dll");

    if (Profile && userenv)
    {
        RegFlushKey((HKEY)Profile);
        ((UnloadFn)(PVOID)GetProcAddress(userenv, "UnloadUserProfile"))(Token, Profile);
    }
    Profile = NULL;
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

    if (!LogOn(wait[1], !given || !lstrcmpiW(command, L"cmd.exe")))
        goto done;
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
        !(Token ? CreateProcessAsUserW(Token, NULL, command, NULL, NULL, FALSE,
                                       EXTENDED_STARTUPINFO_PRESENT | (Environment ? CREATE_UNICODE_ENVIRONMENT : 0),
                                       Environment, Home[0] ? Home : NULL, &startup.StartupInfo, &process)
                : CreateProcessW(NULL, command, NULL, NULL, FALSE, EXTENDED_STARTUPINFO_PRESENT,
                                 NULL, NULL, &startup.StartupInfo, &process)))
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
    LogOff();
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
