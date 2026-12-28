/*
 * PROJECT:     liberoxs (LiberNT's kernel in a macOS process)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     \\.\LxGpu: programs' Vulkan driver to the Mac's GPU (docs/gpu.md)
 */

#include <ntoskrnl.h>
#include <libernt/lxgpu.h>

#define NDEBUG
#include <debug.h>

/*
 * One handle is one context, whose drawing a process on the Mac does (host/kgpu.c).
 * Commands and pictures are in memory that the host shares with it, beside
 * Windows' RAM in the machine; this device maps pieces of it into the program,
 * passes on what is not in there, and lets threads wait. The host never makes
 * us wait: it raises line 51 when something has changed that somebody waits for.
 */

#define LXG_TAG 'GpxL'

typedef struct _LXG_BLOB
{
    LIST_ENTRY Entry;
    ULONG Resource;
    PVOID Address;                  /* in the program, or NULL */
} LXG_BLOB, *PLXG_BLOB;

typedef struct _LXG_WAITER
{
    LIST_ENTRY Entry;
    KEVENT Event;
} LXG_WAITER, *PLXG_WAITER;

typedef struct _LXG_CONTEXT
{
    LIST_ENTRY Entry;               /* LxgContexts */
    ULONG Id;
    PEPROCESS Process;
    struct lxgpu_status *Status;    /* the host's page: beside RAM, so not in our tables, but there in this process */
    ULONG64 StatusPhysical;
    PVOID StatusAddress;            /* in the program, read-only */
    LIST_ENTRY Waiters;             /* with LxgLock */
    FAST_MUTEX Lock;                /* what follows, and mapping */
    LIST_ENTRY Blobs;
    ULONG LastResource;
} LXG_CONTEXT, *PLXG_CONTEXT;

static LIST_ENTRY LxgContexts;
static KSPIN_LOCK LxgLock;
static KDPC LxgDpc;
static PKINTERRUPT LxgInterrupt;

static
LONG64
LxgHost(ULONG64 Operation, ULONG64 A, ULONG64 B, ULONG64 C, ULONG64 D, ULONG64 E)
{
    register ULONG64 X0 __asm__("x0") = Operation;
    register ULONG64 X1 __asm__("x1") = A;
    register ULONG64 X2 __asm__("x2") = B;
    register ULONG64 X3 __asm__("x3") = C;
    register ULONG64 X4 __asm__("x4") = D;
    register ULONG64 X5 __asm__("x5") = E;
    __asm__ volatile("brk #0x5ed0" : "+r"(X0) : "r"(X1), "r"(X2), "r"(X3), "r"(X4), "r"(X5) : "memory");
    return (LONG64)X0;
}

static
VOID
NTAPI
LxgDpcRoutine(PKDPC Dpc, PVOID DeferredContext, PVOID SystemArgument1, PVOID SystemArgument2)
{
    PLIST_ENTRY Entry, Waiter;
    LONG64 Id;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(DeferredContext);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);
    KeAcquireSpinLockAtDpcLevel(&LxgLock);
    while ((Id = LxgHost(LXGPU_HOST_CHANGED, 0, 0, 0, 0, 0)) > 0)
    {
        for (Entry = LxgContexts.Flink; Entry != &LxgContexts; Entry = Entry->Flink)
        {
            PLXG_CONTEXT Context = CONTAINING_RECORD(Entry, LXG_CONTEXT, Entry);

            if (Context->Id != (ULONG)Id) continue;
            for (Waiter = Context->Waiters.Flink; Waiter != &Context->Waiters; Waiter = Waiter->Flink)
                KeSetEvent(&CONTAINING_RECORD(Waiter, LXG_WAITER, Entry)->Event, IO_NO_INCREMENT, FALSE);
            break;
        }
    }
    KeReleaseSpinLockFromDpcLevel(&LxgLock);
}

static
BOOLEAN
NTAPI
LxgIsr(PKINTERRUPT Interrupt, PVOID ServiceContext)
{
    UNREFERENCED_PARAMETER(Interrupt);
    UNREFERENCED_PARAMETER(ServiceContext);
    KeInsertQueueDpc(&LxgDpc, NULL, NULL);
    return TRUE;
}

/* until the host's count is not Seen; Timeout as for KeWaitForSingleObject */
static
NTSTATUS
LxgWait(PLXG_CONTEXT Context, ULONG Seen, KPROCESSOR_MODE Mode, PLARGE_INTEGER Timeout)
{
    NTSTATUS Status = STATUS_SUCCESS;
    LXG_WAITER Waiter;
    KIRQL OldIrql;

    KeInitializeEvent(&Waiter.Event, NotificationEvent, FALSE);
    KeAcquireSpinLock(&LxgLock, &OldIrql);
    InsertTailList(&Context->Waiters, &Waiter.Entry);
    InterlockedIncrement((volatile LONG *)&Context->Status->waiting);
    KeReleaseSpinLock(&LxgLock, OldIrql);
    MemoryBarrier();

    if (Context->Status->count == Seen && !Context->Status->dead)
        Status = KeWaitForSingleObject(&Waiter.Event, UserRequest, Mode, FALSE, Timeout);

    KeAcquireSpinLock(&LxgLock, &OldIrql);
    RemoveEntryList(&Waiter.Entry);
    InterlockedDecrement((volatile LONG *)&Context->Status->waiting);
    KeReleaseSpinLock(&LxgLock, OldIrql);
    return Status;
}

/* Size bytes of the host's memory at Physical, in the program that asks */
static
NTSTATUS
LxgMap(ULONG64 Physical, ULONG64 Size, BOOLEAN Write, PVOID *Address)
{
    ULONG64 Pages = (Size + PAGE_SIZE - 1) >> PAGE_SHIFT, Index;
    NTSTATUS Status = STATUS_SUCCESS;
    PMDL Mdl;

    if (!Pages || Pages >= (MAXULONG >> PAGE_SHIFT)) return STATUS_INVALID_PARAMETER;
    Mdl = ExAllocatePoolWithTag(NonPagedPool, sizeof(MDL) + (SIZE_T)Pages * sizeof(PFN_NUMBER), LXG_TAG);
    if (!Mdl) return STATUS_INSUFFICIENT_RESOURCES;
    MmInitializeMdl(Mdl, NULL, (SIZE_T)Pages << PAGE_SHIFT);
    Mdl->MdlFlags |= MDL_PAGES_LOCKED | MDL_IO_SPACE;
    for (Index = 0; Index < Pages; Index++)
        MmGetMdlPfnArray(Mdl)[Index] = (PFN_NUMBER)((Physical >> PAGE_SHIFT) + Index);
    _SEH2_TRY
    {
        *Address = MmMapLockedPagesSpecifyCache(Mdl, UserMode, MmCached, NULL, FALSE,
                                                NormalPagePriority | (Write ? 0 : MdlMappingNoWrite));
        if (!*Address) Status = STATUS_INSUFFICIENT_RESOURCES;
    }
    _SEH2_EXCEPT(EXCEPTION_EXECUTE_HANDLER)
    {
        Status = _SEH2_GetExceptionCode();
    }
    _SEH2_END;
    ExFreePoolWithTag(Mdl, LXG_TAG);    /* the mapping does not need it */
    return Status;
}

static
VOID
LxgUnmap(PVOID Address)
{
    MDL Mdl;

    if (!Address) return;
    MmInitializeMdl(&Mdl, NULL, PAGE_SIZE);
    MmUnmapLockedPages(Address, &Mdl);
}

static
NTSTATUS
LxgInit(PLXG_CONTEXT Context, struct lxgpu_init *Init)
{
    NTSTATUS Status = STATUS_SUCCESS;
    LONG64 Size;

    RtlZeroMemory(Init, sizeof(*Init));
    for (;;)
    {
        ULONG Seen = Context->Status->count;

        Size = LxgHost(LXGPU_HOST_CAPSET, Context->Id, (ULONG64)(ULONG_PTR)Init->capset, sizeof(Init->capset), 0, 0);
        if (Size < 0) return STATUS_DEVICE_NOT_READY;
        if (Size > 0) break;
        Status = LxgWait(Context, Seen, UserMode, NULL);
        if (Status != STATUS_SUCCESS) return STATUS_CANCELLED;
    }
    Init->capset_size = (ULONG)Size;
    ExAcquireFastMutex(&Context->Lock);
    if (!Context->StatusAddress)
        Status = LxgMap(Context->StatusPhysical, sizeof(struct lxgpu_status), FALSE, &Context->StatusAddress);
    ExReleaseFastMutex(&Context->Lock);
    Init->status = (ULONG64)(ULONG_PTR)Context->StatusAddress;
    return Status;
}

static
NTSTATUS
LxgCreateBlob(PLXG_CONTEXT Context, struct lxgpu_create Create, struct lxgpu_created *Created)
{
    PLXG_BLOB Blob;
    LONG64 Place;
    NTSTATUS Status = STATUS_SUCCESS;

    if (!Create.size) return STATUS_INVALID_PARAMETER;
    Blob = ExAllocatePoolWithTag(NonPagedPool, sizeof(*Blob), LXG_TAG);
    if (!Blob) return STATUS_INSUFFICIENT_RESOURCES;
    Blob->Address = NULL;
    ExAcquireFastMutex(&Context->Lock);
    Blob->Resource = ++Context->LastResource;
    ExReleaseFastMutex(&Context->Lock);

    if (LxgHost(LXGPU_HOST_CREATE, Context->Id, Blob->Resource, Create.blob, Create.size, Create.flags) < 0)
    {
        ExFreePoolWithTag(Blob, LXG_TAG);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    for (;;)
    {
        ULONG Seen = Context->Status->count;

        Place = LxgHost(LXGPU_HOST_CREATED, Context->Id, Blob->Resource, 0, 0, 0);
        if (Place) break;
        if (LxgWait(Context, Seen, UserMode, NULL) != STATUS_SUCCESS) { Status = STATUS_CANCELLED; break; }
    }
    if (Place < 0) Status = STATUS_INSUFFICIENT_RESOURCES;
    if (NT_SUCCESS(Status))
    {
        ExAcquireFastMutex(&Context->Lock);
        if (Create.map) Status = LxgMap((ULONG64)Place, Create.size, TRUE, &Blob->Address);
        if (NT_SUCCESS(Status)) InsertTailList(&Context->Blobs, &Blob->Entry);
        ExReleaseFastMutex(&Context->Lock);
    }
    if (!NT_SUCCESS(Status))
    {
        LxgHost(LXGPU_HOST_UNREF, Context->Id, Blob->Resource, 0, 0, 0);
        ExFreePoolWithTag(Blob, LXG_TAG);
        return Status;
    }
    Created->resource = Blob->Resource;
    Created->reserved = 0;
    Created->address = (ULONG64)(ULONG_PTR)Blob->Address;
    return Status;
}

static
NTSTATUS
LxgUnref(PLXG_CONTEXT Context, ULONG Resource)
{
    PLIST_ENTRY Entry;
    PLXG_BLOB Blob = NULL;

    ExAcquireFastMutex(&Context->Lock);
    for (Entry = Context->Blobs.Blink; Entry != &Context->Blobs; Entry = Entry->Blink)
    {
        if (CONTAINING_RECORD(Entry, LXG_BLOB, Entry)->Resource != Resource) continue;
        Blob = CONTAINING_RECORD(Entry, LXG_BLOB, Entry);
        RemoveEntryList(Entry);
        LxgUnmap(Blob->Address);    /* before the host may use the memory again */
        break;
    }
    ExReleaseFastMutex(&Context->Lock);
    if (!Blob) return STATUS_NOT_FOUND;
    LxgHost(LXGPU_HOST_UNREF, Context->Id, Resource, 0, 0, 0);
    ExFreePoolWithTag(Blob, LXG_TAG);
    return STATUS_SUCCESS;
}

static
NTSTATUS
LxgControl(PLXG_CONTEXT Context, ULONG Code, PVOID Buffer, ULONG In, ULONG Out, PULONG_PTR Information)
{
    /* the addresses are the program's that opened it */
    if (!Context || PsGetCurrentProcess() != Context->Process) return STATUS_INVALID_DEVICE_REQUEST;
    switch (Code)
    {
        case LXGPU_INIT:
            if (Out < sizeof(struct lxgpu_init)) return STATUS_BUFFER_TOO_SMALL;
            *Information = sizeof(struct lxgpu_init);
            return LxgInit(Context, Buffer);

        case LXGPU_SUBMIT:
        {
            struct lxgpu_submit *Submit = Buffer;

            if (In < sizeof(*Submit) || Submit->ring >= LXGPU_RINGS) return STATUS_INVALID_PARAMETER;
            return LxgHost(LXGPU_HOST_SUBMIT, Context->Id, (ULONG64)(ULONG_PTR)(Submit + 1), In - sizeof(*Submit),
                           Submit->ring, Submit->fence) < 0 ? STATUS_DEVICE_NOT_CONNECTED : STATUS_SUCCESS;
        }

        case LXGPU_CREATE:
            if (In < sizeof(struct lxgpu_create) || Out < sizeof(struct lxgpu_created)) return STATUS_INVALID_PARAMETER;
            *Information = sizeof(struct lxgpu_created);
            return LxgCreateBlob(Context, *(struct lxgpu_create *)Buffer, Buffer);

        case LXGPU_UNREF:
            if (In < sizeof(ULONG)) return STATUS_INVALID_PARAMETER;
            return LxgUnref(Context, *(PULONG)Buffer);

        case LXGPU_WAIT:
        {
            struct lxgpu_wait *Wait = Buffer;
            LARGE_INTEGER Timeout;

            if (In < sizeof(*Wait)) return STATUS_INVALID_PARAMETER;
            Timeout.QuadPart = -Wait->timeout;
            return LxgWait(Context, Wait->seen, UserMode, Wait->timeout < 0 ? NULL : &Timeout);
        }

        case LXGPU_WAKE:
            LxgHost(LXGPU_HOST_BUMP, Context->Id, 0, 0, 0, 0);
            return STATUS_SUCCESS;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

static
NTSTATUS
LxgOpen(PFILE_OBJECT FileObject)
{
    PLXG_CONTEXT Context = ExAllocatePoolWithTag(NonPagedPool, sizeof(*Context), LXG_TAG);
    KIRQL OldIrql;

    if (!Context) return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(Context, sizeof(*Context));
    Context->Id = (ULONG)LxgHost(LXGPU_HOST_OPEN, (ULONG64)(ULONG_PTR)PsGetCurrentProcessId(), 0, 0, 0, 0);
    if (!Context->Id)
    {
        ExFreePoolWithTag(Context, LXG_TAG);
        return STATUS_NO_SUCH_DEVICE;
    }
    Context->StatusPhysical = (ULONG64)LxgHost(LXGPU_HOST_STATUS, Context->Id, 0, 0, 0, 0);
    Context->Status = (struct lxgpu_status *)(KSEG0_BASE + Context->StatusPhysical);
    Context->Process = PsGetCurrentProcess();
    ObReferenceObject(Context->Process);
    InitializeListHead(&Context->Waiters);
    InitializeListHead(&Context->Blobs);
    ExInitializeFastMutex(&Context->Lock);
    KeAcquireSpinLock(&LxgLock, &OldIrql);
    InsertTailList(&LxgContexts, &Context->Entry);
    KeReleaseSpinLock(&LxgLock, OldIrql);
    FileObject->FsContext = Context;
    return STATUS_SUCCESS;
}

/* the last handle is closed: nothing of the host's memory stays in the program */
static
VOID
LxgCleanup(PLXG_CONTEXT Context)
{
    KAPC_STATE ApcState;
    BOOLEAN Other = PsGetCurrentProcess() != Context->Process;

    if (Other) KeStackAttachProcess(&Context->Process->Pcb, &ApcState);
    ExAcquireFastMutex(&Context->Lock);
    while (!IsListEmpty(&Context->Blobs))
    {
        PLXG_BLOB Blob = CONTAINING_RECORD(RemoveHeadList(&Context->Blobs), LXG_BLOB, Entry);

        LxgUnmap(Blob->Address);
        ExFreePoolWithTag(Blob, LXG_TAG);
    }
    LxgUnmap(Context->StatusAddress);
    Context->StatusAddress = NULL;
    ExReleaseFastMutex(&Context->Lock);
    if (Other) KeUnstackDetachProcess(&ApcState);
}

static
VOID
LxgClose(PLXG_CONTEXT Context)
{
    KIRQL OldIrql;

    KeAcquireSpinLock(&LxgLock, &OldIrql);
    RemoveEntryList(&Context->Entry);
    KeReleaseSpinLock(&LxgLock, OldIrql);
    LxgHost(LXGPU_HOST_CLOSE, Context->Id, 0, 0, 0, 0);     /* with all its resources */
    ObDereferenceObject(Context->Process);
    ExFreePoolWithTag(Context, LXG_TAG);
}

static
NTSTATUS
NTAPI
LxgDispatch(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    PLXG_CONTEXT Context = Stack->FileObject ? Stack->FileObject->FsContext : NULL;
    NTSTATUS Status = STATUS_SUCCESS;

    UNREFERENCED_PARAMETER(DeviceObject);
    Irp->IoStatus.Information = 0;
    switch (Stack->MajorFunction)
    {
        case IRP_MJ_CREATE:
            Status = LxgOpen(Stack->FileObject);
            break;
        case IRP_MJ_CLEANUP:
            if (Context) LxgCleanup(Context);
            break;
        case IRP_MJ_CLOSE:
            if (Context) LxgClose(Context);
            break;
        case IRP_MJ_DEVICE_CONTROL:
            Status = LxgControl(Context, Stack->Parameters.DeviceIoControl.IoControlCode, Irp->AssociatedIrp.SystemBuffer,
                                Stack->Parameters.DeviceIoControl.InputBufferLength,
                                Stack->Parameters.DeviceIoControl.OutputBufferLength, &Irp->IoStatus.Information);
            if (!NT_SUCCESS(Status)) Irp->IoStatus.Information = 0;
            break;
        default:
            Status = STATUS_INVALID_DEVICE_REQUEST;
            break;
    }
    Irp->IoStatus.Status = Status;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return Status;
}

static
NTSTATUS
NTAPI
LxgDriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    UNICODE_STRING Name = RTL_CONSTANT_STRING(L"\\Device\\LxGpu");
    UNICODE_STRING Link = RTL_CONSTANT_STRING(L"\\DosDevices\\LxGpu");
    /*
     * Who may use it: every user, also in a process of low integrity (LW), which a browser's graphics process is. A page's own process is
     * not let in: its token does not count as an authenticated user's (AU).
     */
    static const WCHAR Access[] = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;AU)(A;;GRGW;;;BU)S:(ML;;NW;;;LW)";
    PSECURITY_DESCRIPTOR Security;
    PDEVICE_OBJECT Device;
    KAFFINITY Affinity;
    NTSTATUS Status;
    ULONG Vector, Index;
    KIRQL Irql;

    UNREFERENCED_PARAMETER(RegistryPath);
    for (Index = 0; Index <= IRP_MJ_MAXIMUM_FUNCTION; Index++)
        DriverObject->MajorFunction[Index] = LxgDispatch;
    InitializeListHead(&LxgContexts);
    KeInitializeSpinLock(&LxgLock);
    KeInitializeDpc(&LxgDpc, LxgDpcRoutine, NULL);
    Vector = HalGetInterruptVector(Internal, 0, LXGPU_LINE, LXGPU_LINE, &Irql, &Affinity);
    if (!Vector || !Affinity) return STATUS_INSUFFICIENT_RESOURCES;
    Status = IoConnectInterrupt(&LxgInterrupt, LxgIsr, NULL, NULL, Vector, Irql, Irql, LevelSensitive, FALSE, Affinity, FALSE);
    if (!NT_SUCCESS(Status)) return Status;
    Status = IoCreateDevice(DriverObject, 0, &Name, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &Device);
    if (!NT_SUCCESS(Status)) return Status;
    Status = SeConvertStringSecurityDescriptorToSecurityDescriptor(Access, 1, &Security, NULL);
    if (NT_SUCCESS(Status))
    {
        Status = ObSetSecurityObjectByPointer(Device, DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION, Security);
        ExFreePoolWithTag(Security, TAG_SD);
    }
    /* then low integrity stays outside, as with any device */
    if (!NT_SUCCESS(Status)) DPRINT1("liberoxs: the GPU's device keeps the default access (%lx)\n", Status);
    Device->Flags &= ~DO_DEVICE_INITIALIZING;
    return IoCreateSymbolicLink(&Link, &Name);
}

VOID
NTAPI
LiberoxsGpuInit(VOID)
{
    UNICODE_STRING Name = RTL_CONSTANT_STRING(L"\\Driver\\LiberoxsGpu");
    NTSTATUS Status = IoCreateDriver(&Name, LxgDriverEntry);

    if (!NT_SUCCESS(Status)) DPRINT1("liberoxs: the GPU's device did not start (%lx)\n", Status);
}
