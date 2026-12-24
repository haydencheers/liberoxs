/*
 * PROJECT:     liberoxs (LiberNT's kernel in a macOS process)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     The sound card of liberoxs: what Windows plays goes to the Mac
 *
 * k1xaudio is a sound driver in two halves: what Windows sees (miniport.cpp,
 * stream.cpp, k1xaudio.cpp) and the chip (hardware.cpp, the class
 * CK1xAudioAdapter). This is another chip for the same Windows half. The host
 * (host/ksound.c) is the chip: it reads the buffer at the pace of a clock and
 * raises line 50 at the end of each period. It answers `brk #0x5ecc` itself:
 * x0 = the operation, x1 and x2 = its arguments; x0 comes back as the result.
 *   1  is there sound: 0, or -1
 *   2  the buffer: x1 = its physical address, x2 = its size | the size of a period << 32
 *   3  start, from the beginning of the buffer
 *   4  stop
 *   5  where the host is reading: bytes from the buffer's start
 *   6  the volume: x1 = left, x2 = right, in 1/65536 dB; both this low: silence
 *   7  take the interrupt: how many periods have ended since the last time
 *  17  is there a microphone: 0, or -1; 18 to 21: as 2 to 5, for recording
 * Operation 7 says both: periods played, and periods recorded << 32. Without a
 * microphone the capture half of the filters is hidden.
 */

#include "private.h"

#define LXA_PRESENT 1
#define LXA_BUFFER 2
#define LXA_START 3
#define LXA_STOP 4
#define LXA_POSITION 5
#define LXA_VOLUME 6
#define LXA_INTERRUPT 7
#define LXA_LINE 50
#define LXA_SILENCE (-200 * 65536)

#define LXA_MICROPHONE 17
#define LXA_CAPTURE 16          /* added to 2 to 5 */

static PKINTERRUPT LxaInterrupt;
static BOOLEAN LxaHasMicrophone;

static LONG64
LxaHost(ULONG64 Op, ULONG64 A, ULONG64 B)
{
    register ULONG64 X0 __asm__("x0") = Op;
    register ULONG64 X1 __asm__("x1") = A;
    register ULONG64 X2 __asm__("x2") = B;

    __asm__ volatile("brk #0x5ecc" : "+r"(X0) : "r"(X1), "r"(X2) : "memory");
    return (LONG64)X0;
}

static BOOLEAN
NTAPI
LxaIsr(PKINTERRUPT Interrupt, PVOID Context)
{
    UNREFERENCED_PARAMETER(Interrupt);
    KeInsertQueueDpc(static_cast<PKDPC>(Context), NULL, NULL);
    return TRUE;
}

CK1xAudioAdapter::CK1xAudioAdapter()
{
    /* operator new has zeroed the rest */
    KeInitializeSpinLock(&m_EventLock);
    m_Directions[1].Capture = TRUE;
}

CK1xAudioAdapter::~CK1xAudioAdapter()
{
    Shutdown();
}

NTSTATUS
NTAPI
CK1xAudioAdapter::QueryInterface(REFIID InterfaceId, PVOID *Interface)
{
    if (!Interface)
        return STATUS_INVALID_PARAMETER;
    if (IsEqualGUIDAligned(InterfaceId, IID_IUnknown))
    {
        *Interface = static_cast<PUNKNOWN>(this);
        AddRef();
        return STATUS_SUCCESS;
    }
    *Interface = NULL;
    return STATUS_NOINTERFACE;
}

NTSTATUS
CK1xAudioAdapter::Initialize(PDEVICE_OBJECT DeviceObject, PRESOURCELIST ResourceList)
{
    KIRQL Irql;
    KAFFINITY Affinity;
    ULONG Vector;
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(ResourceList);
    m_DeviceObject = DeviceObject;
    if (LxaHost(LXA_PRESENT, 0, 0) != 0)
        return STATUS_NO_SUCH_DEVICE;

    /* the render half comes first in every table */
    LxaHasMicrophone = LxaHost(LXA_MICROPHONE, 0, 0) == 0;
    if (!LxaHasMicrophone)
    {
        K1xAudioWaveFilterDescriptor.PinCount = 2;
        K1xAudioWaveFilterDescriptor.NodeCount = 1;
        K1xAudioWaveFilterDescriptor.ConnectionCount = 2;
        K1xAudioTopologyFilterDescriptor.PinCount = 2;
        K1xAudioTopologyFilterDescriptor.ConnectionCount = 3;
    }
    const_cast<PPCPIN_DESCRIPTOR>(K1xAudioTopologyFilterDescriptor.Pins)[1].KsPinDescriptor.Category = &KSNODETYPE_SPEAKER;

    KeInitializeDpc(&m_Dpc, DpcRoutine, this);
    Vector = HalGetInterruptVector(Internal, 0, LXA_LINE, LXA_LINE, &Irql, &Affinity);
    if (!Vector || !Affinity)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    Status = IoConnectInterrupt(&LxaInterrupt, LxaIsr, &m_Dpc, NULL, Vector, Irql, Irql,
                                LevelSensitive, FALSE, Affinity, FALSE);
    if (!NT_SUCCESS(Status))
    {
        LxaInterrupt = NULL;
        DbgPrint("liberoxs: the sound interrupt was not connected (0x%08lx)\n", Status);
    }
    return Status;
}

VOID
CK1xAudioAdapter::Shutdown()
{
    PPORTEVENTS PortEvents;

    if (InterlockedExchange(&m_Shutdown, 1))
        return;
    Stop(FALSE);
    Stop(TRUE);
    PortEvents = static_cast<PPORTEVENTS>(InterlockedExchangePointer(&m_JackPortEvents, NULL));
    if (PortEvents)
        PortEvents->Release();
    if (LxaInterrupt)
    {
        IoDisconnectInterrupt(LxaInterrupt);
        LxaInterrupt = NULL;
        KeFlushQueuedDpcs();
    }
}

NTSTATUS
CK1xAudioAdapter::RegisterJackEventPort(PPORTEVENTS PortEvents)
{
    if (!PortEvents || m_Shutdown)
        return STATUS_INVALID_DEVICE_STATE;
    PortEvents->AddRef();
    if (InterlockedCompareExchangePointer(&m_JackPortEvents, PortEvents, NULL))
    {
        PortEvents->Release();
        return STATUS_DEVICE_BUSY;
    }
    return STATUS_SUCCESS;
}

BOOLEAN
CK1xAudioAdapter::ClaimStream(BOOLEAN Capture)
{
    return (!Capture || LxaHasMicrophone) && InterlockedCompareExchange(&m_Directions[Capture ? 1 : 0].Open, 1, 0) == 0;
}

VOID
CK1xAudioAdapter::ReleaseStream(BOOLEAN Capture)
{
    InterlockedExchange(&m_Directions[Capture ? 1 : 0].Open, 0);
}

NTSTATUS
CK1xAudioAdapter::AllocateBuffer(
    BOOLEAN Capture,
    PPORTWAVERTSTREAM PortStream,
    ULONG NotificationCount,
    ULONG RequestedSize,
    PMDL *AudioBufferMdl,
    ULONG *ActualSize,
    ULONG *OffsetFromFirstPage,
    MEMORY_CACHING_TYPE *CacheType)
{
    PK1XAUDIO_DIRECTION Direction = &m_Directions[Capture ? 1 : 0];
    PHYSICAL_ADDRESS Low, High;

    if ((Capture && !LxaHasMicrophone) || !PortStream || !AudioBufferMdl || !ActualSize || !OffsetFromFirstPage || !CacheType)
        return STATUS_INVALID_PARAMETER;
    if (Direction->Mdl)
        return STATUS_DEVICE_BUSY;
    if (NotificationCount < 1 || NotificationCount > 64 ||
        RequestedSize < NotificationCount * K1XAUDIO_BLOCK_ALIGN ||
        RequestedSize > K1XAUDIO_MAX_BUFFER_SIZE ||
        RequestedSize % (NotificationCount * K1XAUDIO_BLOCK_ALIGN) != 0)
    {
        DbgPrint("liberoxs: sound: no buffer of %lu bytes in %lu periods\n", RequestedSize, NotificationCount);
        return STATUS_INVALID_PARAMETER;
    }

    Low.QuadPart = 0;
    High.QuadPart = MAXLONG64;
    Direction->Mdl = PortStream->AllocateContiguousPagesForMdl(Low, High, RequestedSize);
    if (Direction->Mdl)
        Direction->Buffer = PortStream->MapAllocatedPages(Direction->Mdl, MmCached);
    if (!Direction->Buffer)
    {
        if (Direction->Mdl)
            PortStream->FreePagesFromMdl(Direction->Mdl);
        Direction->Mdl = NULL;
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Direction->BufferSize = RequestedSize;
    Direction->NotificationCount = NotificationCount;
    Direction->PeriodBytes = RequestedSize / NotificationCount;
    RtlZeroMemory(Direction->Buffer, RequestedSize);
    LxaHost((Capture ? LXA_CAPTURE : 0) + LXA_BUFFER, static_cast<ULONG64>(MmGetMdlPfnArray(Direction->Mdl)[0]) << PAGE_SHIFT,
            RequestedSize | (static_cast<ULONG64>(Direction->PeriodBytes) << 32));

    *AudioBufferMdl = Direction->Mdl;
    *ActualSize = RequestedSize;
    *OffsetFromFirstPage = 0;
    *CacheType = MmCached;
    return STATUS_SUCCESS;
}

VOID
CK1xAudioAdapter::FreeBuffer(BOOLEAN Capture, PPORTWAVERTSTREAM PortStream, PMDL AudioBufferMdl)
{
    PK1XAUDIO_DIRECTION Direction = &m_Directions[Capture ? 1 : 0];

    if (!PortStream || !Direction->Mdl || AudioBufferMdl != Direction->Mdl)
        return;
    Stop(Capture);
    LxaHost((Capture ? LXA_CAPTURE : 0) + LXA_BUFFER, 0, 0);
    PortStream->UnmapAllocatedPages(Direction->Buffer, Direction->Mdl);
    PortStream->FreePagesFromMdl(Direction->Mdl);
    Direction->Buffer = NULL;
    Direction->Mdl = NULL;
    Direction->BufferSize = 0;
    Direction->NotificationCount = 0;
    Direction->PeriodBytes = 0;
}

NTSTATUS
CK1xAudioAdapter::SetStreamState(BOOLEAN Capture, KSSTATE State)
{
    PK1XAUDIO_DIRECTION Direction = &m_Directions[Capture ? 1 : 0];

    if (State != KSSTATE_RUN)
    {
        Stop(Capture);
        return STATUS_SUCCESS;
    }
    if (!Direction->Mdl)
        return STATUS_INVALID_DEVICE_STATE;
    if (InterlockedExchange(&Direction->Running, 1))
        return STATUS_SUCCESS;
    LxaHost((Capture ? LXA_CAPTURE : 0) + LXA_START, 0, 0);
    return STATUS_SUCCESS;
}

VOID
CK1xAudioAdapter::Stop(BOOLEAN Capture)
{
    if (InterlockedExchange(&m_Directions[Capture ? 1 : 0].Running, 0))
        LxaHost((Capture ? LXA_CAPTURE : 0) + LXA_STOP, 0, 0);
}

VOID
NTAPI
CK1xAudioAdapter::DpcRoutine(PRKDPC Dpc, PVOID DeferredContext, PVOID SystemArgument1, PVOID SystemArgument2)
{
    CK1xAudioAdapter *Adapter = static_cast<CK1xAudioAdapter *>(DeferredContext);
    LONG64 Ended;
    ULONG i;

    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);
    Ended = LxaHost(LXA_INTERRUPT, 0, 0);
    if (Ended <= 0)
        return;
    KeAcquireSpinLockAtDpcLevel(&Adapter->m_EventLock);
    for (i = 0; i < 2; i++)
    {
        PK1XAUDIO_DIRECTION Direction = &Adapter->m_Directions[i];

        if ((ULONG)(Ended >> (32 * i)) && Direction->Running && Direction->NotificationEvent)
            KeSetEvent(Direction->NotificationEvent, IO_SOUND_INCREMENT, FALSE);
    }
    KeReleaseSpinLockFromDpcLevel(&Adapter->m_EventLock);
}

NTSTATUS
CK1xAudioAdapter::GetPosition(BOOLEAN Capture, PKSAUDIO_POSITION Position)
{
    if (!Position)
        return STATUS_INVALID_PARAMETER;
    if (!m_Directions[Capture ? 1 : 0].Mdl)
        return STATUS_INVALID_DEVICE_STATE;
    Position->PlayOffset = m_Directions[Capture ? 1 : 0].Running ? LxaHost((Capture ? LXA_CAPTURE : 0) + LXA_POSITION, 0, 0) : 0;
    Position->WriteOffset = Position->PlayOffset;
    return STATUS_SUCCESS;
}

NTSTATUS
CK1xAudioAdapter::RegisterNotificationEvent(BOOLEAN Capture, PKEVENT NotificationEvent)
{
    PK1XAUDIO_DIRECTION Direction = &m_Directions[Capture ? 1 : 0];
    NTSTATUS Status = STATUS_SUCCESS;
    KIRQL OldIrql;

    KeAcquireSpinLock(&m_EventLock, &OldIrql);
    if (Direction->NotificationEvent && Direction->NotificationEvent != NotificationEvent)
        Status = STATUS_DEVICE_BUSY;
    else
        Direction->NotificationEvent = NotificationEvent;
    KeReleaseSpinLock(&m_EventLock, OldIrql);
    return Status;
}

NTSTATUS
CK1xAudioAdapter::UnregisterNotificationEvent(BOOLEAN Capture, PKEVENT NotificationEvent)
{
    PK1XAUDIO_DIRECTION Direction = &m_Directions[Capture ? 1 : 0];
    KIRQL OldIrql;

    KeAcquireSpinLock(&m_EventLock, &OldIrql);
    if (Direction->NotificationEvent == NotificationEvent)
        Direction->NotificationEvent = NULL;
    KeReleaseSpinLock(&m_EventLock, OldIrql);
    return STATUS_SUCCESS;
}

static VOID
LxaSetVolume(LONG Left, LONG Right, BOOLEAN Mute)
{
    if (Mute)
        Left = Right = LXA_SILENCE;
    LxaHost(LXA_VOLUME, static_cast<ULONG64>(static_cast<LONG64>(Left)), static_cast<ULONG64>(static_cast<LONG64>(Right)));
}

NTSTATUS
CK1xAudioAdapter::GetVolume(ULONG Channel, PLONG Level)
{
    if (Channel >= K1XAUDIO_CHANNELS || !Level)
        return STATUS_INVALID_PARAMETER;
    *Level = m_VolumeLevel[Channel];
    return STATUS_SUCCESS;
}

NTSTATUS
CK1xAudioAdapter::SetVolume(ULONG Channel, LONG Level)
{
    if (Channel >= K1XAUDIO_CHANNELS)
        return STATUS_INVALID_PARAMETER;
    Level = min(max(Level, K1XAUDIO_VOLUME_MINIMUM), K1XAUDIO_VOLUME_MAXIMUM);
    Level -= (Level - K1XAUDIO_VOLUME_MINIMUM) % K1XAUDIO_VOLUME_STEP;
    InterlockedExchange(&m_VolumeLevel[Channel], Level);
    LxaSetVolume(m_VolumeLevel[0], m_VolumeLevel[1], GetMute());
    return STATUS_SUCCESS;
}

BOOLEAN
CK1xAudioAdapter::GetMute()
{
    return m_Mute != 0;
}

VOID
CK1xAudioAdapter::SetMute(BOOLEAN Mute)
{
    InterlockedExchange(&m_Mute, Mute ? TRUE : FALSE);
    LxaSetVolume(m_VolumeLevel[0], m_VolumeLevel[1], Mute);
}

BOOLEAN
CK1xAudioAdapter::IsSinkConnected()
{
    return TRUE;
}
