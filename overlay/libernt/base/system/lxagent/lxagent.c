/*
 * PROJECT:     liberoxs (LiberNT's kernel in a macOS process)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     lxagent.exe: what the Mac and Windows share while a window is
 *              open: the clipboard, the size of the screen, the keyboard's
 *              layout, files and web addresses to open
 *
 * Started for the user by userinit, or by winlogon with -r: then it also runs
 * the one program of `liberoxs --window` and ends with it. `lxagent -l ADDRESS`
 * opens a web address in the Mac's browser. The host
 * (host/kagent.c, a macOS process outside Windows) is called with
 * `brk #0x5ec8`; the kernel's input driver sets the event \LiberoxsHost when
 * the host has a message.
 */

#define COBJMACROS
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <winver.h>
#include <winternl.h>
#include <libernt/dwmframe.h>
#include <libernt/lxscreens.h>
#include "../lxcon/lxlogon.h"

NTSTATUS NTAPI NtOpenEvent(PHANDLE Handle, ACCESS_MASK Access, POBJECT_ATTRIBUTES Attributes);

#define HOST_COMMAND 4
#define HOST_TAKE    16
#define HOST_GIVE    17
#define HOST_SCREEN  18
#define HOST_END     19
#define HOST_FOLDER  20
#define HOST_PIXELS  21
#define HOST_LEFT    22
#define HOST_USER    38

/* kinds of message: host/kagent.h */
#define AGENT_TEXT    1
#define AGENT_PICTURE 2
#define AGENT_SCREEN  3
#define AGENT_OPEN    4
#define AGENT_LINK    5
#define AGENT_HELLO   6
#define AGENT_LAYOUT  7
#define AGENT_DROP    8
#define AGENT_FILES   9
#define AGENT_SHUTDOWN 10
#define AGENT_TERMINAL 11
#define AGENT_RUN     12
#define AGENT_WANT    13
#define AGENT_WINDOWS 14
#define AGENT_FRONT   15
#define AGENT_PROGRAM 16
#define AGENT_CLOSE   17
#define AGENT_PLACE_WINDOW 40
#define AGENT_CLOSE_WINDOW 41
#define AGENT_SMALL   18
#define AGENT_SCREENS 19
#define AGENT_MENU    20
#define AGENT_STARTED 21

#define PIECE 65536

static HWND Window;
static DWORD OwnChange;     /* the clipboard's sequence number after our own change */
static BYTE *Piece;         /* what the host reads and writes directly */

static LONG64 host(ULONG64 op, ULONG64 a, ULONG64 b, ULONG64 c, ULONG64 d, ULONG64 *second, ULONG64 *third)
{
    register ULONG64 x0 __asm__("x0") = op;
    register ULONG64 x1 __asm__("x1") = a;
    register ULONG64 x2 __asm__("x2") = b;
    register ULONG64 x3 __asm__("x3") = c;
    register ULONG64 x4 __asm__("x4") = d;
    __asm__ volatile("brk #0x5ec8" : "+r"(x0), "+r"(x1), "+r"(x2) : "r"(x3), "r"(x4) : "memory");
    if (second) *second = x1;
    if (third) *third = x2;
    return (LONG64)x0;
}

/* the host cannot bring in a page: all of the piece has to be there, and writable */
static void TouchPiece(void)
{
    ULONG at;

    for (at = 0; at < PIECE; at += 4096)
        ((volatile BYTE *)Piece)[at] = Piece[at];
}

static void Give(ULONG kind, const void *data, SIZE_T bytes)
{
    const BYTE *from = data;

    do
    {
        SIZE_T n = bytes < PIECE ? bytes : PIECE;

        CopyMemory(Piece, from, n);
        while (host(HOST_GIVE, (ULONG64)Piece, n, kind, n == bytes, NULL, NULL) == 0)
            TouchPiece();
        from += n;
        bytes -= n;
    } while (bytes);
}

/* the host's next message, or NULL; with two zero bytes after it; HeapFree it */
static BYTE *Take(ULONG *kind, SIZE_T *bytes)
{
    BYTE *message = NULL;
    SIZE_T have = 0;

    for (;;)
    {
        ULONG64 type, left;
        LONG64 got = host(HOST_TAKE, (ULONG64)Piece, PIECE, 0, 0, &type, &left);

        if (got < 0)
        {
            TouchPiece();
            continue;
        }
        if (!type)
            return NULL;
        if (!have)
            message = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, got + left + 2);
        if (message)
            CopyMemory(message + have, Piece, got);
        have += got;
        if (!left)
        {
            *kind = (ULONG)type;
            *bytes = have;
            if (message)
                return message;
            have = 0;    /* no memory for it: the next one */
        }
    }
}

/* another program may have the clipboard open for a moment */
static BOOL OpenClipboardSoon(void)
{
    int tries;

    for (tries = 0; tries < 50; tries++)
    {
        if (OpenClipboard(Window))
            return TRUE;
        Sleep(10);
    }
    return FALSE;
}

static void SetClipboard(UINT format, HGLOBAL data)
{
    if (!OpenClipboardSoon())
    {
        GlobalFree(data);
        return;
    }
    EmptyClipboard();
    if (!SetClipboardData(format, data))
        GlobalFree(data);
    CloseClipboard();
    OwnChange = GetClipboardSequenceNumber();
}

/* the Mac's text: its line ends become Windows' */
static void TextFromMac(const WCHAR *text, SIZE_T count)
{
    SIZE_T i, n = 0;
    HGLOBAL data;
    WCHAR *to;

    for (i = 0; i < count; i++)
        n += (text[i] == L'\n' && (!i || text[i - 1] != L'\r')) ? 2 : 1;
    data = GlobalAlloc(GMEM_MOVEABLE, (n + 1) * sizeof(WCHAR));
    if (!data)
        return;
    to = GlobalLock(data);
    for (i = 0; i < count; i++)
    {
        if (text[i] == L'\n' && (!i || text[i - 1] != L'\r'))
            *to++ = L'\r';
        *to++ = text[i];
    }
    *to = 0;
    GlobalUnlock(data);
    SetClipboard(CF_UNICODETEXT, data);
}

/* a BMP file is a 14-byte header before what the clipboard calls a DIB */
#define BMP_HEADER 14

static void PictureFromMac(const BYTE *bmp, SIZE_T bytes)
{
    HGLOBAL data;

    if (bytes <= BMP_HEADER + sizeof(BITMAPINFOHEADER))
        return;
    data = GlobalAlloc(GMEM_MOVEABLE, bytes - BMP_HEADER);
    if (!data)
        return;
    CopyMemory(GlobalLock(data), bmp + BMP_HEADER, bytes - BMP_HEADER);
    GlobalUnlock(data);
    SetClipboard(CF_DIB, data);
}

/*
 * Files copied in Windows. The Mac cannot read Windows' disk, so they are copied to a
 * folder of the Mac (HOST_FOLDER), and those are what its clipboard gets. A few small
 * ones at once; more when the user turns to the Mac (AGENT_WANT), with Windows' own
 * window for the progress: most copies stay within Windows, and need none of this.
 */
#define SMALL_BYTES (64u << 20)
#define SMALL_FILES 1000
#define WM_COPIED (WM_APP + 1)

typedef struct
{
    LONG number;        /* which copy: a later one makes this one stale */
    BOOL shown;         /* with a window, however large */
    WCHAR *files;       /* each with a 0, and one more */
    WCHAR *result;      /* the same on the Mac's drive, or NULL */
    SIZE_T characters;  /* of result */
} JOB;

static LONG CopyNumber;
static WCHAR *Waiting;  /* files to copy out when the Mac wants them */
static BOOL Wanted;     /* it does already */

static BOOL IsSmall(const WCHAR *path, ULONG64 *bytes, ULONG *files)
{
    WCHAR *inside;
    WIN32_FIND_DATAW found;
    HANDLE find = FindFirstFileW(path, &found);
    BOOL fits = TRUE;

    if (find == INVALID_HANDLE_VALUE)
        return TRUE;
    FindClose(find);
    *bytes += ((ULONG64)found.nFileSizeHigh << 32) + found.nFileSizeLow;
    if (++*files > SMALL_FILES || *bytes > SMALL_BYTES)
        return FALSE;
    if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return TRUE;
    inside = HeapAlloc(GetProcessHeap(), 0, (lstrlenW(path) + MAX_PATH + 2) * sizeof(WCHAR));
    if (!inside)
        return FALSE;
    wsprintfW(inside, L"%s\\*", path);
    find = FindFirstFileW(inside, &found);
    if (find != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (!lstrcmpW(found.cFileName, L".") || !lstrcmpW(found.cFileName, L".."))
                continue;
            lstrcpyW(inside + lstrlenW(path) + 1, found.cFileName);
            fits = IsSmall(inside, bytes, files);
        } while (fits && FindNextFileW(find, &found));
        FindClose(find);
    }
    HeapFree(GetProcessHeap(), 0, inside);
    return fits;
}

static BOOL AllSmall(const WCHAR *files)
{
    ULONG64 bytes = 0;
    ULONG count = 0;

    for (; *files; files += lstrlenW(files) + 1)
        if (!IsSmall(files, &bytes, &count))
            return FALSE;
    return TRUE;
}

/* what lies in the folder now, as a list */
static void ListFolder(const WCHAR *folder, JOB *job)
{
    WCHAR pattern[256];
    WIN32_FIND_DATAW found;
    HANDLE find;
    SIZE_T room = 0, need;

    wsprintfW(pattern, L"%s\\*", folder);
    find = FindFirstFileW(pattern, &found);
    if (find == INVALID_HANDLE_VALUE)
        return;
    do
    {
        if (!lstrcmpW(found.cFileName, L".") || !lstrcmpW(found.cFileName, L".."))
            continue;
        need = job->characters + lstrlenW(folder) + lstrlenW(found.cFileName) + 3;
        if (need > room)
        {
            WCHAR *more;

            room = need * 2;
            more = job->result ? HeapReAlloc(GetProcessHeap(), 0, job->result, room * sizeof(WCHAR))
                               : HeapAlloc(GetProcessHeap(), 0, room * sizeof(WCHAR));
            if (!more)
                break;
            job->result = more;
        }
        lstrcpyW(job->result + job->characters, folder);
        lstrcatW(job->result + job->characters, L"\\");
        lstrcatW(job->result + job->characters, found.cFileName);
        job->characters += lstrlenW(job->result + job->characters) + 1;
    } while (FindNextFileW(find, &found));
    FindClose(find);
}

static DWORD WINAPI CopyOut(PVOID given)
{
    JOB *job = given;
    static __declspec(align(4096)) WCHAR page[2][2048];    /* the host writes it: quiet and shown may run together */
    WCHAR *folder = page[job->shown];
    SHFILEOPSTRUCTW copy = { 0 };
    LONG64 got = 0;

    OleInitialize(NULL);
    if (job->shown || AllSmall(job->files))
    {
        do
            ZeroMemory(page[job->shown], sizeof(page[0]));
        while ((got = host(HOST_FOLDER, (ULONG64)folder, 1024, 0, 0, NULL, NULL)) < 0);
    }
    if (got > 0)
    {
        copy.wFunc = FO_COPY;
        copy.pFrom = job->files;
        copy.pTo = folder;      /* two 0s after it: the page was empty */
        copy.fFlags = FOF_RENAMEONCOLLISION | FOF_NOCONFIRMMKDIR;
        if (!job->shown)
            copy.fFlags |= FOF_SILENT | FOF_NOCONFIRMATION | FOF_NOERRORUI;
        if (!SHFileOperationW(&copy) && !copy.fAnyOperationsAborted)
            ListFolder(folder, job);
    }
    OleUninitialize();
    PostMessageW(Window, WM_COPIED, 0, (LPARAM)job);
    return 0;
}

static void StartCopy(WCHAR *files, BOOL shown)
{
    JOB *job = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*job));
    HANDLE thread;

    if (job)
    {
        job->number = CopyNumber;
        job->shown = shown;
        job->files = files;
        thread = CreateThread(NULL, 0, CopyOut, job, 0, NULL);
        if (thread)
        {
            CloseHandle(thread);
            return;
        }
        HeapFree(GetProcessHeap(), 0, job);
    }
    HeapFree(GetProcessHeap(), 0, files);
}

/* the last copy counts, whatever it is */
static void ForgetFiles(void)
{
    CopyNumber++;
    Wanted = FALSE;
    if (Waiting)
        HeapFree(GetProcessHeap(), 0, Waiting);
    Waiting = NULL;
}

static void MacWantsFiles(void)
{
    WCHAR *files = Waiting;

    Wanted = TRUE;
    Waiting = NULL;
    if (files)
        StartCopy(files, TRUE);
}

static void Copied(JOB *job)
{
    if (job->number == CopyNumber && job->result)
        Give(AGENT_FILES, job->result, job->characters * sizeof(WCHAR));
    else if (job->number == CopyNumber && !job->shown)
    {
        /* too much to do unasked, or one could not be read: later, with a window that says so */
        Give(AGENT_FILES, L"", 0);
        Waiting = job->files;
        job->files = NULL;
        if (Wanted)
            MacWantsFiles();
    }
    if (job->files)
        HeapFree(GetProcessHeap(), 0, job->files);
    if (job->result)
        HeapFree(GetProcessHeap(), 0, job->result);
    HeapFree(GetProcessHeap(), 0, job);
}

/* the clipboard is open and has files */
static void FilesToMac(HDROP drop)
{
    WCHAR letter = (WCHAR)host(HOST_FOLDER, 0, 0, 0, 0, NULL, NULL), *files;
    UINT count = DragQueryFileW(drop, 0xFFFFFFFF, NULL, 0), i;
    SIZE_T room = 1, at = 0;
    BOOL there = TRUE;

    if (!letter || !count)
        return;
    for (i = 0; i < count; i++)
        room += DragQueryFileW(drop, i, NULL, 0) + 1;
    files = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, room * sizeof(WCHAR));
    if (!files)
        return;
    for (i = 0; i < count; i++)
    {
        UINT length = DragQueryFileW(drop, i, files + at, (UINT)(room - at));

        if (!length)
            continue;
        if ((files[at] & ~0x20) != letter)
            there = FALSE;
        at += length + 1;
    }
    if (there)
    {
        /* they are the Mac's own: nothing to copy */
        Give(AGENT_FILES, files, at * sizeof(WCHAR));
        HeapFree(GetProcessHeap(), 0, files);
    }
    else
        StartCopy(files, FALSE);
}

/* something was copied in Windows */
static void ClipboardToMac(void)
{
    HANDLE data;
    BYTE *out = NULL;
    SIZE_T bytes = 0;
    ULONG kind = 0;

    ForgetFiles();
    if (GetClipboardSequenceNumber() == OwnChange)
        return;
    if (!IsClipboardFormatAvailable(CF_HDROP) && !IsClipboardFormatAvailable(CF_UNICODETEXT) && !IsClipboardFormatAvailable(CF_DIB))
        return;
    if (!OpenClipboardSoon())
        return;
    if ((data = GetClipboardData(CF_HDROP)) != NULL)
        FilesToMac(data);
    else if ((data = GetClipboardData(CF_UNICODETEXT)) != NULL)
    {
        const WCHAR *text = GlobalLock(data);
        SIZE_T most = GlobalSize(data) / sizeof(WCHAR), i, n = 0;

        if (text && (out = HeapAlloc(GetProcessHeap(), 0, most * sizeof(WCHAR) + 1)) != NULL)
        {
            for (i = 0; i < most && text[i]; i++)
                if (text[i] != L'\r' || i + 1 == most || text[i + 1] != L'\n')
                    ((WCHAR *)out)[n++] = text[i];
            bytes = n * sizeof(WCHAR);
            kind = AGENT_TEXT;
        }
        if (text)
            GlobalUnlock(data);
    }
    else if ((data = GetClipboardData(CF_DIB)) != NULL)
    {
        const BITMAPINFOHEADER *dib = GlobalLock(data);
        SIZE_T size = GlobalSize(data);

        if (dib && size > sizeof(*dib) && (out = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, size + BMP_HEADER)) != NULL)
        {
            ULONG colors = dib->biClrUsed;

            if (!colors && dib->biBitCount <= 8)
                colors = 1u << dib->biBitCount;
            if (dib->biCompression == BI_BITFIELDS && dib->biSize == sizeof(*dib))
                colors += 3;    /* the three masks */
            bytes = size + BMP_HEADER;
            out[0] = 'B';
            out[1] = 'M';
            *(UNALIGNED DWORD *)(out + 2) = (DWORD)bytes;
            *(UNALIGNED DWORD *)(out + 10) = BMP_HEADER + dib->biSize + colors * 4;
            CopyMemory(out + BMP_HEADER, dib, size);
            kind = AGENT_PICTURE;
        }
        if (dib)
            GlobalUnlock(data);
    }
    CloseClipboard();
    if (kind)
        Give(kind, out, bytes);
    if (out)
        HeapFree(GetProcessHeap(), 0, out);
}

/* ---- the screen's size: the Mac window's ---- */

static DWORD WantWidth, WantHeight, SizeTries;
#define TIMER_SIZE 1

static void SetSize(void)
{
    DEVMODEW mode = { 0 };

    KillTimer(Window, TIMER_SIZE);
    if (!WantWidth || (GetSystemMetrics(SM_CXSCREEN) == (int)WantWidth && GetSystemMetrics(SM_CYSCREEN) == (int)WantHeight))
        return;
    if (!host(HOST_SCREEN, WantWidth, WantHeight, 0, 0, NULL, NULL))
        return;
    mode.dmSize = sizeof(mode);
    mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
    mode.dmPelsWidth = WantWidth;
    mode.dmPelsHeight = WantHeight;
    /* not while the logon screen or a UAC prompt is in front: again later */
    if (ChangeDisplaySettingsExW(NULL, &mode, NULL, 0, NULL) != DISP_CHANGE_SUCCESSFUL && SizeTries++ < 60)
        SetTimer(Window, TIMER_SIZE, 1000, NULL);
}

/* ---- the keyboard's layout: the Mac's ---- */

static BOOL CALLBACK TellLayout(HWND window, LPARAM layout)
{
    PostMessageW(window, WM_INPUTLANGCHANGEREQUEST, 0, layout);
    return TRUE;
}

static void UseLayout(DWORD number)
{
    WCHAR name[KL_NAMELENGTH];
    HKL layout;

    wsprintfW(name, L"%08lX", number);
    layout = LoadKeyboardLayoutW(name, KLF_ACTIVATE | KLF_SUBSTITUTE_OK);
    if (!layout)
        return;
    SystemParametersInfoW(SPI_SETDEFAULTINPUTLANG, 0, &layout, SPIF_SENDCHANGE);
    EnumWindows(TellLayout, (LPARAM)layout);
}

/* ---- files of the Mac ---- */

/* the shell's data object for files, given as paths with a 0 after each: those in the first one's folder */
static IDataObject *FilesObject(const WCHAR *paths, SIZE_T count)
{
    LPITEMIDLIST full[256];
    LPCITEMIDLIST child[256];
    IShellFolder *folder = NULL, *other;
    IDataObject *object = NULL;
    const WCHAR *path = paths, *end = paths + count;
    WCHAR first[MAX_PATH * 4] = L"", parent[MAX_PATH * 4];
    UINT files = 0, i;

    for (; path < end && *path && files < ARRAYSIZE(full); path += lstrlenW(path) + 1)
    {
        lstrcpynW(parent, path, ARRAYSIZE(parent));
        PathRemoveFileSpecW(parent);
        if (!files)
            lstrcpynW(first, parent, ARRAYSIZE(first));
        else if (lstrcmpiW(first, parent))
            continue;
        if (FAILED(SHParseDisplayName(path, NULL, &full[files], 0, NULL)))
            continue;
        if (FAILED(SHBindToParent(full[files], &IID_IShellFolder, (void **)&other, &child[files])))
        {
            CoTaskMemFree(full[files]);
            continue;
        }
        if (folder)
            IShellFolder_Release(other);
        else
            folder = other;
        files++;
    }
    if (files)
        IShellFolder_GetUIObjectOf(folder, NULL, files, child, &IID_IDataObject, NULL, (void **)&object);
    for (i = 0; i < files; i++)
        CoTaskMemFree(full[i]);
    if (folder)
        IShellFolder_Release(folder);
    return object;
}

static void CopyFiles(const WCHAR *paths, SIZE_T count)
{
    IDataObject *object = FilesObject(paths, count);

    if (!object)
        return;
    if (SUCCEEDED(OleSetClipboard(object)))
    {
        OleFlushClipboard();
        OwnChange = GetClipboardSequenceNumber();
    }
    IDataObject_Release(object);
}

/*
 * A drop: the mouse button went up on the Mac, where the pointer is. To the
 * window there it is an ordinary drag that ends at once.
 */
static int Asked;

static HRESULT STDMETHODCALLTYPE SourceQueryInterface(IDropSource *self, REFIID id, void **object)
{
    if (IsEqualIID(id, &IID_IUnknown) || IsEqualIID(id, &IID_IDropSource))
    {
        *object = self;
        return S_OK;
    }
    *object = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE SourceAddRef(IDropSource *self)
{
    (void)self;
    return 2;
}

static ULONG STDMETHODCALLTYPE SourceRelease(IDropSource *self)
{
    (void)self;
    return 1;
}

static HRESULT STDMETHODCALLTYPE SourceContinue(IDropSource *self, BOOL escape, DWORD keys)
{
    (void)self;
    (void)escape;
    (void)keys;
    return Asked++ ? DRAGDROP_S_DROP : S_OK;
}

static HRESULT STDMETHODCALLTYPE SourceFeedback(IDropSource *self, DWORD effect)
{
    (void)self;
    (void)effect;
    return DRAGDROP_S_USEDEFAULTCURSORS;
}

static IDropSourceVtbl SourceMethods =
    { SourceQueryInterface, SourceAddRef, SourceRelease, SourceContinue, SourceFeedback };
static IDropSource Source = { &SourceMethods };

static void DropFiles(const WCHAR *paths, SIZE_T count)
{
    IDataObject *object;
    DWORD effect = DROPEFFECT_NONE;
    POINT at;
    HWND target;
    int i;

    Sleep(50);    /* the pointer is on its way there, as a mouse's */
    GetCursorPos(&at);
    target = WindowFromPoint(at);
    if (target)
        SetForegroundWindow(GetAncestor(target, GA_ROOT));
    /* a window that takes files the old way */
    while (target && !(GetWindowLongW(target, GWL_EXSTYLE) & WS_EX_ACCEPTFILES) && !GetPropW(target, L"OleDropTargetInterface"))
        target = GetParent(target);
    if (target && !GetPropW(target, L"OleDropTargetInterface"))
    {
        HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + (count + 2) * sizeof(WCHAR));
        DROPFILES *drop = memory ? GlobalLock(memory) : NULL;

        if (!drop)
            return;
        drop->pFiles = sizeof(*drop);
        drop->fWide = TRUE;
        drop->pt = at;
        ScreenToClient(target, &drop->pt);
        CopyMemory(drop + 1, paths, count * sizeof(WCHAR));
        GlobalUnlock(memory);
        if (!PostMessageW(target, WM_DROPFILES, (WPARAM)memory, 0))
            GlobalFree(memory);
        return;
    }
    object = FilesObject(paths, count);
    if (!object)
        return;
    Asked = 0;
    for (i = 0; i < 4; i++)    /* DoDragDrop looks again at each message of the mouse */
        PostThreadMessageW(GetCurrentThreadId(), WM_MOUSEMOVE, 0, 0);
    DoDragDrop(object, &Source, DROPEFFECT_COPY | DROPEFFECT_LINK, &effect);
    IDataObject_Release(object);
}

static void Open(const WCHAR *path)
{
    WCHAR folder[MAX_PATH * 4];

    lstrcpynW(folder, path, ARRAYSIZE(folder));
    PathRemoveFileSpecW(folder);
    ShellExecuteW(NULL, NULL, path, NULL, folder, SW_SHOWNORMAL);
}

/* ---- web addresses: the Mac's browser, until Windows has one ---- */

static void TakeLinks(void)
{
    static const WCHAR *const scheme[] = { L"http", L"https" };
    WCHAR key[128], command[MAX_PATH * 2], own[MAX_PATH + 16], module[MAX_PATH];
    DWORD size;
    HKEY handle;
    int i;

    GetModuleFileNameW(NULL, module, MAX_PATH);
    wsprintfW(own, L"\"%s\" -l \"%%1\"", module);
    for (i = 0; i < 2; i++)
    {
        BOOL chosen, mine;

        /* the user's own choice of a browser */
        wsprintfW(key, L"Software\\Microsoft\\Windows\\Shell\\Associations\\UrlAssociations\\%s\\UserChoice", scheme[i]);
        size = sizeof(command);
        chosen = RegGetValueW(HKEY_CURRENT_USER, key, L"ProgId", RRF_RT_REG_SZ, NULL, command, &size) == ERROR_SUCCESS;
        /* what Windows would run: its Internet Explorer has no engine */
        wsprintfW(key, L"%s\\shell\\open\\command", scheme[i]);
        size = sizeof(command);
        command[0] = 0;
        RegGetValueW(HKEY_CLASSES_ROOT, key, NULL, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, NULL, command, &size);
        mine = StrStrIW(command, L"lxagent.exe") != NULL;
        wsprintfW(key, L"Software\\Classes\\%s\\shell\\open\\command", scheme[i]);
        if (mine && chosen)
            RegDeleteTreeW(HKEY_CURRENT_USER, key);
        else if (!mine && !chosen && (!command[0] || StrStrIW(command, L"iexplore.exe")) &&
                 RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, NULL, 0, KEY_SET_VALUE, NULL, &handle, NULL) == ERROR_SUCCESS)
        {
            RegSetValueExW(handle, NULL, 0, REG_SZ, (const BYTE *)own, (lstrlenW(own) + 1) * sizeof(WCHAR));
            RegCloseKey(handle);
        }
    }
}

static void OpenOnMac(const WCHAR *arguments)
{
    char address[8192];
    int n;

    while (*arguments == L' ' || *arguments == L'"')
        arguments++;
    n = WideCharToMultiByte(CP_UTF8, 0, arguments, -1, address, sizeof(address), NULL, NULL) - 1;
    while (n > 0 && (address[n - 1] == '"' || address[n - 1] == ' '))
        n--;
    if (n > 0)
        Give(AGENT_LINK, address, n);
}

/* a program for a Mac terminal, as this user and from the user's folder */
static WCHAR line[32];

static int Empty;           /* how many times in a row there was no window, twice a second */
static int Patience = 4;    /* and how many are the end: more while a program is still to show its first */

/* the host says so where the program was asked for: in the terminal, or an app of the Mac's */
static void TellStarted(const WCHAR *command, DWORD error)
{
    struct { DWORD Error; WCHAR Command[256]; } told = { error };

    lstrcpynW(told.Command, command, ARRAYSIZE(told.Command));
    Give(AGENT_STARTED, &told, sizeof(told));
}

/* a command line; else what the shell knows by that name (App Paths), a document or a folder. The process may be NULL then */
static DWORD StartProcess(WCHAR *command, const WCHAR *folder, HANDLE *process)
{
    STARTUPINFOW startup = { sizeof(startup) };
    PROCESS_INFORMATION made;
    SHELLEXECUTEINFOW shell = { sizeof(shell) };
    WCHAR *copy = StrDupW(command), *file;    /* CreateProcessW writes in it */
    DWORD error;

    *process = NULL;
    startup.lpDesktop = (LPWSTR)L"WinSta0\\Default";
    if (CreateProcessW(NULL, command, NULL, NULL, FALSE, 0, NULL, folder, &startup, &made))
    {
        CloseHandle(made.hThread);
        *process = made.hProcess;
        LocalFree(copy);
        return 0;
    }
    error = GetLastError();
    if (copy)
    {
        file = copy;
        while (*file == L' ')
            file++;
        shell.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
        shell.lpParameters = PathGetArgsW(file);
        PathRemoveArgsW(file);
        PathUnquoteSpacesW(file);
        shell.lpFile = file;
        shell.lpDirectory = folder;
        shell.nShow = SW_SHOWNORMAL;
        if (*file && ShellExecuteExW(&shell))
        {
            *process = shell.hProcess;
            error = 0;
        }
        LocalFree(copy);
    }
    return error;
}

static void Start(WCHAR *command)
{
    WCHAR home[MAX_PATH];
    DWORD length = GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH), error;
    HANDLE process;

    error = StartProcess(command, length && length < MAX_PATH ? home : NULL, &process);
    TellStarted(command, error);
    if (error)
        return;
    Empty = 0;
    Patience = 40;
    if (process)
        CloseHandle(process);
}

static void ShutDown(void)
{
    TOKEN_PRIVILEGES privileges = { 1 };
    HANDLE token;

    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token))
    {
        LookupPrivilegeValueW(NULL, SE_SHUTDOWN_NAME, &privileges.Privileges[0].Luid);
        privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        AdjustTokenPrivileges(token, FALSE, &privileges, 0, NULL, NULL);
        CloseHandle(token);
    }
    ExitWindowsEx(EWX_POWEROFF, SHTDN_REASON_FLAG_PLANNED);
}

static void StartTelling(void);
static void UseScreens(void);
static LX_SCREENS Screens;
static BOOL Telling;
static void ToFront(const DWORD *numbers, SIZE_T count);
static void CloseProgram(DWORD number);

static void FromMac(void)
{
    ULONG kind;
    SIZE_T bytes;
    BYTE *message;

    while ((message = Take(&kind, &bytes)) != NULL)
    {
        switch (kind)
        {
            case AGENT_TEXT:
                TextFromMac((const WCHAR *)message, bytes / sizeof(WCHAR));
                break;
            case AGENT_PICTURE:
                PictureFromMac(message, bytes);
                break;
            case AGENT_SCREEN:
                WantWidth = ((DWORD *)message)[0];
                WantHeight = ((DWORD *)message)[1];
                SizeTries = 0;
                SetSize();
                break;
            case AGENT_SCREENS:
                CopyMemory(&Screens, message, min(bytes, sizeof(Screens)));
                UseScreens();
                break;
            case AGENT_LAYOUT:
                UseLayout(*(DWORD *)message);
                break;
            case AGENT_OPEN:
                Open((const WCHAR *)message);
                break;
            case AGENT_FILES:
                CopyFiles((const WCHAR *)message, bytes / sizeof(WCHAR));
                break;
            case AGENT_DROP:
                DropFiles((const WCHAR *)message, bytes / sizeof(WCHAR));
                break;
            case AGENT_TERMINAL:
                wsprintfW(line, L"lxcon.exe -t %lu", *(DWORD *)message);
                Start(line);
                break;
            case AGENT_RUN:
                Start((WCHAR *)message);
                break;
            case AGENT_WANT:
                MacWantsFiles();
                break;
            case AGENT_WINDOWS:
                StartTelling();
                break;
            case AGENT_FRONT:
                if (bytes >= sizeof(DWORD))
                    ToFront((const DWORD *)message, bytes / sizeof(DWORD));
                break;
            case AGENT_CLOSE:
                CloseProgram(*(DWORD *)message);
                break;
            case AGENT_PLACE_WINDOW:
                if (bytes >= 6 * sizeof(DWORD))
                {
                    const LONG *move = (const LONG *)message;    /* struct agent_move */
                    HWND window = ULongToHandle(((const DWORD *)message)[0]);

                    if (move[1])
                        PostMessageW(window, WM_SYSCOMMAND, IsZoomed(window) ? SC_RESTORE : SC_MAXIMIZE, 0);
                    else
                        SetWindowPos(window, NULL, move[2], move[3], move[4], move[5], SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
                }
                break;
            case AGENT_CLOSE_WINDOW:
                PostMessageW(ULongToHandle(*(DWORD *)message), WM_SYSCOMMAND, SC_CLOSE, 0);
                break;
            case AGENT_SMALL:
                PostMessageW(ULongToHandle(*(DWORD *)message), WM_SYSCOMMAND, SC_MINIMIZE, 0);
                break;
            case AGENT_SHUTDOWN:
                ShutDown();
                break;
        }
        HeapFree(GetProcessHeap(), 0, message);
    }
}

/* ---- a window of the Mac's for each of Windows' ---- */

typedef struct    /* host/kagent.h, struct agent_window */
{
    DWORD Number;
    LONG X, Y, Width, Height;
    DWORD Is;
    DWORD Program;
    WCHAR Title[64];
} SEEN;
#define SEEN_MOST 128

static BOOL Changed;
static SEEN Now[SEEN_MOST], Told[SEEN_MOST];
static UINT NowCount, ToldCount = ~0u;

/* the programs that have had a window, by their file */
#define PROGRAMS 256
#define ICON_SIDE 256
static WCHAR *Programs[PROGRAMS];
static DWORD ProgramCount;

typedef struct    /* host/kagent.h, struct agent_program */
{
    DWORD Number;
    WCHAR Name[64];
    DWORD Side;
    BYTE Icon[ICON_SIDE * ICON_SIDE * 4];
} PROGRAM;

/* what the file says the program is called, else the file's own name */
static void NameOf(const WCHAR *path, WCHAR *name, int room)
{
    DWORD zero, bytes = GetFileVersionInfoSizeW(path, &zero);
    BYTE *info = bytes ? HeapAlloc(GetProcessHeap(), 0, bytes) : NULL;
    struct { WORD Language, CodePage; } *first;
    WCHAR *text, query[64];
    UINT length;

    lstrcpynW(name, PathFindFileNameW(path), room);
    PathRemoveExtensionW(name);
    if (info && GetFileVersionInfoW(path, 0, bytes, info) &&
        VerQueryValueW(info, L"\\VarFileInfo\\Translation", (void **)&first, &length) && length >= sizeof(*first))
    {
        wsprintfW(query, L"\\StringFileInfo\\%04x%04x\\FileDescription", first->Language, first->CodePage);
        if (VerQueryValueW(info, query, (void **)&text, &length) && length > 1 && *text)
            lstrcpynW(name, text, room);
    }
    if (info)
        HeapFree(GetProcessHeap(), 0, info);
}

static BOOL IconOf(const WCHAR *path, int index, BYTE *pixels)
{
    BITMAPINFO format = { { sizeof(BITMAPINFOHEADER), ICON_SIDE, -ICON_SIDE, 1, 32, BI_RGB } };
    HICON icon = NULL;
    HBITMAP bitmap;
    HDC dc;
    BYTE *bits;
    BOOL seen = FALSE;
    UINT id;
    SIZE_T at;

    if (PrivateExtractIconsW(path, index, ICON_SIDE, ICON_SIDE, &icon, &id, 1, 0) != 1 || !icon)
        return FALSE;
    dc = CreateCompatibleDC(NULL);
    bitmap = CreateDIBSection(dc, &format, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
    if (bitmap)
    {
        HGDIOBJ old = SelectObject(dc, bitmap);

        ZeroMemory(bits, ICON_SIDE * ICON_SIDE * 4);
        DrawIconEx(dc, 0, 0, icon, ICON_SIDE, ICON_SIDE, 0, NULL, DI_NORMAL);
        GdiFlush();
        CopyMemory(pixels, bits, ICON_SIDE * ICON_SIDE * 4);
        for (at = 3; at < ICON_SIDE * ICON_SIDE * 4 && !seen; at += 4)
            seen = pixels[at] != 0;
        /* an old icon has no transparency of its own: what it draws over white and over black alike is its */
        if (!seen)
        {
            memset(bits, 0xFF, ICON_SIDE * ICON_SIDE * 4);
            DrawIconEx(dc, 0, 0, icon, ICON_SIDE, ICON_SIDE, 0, NULL, DI_NORMAL);
            GdiFlush();
            for (at = 0; at < ICON_SIDE * ICON_SIDE * 4; at += 4)
                pixels[at + 3] = memcmp(pixels + at, bits + at, 3) ? 0 : 0xFF;
        }
        SelectObject(dc, old);
        DeleteObject(bitmap);
    }
    DeleteDC(dc);
    DestroyIcon(icon);
    return bitmap != NULL;
}

static DWORD ProgramOf(HWND window)
{
    static DWORD last, lastProgram;
    WCHAR path[MAX_PATH] = L"Windows";
    DWORD process = 0, length = MAX_PATH, i;
    SIZE_T bytes;
    HANDLE handle;
    PROGRAM *program;

    GetWindowThreadProcessId(window, &process);
    if (process == last)    /* (most have several windows) */
        return lastProgram;
    handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process);
    if (handle)
    {
        BOOL known = QueryFullProcessImageNameW(handle, 0, path, &length);

        CloseHandle(handle);
        if (!known)
        {
            lstrcpyW(path, L"Windows");
            handle = NULL;
        }
    }
    for (i = 0; i < ProgramCount && lstrcmpiW(Programs[i], path); i++)
        ;
    if (i == ProgramCount)
    {
        if (ProgramCount == PROGRAMS)
            return 0;
        Programs[i] = StrDupW(path);
        program = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*program) + sizeof(path));
        if (!Programs[i] || !program)
            return 0;
        ProgramCount++;
        program->Number = i;
        NameOf(path, program->Name, ARRAYSIZE(program->Name));
        /* Explorer's folder windows on their own (tools/liberoxs --app explorer): Explorer to the user */
        if (!lstrcmpiW(PathFindFileNameW(path), L"filebrowser.exe"))
        {
            WCHAR explorer[MAX_PATH];
            UINT windows = GetWindowsDirectoryW(explorer, MAX_PATH);

            lstrcpyW(program->Name, L"File Explorer");
            if (windows && windows < MAX_PATH - 16)
                lstrcatW(explorer, L"\\explorer.exe");
            if (IconOf(explorer, 0, program->Icon))
                program->Side = ICON_SIDE;
        }
        else if (IconOf(path, 0, program->Icon))
            program->Side = ICON_SIDE;
        bytes = program->Side ? sizeof(*program) : FIELD_OFFSET(PROGRAM, Icon);
        if (handle)    /* then its file, to start it by */
        {
            CopyMemory((BYTE *)program + bytes, path, lstrlenW(path) * sizeof(WCHAR));
            bytes += lstrlenW(path) * sizeof(WCHAR);
        }
        Give(AGENT_PROGRAM, program, bytes);
        HeapFree(GetProcessHeap(), 0, program);
    }
    last = process;
    lastProgram = i;
    return i;
}

static BOOL CALLBACK See(HWND window, LPARAM front)
{
    RECT screen = { GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN) }, common;    /* all of them */
    SEEN *seen = &Now[NowCount];
    LONG style = GetWindowLongW(window, GWL_STYLE), more = GetWindowLongW(window, GWL_EXSTYLE);
    BOOL iconic = IsIconic(window);
    RECT place;

    screen.right = screen.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
    screen.bottom = screen.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (NowCount == SEEN_MOST)
        return FALSE;
    if (!IsWindowVisible(window) || !GetWindowRect(window, &place) || IsRectEmpty(&place) || window == GetShellWindow())
        return TRUE;
    if (!iconic && !IntersectRect(&common, &place, &screen))
        return TRUE;
    ZeroMemory(seen, sizeof(*seen));
    seen->Program = ProgramOf(window);
    seen->Number = HandleToULong(window);
    seen->X = place.left;
    seen->Y = place.top;
    seen->Width = place.right - place.left;
    seen->Height = place.bottom - place.top;
    if (window == (HWND)front)
        seen->Is |= 1;
    else if ((more & (WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW)) || ((style & WS_POPUP) && (style & WS_CAPTION) != WS_CAPTION))
        seen->Is |= 2;
    if (iconic)
        seen->Is |= 4;
    /* a title bar that Windows draws itself, not the program: the Mac may put its own there */
    if (!iconic && !(seen->Is & 2) && (style & WS_CAPTION) == WS_CAPTION && !(more & WS_EX_TOOLWINDOW))
    {
        POINT origin = { 0, 0 };
        LONG caption = GetSystemMetrics(SM_CYCAPTION), border;

        ClientToScreen(window, &origin);
        border = origin.x - place.left;
        if (border >= 0 && border < 64 && origin.y - place.top >= caption && caption + border < 256)
            seen->Is |= (DWORD)(caption + border) << 8 | (DWORD)border << 16 | ((style & WS_THICKFRAME) ? 8 : 0);
    }
    InternalGetWindowText(window, seen->Title, ARRAYSIZE(seen->Title));
    NowCount++;
    return TRUE;
}

static void TellWindows(void)
{
    Changed = FALSE;
    NowCount = 0;
    EnumWindows(See, (LPARAM)GetForegroundWindow());
    if (NowCount == ToldCount && !memcmp(Now, Told, NowCount * sizeof(SEEN)))
        return;
    Give(AGENT_WINDOWS, Now, NowCount * sizeof(SEEN));
    CopyMemory(Told, Now, NowCount * sizeof(SEEN));
    ToldCount = NowCount;
}

static void CALLBACK SomethingChanged(HWINEVENTHOOK hook, DWORD event, HWND window, LONG object, LONG child, DWORD thread, DWORD time)
{
    if (window && object == OBJID_WINDOW)
        Changed = TRUE;
}

/* ---- each window's own pixels ----
 * win32k can keep every window's pixels apart, for a compositor. This process attaches as that and draws nothing:
 * the host copies what changed of each window (host/kscreen.c), and the Mac puts the windows together. */

DWORD_PTR NTAPI NtUserCallOneParam(DWORD_PTR Param, DWORD Routine);

typedef struct    /* host/kscreen.c, struct pixels */
{
    ULONG Number, Width, Height, Stride;
    ULONG Flags, Alpha, Key, ShapeCount;
    LONG Left, Top, Right, Bottom;    /* what changed */
    ULONG64 Pixels, Shape;
    ULONG Last, Zero;
} PIXELS;

typedef struct
{
    const BYTE *View;
    ULONG Generation, Touched, Flags, Alpha, ShapeSum;
    ULONGLONG Update, Number;
} SURFACE;

static SURFACE Surfaces[DWM_MAX_SURFACES];

/* the host needs the pages there; the first read of each brings it in */
static void TouchRows(const BYTE *view, ULONG stride, LONG top, LONG bottom)
{
    SIZE_T at;

    for (at = (SIZE_T)top * stride & ~(SIZE_T)4095; at < (SIZE_T)bottom * stride; at += 4096)
        (void)*(volatile const BYTE *)(view + at);
}

/* FALSE: try again at the next frame */
static BOOL GivePixels(const DWM_WIN *w, const RECTL *shapes)
{
    static __declspec(align(4096)) PIXELS p;
    SURFACE *s = &Surfaces[w->SurfaceId];
    BOOL whole = FALSE;
    LONG row, rows, bottom;
    ULONG i, sum = w->ShapeRectCount;
    LONG64 did;

    for (i = 0; i < w->ShapeRectCount * 4; i++)
        sum = sum * 31 + ((const ULONG *)(shapes + w->ShapeRectBase))[i];
    if (!s->View || s->Generation != w->Generation)
    {
        DWM_OPEN_SURFACE open = { w->SurfaceId, w->Generation, NULL };

        if (s->View)
            UnmapViewOfFile(s->View);
        s->View = NULL;
        if ((LONG)NtUserCallOneParam((DWORD_PTR)&open, DWM_ROUTINE_OPENSURFACE) < 0 || !open.hSection)
            return FALSE;
        s->View = MapViewOfFile(open.hSection, FILE_MAP_READ, 0, 0, 0);
        CloseHandle(open.hSection);
        if (!s->View)
            return FALSE;
        s->Generation = w->Generation;
        whole = TRUE;
    }
    if (s->Number != w->WindowHandle)
        whole = TRUE;
    if (!whole && s->Update == w->BaseUpdateId && s->Flags == w->LayerFlags && s->Alpha == w->Alpha && s->ShapeSum == sum)
        return TRUE;
    ZeroMemory(&p, sizeof(p));
    p.Number = (ULONG)w->WindowHandle;
    p.Width = w->cx;
    p.Height = w->cy;
    p.Stride = w->Stride;
    p.Flags = w->LayerFlags;
    p.Alpha = w->Alpha;
    p.Key = w->ColorKey;
    p.Shape = (ULONG64)(shapes + w->ShapeRectBase);
    p.ShapeCount = w->ShapeRectCount;
    p.Right = w->cx;
    bottom = w->cy;
    if (!whole && s->Update == w->BaseUpdateId)
        bottom = 0;    /* only how it is shown changed */
    else if (!whole && s->Update == w->BasePreviousUpdateId)
    {
        p.Left = max(0, w->BaseDirtyRect.left);
        p.Top = max(0, w->BaseDirtyRect.top);
        p.Right = min(w->cx, w->BaseDirtyRect.right);
        bottom = min(w->cy, w->BaseDirtyRect.bottom);
    }
    p.Pixels = (ULONG64)s->View;
    rows = max(1, 0x200000 / (LONG)w->Stride);    /* the host serves nobody else meanwhile: not too much at once */
    row = p.Top;
    do
    {
        p.Top = row;
        p.Bottom = max(row, min(bottom, row + rows));
        p.Last = p.Bottom >= bottom;
        for (i = 0; (did = host(HOST_PIXELS, (ULONG64)&p, 0, 0, 0, NULL, NULL)) == 0 && i < 3; i++)
            TouchRows(s->View, w->Stride, p.Top, p.Bottom);
        if (did != 1)
            return did < 0;    /* no room there: the Mac shows the window without its own pixels */
        row = p.Bottom;
    } while (!p.Last);
    s->Number = w->WindowHandle;
    s->Update = w->BaseUpdateId;
    s->Flags = w->LayerFlags;
    s->Alpha = w->Alpha;
    s->ShapeSum = sum;
    return TRUE;
}

static volatile BOOL Attached;
#define WM_ATTACHED (WM_APP + 9)

static DWORD WINAPI Pictures(LPVOID unused)
{
    static __declspec(align(4096)) ULONG there[DWM_MAX_WINDOWS];
    BYTE *buffer = VirtualAlloc(NULL, DWM_FRAME_BYTES, MEM_COMMIT, PAGE_READWRITE);
    DWM_FRAME_HEADER *frame = (DWM_FRAME_HEADER *)buffer;
    DWM_ATTACH attach = { 1 };
    BOOL again = TRUE;
    DWORD wait = INFINITE, last = 0;

    (void)unused;
    /* the answer of an old kernel: the Mac cuts the windows out of the screen then */
    if (!buffer || (LONG)NtUserCallOneParam((DWORD_PTR)&attach, DWM_ROUTINE_ATTACH) < 0)
        return 1;
    Attached = TRUE;
    PostMessageW(Window, WM_ATTACHED, 0, 0);
    for (;;)
    {
        const DWM_WIN *windows;
        ULONG i, count = 0;
        LONG status;

        if (!again)
            WaitForSingleObject(attach.hWake, wait);
        i = GetTickCount() - last;
        if (i < 15)
            Sleep(15 - i);
        last = GetTickCount();
        frame->Magic = DWM_FRAME_MAGIC;
        frame->BufBytes = DWM_FRAME_BYTES;
        frame->PointerComposed = frame->ScreenMirror = frame->ScreenReadServed = 0;
        status = (LONG)NtUserCallOneParam((DWORD_PTR)buffer, DWM_ROUTINE_GETFRAME);
        if (status == (LONG)0xC0000022)    /* detached: we were silent for too long */
        {
            attach.Attach = 1;
            ZeroMemory(Surfaces, sizeof(Surfaces));
            if ((LONG)NtUserCallOneParam((DWORD_PTR)&attach, DWM_ROUTINE_ATTACH) < 0)
                return 1;
            again = TRUE;
            continue;
        }
        again = FALSE;
        wait = 50;
        if (status < 0 || frame->Magic != DWM_FRAME_MAGIC || frame->Count > DWM_MAX_WINDOWS)
            continue;
        wait = frame->IdleRetryMs ? frame->IdleRetryMs : INFINITE;
        if (frame->Held)
            continue;
        windows = (const DWM_WIN *)(buffer + frame->WinArrayBase);
        for (i = 0; i < frame->Count; i++)
        {
            const DWM_WIN *w = &windows[i];

            there[count++] = (ULONG)w->WindowHandle;
            if (!w->Generation || !w->BaseUpdateId || w->SurfaceId >= DWM_MAX_SURFACES || w->cx <= 0 || w->cy <= 0 ||
                w->Stride < (ULONG)w->cx * 4 || w->ShapeRectBase + w->ShapeRectCount > frame->ShapeRectCount)
                continue;
            if (!GivePixels(w, (const RECTL *)(buffer + frame->ShapeRectArrayBase)))
                again = TRUE;
        }
        host(HOST_LEFT, (ULONG64)there, count, 0, 0, NULL, NULL);
        if (frame->Dirty)
        {
            NtUserCallOneParam(DWM_PRESENTED_FRAME, DWM_ROUTINE_PRESENTED);
            again = TRUE;    /* some of the change may have been put off */
        }
    }
}


/* the Mac's screens as Windows' monitors. Only when windows have pixels of their own: the one display is no larger than the
 * main screen. The host hears that it is so: from then on places are on all of them. An older Windows never says so. */
static void UseScreens(void)
{
    if (!Attached || !Screens.Count || (LONG)NtUserCallOneParam((DWORD_PTR)&Screens, LX_ROUTINE_SCREENS) < 0)
        return;
    Give(AGENT_SCREENS, &Screens, sizeof(Screens));
    ToldCount = ~0u;
    Changed = TRUE;
}

static void StartTelling(void)
{
    if (!Telling)
    {
        HANDLE thread = CreateThread(NULL, 0, Pictures, NULL, 0, NULL);

        if (thread)
            CloseHandle(thread);
        Telling = TRUE;
        SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_MINIMIZEEND, NULL, SomethingChanged, 0, 0, WINEVENT_OUTOFCONTEXT);
        SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_NAMECHANGE, NULL, SomethingChanged, 0, 0, WINEVENT_OUTOFCONTEXT);
    }
    ToldCount = ~0u;
    Changed = TRUE;
}

/* the Mac has these on top now, in this order */
static void ToFront(const DWORD *numbers, SIZE_T count)
{
    HWND first = ULongToHandle(numbers[0]);

    while (count-- > 1)
        SetWindowPos(ULongToHandle(numbers[count]), HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
    if (IsIconic(first))
        ShowWindowAsync(first, SW_RESTORE);
    if (!IsWindowEnabled(first))    /* it waits for a dialog of its own */
        first = GetLastActivePopup(first);
    if (GetForegroundWindow() != first)
        SetForegroundWindow(first);
    /* the Mac may have to put its windows back: tell in any case */
    ToldCount = ~0u;
    Changed = TRUE;
}

static void CloseProgram(DWORD number)
{
    UINT i;

    for (i = 0; i < ToldCount && ToldCount <= SEEN_MOST; i++)
        if (Told[i].Program == number && !(Told[i].Is & 2) && IsWindowEnabled(ULongToHandle(Told[i].Number)))
            PostMessageW(ULongToHandle(Told[i].Number), WM_SYSCOMMAND, SC_CLOSE, 0);
}

/* ---- the programs in the Start menu, for the Mac's list of them ---- */

#define WM_MENU (WM_APP + 10)
#define MENU_MOST 256

typedef struct    /* host/kagent.h, struct agent_menu */
{
    DWORD Index, Count;
    WCHAR Name[64];
    WCHAR Folder[64];
    WCHAR Command[MAX_PATH + 512];
    DWORD Side;
    BYTE Icon[ICON_SIDE * ICON_SIDE * 4];
} MENU_ITEM;

typedef struct
{
    WCHAR *Path[MENU_MOST];    /* the shortcuts' files */
    WCHAR *Folder[MENU_MOST];
    DWORD Count;
} MENU;

static void FindShortcuts(MENU *menu, const WCHAR *folder, const WCHAR *name, int depth)
{
    WCHAR path[MAX_PATH];
    WIN32_FIND_DATAW found;
    HANDLE find;

    if (!PathCombineW(path, folder, L"*") || (find = FindFirstFileW(path, &found)) == INVALID_HANDLE_VALUE)
        return;
    do
    {
        if (found.cFileName[0] == L'.' || !PathCombineW(path, folder, found.cFileName))
            continue;
        if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            if (depth < 4)
                FindShortcuts(menu, path, found.cFileName, depth + 1);
        }
        else if (menu->Count < MENU_MOST && !lstrcmpiW(PathFindExtensionW(path), L".lnk"))
        {
            menu->Path[menu->Count] = StrDupW(path);
            menu->Folder[menu->Count] = StrDupW(name);
            if (menu->Path[menu->Count] && menu->Folder[menu->Count])
                menu->Count++;
        }
    } while (FindNextFileW(find, &found));
    FindClose(find);
}

/* what the shortcut starts; not documents, nor what removes a program */
static BOOL ReadShortcut(const WCHAR *file, MENU_ITEM *item)
{
    WCHAR target[MAX_PATH] = L"", arguments[500] = L"", icon[MAX_PATH] = L"", full[MAX_PATH];
    IShellLinkW *link = NULL;
    IPersistFile *persist = NULL;
    int index = 0;
    BOOL good = FALSE;

    if (FAILED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&link)))
        return FALSE;
    if (SUCCEEDED(IShellLinkW_QueryInterface(link, &IID_IPersistFile, (void **)&persist)))
    {
        good = SUCCEEDED(IPersistFile_Load(persist, file, STGM_READ)) &&
               IShellLinkW_GetPath(link, target, MAX_PATH, NULL, 0) == S_OK && target[0];
        IShellLinkW_GetArguments(link, arguments, ARRAYSIZE(arguments));
        IShellLinkW_GetIconLocation(link, icon, MAX_PATH, &index);
        IPersistFile_Release(persist);
    }
    IShellLinkW_Release(link);
    if (!good)
        return FALSE;
    if (ExpandEnvironmentStringsW(target, full, MAX_PATH) - 1 < MAX_PATH)
        lstrcpyW(target, full);
    lstrcpynW(item->Name, PathFindFileNameW(file), ARRAYSIZE(item->Name));
    PathRemoveExtensionW(item->Name);
    if (lstrcmpiW(PathFindExtensionW(target), L".exe") || !PathFileExistsW(target) || StrStrIW(item->Name, L"uninstall"))
        return FALSE;
    wsprintfW(item->Command, L"\"%s\"", target);
    if (arguments[0])
    {
        lstrcatW(item->Command, L" ");
        lstrcatW(item->Command, arguments);
    }
    if (ExpandEnvironmentStringsW(icon, full, MAX_PATH) - 1 < MAX_PATH)
        lstrcpyW(icon, full);
    if ((icon[0] && IconOf(icon, index, item->Icon)) || IconOf(target, 0, item->Icon))
        item->Side = ICON_SIDE;
    return TRUE;
}

/* a thread of its own, that gives way to all others: soon after the start, then whenever a program was added or removed */
static DWORD WINAPI Menu(LPVOID unused)
{
    static const int folders[] = { CSIDL_COMMON_PROGRAMS, CSIDL_PROGRAMS };
    static MENU menu;
    WCHAR path[MAX_PATH];
    HANDLE change[2];
    DWORD changes = 0, i;

    (void)unused;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
    CoInitialize(NULL);
    for (i = 0; i < ARRAYSIZE(folders); i++)
    {
        if (SHGetFolderPathW(NULL, folders[i], NULL, SHGFP_TYPE_CURRENT, path) != S_OK)
            continue;
        change[changes] = FindFirstChangeNotificationW(path, TRUE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME);
        if (change[changes] != INVALID_HANDLE_VALUE)
            changes++;
    }
    for (;;)
    {
        MENU_ITEM *last = NULL;
        DWORD known = 0;

        Sleep(3000);    /* an installer makes several */
        menu.Count = 0;
        for (i = 0; i < ARRAYSIZE(folders); i++)
            if (SHGetFolderPathW(NULL, folders[i], NULL, SHGFP_TYPE_CURRENT, path) == S_OK)
                FindShortcuts(&menu, path, L"", 0);
        for (i = 0; i < menu.Count; i++)
        {
            MENU_ITEM *item = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*item));

            if (item && ReadShortcut(menu.Path[i], item))
            {
                lstrcpynW(item->Folder, menu.Folder[i], ARRAYSIZE(item->Folder));
                item->Index = known++;
                if (last)
                    PostMessageW(Window, WM_MENU, 0, (LPARAM)last);
                last = item;
            }
            else if (item)
                HeapFree(GetProcessHeap(), 0, item);
            LocalFree(menu.Path[i]);
            LocalFree(menu.Folder[i]);
        }
        if (last)
        {
            last->Count = known;    /* the last one says how many: then the list is whole */
            PostMessageW(Window, WM_MENU, 0, (LPARAM)last);
        }
        if (!changes || WaitForMultipleObjects(changes, change, FALSE, INFINITE) >= WAIT_OBJECT_0 + changes)
            break;
        for (i = 0; i < changes; i++)
            while (WaitForSingleObject(change[i], 0) == WAIT_OBJECT_0 && FindNextChangeNotification(change[i]))
                ;
    }
    CoUninitialize();
    return 0;
}

static LRESULT CALLBACK Procedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_CLIPBOARDUPDATE)
    {
        ClipboardToMac();
        return 0;
    }
    if (message == WM_COPIED)
    {
        Copied((JOB *)lParam);
        return 0;
    }
    if (message == WM_MENU)
    {
        MENU_ITEM *item = (MENU_ITEM *)lParam;

        Give(AGENT_MENU, item, item->Side ? sizeof(*item) : FIELD_OFFSET(MENU_ITEM, Icon));
        HeapFree(GetProcessHeap(), 0, item);
        return 0;
    }
    if (message == WM_ATTACHED)
    {
        UseScreens();
        return 0;
    }
    if (message == WM_TIMER && wParam == TIMER_SIZE)
    {
        SetSize();
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

/* -r: the program the host was started for; NULL when there is none or it cannot start */
static HANDLE RunCommand(BOOL *started)
{
    WCHAR *command = VirtualAlloc(NULL, PIECE, MEM_COMMIT, PAGE_READWRITE);
    HANDLE process;
    DWORD error;
    ULONG at;

    *started = FALSE;
    if (!command)
        return NULL;
    for (at = 0; at < PIECE; at += 4096)
        ((volatile BYTE *)command)[at] = 0;
    if (host(HOST_COMMAND, (ULONG64)command, PIECE, 0, 0, NULL, NULL) < 0)
        return NULL;
    error = StartProcess(command, NULL, &process);
    if (Window)
        TellStarted(command, error);
    *started = !error;
    return process;
}

/*
 * -r as SYSTEM: winlogon started this before any logon. If Windows would log its user on
 * without asking, an lxagent of theirs does it all instead, and this one only waits:
 * then the program, its files and settings and the clipboard are one user's.
 */
static BOOL AsUser(DWORD *code)
{
    WCHAR name[257], domain[257], secret[257], command[MAX_PATH + 8];
    STARTUPINFOW startup = { sizeof(startup) };
    PROCESS_INFORMATION process;
    BOOL automatic;

    if (host(HOST_USER, 0, 0, 0, 0, NULL, NULL) != 0 || !IsSystem())
        return FALSE;
    if (!WindowsUser(name, domain, secret, &automatic) || !automatic || !LogOnAs(name, domain, secret))
        return FALSE;
    command[0] = L'"';
    GetModuleFileNameW(NULL, command + 1, MAX_PATH);
    lstrcatW(command, L"\" -r");
    startup.lpDesktop = (LPWSTR)L"WinSta0\\Default";
    if (!StartAsUser(command, 0, FALSE, &startup, &process))
    {
        LogOff();
        return FALSE;
    }
    CloseHandle(process.hThread);
    WaitForSingleObject(process.hProcess, INFINITE);
    GetExitCodeProcess(process.hProcess, code);
    CloseHandle(process.hProcess);
    LogOff();
    return TRUE;
}

static BOOL CALLBACK FindVisible(HWND window, LPARAM found)
{
    RECT place;

    if (!IsWindowVisible(window) || !GetWindowRect(window, &place) || IsRectEmpty(&place))
        return TRUE;
    *(BOOL *)found = TRUE;
    return FALSE;
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous, LPWSTR arguments, int show)
{
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attributes;
    WNDCLASSW class = { 0 };
    HANDLE wait[2];
    DWORD waits = 1, code = 0;
    BOOL run = !wcsncmp(arguments, L"-r", 2);
    BOOL ended = FALSE;
    MSG message;

    (void)previous;
    (void)show;
    Piece = VirtualAlloc(NULL, PIECE, MEM_COMMIT, PAGE_READWRITE);
    if (Piece && !wcsncmp(arguments, L"-l", 2))
    {
        TouchPiece();
        OpenOnMac(arguments + 2);
        return 0;
    }
    if (run && AsUser(&code))
        return (int)code;
    RtlInitUnicodeString(&name, L"\\LiberoxsHost");
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!Piece || !NT_SUCCESS(NtOpenEvent(&wait[0], SYNCHRONIZE, &attributes)))
        wait[0] = NULL;    /* not under liberoxs, or no window */

    if (wait[0])
    {
        class.lpfnWndProc = Procedure;
        class.hInstance = instance;
        class.lpszClassName = L"LiberoxsAgent";
        RegisterClassW(&class);
        Window = CreateWindowExW(0, class.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, instance, NULL);
        TouchPiece();
        OleInitialize(NULL);
        TakeLinks();
        AddClipboardFormatListener(Window);
        Give(AGENT_HELLO, L"", 0);
        FromMac();
        {
            HANDLE thread = CreateThread(NULL, 0, Menu, NULL, 0, NULL);

            if (thread)
                CloseHandle(thread);
        }
    }
    if (run)
    {
        BOOL started;

        wait[waits] = RunCommand(&started);
        if (wait[waits])
            waits++;
        else if (!wait[0])
            return 1;
        else
        {
            ended = TRUE;    /* when no window is left */
            code = !started;
        }
        if (Telling || !started)
            Patience = started ? 40 : 1;    /* some start another process, which takes its time to show a window */
        if (!wait[0])
        {
            WaitForSingleObject(wait[1], INFINITE);
            GetExitCodeProcess(wait[1], &code);
            return (int)code;
        }
    }
    else if (!wait[0])
        return 0;

    for (;;)
    {
        DWORD what = MsgWaitForMultipleObjectsEx(waits, wait, ended ? 500 : INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);

        if (what == WAIT_OBJECT_0)
            FromMac();
        else if (waits == 2 && what == WAIT_OBJECT_0 + 1)
        {
            GetExitCodeProcess(wait[1], &code);
            ended = TRUE;
            waits = 1;
        }
        else if (what == WAIT_TIMEOUT)
        {
            /* it may have started another program: the end is when no window is left for two seconds */
            BOOL found = FALSE;

            EnumWindows(FindVisible, (LPARAM)&found);
            Empty = found ? 0 : Empty + 1;
            if (found)
                Patience = 4;
            if (Empty == Patience)
                RegFlushKey(HKEY_CURRENT_USER);
            if (Empty >= Patience && host(HOST_END, code, 0, 0, 0, NULL, NULL) != 1)    /* 1: Mac terminals still use this Windows */
                break;
        }
        else if (what == WAIT_FAILED)
            return 1;
        while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE))
        {
            if (message.message == WM_QUIT)
                return 0;
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (Changed)
            TellWindows();
    }
    return (int)code;
}
