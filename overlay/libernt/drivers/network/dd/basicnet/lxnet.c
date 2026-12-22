/*
 * PROJECT:     liberoxs (LiberNT's kernel in a macOS process)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     The network adapter of liberoxs: Ethernet frames to and from
 *              the host, which routes them (libslirp, host/knet.c)
 *
 * A third adapter for basicnet.c, beside hardware.c and kdnic.c. The host
 * answers `brk #0x5ecb` itself: x0 = the operation, x1 = a buffer, x2 = its
 * size; x0 comes back as the result (-1: no network on the host).
 *   1  the adapter's MAC address into x1 (6 bytes)
 *   2  send the frame in x1, x2 bytes long
 *   3  the next received frame into x1, at most x2 bytes: its length, or 0
 * The device is ROOT\LXNET, set up in the registry (lxnet_reg.inf), with
 * TCP/IP bound to it. basicnet.c polls for frames while there is traffic;
 * when it has gone quiet (polling once a second, BASICNET_IDLE_INTERVAL in
 * CMakeLists.txt), the host raises interrupt line 49 for frames waiting, and
 * that starts a poll at once.
 */

#include "basicnet.h"

const BASICNET_PLATFORM BasicNetPlatform =
{
    "liberoxs network adapter",
    NDIS_MINIPORT_ATTRIBUTES_NDIS_WDM | NDIS_MINIPORT_ATTRIBUTES_SURPRISE_REMOVE_OK,
    NdisInterfaceInternal
};

#define LXNET_INFO    1
#define LXNET_SEND    2
#define LXNET_RECEIVE 3
#define LXNET_TAG 'teNL'

/* the adapter's memory: one received frame, then one to send */
typedef struct _LXNET_MEMORY
{
    UCHAR Receive[2048];
    UCHAR Send[2048];
    ULONG ReceiveLength;
} LXNET_MEMORY, *PLXNET_MEMORY;

#define LXNET_LINE 49

static volatile LONG LxNetAttached;
static PBASICNET_ADAPTER LxNetAdapter;
static PKINTERRUPT LxNetInterrupt;
static KDPC LxNetDpc;

static
LONG64
LxNetHost(ULONG64 Op, PVOID Buffer, ULONG64 Size)
{
    register ULONG64 X0 __asm__("x0") = Op;
    register ULONG64 X1 __asm__("x1") = (ULONG64)Buffer;
    register ULONG64 X2 __asm__("x2") = Size;

    __asm__ volatile("brk #0x5ecb" : "+r"(X0) : "r"(X1), "r"(X2) : "memory");
    return (LONG64)X0;
}

static
NTSTATUS
NTAPI
LxNetInitializeController(
    _In_ PKDNET_SHARED_DATA KdNet)
{
    UCHAR Mac[8];

    if (LxNetHost(LXNET_INFO, Mac, sizeof(Mac)) < 0)
        return STATUS_NO_SUCH_DEVICE;
    RtlCopyMemory(KdNet->TargetMacAddress, Mac, MAC_ADDRESS_SIZE);
    KdNet->LinkSpeed = 1000;    /* Mbit/s */
    KdNet->LinkDuplex = 1;      /* full */
    *KdNet->LinkState = 1;
    return STATUS_SUCCESS;
}

static
VOID
NTAPI
LxNetShutdownController(
    _In_ PVOID Adapter)
{
    UNREFERENCED_PARAMETER(Adapter);
}

static
NTSTATUS
NTAPI
LxNetGetRxPacket(
    _In_ PVOID Adapter,
    _Out_ PULONG Handle,
    _Out_ PVOID *Packet,
    _Out_ PULONG Length)
{
    PLXNET_MEMORY Memory = Adapter;
    LONG64 Got = LxNetHost(LXNET_RECEIVE, Memory->Receive, sizeof(Memory->Receive));

    if (Got <= 0)
        return STATUS_IO_TIMEOUT;
    *Handle = 0;
    *Packet = Memory->Receive;
    *Length = (ULONG)Got;
    return STATUS_SUCCESS;
}

static
VOID
NTAPI
LxNetReleaseRxPacket(
    _In_ PVOID Adapter,
    _In_ ULONG Handle)
{
    UNREFERENCED_PARAMETER(Adapter);
    UNREFERENCED_PARAMETER(Handle);
}

static
NTSTATUS
NTAPI
LxNetGetTxPacket(
    _In_ PVOID Adapter,
    _Out_ PULONG Handle)
{
    UNREFERENCED_PARAMETER(Adapter);
    *Handle = 0;
    return STATUS_SUCCESS;
}

static
PVOID
NTAPI
LxNetGetPacketAddress(
    _In_ PVOID Adapter,
    _In_ ULONG Handle)
{
    UNREFERENCED_PARAMETER(Handle);
    return ((PLXNET_MEMORY)Adapter)->Send;
}

static
NTSTATUS
NTAPI
LxNetSendTxPacket(
    _In_ PVOID Adapter,
    _In_ ULONG Handle,
    _In_ ULONG Length)
{
    PLXNET_MEMORY Memory = Adapter;

    UNREFERENCED_PARAMETER(Handle);
    if (Length > sizeof(Memory->Send))
        return STATUS_INVALID_PARAMETER;
    /* the host takes the frame at once: the buffer is free again */
    return LxNetHost(LXNET_SEND, Memory->Send, Length) < 0 ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
}

/* frames are waiting: poll now rather than at the next quiet-time poll */
static
VOID
NTAPI
LxNetDpcRoutine(PKDPC Dpc, PVOID Context, PVOID Arg1, PVOID Arg2)
{
    PBASICNET_ADAPTER Adapter = LxNetAdapter;

    UNREFERENCED_PARAMETER(Dpc); UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Arg1); UNREFERENCED_PARAMETER(Arg2);
    if (Adapter && Adapter->Timer && Adapter->Running)
        ExSetTimer(Adapter->Timer, -1, 0, NULL);
}

static
BOOLEAN
NTAPI
LxNetIsr(PKINTERRUPT Interrupt, PVOID Context)
{
    UNREFERENCED_PARAMETER(Interrupt); UNREFERENCED_PARAMETER(Context);
    KeInsertQueueDpc(&LxNetDpc, NULL, NULL);
    return TRUE;
}

VOID
BasicNetPlatformInitialize(VOID)
{
}

static
VOID
LxNetConnect(VOID)
{
    KIRQL Irql;
    KAFFINITY Affinity;
    ULONG Vector;
    NTSTATUS Status;

    if (LxNetInterrupt)
        return;
    KeInitializeDpc(&LxNetDpc, LxNetDpcRoutine, NULL);
    Vector = HalGetInterruptVector(Internal, 0, LXNET_LINE, LXNET_LINE, &Irql, &Affinity);
    if (!Vector || !Affinity)
        return;
    Status = IoConnectInterrupt(&LxNetInterrupt, LxNetIsr, NULL, NULL, Vector, Irql, Irql,
                                LevelSensitive, FALSE, Affinity, FALSE);
    if (!NT_SUCCESS(Status))
    {
        /* without it, frames wait for the next quiet-time poll: slow, but they come */
        DPRINT1("lxnet: interrupt %lu not connected (%lx)\n", Vector, Status);
        LxNetInterrupt = NULL;
    }
}

NDIS_STATUS
BasicNetPlatformAttach(
    _Inout_ PBASICNET_ADAPTER Adapter,
    _In_opt_ PNDIS_RESOURCE_LIST Resources)
{
    PLXNET_MEMORY Memory;
    UCHAR Mac[8];

    UNREFERENCED_PARAMETER(Resources);

    if (LxNetHost(LXNET_INFO, Mac, sizeof(Mac)) < 0)
        return NDIS_STATUS_ADAPTER_NOT_FOUND;   /* the host has no network */
    if (InterlockedExchange(&LxNetAttached, TRUE))
        return NDIS_STATUS_RESOURCE_CONFLICT;

    /* non-paged: the host writes received frames straight into it */
    Memory = ExAllocatePoolZero(NonPagedPoolNx, sizeof(*Memory), LXNET_TAG);
    if (!Memory)
    {
        InterlockedExchange(&LxNetAttached, FALSE);
        return NDIS_STATUS_RESOURCES;
    }
    Adapter->Memory = Memory;
    Adapter->MemoryLength = sizeof(*Memory);
    Adapter->Nic.FunctionCount = KDNET_EXT_EXPORTS;
    Adapter->Nic.KdInitializeController = LxNetInitializeController;
    Adapter->Nic.KdShutdownController = LxNetShutdownController;
    Adapter->Nic.KdGetRxPacket = LxNetGetRxPacket;
    Adapter->Nic.KdReleaseRxPacket = LxNetReleaseRxPacket;
    Adapter->Nic.KdGetTxPacket = LxNetGetTxPacket;
    Adapter->Nic.KdGetPacketAddress = LxNetGetPacketAddress;
    Adapter->Nic.KdSendTxPacket = LxNetSendTxPacket;
    LxNetAdapter = Adapter;
    LxNetConnect();
    return NDIS_STATUS_SUCCESS;
}

VOID
BasicNetPlatformDetach(
    _Inout_ PBASICNET_ADAPTER Adapter)
{
    if (!Adapter->Memory)
        return;
    LxNetAdapter = NULL;
    KeFlushQueuedDpcs();
    ExFreePoolWithTag(Adapter->Memory, LXNET_TAG);
    Adapter->Memory = NULL;
    InterlockedExchange(&LxNetAttached, FALSE);
}

VOID
BasicNetPlatformReset(
    _Inout_ PBASICNET_ADAPTER Adapter)
{
    UNREFERENCED_PARAMETER(Adapter);
}

VOID
BasicNetPlatformService(VOID)
{
}
