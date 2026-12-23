/*
 * PROJECT:     liberoxs (LiberNT's kernel in a macOS process)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     The Mac window's keyboard and mouse as a Windows keyboard and
 *              mouse (the host collects the events: host/kscreen.c)
 */

#include <ntoskrnl.h>
#include <ntddkbd.h>
#include <ntddmou.h>

#define NDEBUG
#include <debug.h>

/*
 * One keyboard and one mouse, each a device the PnP manager is told about
 * (IoReportDetectedDevice) with the keyboard or mouse device interface, which
 * is how win32k finds input devices. win32k reads KEYBOARD_INPUT_DATA and
 * MOUSE_INPUT_DATA records from them, as it would from kbdclass and mouclass.
 *
 * A system thread asks the host for the window's events every 8 ms
 * (`brk #0x5eca`: x1 = a buffer of LXINPUT_EVENT, x2 = how many fit; x0 =
 * how many came), keeps them per device, and completes the pending read.
 */

#define LXI_TAG 'IxlL'
#define LXI_QUEUE 256

typedef struct _LXINPUT_EVENT
{
    USHORT Kind;        /* 1 key, 2 mouse, 3 the window was closed, 4 a message for lxagent, 5 the clock is wrong, 6 for lxcon number Code */
    USHORT Flags;       /* key: KEY_BREAK, KEY_E0; mouse: MOUSE_MOVE_ABSOLUTE */
    USHORT Code;        /* key: the scan code */
    USHORT Buttons;     /* mouse: the ButtonFlags */
    LONG X, Y;          /* mouse: 0..65535 across the screen */
    SHORT Wheel;        /* mouse: ButtonData with MOUSE_WHEEL */
    USHORT Reserved;
} LXINPUT_EVENT, *PLXINPUT_EVENT;
C_ASSERT(sizeof(LXINPUT_EVENT) == 20);

typedef struct _LXI_DEVICE
{
    BOOLEAN Keyboard;
    PDEVICE_OBJECT Lower;
    KSPIN_LOCK Lock;
    PIRP Pending;
    ULONG Head, Count;
    union
    {
        KEYBOARD_INPUT_DATA Key[LXI_QUEUE];
        MOUSE_INPUT_DATA Mouse[LXI_QUEUE];
    } Queue;
} LXI_DEVICE, *PLXI_DEVICE;

static const GUID LxiKeyboardInterface = { 0x884b96c3, 0x56ef, 0x11d1, { 0xbc, 0x8c, 0x00, 0xa0, 0xc9, 0x14, 0x05, 0xdd } };
static const GUID LxiMouseInterface = { 0x378de44c, 0x56ef, 0x11d1, { 0xbc, 0x8c, 0x00, 0xa0, 0xc9, 0x14, 0x05, 0xdd } };
static PLXI_DEVICE LxiKeyboard, LxiMouse;
static BOOLEAN LxiWindow;

static
LONG64
LxiCall(ULONG64 Operation, PLXINPUT_EVENT Events, ULONG Room)
{
    register ULONG64 X0 __asm__("x0") = Operation;
    register ULONG64 X1 __asm__("x1") = (ULONG64)Events;
    register ULONG64 X2 __asm__("x2") = Room;
    __asm__ volatile("brk #0x5eca" : "+r"(X0) : "r"(X1), "r"(X2) : "memory");
    return (LONG64)X0;
}

static
LONG
LxiHost(PLXINPUT_EVENT Events, ULONG Room)
{
    return (LONG)LxiCall(0, Events, Room);
}

/* the Mac slept, or its clock was corrected: x0 = 5 is the time now, UTC */
static WORK_QUEUE_ITEM LxiClockItem;
static volatile LONG LxiClockQueued;

static
VOID
NTAPI
LxiSetClock(PVOID Context)
{
    LARGE_INTEGER Now;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Context);
    InterlockedExchange(&LxiClockQueued, 0);
    Now.QuadPart = LxiCall(5, NULL, 0);
    if (Now.QuadPart <= 0) return;
    Status = ZwSetSystemTime(&Now, NULL);
    if (!NT_SUCCESS(Status)) DPRINT1("liberoxs: the clock was not set (%lx)\n", Status);
}

/* moves queued records into the pending read; under the lock */
static
PIRP
LxiFill(PLXI_DEVICE Device)
{
    PIRP Irp = Device->Pending;
    PIO_STACK_LOCATION Stack;
    ULONG Size, Room, N, Index;

    if (!Irp || Device->Count == 0) return NULL;
    if (IoSetCancelRoutine(Irp, NULL) == NULL) return NULL;    /* being cancelled */
    Device->Pending = NULL;

    Stack = IoGetCurrentIrpStackLocation(Irp);
    Size = Device->Keyboard ? sizeof(KEYBOARD_INPUT_DATA) : sizeof(MOUSE_INPUT_DATA);
    Room = Stack->Parameters.Read.Length / Size;
    N = min(Room, Device->Count);
    for (Index = 0; Index < N; Index++)
    {
        ULONG Slot = (Device->Head + Index) % LXI_QUEUE;
        RtlCopyMemory((PUCHAR)Irp->AssociatedIrp.SystemBuffer + Index * Size,
                      Device->Keyboard ? (PVOID)&Device->Queue.Key[Slot] : (PVOID)&Device->Queue.Mouse[Slot], Size);
    }
    Device->Head = (Device->Head + N) % LXI_QUEUE;
    Device->Count -= N;
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = N * Size;
    return Irp;
}

static
VOID
LxiPush(PLXI_DEVICE Device, PLXINPUT_EVENT Event)
{
    KIRQL Irql;
    PIRP Done;
    ULONG Slot;

    KeAcquireSpinLock(&Device->Lock, &Irql);
    if (Device->Count == LXI_QUEUE)    /* full: the oldest goes */
    {
        Device->Head = (Device->Head + 1) % LXI_QUEUE;
        Device->Count--;
    }
    Slot = (Device->Head + Device->Count) % LXI_QUEUE;
    if (Device->Keyboard)
    {
        PKEYBOARD_INPUT_DATA Key = &Device->Queue.Key[Slot];
        RtlZeroMemory(Key, sizeof(*Key));
        Key->MakeCode = Event->Code;
        Key->Flags = Event->Flags;
    }
    else
    {
        PMOUSE_INPUT_DATA Mouse = &Device->Queue.Mouse[Slot];
        RtlZeroMemory(Mouse, sizeof(*Mouse));
        Mouse->Flags = Event->Flags;
        Mouse->ButtonFlags = Event->Buttons;
        Mouse->ButtonData = (USHORT)Event->Wheel;
        Mouse->LastX = Event->X;
        Mouse->LastY = Event->Y;
    }
    Device->Count++;
    Done = LxiFill(Device);
    KeReleaseSpinLock(&Device->Lock, Irql);
    if (Done) IoCompleteRequest(Done, IO_KEYBOARD_INCREMENT);
}

/*
 * The window was closed: what Windows still holds in memory goes to the disk
 * first, then the host is told it may stop (x1 = 0, x2 = 1).
 */
static WORK_QUEUE_ITEM LxiCloseItem;
static BOOLEAN LxiClosing;

static
VOID
NTAPI
LxiClose(PVOID Context)
{
    UNICODE_STRING Machine = RTL_CONSTANT_STRING(L"\\Registry\\Machine");
    UNICODE_STRING Volume;
    OBJECT_ATTRIBUTES Attributes;
    IO_STATUS_BLOCK Io;
    HANDLE Handle;
    NTSTATUS Status;
    WCHAR Letter[] = L"\\??\\X:";

    UNREFERENCED_PARAMETER(Context);

    /* the top key: all of the registry */
    InitializeObjectAttributes(&Attributes, &Machine, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    Status = ZwOpenKey(&Handle, KEY_READ, &Attributes);
    if (NT_SUCCESS(Status))
    {
        Status = ZwFlushKey(Handle);
        ZwClose(Handle);
    }
    if (!NT_SUCCESS(Status)) DPRINT1("liberoxs: closing: the registry was not written (%lx)\n", Status);

    /* the volume: all of its files */
    Letter[4] = SharedUserData->NtSystemRoot[0];
    RtlInitUnicodeString(&Volume, Letter);
    InitializeObjectAttributes(&Attributes, &Volume, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    Status = ZwOpenFile(&Handle, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &Attributes, &Io,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_SYNCHRONOUS_IO_NONALERT);
    if (NT_SUCCESS(Status))
    {
        Status = ZwFlushBuffersFile(Handle, &Io);
        ZwClose(Handle);
    }
    if (!NT_SUCCESS(Status)) DPRINT1("liberoxs: closing: the disk was not written (%lx)\n", Status);

    LxiHost(NULL, 1);
}

/*
 * lxagent.exe, liberoxs' helper program in Windows, waits for this event and then takes
 * the host's messages itself (host/kagent.c). Any program may wait for it: a program
 * of the user, whoever that is, has to.
 */
static PKEVENT LxiAgentEvent;
/* the same for lxcon, one for each Mac terminal (host/kterm.c): \LiberoxsConsole0 to 15 */
#define LXI_CONSOLES 16
static PKEVENT LxiConsoleEvent[LXI_CONSOLES];

static
PKEVENT
LxiCreateEvent(PCWSTR Text)
{
    UNICODE_STRING Name;
    OBJECT_ATTRIBUTES Attributes;
    SECURITY_DESCRIPTOR Security;
    PKEVENT Event = NULL;
    HANDLE Handle;
    NTSTATUS Status;

    RtlInitUnicodeString(&Name, Text);
    RtlCreateSecurityDescriptor(&Security, SECURITY_DESCRIPTOR_REVISION);
    RtlSetDaclSecurityDescriptor(&Security, TRUE, NULL, FALSE);
    InitializeObjectAttributes(&Attributes, &Name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | OBJ_PERMANENT, NULL, &Security);
    Status = ZwCreateEvent(&Handle, EVENT_ALL_ACCESS, &Attributes, SynchronizationEvent, FALSE);
    if (NT_SUCCESS(Status))
    {
        Status = ObReferenceObjectByHandle(Handle, EVENT_ALL_ACCESS, ExEventObjectType, KernelMode, (PVOID *)&Event, NULL);
        ZwClose(Handle);
    }
    if (!NT_SUCCESS(Status)) DPRINT1("liberoxs: no event %S (%lx)\n", Text, Status);
    return NT_SUCCESS(Status) ? Event : NULL;
}

static
VOID
LxiCreateAgentEvent(VOID)
{
    WCHAR Name[] = L"\\LiberoxsConsole0";
    ULONG Index;

    LxiAgentEvent = LxiCreateEvent(L"\\LiberoxsHost");
    for (Index = 0; Index < LXI_CONSOLES; Index++)
    {
        Name[RTL_NUMBER_OF(Name) - 2] = L"0123456789ABCDEF"[Index];
        LxiConsoleEvent[Index] = LxiCreateEvent(Name);
    }
}

/* take what the host has queued (at or below DISPATCH_LEVEL) */
static LXINPUT_EVENT LxiEvents[64];
static
VOID
LxiDrain(VOID)
{
    LONG N, Index;

    do
    {
        N = LxiHost(LxiEvents, 64);
        for (Index = 0; Index < N; Index++)
        {
            if (LxiEvents[Index].Kind == 1 && LxiKeyboard) LxiPush(LxiKeyboard, &LxiEvents[Index]);
            if (LxiEvents[Index].Kind == 2 && LxiMouse) LxiPush(LxiMouse, &LxiEvents[Index]);
            if (LxiEvents[Index].Kind == 4 && LxiAgentEvent) KeSetEvent(LxiAgentEvent, IO_NO_INCREMENT, FALSE);
            if (LxiEvents[Index].Kind == 6 && LxiEvents[Index].Code < LXI_CONSOLES && LxiConsoleEvent[LxiEvents[Index].Code])
                KeSetEvent(LxiConsoleEvent[LxiEvents[Index].Code], IO_NO_INCREMENT, FALSE);
            if (LxiEvents[Index].Kind == 5 && InterlockedExchange(&LxiClockQueued, 1) == 0)
            {
                ExInitializeWorkItem(&LxiClockItem, LxiSetClock, NULL);
                ExQueueWorkItem(&LxiClockItem, DelayedWorkQueue);
            }
            if (LxiEvents[Index].Kind == 3 && !LxiClosing)
            {
                LxiClosing = TRUE;
                ExInitializeWorkItem(&LxiCloseItem, LxiClose, NULL);
                ExQueueWorkItem(&LxiCloseItem, DelayedWorkQueue);
            }
        }
    } while (N == 64);
}

/*
 * The host raises line LXI_LINE when it queues an event, and again while
 * events wait (level-triggered: the HAL may hold or drop one that comes at a
 * higher IRQL); the ISR queues the DPC that takes them. Without the line, a
 * thread asks every 8 ms.
 */
#define LXI_LINE 48
static PKINTERRUPT LxiInterrupt;
static KDPC LxiDpc;

static
VOID
NTAPI
LxiDpcRoutine(PKDPC Dpc, PVOID Context, PVOID Arg1, PVOID Arg2)
{
    UNREFERENCED_PARAMETER(Dpc); UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Arg1); UNREFERENCED_PARAMETER(Arg2);
    LxiDrain();
}

static
BOOLEAN
NTAPI
LxiIsr(PKINTERRUPT Interrupt, PVOID Context)
{
    UNREFERENCED_PARAMETER(Interrupt); UNREFERENCED_PARAMETER(Context);
    KeInsertQueueDpc(&LxiDpc, NULL, NULL);
    return TRUE;
}

static
BOOLEAN
LxiConnect(VOID)
{
    KIRQL Irql;
    KAFFINITY Affinity;
    ULONG Vector;
    NTSTATUS Status;

    KeInitializeDpc(&LxiDpc, LxiDpcRoutine, NULL);
    Vector = HalGetInterruptVector(Internal, 0, LXI_LINE, LXI_LINE, &Irql, &Affinity);
    if (!Vector || !Affinity) return FALSE;
    Status = IoConnectInterrupt(&LxiInterrupt, LxiIsr, NULL, NULL, Vector, Irql, Irql,
                                LevelSensitive, FALSE, Affinity, FALSE);
    if (!NT_SUCCESS(Status))
    {
        DPRINT1("liberoxs: input interrupt %lu not connected (%lx); polling\n", Vector, Status);
        return FALSE;
    }
    KeInsertQueueDpc(&LxiDpc, NULL, NULL);    /* anything queued before */
    return TRUE;
}

static
VOID
NTAPI
LxiPoll(PVOID Context)
{
    LARGE_INTEGER Interval;

    UNREFERENCED_PARAMETER(Context);
    Interval.QuadPart = -80000;    /* 8 ms */
    for (;;)
    {
        KeDelayExecutionThread(KernelMode, FALSE, &Interval);
        LxiDrain();
    }
}

static
VOID
NTAPI
LxiCancel(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PLXI_DEVICE Device = DeviceObject->DeviceExtension;
    KIRQL Irql;

    IoReleaseCancelSpinLock(Irp->CancelIrql);
    KeAcquireSpinLock(&Device->Lock, &Irql);
    if (Device->Pending == Irp) Device->Pending = NULL;
    KeReleaseSpinLock(&Device->Lock, Irql);
    Irp->IoStatus.Status = STATUS_CANCELLED;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
}

static
NTSTATUS
LxiRead(PLXI_DEVICE Device, PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    ULONG Size = Device->Keyboard ? sizeof(KEYBOARD_INPUT_DATA) : sizeof(MOUSE_INPUT_DATA);
    KIRQL Irql;
    PIRP Done;

    UNREFERENCED_PARAMETER(DeviceObject);
    if (Stack->Parameters.Read.Length < Size)
    {
        Irp->IoStatus.Status = STATUS_BUFFER_TOO_SMALL;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_BUFFER_TOO_SMALL;
    }
    KeAcquireSpinLock(&Device->Lock, &Irql);
    if (Device->Pending)
    {
        KeReleaseSpinLock(&Device->Lock, Irql);
        Irp->IoStatus.Status = STATUS_DEVICE_BUSY;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_DEVICE_BUSY;
    }
    IoMarkIrpPending(Irp);
    Device->Pending = Irp;
    IoSetCancelRoutine(Irp, LxiCancel);
    if (Irp->Cancel && IoSetCancelRoutine(Irp, NULL))
    {
        Device->Pending = NULL;
        KeReleaseSpinLock(&Device->Lock, Irql);
        Irp->IoStatus.Status = STATUS_CANCELLED;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_PENDING;
    }
    Done = LxiFill(Device);
    KeReleaseSpinLock(&Device->Lock, Irql);
    if (Done) IoCompleteRequest(Done, IO_KEYBOARD_INCREMENT);
    return STATUS_PENDING;
}

static
NTSTATUS
LxiControl(PLXI_DEVICE Device, PIRP Irp)
{
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    ULONG Out = Stack->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID Buffer = Irp->AssociatedIrp.SystemBuffer;

    Irp->IoStatus.Information = 0;
    switch (Stack->Parameters.DeviceIoControl.IoControlCode)
    {
        case IOCTL_KEYBOARD_QUERY_ATTRIBUTES:
        {
            PKEYBOARD_ATTRIBUTES A = Buffer;
            if (!Device->Keyboard || Out < sizeof(*A)) return STATUS_BUFFER_TOO_SMALL;
            RtlZeroMemory(A, sizeof(*A));
            A->KeyboardIdentifier.Type = 4;     /* 101/102-key enhanced */
            A->KeyboardMode = 1;
            A->NumberOfFunctionKeys = 12;
            A->NumberOfIndicators = 3;
            A->NumberOfKeysTotal = 101;
            A->InputDataQueueLength = LXI_QUEUE;
            A->KeyRepeatMinimum.Rate = 2;
            A->KeyRepeatMinimum.Delay = 250;
            A->KeyRepeatMaximum.Rate = 30;
            A->KeyRepeatMaximum.Delay = 1000;
            Irp->IoStatus.Information = sizeof(*A);
            return STATUS_SUCCESS;
        }
        case IOCTL_KEYBOARD_QUERY_INDICATORS:
        case IOCTL_KEYBOARD_QUERY_TYPEMATIC:
            if (!Device->Keyboard || Out < sizeof(KEYBOARD_INDICATOR_PARAMETERS)) return STATUS_BUFFER_TOO_SMALL;
            RtlZeroMemory(Buffer, sizeof(KEYBOARD_INDICATOR_PARAMETERS));
            Irp->IoStatus.Information = sizeof(KEYBOARD_INDICATOR_PARAMETERS);
            return STATUS_SUCCESS;
        case IOCTL_KEYBOARD_SET_INDICATORS:
        case IOCTL_KEYBOARD_SET_TYPEMATIC:
            return STATUS_SUCCESS;
        case IOCTL_MOUSE_QUERY_ATTRIBUTES:
        {
            PMOUSE_ATTRIBUTES A = Buffer;
            if (Device->Keyboard || Out < sizeof(*A)) return STATUS_BUFFER_TOO_SMALL;
            RtlZeroMemory(A, sizeof(*A));
            A->MouseIdentifier = MOUSE_HID_HARDWARE;
            A->NumberOfButtons = 3;
            A->SampleRate = 125;
            A->InputDataQueueLength = LXI_QUEUE;
            Irp->IoStatus.Information = sizeof(*A);
            return STATUS_SUCCESS;
        }
        default:
            return STATUS_NOT_SUPPORTED;
    }
}

static
NTSTATUS
NTAPI
LxiDispatch(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PLXI_DEVICE Device = DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS Status;

    switch (Stack->MajorFunction)
    {
        case IRP_MJ_READ:
            return LxiRead(Device, DeviceObject, Irp);
        case IRP_MJ_DEVICE_CONTROL:
        case IRP_MJ_INTERNAL_DEVICE_CONTROL:
            Status = LxiControl(Device, Irp);
            break;
        case IRP_MJ_PNP:
            IoSkipCurrentIrpStackLocation(Irp);
            return IoCallDriver(Device->Lower, Irp);
        case IRP_MJ_POWER:
            PoStartNextPowerIrp(Irp);
            IoSkipCurrentIrpStackLocation(Irp);
            return PoCallDriver(Device->Lower, Irp);
        case IRP_MJ_CREATE:
        case IRP_MJ_CLOSE:
        case IRP_MJ_CLEANUP:
            Status = STATUS_SUCCESS;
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
PLXI_DEVICE
LxiCreate(PDRIVER_OBJECT DriverObject, BOOLEAN Keyboard)
{
    PDEVICE_OBJECT Pdo = NULL, Fdo;
    UNICODE_STRING Link;
    PLXI_DEVICE Device;
    NTSTATUS Status;

    Status = IoReportDetectedDevice(DriverObject, InterfaceTypeUndefined, (ULONG)-1, (ULONG)-1,
                                    NULL, NULL, FALSE, &Pdo);
    if (!NT_SUCCESS(Status))
    {
        DPRINT1("liberoxs: no %s device (%lx)\n", Keyboard ? "keyboard" : "mouse", Status);
        return NULL;
    }
    Status = IoCreateDevice(DriverObject, sizeof(LXI_DEVICE), NULL,
                            Keyboard ? FILE_DEVICE_KEYBOARD : FILE_DEVICE_MOUSE, 0, FALSE, &Fdo);
    if (!NT_SUCCESS(Status)) return NULL;
    Device = Fdo->DeviceExtension;
    RtlZeroMemory(Device, sizeof(*Device));
    Device->Keyboard = Keyboard;
    KeInitializeSpinLock(&Device->Lock);
    Device->Lower = IoAttachDeviceToDeviceStack(Fdo, Pdo);
    Fdo->Flags |= DO_BUFFERED_IO | DO_POWER_PAGABLE;
    Fdo->Flags &= ~DO_DEVICE_INITIALIZING;

    Status = IoRegisterDeviceInterface(Pdo, Keyboard ? &LxiKeyboardInterface : &LxiMouseInterface, NULL, &Link);
    if (NT_SUCCESS(Status))
    {
        Status = IoSetDeviceInterfaceState(&Link, TRUE);
        DPRINT1("liberoxs: the Mac window's %s is %wZ (%lx)\n", Keyboard ? "keyboard" : "mouse", &Link, Status);
        RtlFreeUnicodeString(&Link);
    }
    else
    {
        DPRINT1("liberoxs: the %s interface was not registered (%lx)\n", Keyboard ? "keyboard" : "mouse", Status);
    }
    return Device;
}

static
NTSTATUS
NTAPI
LxiDriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    HANDLE Thread;
    ULONG Index;

    UNREFERENCED_PARAMETER(RegistryPath);
    for (Index = 0; Index <= IRP_MJ_MAXIMUM_FUNCTION; Index++)
        DriverObject->MajorFunction[Index] = LxiDispatch;
    LxiCreateAgentEvent();
    if (LxiWindow)
    {
        LxiKeyboard = LxiCreate(DriverObject, TRUE);
        LxiMouse = LxiCreate(DriverObject, FALSE);
    }
    if (!LxiConnect() &&
        NT_SUCCESS(PsCreateSystemThread(&Thread, THREAD_ALL_ACCESS, NULL, NULL, NULL, LxiPoll, NULL)))
        ZwClose(Thread);
    return STATUS_SUCCESS;
}

VOID
NTAPI
LiberoxsInputInit(VOID)
{
    UNICODE_STRING Name = RTL_CONSTANT_STRING(L"\\Driver\\LiberoxsInput");
    NTSTATUS Status;

    LxiWindow = LxiHost(NULL, 0) >= 0;     /* without one: only the clock, and a clean end (Ctrl+]) */
    Status = IoCreateDriver(&Name, LxiDriverEntry);
    if (!NT_SUCCESS(Status)) DPRINT1("liberoxs: the input driver did not start (%lx)\n", Status);
}
