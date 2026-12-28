/*
 * PROJECT:     liberoxs
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Direct3D 10 and 11 on the Mac's GPU: whether a program gets DXVK (Direct3D as Vulkan) or LiberNT's own
 *
 * DXVK's two files are in system32\dxvk (Arm programs: system32\dxvk\arm64); its d3d11.dll does Direct3D 10 as well. Decided once for each program, at its first use of DXGI, as the objects of the two
 * do not mix. LiberNT's own it stays when
 *  - there is no such file for this kind of program, or no GPU of the Mac's behind Vulkan (then the software driver draws),
 *  - the program itself links to d3d12.dll: its windows need LiberNT's DXGI,
 *  - it is Firefox, whose sandbox keeps one of its processes from the GPU: not tried yet with DXVK, and it works with LiberNT's own,
 *  - the variable LIBEROXS_D3D is "libernt". "dxvk" lets Firefox and programs that link to d3d12.dll have DXVK.
 */

#define COBJMACROS
#include <windows.h>
#include <wchar.h>
#include <dxgi1_3.h>

BOOL WINAPI SetThreadErrorMode(DWORD, DWORD *);

/* one dxgi.dll serves Arm and 64-bit Intel programs, with code for each; of DXVK there are two files */
#if defined(__aarch64__) && !defined(__arm64ec__)
#define FOLDER L"\\dxvk\\arm64\\"
#else
#define FOLDER L"\\dxvk\\"
#endif

typedef HRESULT (WINAPI *CREATE)(REFIID, void **);
typedef HRESULT (WINAPI *CREATE2)(UINT, REFIID, void **);

static INIT_ONCE Once = INIT_ONCE_STATIC_INIT;
static HMODULE Dxgi;
/* the thread is in DXVK's DXGI: Vulkan's loader asks for a factory of its own meanwhile, and gets LiberNT's */
static DWORD Inside = TLS_OUT_OF_INDEXES;

static HMODULE Load(const WCHAR *Name)
{
    WCHAR Path[MAX_PATH + 32];
    UINT Length = GetSystemDirectoryW(Path, MAX_PATH);
    HMODULE Module;
    DWORD Mode;

    if (!Length || Length >= MAX_PATH)
        return NULL;
    swprintf(Path + Length, 32, FOLDER L"%ls.dll", Name);
    if (GetFileAttributesW(Path) == INVALID_FILE_ATTRIBUTES)
        return NULL;
    SetThreadErrorMode(SEM_FAILCRITICALERRORS, &Mode);  /* another processor's file is no reason for a message */
    Module = LoadLibraryExW(Path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    SetThreadErrorMode(Mode, NULL);
    return Module;
}

static BOOL IsFirefox(void)
{
    WCHAR Path[MAX_PATH * 2];
    DWORD Length = GetModuleFileNameW(NULL, Path, ARRAYSIZE(Path));
    static const WCHAR Name[] = L"\\firefox.exe";

    return Length >= ARRAYSIZE(Name) && Length < ARRAYSIZE(Path) && !lstrcmpiW(Path + Length - (ARRAYSIZE(Name) - 1), Name);
}

static BOOL LinksToD3D12(void)
{
    const BYTE *Base = (const BYTE *)GetModuleHandleW(NULL);
    const IMAGE_NT_HEADERS *Headers = (const IMAGE_NT_HEADERS *)(Base + ((const IMAGE_DOS_HEADER *)Base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY *Entry = &Headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    const IMAGE_IMPORT_DESCRIPTOR *Import = (const IMAGE_IMPORT_DESCRIPTOR *)(Base + Entry->VirtualAddress);

    if (!Entry->VirtualAddress || !Entry->Size)
        return FALSE;
    for (; Import->Name; ++Import)
    {
        if (!lstrcmpiA((const char *)Base + Import->Name, "d3d12.dll"))
            return TRUE;
    }
    return FALSE;
}

/* Only the Mac's GPU will do: with Vulkan drawn by the processor, LiberNT's own driver is the better one */
static BOOL HasGpu(HMODULE Module)
{
    CREATE Create = (CREATE)GetProcAddress(Module, "CreateDXGIFactory1");
    IDXGIFactory1 *Factory = NULL;
    IDXGIAdapter1 *Adapter = NULL;
    DXGI_ADAPTER_DESC1 Desc;
    BOOL Found = FALSE;

    if (!Create || FAILED(Create(&IID_IDXGIFactory1, (void **)&Factory)))
        return FALSE;
    if (IDXGIFactory1_EnumAdapters1(Factory, 0, &Adapter) == S_OK)
    {
        Found = SUCCEEDED(IDXGIAdapter1_GetDesc1(Adapter, &Desc)) && wcsstr(Desc.Description, L"Virtio-GPU Venus");
        IDXGIAdapter1_Release(Adapter);
    }
    IDXGIFactory1_Release(Factory);
    return Found;
}

static BOOL CALLBACK Decide(INIT_ONCE *Unused, void *Parameter, void **Context)
{
    WCHAR Want[16] = L"";
    HMODULE Module;

    Inside = TlsAlloc();
    if (Inside == TLS_OUT_OF_INDEXES)
        return TRUE;
    if (GetEnvironmentVariableW(L"LIBEROXS_D3D", Want, ARRAYSIZE(Want)) >= ARRAYSIZE(Want))
        Want[0] = 0;
    if (!lstrcmpiW(Want, L"libernt"))
        return TRUE;
    if (lstrcmpiW(Want, L"dxvk") && (LinksToD3D12() || IsFirefox()))
        return TRUE;
    /* it would write a file of messages beside every program */
    if (!GetEnvironmentVariableW(L"DXVK_LOG_LEVEL", NULL, 0))
        SetEnvironmentVariableW(L"DXVK_LOG_LEVEL", L"none");
    if (!(Module = Load(L"dxgi")))
        return TRUE;
    TlsSetValue(Inside, (void *)1);
    if (HasGpu(Module))
        Dxgi = Module;
    TlsSetValue(Inside, NULL);
    if (!Dxgi)
        FreeLibrary(Module);
    return TRUE;
}

static BOOL IsInside(void)
{
    return Inside != TLS_OUT_OF_INDEXES && TlsGetValue(Inside);
}

/* For d3d11.dll, d3d10core.dll and d3d12.dll: DXVK's library of that name, or NULL when the program has LiberNT's own */
HMODULE WINAPI LiberoxsDxvk(const WCHAR *Name)
{
    if (IsInside())
        return NULL;
    InitOnceExecuteOnce(&Once, Decide, NULL, NULL);
    return Dxgi ? Load(Name) : NULL;
}

/* A factory of DXVK's, if the program gets those; Export is which of the three functions */
BOOL LiberoxsFactory(const void *Caller, const char *Export, UINT Flags, REFIID Iid, void **Factory, HRESULT *Result)
{
    HMODULE Vulkan = GetModuleHandleW(L"vulkan-1.dll"), Module;
    FARPROC Create;

    if (IsInside())
        return FALSE;
    /* Vulkan's loader asks, holding its lock, which DXVK would need */
    if (Vulkan && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                     (const WCHAR *)Caller, &Module) && Module == Vulkan)
        return FALSE;
    InitOnceExecuteOnce(&Once, Decide, NULL, NULL);
    if (!Dxgi || !(Create = GetProcAddress(Dxgi, Export)))
        return FALSE;
    TlsSetValue(Inside, (void *)1);
    *Result = Export[17] == '2' ? ((CREATE2)Create)(Flags, Iid, Factory) : ((CREATE)Create)(Iid, Factory);
    TlsSetValue(Inside, NULL);
    return TRUE;
}
