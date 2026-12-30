/*
 * PROJECT:     liberoxs (LiberNT's kernel in a macOS process)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     A Mac folder as a drive: a small file system whose files are
 *              the host's (host/kshare.c does each request with Mac calls)
 */

#include <ntoskrnl.h>

#define NDEBUG
#include <debug.h>

/*
 * The drive is a device with no volume (\Device\LiberoxsShare, linked as
 * \DosDevices\M: or the letter the host gives), so the I/O manager sends
 * every open straight here, with the path relative to the folder.
 *
 * Each open gets its own FCB: the host's file handle, the header the memory
 * manager and FsRtl expect, and the section pointers. Nothing is cached in
 * the kernel: reads and writes, paging ones included, go to the host, so the
 * Mac sees writes at once. Two opens of one file do not share mapped pages.
 *
 * Who may open a file beside whom, and byte-range locks, are Windows' rules
 * and kept here, in one record for each file that is open, however it is
 * named. Programs on the Mac are not held to them.
 *
 * A request to the host is `brk #0x5ec9` with x1 = an LXREQ in non-paged
 * pool; data moves between the Mac file and locked (MDL) or non-paged
 * buffers, which the host reaches through the kernel's page tables.
 */

#define LXS_TAG 'SxlL'
#define LXS_NAME_CHARS 1024

enum
{
    LxOpInfo = 1, LxOpOpen, LxOpClose, LxOpRead, LxOpWrite, LxOpStat, LxOpReadDir, LxOpTruncate,
    LxOpDelete, LxOpRename, LxOpVolume, LxOpFlush, LxOpSetTimes
};

typedef struct _LXREQ
{
    ULONG Op;
    NTSTATUS Status;
    ULONG64 Handle;
    ULONG64 Offset;
    ULONG64 Length;
    ULONG64 Buffer;
    ULONG Flags;
    ULONG Info;
    ULONG64 Size, Alloc, CreationTime, AccessTime, WriteTime, ChangeTime, FileId;
    ULONG Attributes;
    USHORT NameLength, Name2Length;
    WCHAR Name[LXS_NAME_CHARS], Name2[LXS_NAME_CHARS];
} LXREQ, *PLXREQ;
C_ASSERT(sizeof(LXREQ) == 112 + 4 * LXS_NAME_CHARS);

typedef struct _LXS_FILE
{
    LIST_ENTRY Link;
    ULONG64 Id;                 /* the Mac's number for the file */
    ULONG Opens;
    SHARE_ACCESS Share;
    FILE_LOCK Locks;
} LXS_FILE, *PLXS_FILE;

static LIST_ENTRY LxsFiles;
static FAST_MUTEX LxsFilesMutex;    /* the list, the share counts, and opening */

typedef struct _LXS_FCB
{
    FSRTL_ADVANCED_FCB_HEADER Header;
    FAST_MUTEX HeaderMutex;
    ERESOURCE Resource;
    ERESOURCE PagingIoResource;
    SECTION_OBJECT_POINTERS Sections;
    ULONG64 Handle;
    BOOLEAN IsDirectory;
    BOOLEAN DeleteOnClose;
    BOOLEAN QueryStarted;
    ULONG64 DirIndex;
    UNICODE_STRING Pattern;     /* upcased; empty: everything */
    UNICODE_STRING Path;        /* from the folder, with a leading '\' */
    PLXS_FILE File;
    BOOLEAN Shared;             /* counted in File->Share */
} LXS_FCB, *PLXS_FCB;

static PDEVICE_OBJECT LxsDevice;
static WCHAR LxsLetter = L'M';

static
VOID
LxsHost(PLXREQ Request)
{
    register ULONG64 X1 __asm__("x1") = (ULONG64)Request;
    __asm__ volatile("brk #0x5ec9" : : "r"(X1) : "memory");
}

static
PLXREQ
LxsAllocRequest(ULONG Op)
{
    PLXREQ Request = ExAllocatePoolZero(NonPagedPool, sizeof(LXREQ), LXS_TAG);
    if (Request) Request->Op = Op;
    return Request;
}

static
BOOLEAN
LxsSetName(PWCHAR Target, PUSHORT TargetLength, PCUNICODE_STRING Name)
{
    if (Name->Length > LXS_NAME_CHARS * sizeof(WCHAR)) return FALSE;
    RtlCopyMemory(Target, Name->Buffer, Name->Length);
    *TargetLength = Name->Length;
    return TRUE;
}

/* a call on the FCB's host handle with nothing else to pass */
static
NTSTATUS
LxsSimple(ULONG Op, PLXS_FCB Fcb, ULONG64 Offset)
{
    PLXREQ Request = LxsAllocRequest(Op);
    NTSTATUS Status;

    if (!Request) return STATUS_INSUFFICIENT_RESOURCES;
    Request->Handle = Fcb->Handle;
    Request->Offset = Offset;
    LxsHost(Request);
    Status = Request->Status;
    ExFreePoolWithTag(Request, LXS_TAG);
    return Status;
}

static
VOID
LxsUpdateSizes(PLXS_FCB Fcb, PLXREQ Request)
{
    Fcb->Header.FileSize.QuadPart = Request->Size;
    Fcb->Header.ValidDataLength.QuadPart = Request->Size;
    Fcb->Header.AllocationSize.QuadPart = max(Request->Alloc, Request->Size);
}

/* the file's attributes now, from the host */
static
NTSTATUS
LxsStat(PLXS_FCB Fcb, PLXREQ *Out)
{
    PLXREQ Request = LxsAllocRequest(LxOpStat);

    if (!Request) return STATUS_INSUFFICIENT_RESOURCES;
    Request->Handle = Fcb->Handle;
    LxsHost(Request);
    if (!NT_SUCCESS(Request->Status))
    {
        NTSTATUS Status = Request->Status;
        ExFreePoolWithTag(Request, LXS_TAG);
        return Status;
    }
    LxsUpdateSizes(Fcb, Request);
    *Out = Request;
    return STATUS_SUCCESS;
}

static
VOID
LxsFreeFcb(PLXS_FCB Fcb)
{
    ExDeleteResourceLite(&Fcb->Resource);
    ExDeleteResourceLite(&Fcb->PagingIoResource);
    if (Fcb->Pattern.Buffer) RtlFreeUnicodeString(&Fcb->Pattern);
    if (Fcb->Path.Buffer) ExFreePoolWithTag(Fcb->Path.Buffer, LXS_TAG);
    ExFreePoolWithTag(Fcb, LXS_TAG);
}

/* Parent + '\' + Name (or either alone), with no trailing '\' unless it is the root */
static
NTSTATUS
LxsJoin(PCUNICODE_STRING Parent, PCUNICODE_STRING Name, PUNICODE_STRING Out)
{
    USHORT ParentLength = Parent ? Parent->Length : 0, NameLength = Name ? Name->Length : 0;
    ULONG Length = ParentLength + sizeof(WCHAR) + NameLength;
    USHORT Index;

    if (Length > LXS_NAME_CHARS * sizeof(WCHAR)) return STATUS_OBJECT_NAME_INVALID;
    Out->Buffer = ExAllocatePoolWithTag(PagedPool, Length + sizeof(WCHAR), LXS_TAG);
    if (!Out->Buffer) return STATUS_INSUFFICIENT_RESOURCES;
    Out->MaximumLength = (USHORT)Length + sizeof(WCHAR);
    Out->Length = 0;
    if (ParentLength) RtlAppendUnicodeStringToString(Out, Parent);
    if (NameLength)
    {
        if (Name->Buffer[0] != L'\\' && (Out->Length == 0 || Out->Buffer[Out->Length / sizeof(WCHAR) - 1] != L'\\'))
            RtlAppendUnicodeToString(Out, L"\\");
        RtlAppendUnicodeStringToString(Out, Name);
    }
    if (Out->Length == 0 || Out->Buffer[0] != L'\\')
    {
        /* the result always starts at the root */
        RtlMoveMemory(Out->Buffer + 1, Out->Buffer, Out->Length);
        Out->Buffer[0] = L'\\';
        Out->Length += sizeof(WCHAR);
    }
    while (Out->Length > sizeof(WCHAR) && Out->Buffer[Out->Length / sizeof(WCHAR) - 1] == L'\\')
        Out->Length -= sizeof(WCHAR);
    for (Index = 0; Index < Out->Length / sizeof(WCHAR); Index++)
    {
        WCHAR C = Out->Buffer[Index];
        if (C == L'*' || C == L'?' || C == L'<' || C == L'>' || C == L'"' || C == L'|' || C < 32)
        {
            ExFreePoolWithTag(Out->Buffer, LXS_TAG);
            Out->Buffer = NULL;
            return STATUS_OBJECT_NAME_INVALID;
        }
    }
    return STATUS_SUCCESS;
}

/* the last part of a path, and the rest */
static
VOID
LxsSplit(PCUNICODE_STRING Path, PUNICODE_STRING Parent, PUNICODE_STRING Last)
{
    USHORT Index = Path->Length / sizeof(WCHAR);

    while (Index > 0 && Path->Buffer[Index - 1] != L'\\') Index--;
    Last->Buffer = Path->Buffer + Index;
    Last->Length = Last->MaximumLength = Path->Length - Index * sizeof(WCHAR);
    Parent->Buffer = Path->Buffer;
    Parent->Length = Parent->MaximumLength = (Index > 1 ? Index - 1 : Index) * sizeof(WCHAR);
}

static
NTSTATUS
LxsOpenPath(PCUNICODE_STRING Path, ULONG Disposition, ULONG Flags, PLXREQ Request)
{
    RtlZeroMemory(Request, sizeof(*Request));
    Request->Op = LxOpOpen;
    Request->Flags = Disposition | Flags;
    if (!LxsSetName(Request->Name, &Request->NameLength, Path)) return STATUS_OBJECT_NAME_INVALID;
    LxsHost(Request);
    return Request->Status;
}

/* the record for a file, made if it has none; LxsFilesMutex is held */
static
PLXS_FILE
LxsFindFile(ULONG64 Id, BOOLEAN Make)
{
    PLIST_ENTRY Entry;
    PLXS_FILE File;

    for (Entry = LxsFiles.Flink; Entry != &LxsFiles; Entry = Entry->Flink)
    {
        File = CONTAINING_RECORD(Entry, LXS_FILE, Link);
        if (File->Id == Id) return File;
    }
    if (!Make) return NULL;
    File = ExAllocatePoolZero(NonPagedPool, sizeof(*File), LXS_TAG);
    if (!File) return NULL;
    File->Id = Id;
    FsRtlInitializeFileLock(&File->Locks, NULL, NULL);
    InsertTailList(&LxsFiles, &File->Link);
    return File;
}

static
VOID
LxsReleaseFile(PLXS_FILE File)
{
    ExAcquireFastMutex(&LxsFilesMutex);
    if (!--File->Opens)
    {
        RemoveEntryList(&File->Link);
        FsRtlUninitializeFileLock(&File->Locks);
        ExFreePoolWithTag(File, LXS_TAG);
    }
    ExReleaseFastMutex(&LxsFilesMutex);
}

/* Would the sharing rules let this open be? Asked before the Mac opens the file,
 * which may empty it. LxsFilesMutex is held */
static
NTSTATUS
LxsMayOpen(PCUNICODE_STRING Path, ULONG Disposition, ACCESS_MASK Access, ULONG ShareAccess,
           PFILE_OBJECT FileObject, PLXREQ Request)
{
    PLXS_FILE File;
    NTSTATUS Status = STATUS_SUCCESS;

    if (Disposition == FILE_CREATE) return STATUS_SUCCESS;
    if (!NT_SUCCESS(LxsOpenPath(Path, FILE_OPEN, 0, Request))) return STATUS_SUCCESS;
    LxsSimple(LxOpClose, &(LXS_FCB){ .Handle = Request->Handle }, 0);
    /* emptying a file is writing it */
    if (Disposition == FILE_SUPERSEDE) Access |= DELETE;
    if (Disposition == FILE_OVERWRITE || Disposition == FILE_OVERWRITE_IF) Access |= FILE_WRITE_DATA;
    File = LxsFindFile(Request->FileId, FALSE);
    if (File) Status = IoCheckShareAccess(Access, ShareAccess, FileObject, &File->Share, FALSE);
    return Status;
}

/* what FsContext2 holds for a handle on the drive itself (\\.\M:), which has no FsContext */
#define LXS_VOLUME_QUERY ((PVOID)1)    /* opened for its name alone */
#define LXS_VOLUME_DATA  ((PVOID)2)

static
NTSTATUS
LxsCreate(PIRP Irp, PIO_STACK_LOCATION Stack)
{
    PFILE_OBJECT FileObject = Stack->FileObject, Related = FileObject->RelatedFileObject;
    ULONG Options = Stack->Parameters.Create.Options, Disposition = Options >> 24, Flags = 0;
    ACCESS_MASK Access = Stack->Parameters.Create.SecurityContext ?
                         Stack->Parameters.Create.SecurityContext->DesiredAccess : 0;
    PLXS_FCB RelatedFcb = Related ? Related->FsContext : NULL;
    UNICODE_STRING Path, Parent, Last;
    PLXS_FCB Fcb;
    PLXREQ Request;
    NTSTATUS Status;
    ULONG ShareAccess = Stack->Parameters.Create.ShareAccess;
    BOOLEAN Shared = FALSE;

    if (FileObject->FileName.Length && FileObject->FileName.Buffer[0] == L'\\' && RelatedFcb)
        return STATUS_OBJECT_NAME_INVALID;
    if (!FileObject->FileName.Length && !RelatedFcb && !(Stack->Flags & SL_OPEN_TARGET_DIRECTORY))
    {
        if (Disposition != FILE_OPEN && Disposition != FILE_OPEN_IF) return STATUS_ACCESS_DENIED;
        if (Options & FILE_DIRECTORY_FILE) return STATUS_NOT_A_DIRECTORY;
        FileObject->FsContext2 = Access & (FILE_READ_DATA | FILE_WRITE_DATA) ? LXS_VOLUME_DATA : LXS_VOLUME_QUERY;
        Irp->IoStatus.Information = FILE_OPENED;
        return STATUS_SUCCESS;
    }
    Status = LxsJoin(RelatedFcb ? &RelatedFcb->Path : NULL, &FileObject->FileName, &Path);
    if (!NT_SUCCESS(Status)) return Status;

    Request = LxsAllocRequest(LxOpOpen);
    if (!Request)
    {
        ExFreePoolWithTag(Path.Buffer, LXS_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ExAcquireFastMutex(&LxsFilesMutex);
    if (Stack->Flags & SL_OPEN_TARGET_DIRECTORY)
    {
        /* for a rename: open the parent, say whether the last part exists, and
         * leave only the last part in the file object's name */
        BOOLEAN Exists;
        USHORT Index;

        if (Path.Length <= sizeof(WCHAR))
        {
            Status = STATUS_OBJECT_NAME_INVALID;
            goto Done;
        }
        LxsSplit(&Path, &Parent, &Last);
        Exists = NT_SUCCESS(LxsOpenPath(&Path, FILE_OPEN, 0, Request));
        if (Exists) LxsSimple(LxOpClose, &(LXS_FCB){ .Handle = Request->Handle }, 0);
        if (Last.Length > FileObject->FileName.MaximumLength)
        {
            Status = STATUS_OBJECT_NAME_INVALID;
            goto Done;
        }
        for (Index = 0; Index < Last.Length / sizeof(WCHAR); Index++)
            FileObject->FileName.Buffer[Index] = Last.Buffer[Index];
        FileObject->FileName.Length = Last.Length;
        Path.Length = Parent.Length;
        Status = LxsOpenPath(&Path, FILE_OPEN, 0x100, Request);
        Irp->IoStatus.Information = Exists ? FILE_EXISTS : FILE_DOES_NOT_EXIST;
        if (!NT_SUCCESS(Status)) goto Done;
    }
    else
    {
        if (Options & FILE_DIRECTORY_FILE) Flags |= 0x100;
        if (Options & FILE_NON_DIRECTORY_FILE) Flags |= 0x200;
        if (Access & (FILE_WRITE_DATA | FILE_APPEND_DATA)) Flags |= 0x400;
        if (Options & FILE_DELETE_ON_CLOSE) Flags |= 0x800;
        if (Disposition > FILE_MAXIMUM_DISPOSITION)
        {
            Status = STATUS_INVALID_PARAMETER;
            goto Done;
        }
        Shared = TRUE;
        Status = LxsMayOpen(&Path, Disposition, Access, ShareAccess, FileObject, Request);
        if (!NT_SUCCESS(Status)) goto Done;
        Status = LxsOpenPath(&Path, Disposition, Flags, Request);
        if (Status == STATUS_OBJECT_NAME_NOT_FOUND)
        {
            /* a missing folder on the way is "path not found" */
            LxsSplit(&Path, &Parent, &Last);
            if (Parent.Length > sizeof(WCHAR) && !NT_SUCCESS(LxsOpenPath(&Parent, FILE_OPEN, 0x100, Request)))
                Status = STATUS_OBJECT_PATH_NOT_FOUND;
            else if (Parent.Length > sizeof(WCHAR))
                LxsSimple(LxOpClose, &(LXS_FCB){ .Handle = Request->Handle }, 0);
        }
        if (!NT_SUCCESS(Status)) goto Done;
        Irp->IoStatus.Information = Request->Info;
    }

    Fcb = ExAllocatePoolZero(NonPagedPool, sizeof(*Fcb), LXS_TAG);
    if (Fcb) Fcb->File = LxsFindFile(Request->FileId, TRUE);
    if (!Fcb || !Fcb->File)
    {
        if (Fcb) ExFreePoolWithTag(Fcb, LXS_TAG);
        LxsSimple(LxOpClose, &(LXS_FCB){ .Handle = Request->Handle }, 0);
        Status = STATUS_INSUFFICIENT_RESOURCES;
        goto Done;
    }
    ExInitializeResourceLite(&Fcb->Resource);
    ExInitializeResourceLite(&Fcb->PagingIoResource);
    FsRtlSetupAdvancedHeader(&Fcb->Header, &Fcb->HeaderMutex);
    Fcb->Header.NodeTypeCode = 0x4C58;
    Fcb->Header.NodeByteSize = sizeof(*Fcb);
    Fcb->Header.Resource = &Fcb->Resource;
    Fcb->Header.PagingIoResource = &Fcb->PagingIoResource;
    Fcb->Header.IsFastIoPossible = FastIoIsNotPossible;
    Fcb->Handle = Request->Handle;
    Fcb->IsDirectory = (Request->Attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    Fcb->DeleteOnClose = (Options & FILE_DELETE_ON_CLOSE) != 0;
    Fcb->Path = Path;
    Path.Buffer = NULL;
    LxsUpdateSizes(Fcb, Request);

    Fcb->File->Opens++;
    Fcb->Shared = Shared;
    if (Shared)
    {
        /* counts it; it was found allowed above, or the file is new */
        if (!Fcb->File->Share.OpenCount)
            IoSetShareAccess(Access, ShareAccess, FileObject, &Fcb->File->Share);
        else
            IoCheckShareAccess(Access, ShareAccess, FileObject, &Fcb->File->Share, TRUE);
    }

    FileObject->FsContext = Fcb;
    FileObject->FsContext2 = NULL;
    FileObject->SectionObjectPointer = &Fcb->Sections;
    Status = STATUS_SUCCESS;

Done:
    ExReleaseFastMutex(&LxsFilesMutex);
    if (Path.Buffer) ExFreePoolWithTag(Path.Buffer, LXS_TAG);
    ExFreePoolWithTag(Request, LXS_TAG);
    return Status;
}

/* host reads and writes: into the MDL's pages, or through a bounce buffer */
static
NTSTATUS
LxsTransfer(PIRP Irp, PLXS_FCB Fcb, BOOLEAN Write, ULONG64 Offset, ULONG Length, PULONG Done)
{
    PLXREQ Request = LxsAllocRequest(Write ? LxOpWrite : LxOpRead);
    PVOID Bounce = NULL, Target;
    NTSTATUS Status;

    *Done = 0;
    if (!Request) return STATUS_INSUFFICIENT_RESOURCES;
    if (Irp->MdlAddress)
    {
        Target = MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority);
        if (!Target)
        {
            ExFreePoolWithTag(Request, LXS_TAG);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    else
    {
        Bounce = ExAllocatePoolWithTag(NonPagedPool, max(Length, 1), LXS_TAG);
        if (!Bounce)
        {
            ExFreePoolWithTag(Request, LXS_TAG);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        Target = Bounce;
        if (Write)
        {
            _SEH2_TRY
            {
                if (Irp->RequestorMode != KernelMode) ProbeForRead(Irp->UserBuffer, Length, 1);
                RtlCopyMemory(Bounce, Irp->UserBuffer, Length);
            }
            _SEH2_EXCEPT(EXCEPTION_EXECUTE_HANDLER)
            {
                ExFreePoolWithTag(Bounce, LXS_TAG);
                ExFreePoolWithTag(Request, LXS_TAG);
                _SEH2_YIELD(return _SEH2_GetExceptionCode());
            }
            _SEH2_END;
        }
    }

    Request->Handle = Fcb->Handle;
    Request->Offset = Offset;
    Request->Length = Length;
    Request->Buffer = (ULONG64)Target;
    LxsHost(Request);
    Status = Request->Status;
    if (NT_SUCCESS(Status)) *Done = (ULONG)Request->Length;

    if (Bounce)
    {
        if (NT_SUCCESS(Status) && !Write)
        {
            _SEH2_TRY
            {
                if (Irp->RequestorMode != KernelMode) ProbeForWrite(Irp->UserBuffer, Length, 1);
                RtlCopyMemory(Irp->UserBuffer, Bounce, *Done);
            }
            _SEH2_EXCEPT(EXCEPTION_EXECUTE_HANDLER)
            {
                Status = _SEH2_GetExceptionCode();
            }
            _SEH2_END;
        }
        ExFreePoolWithTag(Bounce, LXS_TAG);
    }
    else if (NT_SUCCESS(Status) && !Write && *Done < Length && (Irp->Flags & IRP_PAGING_IO))
    {
        /* a page past the end of the file reads as zeros */
        RtlZeroMemory((PUCHAR)Target + *Done, Length - *Done);
    }
    ExFreePoolWithTag(Request, LXS_TAG);
    return Status;
}

static
NTSTATUS
LxsReadWrite(PIRP Irp, PIO_STACK_LOCATION Stack, BOOLEAN Write)
{
    PFILE_OBJECT FileObject = Stack->FileObject;
    PLXS_FCB Fcb = FileObject->FsContext;
    BOOLEAN Paging = (Irp->Flags & IRP_PAGING_IO) != 0;
    LARGE_INTEGER Offset = Write ? Stack->Parameters.Write.ByteOffset : Stack->Parameters.Read.ByteOffset;
    ULONG Length = Write ? Stack->Parameters.Write.Length : Stack->Parameters.Read.Length, Done;
    NTSTATUS Status;

    if (!Fcb) return STATUS_INVALID_DEVICE_REQUEST;
    if (Fcb->IsDirectory) return STATUS_INVALID_DEVICE_REQUEST;
    if (Stack->MinorFunction & IRP_MN_MDL) return STATUS_INVALID_DEVICE_REQUEST;

    if (Offset.HighPart == -1 && Offset.LowPart == FILE_USE_FILE_POINTER_POSITION)
        Offset = FileObject->CurrentByteOffset;
    if (Write && Offset.HighPart == -1 && Offset.LowPart == FILE_WRITE_TO_END_OF_FILE)
    {
        PLXREQ Attributes;
        Status = LxsStat(Fcb, &Attributes);
        if (!NT_SUCCESS(Status)) return Status;
        ExFreePoolWithTag(Attributes, LXS_TAG);
        Offset = Fcb->Header.FileSize;
    }
    if (Offset.QuadPart < 0) return STATUS_INVALID_PARAMETER;
    if (Length == 0)
    {
        Irp->IoStatus.Information = 0;
        return STATUS_SUCCESS;
    }

    if (Write && Paging)
    {
        /* the memory manager writes whole pages; the file does not grow from them */
        if (Offset.QuadPart >= Fcb->Header.FileSize.QuadPart)
        {
            Irp->IoStatus.Information = Length;
            return STATUS_SUCCESS;
        }
        Length = (ULONG)min((ULONG64)Length, (ULONG64)(Fcb->Header.FileSize.QuadPart - Offset.QuadPart));
    }

    if (!Paging)
    {
        LARGE_INTEGER Count;
        ULONG Key = Write ? Stack->Parameters.Write.Key : Stack->Parameters.Read.Key;
        PEPROCESS Process = IoGetRequestorProcess(Irp);
        Count.QuadPart = Length;
        if (!(Write ? FsRtlFastCheckLockForWrite(&Fcb->File->Locks, &Offset, &Count, Key, FileObject, Process)
                    : FsRtlFastCheckLockForRead(&Fcb->File->Locks, &Offset, &Count, Key, FileObject, Process)))
            return STATUS_FILE_LOCK_CONFLICT;
    }

    Status = LxsTransfer(Irp, Fcb, Write, Offset.QuadPart, Length, &Done);
    if (!NT_SUCCESS(Status)) return Status;

    if (!Write && Done == 0 && !Paging) return STATUS_END_OF_FILE;
    if (Write && Offset.QuadPart + Done > Fcb->Header.FileSize.QuadPart)
    {
        Fcb->Header.FileSize.QuadPart = Offset.QuadPart + Done;
        Fcb->Header.ValidDataLength = Fcb->Header.FileSize;
        if (Fcb->Header.AllocationSize.QuadPart < Fcb->Header.FileSize.QuadPart)
            Fcb->Header.AllocationSize.QuadPart = (Fcb->Header.FileSize.QuadPart + 4095) & ~4095LL;
    }
    if (!Paging && (FileObject->Flags & FO_SYNCHRONOUS_IO))
        FileObject->CurrentByteOffset.QuadPart = Offset.QuadPart + Done;
    /* paging I/O is always whole: the tail of a read is zeros, a write past the end is dropped */
    Irp->IoStatus.Information = !Paging ? Done : Write ? Stack->Parameters.Write.Length : Stack->Parameters.Read.Length;
    return STATUS_SUCCESS;
}

static
VOID
LxsBasic(PLXREQ R, PFILE_BASIC_INFORMATION Basic)
{
    Basic->CreationTime.QuadPart = R->CreationTime;
    Basic->LastAccessTime.QuadPart = R->AccessTime;
    Basic->LastWriteTime.QuadPart = R->WriteTime;
    Basic->ChangeTime.QuadPart = R->ChangeTime;
    Basic->FileAttributes = R->Attributes;
}

static
VOID
LxsStandard(PLXREQ R, PLXS_FCB Fcb, PFILE_STANDARD_INFORMATION Standard)
{
    Standard->AllocationSize.QuadPart = R->Alloc;
    Standard->EndOfFile.QuadPart = R->Size;
    Standard->NumberOfLinks = 1;
    Standard->DeletePending = Fcb->DeleteOnClose;
    Standard->Directory = Fcb->IsDirectory;
}

/* the path as a name, as far as it fits */
static
NTSTATUS
LxsName(PLXS_FCB Fcb, PFILE_NAME_INFORMATION Name, ULONG Room, PULONG Used)
{
    ULONG Fit = min((ULONG)Fcb->Path.Length, Room);
    Name->FileNameLength = Fcb->Path.Length;
    RtlCopyMemory(Name->FileName, Fcb->Path.Buffer, Fit);
    *Used = Fit;
    return Fit < Fcb->Path.Length ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
}

static
NTSTATUS
LxsQueryInformation(PIRP Irp, PIO_STACK_LOCATION Stack)
{
    PFILE_OBJECT FileObject = Stack->FileObject;
    PLXS_FCB Fcb = FileObject->FsContext;
    FILE_INFORMATION_CLASS Class = Stack->Parameters.QueryFile.FileInformationClass;
    ULONG Length = Stack->Parameters.QueryFile.Length, Used = 0, NameUsed;
    PVOID Buffer = Irp->AssociatedIrp.SystemBuffer;
    NTSTATUS Status;
    PLXREQ R;

    if (!Fcb) return STATUS_INVALID_DEVICE_REQUEST;
    Status = LxsStat(Fcb, &R);
    if (!NT_SUCCESS(Status)) return Status;

#define NEED(Size) if (Length < (Size)) { Status = STATUS_INFO_LENGTH_MISMATCH; break; }
    switch (Class)
    {
        case FileBasicInformation:
            NEED(sizeof(FILE_BASIC_INFORMATION));
            LxsBasic(R, Buffer);
            Used = sizeof(FILE_BASIC_INFORMATION);
            break;
        case FileStandardInformation:
            NEED(sizeof(FILE_STANDARD_INFORMATION));
            LxsStandard(R, Fcb, Buffer);
            Used = sizeof(FILE_STANDARD_INFORMATION);
            break;
        case FileInternalInformation:
            NEED(sizeof(FILE_INTERNAL_INFORMATION));
            ((PFILE_INTERNAL_INFORMATION)Buffer)->IndexNumber.QuadPart = R->FileId;
            Used = sizeof(FILE_INTERNAL_INFORMATION);
            break;
        case FileEaInformation:
            NEED(sizeof(FILE_EA_INFORMATION));
            ((PFILE_EA_INFORMATION)Buffer)->EaSize = 0;
            Used = sizeof(FILE_EA_INFORMATION);
            break;
        case FilePositionInformation:
            NEED(sizeof(FILE_POSITION_INFORMATION));
            ((PFILE_POSITION_INFORMATION)Buffer)->CurrentByteOffset = FileObject->CurrentByteOffset;
            Used = sizeof(FILE_POSITION_INFORMATION);
            break;
        case FileNameInformation:
        case FileNormalizedNameInformation:
            NEED(FIELD_OFFSET(FILE_NAME_INFORMATION, FileName));
            Status = LxsName(Fcb, Buffer, Length - FIELD_OFFSET(FILE_NAME_INFORMATION, FileName), &NameUsed);
            Used = FIELD_OFFSET(FILE_NAME_INFORMATION, FileName) + NameUsed;
            break;
        case FileAllInformation:
        {
            PFILE_ALL_INFORMATION All = Buffer;
            NEED(FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation.FileName));
            RtlZeroMemory(All, FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation.FileName));
            LxsBasic(R, &All->BasicInformation);
            LxsStandard(R, Fcb, &All->StandardInformation);
            All->InternalInformation.IndexNumber.QuadPart = R->FileId;
            All->PositionInformation.CurrentByteOffset = FileObject->CurrentByteOffset;
            Status = LxsName(Fcb, &All->NameInformation,
                             Length - FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation.FileName), &NameUsed);
            Used = FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation.FileName) + NameUsed;
            break;
        }
        case FileNetworkOpenInformation:
        {
            PFILE_NETWORK_OPEN_INFORMATION Open = Buffer;
            NEED(sizeof(*Open));
            Open->CreationTime.QuadPart = R->CreationTime;
            Open->LastAccessTime.QuadPart = R->AccessTime;
            Open->LastWriteTime.QuadPart = R->WriteTime;
            Open->ChangeTime.QuadPart = R->ChangeTime;
            Open->AllocationSize.QuadPart = R->Alloc;
            Open->EndOfFile.QuadPart = R->Size;
            Open->FileAttributes = R->Attributes;
            Used = sizeof(*Open);
            break;
        }
        case FileAttributeTagInformation:
            NEED(sizeof(FILE_ATTRIBUTE_TAG_INFORMATION));
            ((PFILE_ATTRIBUTE_TAG_INFORMATION)Buffer)->FileAttributes = R->Attributes;
            ((PFILE_ATTRIBUTE_TAG_INFORMATION)Buffer)->ReparseTag = 0;
            Used = sizeof(FILE_ATTRIBUTE_TAG_INFORMATION);
            break;
        case FileStreamInformation:
        {
            /* one unnamed data stream; a folder has none */
            static const WCHAR Data[] = L"::$DATA";
            PFILE_STREAM_INFORMATION Stream = Buffer;
            if (Fcb->IsDirectory) break;
            NEED(FIELD_OFFSET(FILE_STREAM_INFORMATION, StreamName) + sizeof(Data) - sizeof(WCHAR));
            Stream->NextEntryOffset = 0;
            Stream->StreamNameLength = sizeof(Data) - sizeof(WCHAR);
            Stream->StreamSize.QuadPart = R->Size;
            Stream->StreamAllocationSize.QuadPart = R->Alloc;
            RtlCopyMemory(Stream->StreamName, Data, sizeof(Data) - sizeof(WCHAR));
            Used = FIELD_OFFSET(FILE_STREAM_INFORMATION, StreamName) + sizeof(Data) - sizeof(WCHAR);
            break;
        }
        default:
            Status = STATUS_INVALID_PARAMETER;
            break;
    }
#undef NEED
    ExFreePoolWithTag(R, LXS_TAG);
    Irp->IoStatus.Information = Used;
    return Status;
}

static
NTSTATUS
LxsRename(PLXS_FCB Fcb, PIO_STACK_LOCATION Stack, PFILE_RENAME_INFORMATION Rename, ULONG Length)
{
    PFILE_OBJECT Target = Stack->Parameters.SetFile.FileObject;
    UNICODE_STRING Parent, Last, Name, NewPath;
    PLXREQ Request;
    NTSTATUS Status;

    if (Length < FIELD_OFFSET(FILE_RENAME_INFORMATION, FileName) ||
        Rename->FileNameLength > Length - FIELD_OFFSET(FILE_RENAME_INFORMATION, FileName))
        return STATUS_INVALID_PARAMETER;
    if (Fcb->Path.Length <= sizeof(WCHAR)) return STATUS_ACCESS_DENIED;

    if (Target)
    {
        PLXS_FCB TargetDirectory = Target->FsContext;
        if (!TargetDirectory) return STATUS_NOT_SAME_DEVICE;
        Status = LxsJoin(&TargetDirectory->Path, &Target->FileName, &NewPath);
    }
    else
    {
        Name.Buffer = Rename->FileName;
        Name.Length = Name.MaximumLength = (USHORT)Rename->FileNameLength;
        LxsSplit(&Fcb->Path, &Parent, &Last);
        Status = LxsJoin(&Parent, &Name, &NewPath);
    }
    if (!NT_SUCCESS(Status)) return Status;

    if (Fcb->Sections.ImageSectionObject && !MmFlushImageSection(&Fcb->Sections, MmFlushForDelete))
    {
        ExFreePoolWithTag(NewPath.Buffer, LXS_TAG);
        return STATUS_ACCESS_DENIED;
    }

    Request = LxsAllocRequest(LxOpRename);
    if (!Request)
    {
        ExFreePoolWithTag(NewPath.Buffer, LXS_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Request->Handle = Fcb->Handle;
    Request->Flags = Rename->ReplaceIfExists ? 1 : 0;
    LxsSetName(Request->Name2, &Request->Name2Length, &NewPath);
    LxsHost(Request);
    Status = Request->Status;
    ExFreePoolWithTag(Request, LXS_TAG);
    if (NT_SUCCESS(Status))
    {
        ExFreePoolWithTag(Fcb->Path.Buffer, LXS_TAG);
        Fcb->Path = NewPath;
    }
    else
    {
        ExFreePoolWithTag(NewPath.Buffer, LXS_TAG);
    }
    return Status;
}

static
NTSTATUS
LxsSetDelete(PLXS_FCB Fcb, BOOLEAN Delete)
{
    PLXREQ R;
    NTSTATUS Status;
    ULONG Attributes;
    BOOLEAN ReadOnly;

    if (!Delete)
    {
        Fcb->DeleteOnClose = FALSE;
        return STATUS_SUCCESS;
    }
    if (Fcb->Path.Length <= sizeof(WCHAR)) return STATUS_CANNOT_DELETE;
    /* the file goes at the last close, when nobody can be told any more that it may not */
    Status = LxsStat(Fcb, &R);
    if (!NT_SUCCESS(Status)) return Status;
    Attributes = R->Attributes;
    ReadOnly = R->Info != 0;    /* the Mac's files are Windows' to read only */
    ExFreePoolWithTag(R, LXS_TAG);
    if (ReadOnly) return STATUS_ACCESS_DENIED;
    if (Fcb->IsDirectory)
    {
        /* a folder must be empty: its listing has more than "." and ".." */
        PLXREQ Request = LxsAllocRequest(LxOpReadDir);
        if (!Request) return STATUS_INSUFFICIENT_RESOURCES;
        Request->Handle = Fcb->Handle;
        Request->Offset = 2;
        LxsHost(Request);
        Status = Request->Status;
        ExFreePoolWithTag(Request, LXS_TAG);
        if (Status != STATUS_NO_MORE_FILES) return STATUS_DIRECTORY_NOT_EMPTY;
    }
    else
    {
        if (Attributes & FILE_ATTRIBUTE_READONLY) return STATUS_CANNOT_DELETE;
        if (!MmFlushImageSection(&Fcb->Sections, MmFlushForDelete)) return STATUS_CANNOT_DELETE;
    }
    Fcb->DeleteOnClose = TRUE;
    return STATUS_SUCCESS;
}

static
NTSTATUS
LxsSetInformation(PIRP Irp, PIO_STACK_LOCATION Stack)
{
    PFILE_OBJECT FileObject = Stack->FileObject;
    PLXS_FCB Fcb = FileObject->FsContext;
    ULONG Length = Stack->Parameters.SetFile.Length;
    PVOID Buffer = Irp->AssociatedIrp.SystemBuffer;

    if (!Fcb) return STATUS_INVALID_DEVICE_REQUEST;
    switch (Stack->Parameters.SetFile.FileInformationClass)
    {
        case FileBasicInformation:
        {
            PFILE_BASIC_INFORMATION Basic = Buffer;
            PLXREQ Request;
            NTSTATUS Status;
            if (Length < sizeof(*Basic)) return STATUS_INFO_LENGTH_MISMATCH;
            if (Basic->LastAccessTime.QuadPart <= 0 && Basic->LastWriteTime.QuadPart <= 0) return STATUS_SUCCESS;
            Request = LxsAllocRequest(LxOpSetTimes);
            if (!Request) return STATUS_INSUFFICIENT_RESOURCES;
            Request->Handle = Fcb->Handle;
            Request->AccessTime = Basic->LastAccessTime.QuadPart > 0 ? Basic->LastAccessTime.QuadPart : 0;
            Request->WriteTime = Basic->LastWriteTime.QuadPart > 0 ? Basic->LastWriteTime.QuadPart : 0;
            LxsHost(Request);
            Status = Request->Status;
            ExFreePoolWithTag(Request, LXS_TAG);
            return Status;
        }
        case FilePositionInformation:
            if (Length < sizeof(FILE_POSITION_INFORMATION)) return STATUS_INFO_LENGTH_MISMATCH;
            FileObject->CurrentByteOffset = ((PFILE_POSITION_INFORMATION)Buffer)->CurrentByteOffset;
            return STATUS_SUCCESS;
        case FileEndOfFileInformation:
        case FileAllocationInformation:
        {
            LARGE_INTEGER Size = ((PFILE_END_OF_FILE_INFORMATION)Buffer)->EndOfFile;
            PLXREQ R;
            NTSTATUS Status;
            if (Length < sizeof(FILE_END_OF_FILE_INFORMATION)) return STATUS_INFO_LENGTH_MISMATCH;
            if (Fcb->IsDirectory) return STATUS_INVALID_PARAMETER;
            if (Stack->Parameters.SetFile.AdvanceOnly) return STATUS_SUCCESS;
            Status = LxsStat(Fcb, &R);
            if (!NT_SUCCESS(Status)) return Status;
            ExFreePoolWithTag(R, LXS_TAG);
            /* the allocation only cuts a file shorter */
            if (Stack->Parameters.SetFile.FileInformationClass == FileAllocationInformation &&
                Size.QuadPart >= Fcb->Header.FileSize.QuadPart)
                return STATUS_SUCCESS;
            if (Size.QuadPart < Fcb->Header.FileSize.QuadPart && !MmCanFileBeTruncated(&Fcb->Sections, &Size))
                return STATUS_USER_MAPPED_FILE;
            Status = LxsSimple(LxOpTruncate, Fcb, Size.QuadPart);
            if (NT_SUCCESS(Status))
            {
                Fcb->Header.FileSize = Size;
                Fcb->Header.ValidDataLength = Size;
                Fcb->Header.AllocationSize.QuadPart = (Size.QuadPart + 4095) & ~4095LL;
            }
            return Status;
        }
        case FileDispositionInformation:
            if (Length < sizeof(FILE_DISPOSITION_INFORMATION)) return STATUS_INFO_LENGTH_MISMATCH;
            return LxsSetDelete(Fcb, ((PFILE_DISPOSITION_INFORMATION)Buffer)->DeleteFile);
        case FileDispositionInformationEx:
            if (Length < sizeof(ULONG)) return STATUS_INFO_LENGTH_MISMATCH;
            return LxsSetDelete(Fcb, (*(PULONG)Buffer & 1) != 0);
        case FileRenameInformation:
        case FileRenameInformationEx:
            return LxsRename(Fcb, Stack, Buffer, Length);
        case FileValidDataLengthInformation:
            return STATUS_SUCCESS;
        default:
            return STATUS_INVALID_PARAMETER;
    }
}

/* one directory entry in the class asked for; FALSE if it does not fit */
static
BOOLEAN
LxsDirEntry(FILE_INFORMATION_CLASS Class, PUCHAR Out, ULONG Room, PLXREQ R, ULONG Index, PULONG Size)
{
    ULONG NameOffset, NameLength = R->NameLength;
    PFILE_DIRECTORY_INFORMATION Common = (PFILE_DIRECTORY_INFORMATION)Out;

    switch (Class)
    {
        case FileDirectoryInformation: NameOffset = FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileName); break;
        case FileFullDirectoryInformation: NameOffset = FIELD_OFFSET(FILE_FULL_DIR_INFORMATION, FileName); break;
        case FileBothDirectoryInformation: NameOffset = FIELD_OFFSET(FILE_BOTH_DIR_INFORMATION, FileName); break;
        case FileIdBothDirectoryInformation: NameOffset = FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileName); break;
        case FileIdFullDirectoryInformation: NameOffset = FIELD_OFFSET(FILE_ID_FULL_DIR_INFORMATION, FileName); break;
        case FileNamesInformation: NameOffset = FIELD_OFFSET(FILE_NAMES_INFORMATION, FileName); break;
        default: return FALSE;
    }
    if (NameOffset + NameLength > Room) return FALSE;
    RtlZeroMemory(Out, NameOffset);
    if (Class == FileNamesInformation)
    {
        PFILE_NAMES_INFORMATION Names = (PFILE_NAMES_INFORMATION)Out;
        Names->FileIndex = Index;
        Names->FileNameLength = NameLength;
    }
    else
    {
        Common->FileIndex = Index;
        Common->CreationTime.QuadPart = R->CreationTime;
        Common->LastAccessTime.QuadPart = R->AccessTime;
        Common->LastWriteTime.QuadPart = R->WriteTime;
        Common->ChangeTime.QuadPart = R->ChangeTime;
        Common->EndOfFile.QuadPart = R->Size;
        Common->AllocationSize.QuadPart = R->Alloc;
        Common->FileAttributes = R->Attributes;
        Common->FileNameLength = NameLength;
        if (Class == FileIdBothDirectoryInformation)
            ((PFILE_ID_BOTH_DIR_INFORMATION)Out)->FileId.QuadPart = R->FileId;
        if (Class == FileIdFullDirectoryInformation)
            ((PFILE_ID_FULL_DIR_INFORMATION)Out)->FileId.QuadPart = R->FileId;
    }
    RtlCopyMemory(Out + NameOffset, R->Name, NameLength);
    *Size = NameOffset + NameLength;
    return TRUE;
}

static
NTSTATUS
LxsQueryDirectory(PIRP Irp, PIO_STACK_LOCATION Stack)
{
    PFILE_OBJECT FileObject = Stack->FileObject;
    PLXS_FCB Fcb = FileObject->FsContext;
    FILE_INFORMATION_CLASS Class = Stack->Parameters.QueryDirectory.FileInformationClass;
    PUNICODE_STRING Pattern = Stack->Parameters.QueryDirectory.FileName;
    ULONG Length = Stack->Parameters.QueryDirectory.Length, Offset = 0, Size, Count = 0;
    PULONG PreviousNext = NULL;
    BOOLEAN Single = (Stack->Flags & SL_RETURN_SINGLE_ENTRY) != 0, First;
    PUCHAR Buffer;
    PLXREQ Request;
    NTSTATUS Status = STATUS_SUCCESS;
    UNICODE_STRING Name;

    if (!Fcb || !Fcb->IsDirectory) return STATUS_INVALID_PARAMETER;
    Buffer = Irp->MdlAddress ? MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority) : Irp->UserBuffer;
    if (!Buffer) return STATUS_INSUFFICIENT_RESOURCES;

    First = !Fcb->QueryStarted;
    if (First || (Stack->Flags & SL_RESTART_SCAN))
    {
        Fcb->DirIndex = 0;
        if (Pattern && Pattern->Length && !(Pattern->Length == sizeof(WCHAR) && Pattern->Buffer[0] == L'*'))
        {
            if (Fcb->Pattern.Buffer) RtlFreeUnicodeString(&Fcb->Pattern);
            Status = RtlUpcaseUnicodeString(&Fcb->Pattern, Pattern, TRUE);
            if (!NT_SUCCESS(Status)) return Status;
        }
        else if (First && Fcb->Pattern.Buffer)
        {
            RtlFreeUnicodeString(&Fcb->Pattern);
            RtlZeroMemory(&Fcb->Pattern, sizeof(Fcb->Pattern));
        }
        Fcb->QueryStarted = TRUE;
    }
    if (Stack->Flags & SL_INDEX_SPECIFIED) Fcb->DirIndex = Stack->Parameters.QueryDirectory.FileIndex;

    Request = LxsAllocRequest(LxOpReadDir);
    if (!Request) return STATUS_INSUFFICIENT_RESOURCES;

    _SEH2_TRY
    {
        for (;;)
        {
            Request->Op = LxOpReadDir;
            Request->Handle = Fcb->Handle;
            Request->Offset = Fcb->DirIndex;
            LxsHost(Request);
            if (Request->Status == STATUS_NO_MORE_FILES) break;
            if (!NT_SUCCESS(Request->Status))
            {
                Status = Request->Status;
                break;
            }
            Fcb->DirIndex = Request->Offset;   /* entries gone since the listing are skipped */
            Name.Buffer = Request->Name;
            Name.Length = Name.MaximumLength = Request->NameLength;
            if (Fcb->Pattern.Buffer && !FsRtlIsNameInExpression(&Fcb->Pattern, &Name, TRUE, NULL))
            {
                Fcb->DirIndex++;
                continue;
            }
            Offset = ALIGN_UP_BY(Offset, 8);
            if (Offset >= Length ||
                !LxsDirEntry(Class, Buffer + Offset, Length - Offset, Request, (ULONG)Fcb->DirIndex, &Size))
            {
                if (Count == 0)
                    Status = (Class == FileDirectoryInformation || Class == FileFullDirectoryInformation ||
                              Class == FileBothDirectoryInformation || Class == FileIdBothDirectoryInformation ||
                              Class == FileIdFullDirectoryInformation || Class == FileNamesInformation)
                             ? STATUS_BUFFER_OVERFLOW : STATUS_INVALID_INFO_CLASS;
                break;
            }
            if (PreviousNext) *PreviousNext = (ULONG)((Buffer + Offset) - (PUCHAR)PreviousNext);
            PreviousNext = (PULONG)(Buffer + Offset);   /* NextEntryOffset is first in every class */
            *PreviousNext = 0;
            Offset += Size;
            Count++;
            Fcb->DirIndex++;
            if (Single) break;
        }
    }
    _SEH2_EXCEPT(EXCEPTION_EXECUTE_HANDLER)
    {
        Status = _SEH2_GetExceptionCode();
    }
    _SEH2_END;

    ExFreePoolWithTag(Request, LXS_TAG);
    if (NT_SUCCESS(Status) && Count == 0)
        Status = (First && Fcb->Pattern.Buffer) ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES;
    if (Status == STATUS_BUFFER_OVERFLOW) Offset = 0;
    Irp->IoStatus.Information = NT_SUCCESS(Status) ? Offset : 0;
    return Status;
}

static
NTSTATUS
LxsQueryVolume(PIRP Irp, PIO_STACK_LOCATION Stack)
{
    static const WCHAR Label[] = L"Mac", FsName[] = L"LXFS";
    ULONG Length = Stack->Parameters.QueryVolume.Length, Used = 0;
    PVOID Buffer = Irp->AssociatedIrp.SystemBuffer;
    NTSTATUS Status = STATUS_SUCCESS;
    PLXREQ Request;
    ULONG64 Cluster;

    switch (Stack->Parameters.QueryVolume.FsInformationClass)
    {
        case FileFsVolumeInformation:
        {
            PFILE_FS_VOLUME_INFORMATION Volume = Buffer;
            ULONG Fit;
            if (Length < FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel)) return STATUS_INFO_LENGTH_MISMATCH;
            RtlZeroMemory(Volume, FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel));
            Volume->VolumeSerialNumber = 0x4D414321;
            Volume->VolumeLabelLength = sizeof(Label) - sizeof(WCHAR);
            Fit = min(Length - FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel), Volume->VolumeLabelLength);
            RtlCopyMemory(Volume->VolumeLabel, Label, Fit);
            Used = FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel) + Fit;
            if (Fit < Volume->VolumeLabelLength) Status = STATUS_BUFFER_OVERFLOW;
            break;
        }
        case FileFsSizeInformation:
        case FileFsFullSizeInformation:
            if (Length < (Stack->Parameters.QueryVolume.FsInformationClass == FileFsSizeInformation ?
                          sizeof(FILE_FS_SIZE_INFORMATION) : sizeof(FILE_FS_FULL_SIZE_INFORMATION)))
                return STATUS_INFO_LENGTH_MISMATCH;
            Request = LxsAllocRequest(LxOpVolume);
            if (!Request) return STATUS_INSUFFICIENT_RESOURCES;
            LxsHost(Request);
            Status = Request->Status;
            Cluster = Request->Length ? Request->Length : 4096;
            if (NT_SUCCESS(Status) && Stack->Parameters.QueryVolume.FsInformationClass == FileFsSizeInformation)
            {
                PFILE_FS_SIZE_INFORMATION Size = Buffer;
                Size->TotalAllocationUnits.QuadPart = Request->Size / Cluster;
                Size->AvailableAllocationUnits.QuadPart = Request->Alloc / Cluster;
                Size->SectorsPerAllocationUnit = (ULONG)(Cluster / 512);
                Size->BytesPerSector = 512;
                Used = sizeof(*Size);
            }
            else if (NT_SUCCESS(Status))
            {
                PFILE_FS_FULL_SIZE_INFORMATION Full = Buffer;
                Full->TotalAllocationUnits.QuadPart = Request->Size / Cluster;
                Full->CallerAvailableAllocationUnits.QuadPart = Request->Alloc / Cluster;
                Full->ActualAvailableAllocationUnits.QuadPart = Request->Alloc / Cluster;
                Full->SectorsPerAllocationUnit = (ULONG)(Cluster / 512);
                Full->BytesPerSector = 512;
                Used = sizeof(*Full);
            }
            ExFreePoolWithTag(Request, LXS_TAG);
            break;
        case FileFsDeviceInformation:
        {
            PFILE_FS_DEVICE_INFORMATION Device = Buffer;
            if (Length < sizeof(*Device)) return STATUS_INFO_LENGTH_MISMATCH;
            Device->DeviceType = FILE_DEVICE_DISK;
            Device->Characteristics = 0;
            Used = sizeof(*Device);
            break;
        }
        case FileFsAttributeInformation:
        {
            PFILE_FS_ATTRIBUTE_INFORMATION Attribute = Buffer;
            ULONG Fit;
            if (Length < FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName)) return STATUS_INFO_LENGTH_MISMATCH;
            Attribute->FileSystemAttributes = FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK;
            Attribute->MaximumComponentNameLength = 255;
            Attribute->FileSystemNameLength = sizeof(FsName) - sizeof(WCHAR);
            Fit = min(Length - FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName), Attribute->FileSystemNameLength);
            RtlCopyMemory(Attribute->FileSystemName, FsName, Fit);
            Used = FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName) + Fit;
            if (Fit < Attribute->FileSystemNameLength) Status = STATUS_BUFFER_OVERFLOW;
            break;
        }
        default:
            return STATUS_INVALID_PARAMETER;
    }
    Irp->IoStatus.Information = Used;
    return Status;
}

static
NTSTATUS
NTAPI
LxsDispatch(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PFILE_OBJECT FileObject = Stack->FileObject;
    PLXS_FCB Fcb = FileObject ? FileObject->FsContext : NULL;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(DeviceObject);
    Irp->IoStatus.Information = 0;
    FsRtlEnterFileSystem();
    /* the drive itself has no file to read, list or change */
    if (FileObject && !Fcb && FileObject->FsContext2 &&
        Stack->MajorFunction != IRP_MJ_CREATE && Stack->MajorFunction != IRP_MJ_CLEANUP &&
        Stack->MajorFunction != IRP_MJ_CLOSE && Stack->MajorFunction != IRP_MJ_FILE_SYSTEM_CONTROL &&
        Stack->MajorFunction != IRP_MJ_QUERY_VOLUME_INFORMATION)
    {
        Status = STATUS_INVALID_DEVICE_REQUEST;
    }
    else switch (Stack->MajorFunction)
    {
        case IRP_MJ_CREATE:
            Status = LxsCreate(Irp, Stack);
            break;
        case IRP_MJ_READ:
            Status = LxsReadWrite(Irp, Stack, FALSE);
            break;
        case IRP_MJ_WRITE:
            Status = LxsReadWrite(Irp, Stack, TRUE);
            break;
        case IRP_MJ_QUERY_INFORMATION:
            Status = LxsQueryInformation(Irp, Stack);
            break;
        case IRP_MJ_SET_INFORMATION:
            Status = LxsSetInformation(Irp, Stack);
            break;
        case IRP_MJ_DIRECTORY_CONTROL:
            Status = Stack->MinorFunction == IRP_MN_QUERY_DIRECTORY ? LxsQueryDirectory(Irp, Stack)
                                                                     : STATUS_INVALID_DEVICE_REQUEST;
            break;
        case IRP_MJ_QUERY_VOLUME_INFORMATION:
            Status = LxsQueryVolume(Irp, Stack);
            break;
        case IRP_MJ_FLUSH_BUFFERS:
            Status = Fcb ? LxsSimple(LxOpFlush, Fcb, 0) : STATUS_SUCCESS;
            break;
        case IRP_MJ_LOCK_CONTROL:
            if (!Fcb || Fcb->IsDirectory)
            {
                Status = STATUS_INVALID_PARAMETER;
                break;
            }
            /* this completes the request, at once or when the range is free */
            Status = FsRtlProcessFileLock(&Fcb->File->Locks, Irp, NULL);
            FsRtlExitFileSystem();
            return Status;
        case IRP_MJ_CLEANUP:
            if (Fcb)
            {
                FsRtlFastUnlockAll(&Fcb->File->Locks, FileObject, IoGetRequestorProcess(Irp), NULL);
                if (Fcb->Shared)
                {
                    ExAcquireFastMutex(&LxsFilesMutex);
                    IoRemoveShareAccess(FileObject, &Fcb->File->Share);
                    ExReleaseFastMutex(&LxsFilesMutex);
                    Fcb->Shared = FALSE;
                }
            }
            if (Fcb && (Fcb->DeleteOnClose || (FileObject->Flags & FO_DELETE_ON_CLOSE)))
            {
                if (Fcb->Sections.ImageSectionObject) MmFlushImageSection(&Fcb->Sections, MmFlushForDelete);
                LxsSimple(LxOpDelete, Fcb, 0);
            }
            if (FileObject) FileObject->Flags |= FO_CLEANUP_COMPLETE;
            Status = STATUS_SUCCESS;
            break;
        case IRP_MJ_CLOSE:
            if (Fcb)
            {
                LxsSimple(LxOpClose, Fcb, 0);
                FileObject->FsContext = NULL;
                LxsReleaseFile(Fcb->File);
                LxsFreeFcb(Fcb);
            }
            Status = STATUS_SUCCESS;
            break;
        case IRP_MJ_FILE_SYSTEM_CONTROL:
            /* "is it still there?" A handle for the name alone does not reach a file system */
            Status = Stack->Parameters.FileSystemControl.FsControlCode == FSCTL_IS_VOLUME_MOUNTED &&
                     FileObject->FsContext2 != LXS_VOLUME_QUERY ? STATUS_SUCCESS : STATUS_INVALID_DEVICE_REQUEST;
            break;
        case IRP_MJ_QUERY_EA:
        case IRP_MJ_SET_EA:
            Status = STATUS_EAS_NOT_SUPPORTED;
            break;
        default:
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;
    }
    FsRtlExitFileSystem();
    Irp->IoStatus.Status = Status;
    IoCompleteRequest(Irp, IO_DISK_INCREMENT);
    return Status;
}

static
NTSTATUS
NTAPI
LxsDriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    UNICODE_STRING Device = RTL_CONSTANT_STRING(L"\\Device\\LiberoxsShare");
    WCHAR LinkBuffer[] = L"\\DosDevices\\M:";
    UNICODE_STRING Link;
    NTSTATUS Status;
    ULONG Index;

    UNREFERENCED_PARAMETER(RegistryPath);
    InitializeListHead(&LxsFiles);
    ExInitializeFastMutex(&LxsFilesMutex);
    for (Index = 0; Index <= IRP_MJ_MAXIMUM_FUNCTION; Index++)
        DriverObject->MajorFunction[Index] = LxsDispatch;

    Status = IoCreateDevice(DriverObject, 0, &Device, FILE_DEVICE_DISK_FILE_SYSTEM, 0, FALSE, &LxsDevice);
    if (!NT_SUCCESS(Status)) return Status;
    LxsDevice->Flags |= DO_DIRECT_IO;
    LxsDevice->Flags &= ~DO_DEVICE_INITIALIZING;

    LinkBuffer[12] = LxsLetter;
    RtlInitUnicodeString(&Link, LinkBuffer);
    Status = IoCreateSymbolicLink(&Link, &Device);
    DPRINT1("liberoxs: the Mac folder is %wZ (%lx)\n", &Link, Status);
    return STATUS_SUCCESS;
}

VOID
NTAPI
LiberoxsShareInit(VOID)
{
    UNICODE_STRING Name = RTL_CONSTANT_STRING(L"\\FileSystem\\LiberoxsShare");
    PLXREQ Request = LxsAllocRequest(LxOpInfo);
    NTSTATUS Status;

    if (!Request) return;
    LxsHost(Request);
    Status = Request->Status;
    if (NT_SUCCESS(Status) && Request->Length >= 'A' && Request->Length <= 'Z') LxsLetter = (WCHAR)Request->Length;
    ExFreePoolWithTag(Request, LXS_TAG);
    if (!NT_SUCCESS(Status)) return;    /* no folder shared */

    Status = IoCreateDriver(&Name, LxsDriverEntry);
    if (!NT_SUCCESS(Status)) DPRINT1("liberoxs: the share driver did not start (%lx)\n", Status);
}
