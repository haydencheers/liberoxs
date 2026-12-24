/*
 * PROJECT:     liberoxs (LiberNT's kernel in a macOS process)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Logging Windows' user on from a SYSTEM process, for lxcon and
 *              lxagent (each is one program that includes this once)
 */

#pragma once
#include <userenv.h>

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

/*
 * The user Windows has, FALSE if there is none yet. *automatic: Windows logs them on by
 * itself (AutoAdminLogon), with what is then in secret, mostly nothing.
 */
static BOOL WindowsUser(WCHAR name[257], WCHAR domain[257], WCHAR secret[257], BOOL *automatic)
{
    WCHAR value[8];

    if (!WinlogonValue(L"DefaultUserName", name, 257))
        return FALSE;
    if (!WinlogonValue(L"DefaultDomainName", domain, 257))
        lstrcpyW(domain, L".");
    secret[0] = 0;
    *automatic = WinlogonValue(L"AutoAdminLogon", value, ARRAYSIZE(value)) && value[0] == L'1';
    if (*automatic)
        WinlogonValue(L"DefaultPassword", secret, 257);
    return TRUE;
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

/*
 * Where the user's programs keep their settings. Winlogon writes this down when it logs a user on;
 * this logon is not winlogon's, and without it LOCALAPPDATA and APPDATA stay SYSTEM's.
 */
static void SetDataFolders(HKEY user, LPCWSTR home)
{
    static const WCHAR *const folders[][2] = { { L"APPDATA", L"\\AppData\\Roaming" }, { L"LOCALAPPDATA", L"\\AppData\\Local" } };
    WCHAR value[MAX_PATH + 32];
    HKEY key;
    int i;

    if (RegCreateKeyExW(user, L"Volatile Environment", 0, NULL, REG_OPTION_VOLATILE, KEY_QUERY_VALUE | KEY_SET_VALUE, NULL, &key, NULL))
        return;
    for (i = 0; i < 2; i++)
    {
        if (!RegQueryValueExW(key, folders[i][0], NULL, NULL, NULL, NULL))
            continue;
        lstrcpyW(value, home);
        lstrcatW(value, folders[i][1]);
        RegSetValueExW(key, folders[i][0], 0, REG_SZ, (const BYTE *)value, (lstrlenW(value) + 1) * sizeof(WCHAR));
    }
    RegCloseKey(key);
}

/* Token, Profile, Environment and Home are the user's then; secret is wiped */
static BOOL LogOnAs(WCHAR *name, const WCHAR *domain, WCHAR secret[257])
{
    typedef BOOL (WINAPI *LoadFn)(HANDLE, PROFILEINFOW *);
    typedef BOOL (WINAPI *BlockFn)(LPVOID *, HANDLE, BOOL);
    typedef BOOL (WINAPI *HomeFn)(HANDLE, LPWSTR, LPDWORD);
    PROFILEINFOW profile = { sizeof(profile), PI_NOUI };
    DWORD length = MAX_PATH, session;
    HMODULE userenv;
    BOOL ok = LogonUserW(name, domain, secret, LOGON32_LOGON_INTERACTIVE, LOGON32_PROVIDER_DEFAULT, &Token);

    SecureZeroMemory(secret, 257 * sizeof(WCHAR));
    if (!ok)
    {
        Token = NULL;
        return FALSE;
    }
    /* a new token is session 0's, whose desktop nobody sees: the program belongs in this one */
    if (ProcessIdToSessionId(GetCurrentProcessId(), &session))
        SetTokenInformation(Token, TokenSessionId, &session, sizeof(session));
    ShareDesktop();
    userenv = LoadLibraryW(L"userenv.dll");
    if (!userenv)
        return TRUE;
    profile.lpUserName = name;
    if (((LoadFn)(PVOID)GetProcAddress(userenv, "LoadUserProfileW"))(Token, &profile))
        Profile = profile.hProfile;
    if (!((HomeFn)(PVOID)GetProcAddress(userenv, "GetUserProfileDirectoryW"))(Token, Home, &length))
        Home[0] = 0;
    if (Profile && Home[0])
        SetDataFolders((HKEY)Profile, Home);
    if (!((BlockFn)(PVOID)GetProcAddress(userenv, "CreateEnvironmentBlock"))(&Environment, Token, FALSE))
        Environment = NULL;
    return TRUE;
}

/* the program as the user, in their folder */
static BOOL StartAsUser(WCHAR *command, DWORD flags, BOOL inherit, STARTUPINFOW *startup, PROCESS_INFORMATION *process)
{
    return CreateProcessAsUserW(Token, NULL, command, NULL, NULL, inherit,
                                flags | (Environment ? CREATE_UNICODE_ENVIRONMENT : 0),
                                Environment, Home[0] ? Home : NULL, startup, process);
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
