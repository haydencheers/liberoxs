/*
 * PROJECT:     liberoxs
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Direct3D 10 and 11 on the Mac's GPU: whether a program gets DXVK (Direct3D as Vulkan) or LiberNT's own
 *
 * DXVK's two files are in system32\dxvk (Arm programs: system32\dxvk\arm64); its d3d11.dll does Direct3D 10 as well. Decided once for each program, at its first use of DXGI, as the objects of the two
 * do not mix. LiberNT's own it stays when
 *  - there is no such file for this kind of program, or no GPU of the Mac's behind Vulkan (then the software driver draws),
 *  - the program itself links to d3d12.dll: its windows need LiberNT's DXGI,
 *  - the variable LIBEROXS_D3D is "libernt". "dxvk" lets programs that link to d3d12.dll have DXVK.
 */

#define COBJMACROS
#include <windows.h>
#include <wchar.h>
#include <dxgi1_3.h>
struct wined3d_resource;
struct wined3d_texture;
#include "wine/winedxgi.h"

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

/*
 * DXVK 2.7.1 waits for the screen's next picture in a loop that adds up the time of each turn in steps of 100 ns. Here a turn is shorter, so it
 * adds nothing: a wait took 200 ms in place of 17, with a processor busy (28 Dec 2026). LiberNT's own wait takes its place in the table all
 * outputs of DXVK's share.
 */
HRESULT dxgi_wait_wddm_vblank(const WCHAR *device_name);
static HRESULT (WINAPI *TheirWait)(IDXGIOutput *);

static HRESULT WINAPI WaitForVBlank(IDXGIOutput *Output)
{
    DXGI_OUTPUT_DESC Desc;

    if (SUCCEEDED(IDXGIOutput_GetDesc(Output, &Desc)) && SUCCEEDED(dxgi_wait_wddm_vblank(Desc.DeviceName)))
        return S_OK;
    return TheirWait(Output);
}

static void SetWait(IDXGIAdapter1 *Adapter)
{
    IDXGIOutput *Output;
    IDXGIOutputVtbl *Table;
    DWORD Old;

    if (IDXGIAdapter1_EnumOutputs(Adapter, 0, &Output) != S_OK)
        return;
    Table = (IDXGIOutputVtbl *)Output->lpVtbl;
    if (!TheirWait && VirtualProtect(&Table->WaitForVBlank, sizeof(void *), PAGE_READWRITE, &Old))
    {
        TheirWait = Table->WaitForVBlank;
        InterlockedExchangePointer((void **)&Table->WaitForVBlank, WaitForVBlank);
        VirtualProtect(&Table->WaitForVBlank, sizeof(void *), Old, &Old);
    }
    IDXGIOutput_Release(Output);
}

/*
 * Chromium without a GPU paints by itself and wants a software device (WARP), for one thread, only to hand the pictures over: it gets LiberNT's,
 * with a factory of DXVK's in its hand. A swap chain for such a device is made by LiberNT's factory. Other software devices stay DXVK's: Firefox
 * asks for one when it does not know the graphics driver, and draws on the GPU by it.
 */
HRESULT dxgi_factory_create(REFIID riid, void **factory, BOOL extended, unsigned int flags);
static HRESULT (WINAPI *TheirSwapChain)(IDXGIFactory2 *, IUnknown *, DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **);
static HRESULT (WINAPI *TheirForHwnd)(IDXGIFactory2 *, IUnknown *, HWND, const DXGI_SWAP_CHAIN_DESC1 *, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *,
                                      IDXGIOutput *, IDXGISwapChain1 **);
static HRESULT (WINAPI *TheirForComposition)(IDXGIFactory2 *, IUnknown *, const DXGI_SWAP_CHAIN_DESC1 *, IDXGIOutput *, IDXGISwapChain1 **);

static IDXGIFactory2 *OwnFactoryFor(IUnknown *Device)
{
    IDXGIFactory2 *Own = NULL;
    IUnknown *Mark;

    if (!Device || FAILED(IUnknown_QueryInterface(Device, &IID_IWineDXGISwapChainFactory, (void **)&Mark)))
        return NULL;
    IUnknown_Release(Mark);
    return SUCCEEDED(dxgi_factory_create(&IID_IDXGIFactory2, (void **)&Own, TRUE, 0)) ? Own : NULL;
}

static HRESULT WINAPI SwapChain(IDXGIFactory2 *Factory, IUnknown *Device, DXGI_SWAP_CHAIN_DESC *Desc, IDXGISwapChain **Out)
{
    IDXGIFactory2 *Own = OwnFactoryFor(Device);
    HRESULT Result;

    if (!Own)
        return TheirSwapChain(Factory, Device, Desc, Out);
    Result = IDXGIFactory2_CreateSwapChain(Own, Device, Desc, Out);
    IDXGIFactory2_Release(Own);
    return Result;
}

/* the output they name is DXVK's, which LiberNT's factory does not know: it finds the window's own */
static HRESULT WINAPI ForHwnd(IDXGIFactory2 *Factory, IUnknown *Device, HWND Window, const DXGI_SWAP_CHAIN_DESC1 *Desc,
                              const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *Full, IDXGIOutput *Output, IDXGISwapChain1 **Out)
{
    IDXGIFactory2 *Own = OwnFactoryFor(Device);
    HRESULT Result;

    if (!Own)
        return TheirForHwnd(Factory, Device, Window, Desc, Full, Output, Out);
    Result = IDXGIFactory2_CreateSwapChainForHwnd(Own, Device, Window, Desc, Full, NULL, Out);
    IDXGIFactory2_Release(Own);
    return Result;
}

static HRESULT WINAPI ForComposition(IDXGIFactory2 *Factory, IUnknown *Device, const DXGI_SWAP_CHAIN_DESC1 *Desc, IDXGIOutput *Output,
                                     IDXGISwapChain1 **Out)
{
    IDXGIFactory2 *Own = OwnFactoryFor(Device);
    HRESULT Result;

    if (!Own)
        return TheirForComposition(Factory, Device, Desc, Output, Out);
    Result = IDXGIFactory2_CreateSwapChainForComposition(Own, Device, Desc, NULL, Out);
    IDXGIFactory2_Release(Own);
    return Result;
}

static void Replace(void *Slot, void *Theirs, void *Ours)
{
    DWORD Old;

    if (!VirtualProtect(Slot, sizeof(void *), PAGE_READWRITE, &Old))
        return;
    *(void **)Theirs = *(void **)Slot;
    InterlockedExchangePointer((void **)Slot, Ours);
    VirtualProtect(Slot, sizeof(void *), Old, &Old);
}

static void SetSwapChains(IDXGIFactory1 *Factory)
{
    IDXGIFactory2 *Factory2;
    IDXGIFactory2Vtbl *Table;

    if (TheirSwapChain || FAILED(IDXGIFactory1_QueryInterface(Factory, &IID_IDXGIFactory2, (void **)&Factory2)))
        return;
    Table = (IDXGIFactory2Vtbl *)Factory2->lpVtbl;
    Replace(&Table->CreateSwapChain, &TheirSwapChain, SwapChain);
    Replace(&Table->CreateSwapChainForHwnd, &TheirForHwnd, ForHwnd);
    Replace(&Table->CreateSwapChainForComposition, &TheirForComposition, ForComposition);
    IDXGIFactory2_Release(Factory2);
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
        if (Found)
        {
            SetWait(Adapter);
            SetSwapChains(Factory);
        }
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
    if (lstrcmpiW(Want, L"dxvk") && LinksToD3D12())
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

/*
 * Microsoft's library for window frames (Windows App SDK) draws with a device of its own by DirectComposition, which is LiberNT's and takes no
 * other's; and see SwapChain above (Always). For such a call this is TRUE, and LiberNT's Direct3D is what this thread gets until the call with NULL.
 */
BOOL WINAPI LiberoxsKeepOwn(const void *Caller, BOOL Always)
{
    WCHAR Path[MAX_PATH * 2];
    HMODULE Module;
    WCHAR *Name;

    if (!Caller)
    {
        TlsSetValue(Inside, NULL);
        return FALSE;
    }
    if (IsInside())
        return FALSE;
    InitOnceExecuteOnce(&Once, Decide, NULL, NULL);
    if (Dxgi && Always)
    {
        TlsSetValue(Inside, (void *)1);
        return TRUE;
    }
    if (!Dxgi || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (const WCHAR *)Caller, &Module))
        return FALSE;
#ifdef __arm64ec__
    {
        /* a call from Intel code comes through a thunk in d3d11.dll: the caller is the first on the stack that is neither it nor this library */
        void *Frames[12];
        USHORT i, Count = RtlCaptureStackBackTrace(0, ARRAYSIZE(Frames), Frames, NULL);
        HMODULE D3d11 = GetModuleHandleW(L"d3d11.dll"), Own = GetModuleHandleW(L"dxgi.dll"), Other;

        for (i = 0; (Module == D3d11 || Module == Own) && i < Count; ++i)
        {
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (const WCHAR *)Frames[i], &Other))
                Module = Other;
        }
    }
#endif
    if (!GetModuleFileNameW(Module, Path, ARRAYSIZE(Path)))
        return FALSE;
    Path[ARRAYSIZE(Path) - 1] = 0;
    Name = wcsrchr(Path, L'\\');
    if (_wcsnicmp(Name ? Name + 1 : Path, L"Microsoft.UI.", 13))
        return FALSE;
    TlsSetValue(Inside, (void *)1);
    return TRUE;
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
