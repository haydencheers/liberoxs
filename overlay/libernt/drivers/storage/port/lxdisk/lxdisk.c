/*
 * PROJECT:     liberoxs (LiberNT's kernel in a macOS process)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     The hard disk of liberoxs: a file of the Mac, read and written by the host
 *
 * A StorPort miniport for the device ROOT\LXDISK (lxdisk_reg.inf). The SCSI
 * commands are answered by LiberNT's own virtio driver's code (../vioblk/scsi.c,
 * through lxscsi.c); this file takes the place of its virtio part. The host answers
 * `brk #0x5ecf` itself (host/kdisk.c): x0 = the operation, and as the result
 * 0 or a number, -1 for an error.
 *   1  the disk's size, in sectors of 512 bytes
 *   2  read:  x1 = the pieces of memory (physical address, length), x2 = how many, x3 = the byte on the disk
 *   3  write: the same
 *   4  all that was written is to reach the Mac's disk before what comes later
 *   5  x1 = a byte on the disk, x2 = a length: Windows no longer needs what is there
 * A request is done when the call returns: there is no interrupt.
 */

#include "../vioblk/vioblk.h"

#define LXDISK_SIZE    1
#define LXDISK_READ    2
#define LXDISK_WRITE   3
#define LXDISK_FLUSH   4
#define LXDISK_DISCARD 5

/* one request at a time uses this: VblkHwStartIo holds the adapter's lock */
typedef struct _LXDISK_EXTENSION
{
    VBLK_DEVICE_EXTENSION Vblk;     /* first: what scsi.c knows the adapter by */
    DECLSPEC_ALIGN(16) UCHAR Pages[sizeof(STOR_SCATTER_GATHER_LIST) +
                                   VBLK_MAX_DATA_DESCRIPTORS * sizeof(STOR_SCATTER_GATHER_ELEMENT)];
} LXDISK_EXTENSION, *PLXDISK_EXTENSION;

static
LONG64
LxDiskHost(_In_ ULONG64 Operation, _In_ ULONG64 A, _In_ ULONG64 B, _In_ ULONG64 C)
{
    register ULONG64 X0 __asm__("x0") = Operation;
    register ULONG64 X1 __asm__("x1") = A;
    register ULONG64 X2 __asm__("x2") = B;
    register ULONG64 X3 __asm__("x3") = C;

    __asm__ volatile("brk #0x5ecf" : "+r"(X0) : "r"(X1), "r"(X2), "r"(X3) : "memory");
    return (LONG64)X0;
}

/* In place of StorPortGetScatterGatherList, which a virtual adapter has no list from (CMakeLists.txt) */
PSTOR_SCATTER_GATHER_LIST
NTAPI
LxDiskPages(_In_ PVOID DeviceExtension, _In_ PSCSI_REQUEST_BLOCK Srb)
{
    PSTOR_SCATTER_GATHER_LIST List = (PSTOR_SCATTER_GATHER_LIST)((PLXDISK_EXTENSION)DeviceExtension)->Pages;
    PVOID Original = NULL;
    ULONG Left = Srb->DataTransferLength;
    ULONG_PTR Offset;
    PPFN_NUMBER Pfn;
    ULONG Count = 0;
    PMDL Mdl;

    if (StorPortGetOriginalMdl(DeviceExtension, Srb, &Original) != STOR_STATUS_SUCCESS || Original == NULL)
        return NULL;
    Mdl = Original;
    Offset = (ULONG_PTR)Srb->DataBuffer - (ULONG_PTR)MmGetMdlVirtualAddress(Mdl);
    if (Offset > MmGetMdlByteCount(Mdl) || Left > MmGetMdlByteCount(Mdl) - Offset)
        return NULL;
    Offset += MmGetMdlByteOffset(Mdl);
    Pfn = MmGetMdlPfnArray(Mdl) + (Offset >> PAGE_SHIFT);
    Offset &= PAGE_SIZE - 1;

    while (Left != 0)
    {
        ULONG Piece = min(Left, PAGE_SIZE - (ULONG)Offset);
        ULONGLONG Address = ((ULONGLONG)*Pfn++ << PAGE_SHIFT) + Offset;

        if (Count != 0 &&
            (ULONGLONG)List->List[Count - 1].PhysicalAddress.QuadPart + List->List[Count - 1].Length == Address)
        {
            List->List[Count - 1].Length += Piece;
        }
        else
        {
            if (Count == VBLK_MAX_DATA_DESCRIPTORS)
                return NULL;
            List->List[Count].PhysicalAddress.QuadPart = (LONGLONG)Address;
            List->List[Count].Length = Piece;
            List->List[Count].Reserved = 0;
            Count++;
        }
        Left -= Piece;
        Offset = 0;
    }
    List->NumberOfElements = Count;
    return List;
}

VOID
VblkWriteWriteback(_In_ PVBLK_DEVICE_EXTENSION Device, _In_ BOOLEAN Enable)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(Enable);
}

/* the request is done, and completed, before this returns */
UCHAR
VblkQueueRequest(
    _In_ PVBLK_DEVICE_EXTENSION Device,
    _In_ PSCSI_REQUEST_BLOCK Srb,
    _In_ ULONG Type,
    _In_ ULONGLONG Sector,
    _In_ ULONG DataDescriptors,
    _In_ ULONG InternalDataLength,
    _In_ BOOLEAN DeviceWritesInternalData)
{
    PVBLK_REQUEST_DMA Dma = &((PVBLK_SRB_EXTENSION)Srb->SrbExtension)->Dma;
    LONG64 Result = 0;
    ULONG Index;

    UNREFERENCED_PARAMETER(DeviceWritesInternalData);

    if (!Device->DeviceReady)
        return SRB_STATUS_NO_HBA;

    switch (Type)
    {
        case VIRTIO_BLK_T_IN:
        case VIRTIO_BLK_T_OUT:
            Result = LxDiskHost(Type == VIRTIO_BLK_T_IN ? LXDISK_READ : LXDISK_WRITE,
                                (ULONG_PTR)&Dma->Table[1],
                                DataDescriptors,
                                Sector << VIRTIO_BLK_SECTOR_SHIFT);
            break;

        case VIRTIO_BLK_T_FLUSH:
            Result = LxDiskHost(LXDISK_FLUSH, 0, 0, 0);
            break;

        case VIRTIO_BLK_T_DISCARD:
            for (Index = 0; Index < InternalDataLength / sizeof(VIRTIO_BLK_DISCARD_RANGE) && Result == 0; Index++)
            {
                Result = LxDiskHost(LXDISK_DISCARD,
                                    Dma->Data.Ranges[Index].Sector << VIRTIO_BLK_SECTOR_SHIFT,
                                    (ULONG64)Dma->Data.Ranges[Index].NumberOfSectors << VIRTIO_BLK_SECTOR_SHIFT,
                                    0);
            }
            break;

        case VIRTIO_BLK_T_GET_ID:
            RtlCopyMemory(Dma->Data.Id, "liberoxs0", 9);
            break;

        default:
            Result = -1;
            break;
    }

    Dma->Status = Result == 0 ? VIRTIO_BLK_S_OK : VIRTIO_BLK_S_IOERR;
    VblkCompleteRequest(Device, Srb);
    return SRB_STATUS_PENDING;
}

static
ULONG
NTAPI
LxDiskFindAdapter(
    _In_ PVOID DeviceExtension,
    _In_ PVOID HwContext,
    _In_ PVOID BusInformation,
    _In_ PCHAR ArgumentString,
    _Inout_ PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    _Out_ PBOOLEAN Again)
{
    PVBLK_DEVICE_EXTENSION Device = DeviceExtension;
    LONG64 Sectors = LxDiskHost(LXDISK_SIZE, 0, 0, 0);

    UNREFERENCED_PARAMETER(HwContext);
    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(ArgumentString);

    *Again = FALSE;
    if (Sectors <= 0)
        return SP_RETURN_NOT_FOUND;

    Device->CapacitySectors = (ULONGLONG)Sectors;
    Device->BlockSize = 1UL << VIRTIO_BLK_SECTOR_SHIFT;
    Device->BlockShift = VIRTIO_BLK_SECTOR_SHIFT;
    Device->PhysicalBlockExponent = 3;  /* 4096 bytes, as the file system of the Mac */
    Device->Flush = TRUE;
    Device->WriteCacheEnabled = TRUE;
    Device->DefaultWriteCache = TRUE;
    Device->Discard = TRUE;
    Device->MaxDiscardSectors = 0x7FFFFFFF;
    Device->MaxDiscardRanges = VBLK_MAX_DISCARD_RANGES;
    Device->DiscardAlignmentSectors = 8;
    Device->MaxDataDescriptors = VBLK_MAX_DATA_DESCRIPTORS;
    Device->MaxTransferLength = (VBLK_MAX_DATA_DESCRIPTORS - 1) * PAGE_SIZE;
    VblkUpdateGeometry(Device);

    ConfigInfo->VirtualDevice = TRUE;
    ConfigInfo->ScatterGather = TRUE;
    ConfigInfo->Master = TRUE;
    ConfigInfo->MaximumTransferLength = Device->MaxTransferLength;
    ConfigInfo->NumberOfPhysicalBreaks = VBLK_MAX_DATA_DESCRIPTORS;
    ConfigInfo->AlignmentMask = 0;
    ConfigInfo->CachesData = TRUE;
    ConfigInfo->MaximumNumberOfTargets = 1;
    ConfigInfo->MaximumNumberOfLogicalUnits = 1;
    ConfigInfo->NumberOfBuses = 1;
    ConfigInfo->MaxNumberOfIO = 32;
    ConfigInfo->SynchronizationModel = StorSynchronizeFullDuplex;
    return SP_RETURN_FOUND;
}

static
BOOLEAN
NTAPI
LxDiskInitialize(_In_ PVOID DeviceExtension)
{
    ((PVBLK_DEVICE_EXTENSION)DeviceExtension)->DeviceReady = TRUE;
    return TRUE;
}

static
BOOLEAN
NTAPI
LxDiskResetBus(_In_ PVOID DeviceExtension, _In_ ULONG PathId)
{
    UNREFERENCED_PARAMETER(DeviceExtension);
    UNREFERENCED_PARAMETER(PathId);
    return TRUE;    /* no request is ever under way */
}

static
SCSI_ADAPTER_CONTROL_STATUS
NTAPI
LxDiskAdapterControl(
    _In_ PVOID DeviceExtension,
    _In_ SCSI_ADAPTER_CONTROL_TYPE ControlType,
    _In_ PVOID Parameters)
{
    PSCSI_SUPPORTED_CONTROL_TYPE_LIST List = Parameters;

    switch (ControlType)
    {
        case ScsiQuerySupportedControlTypes:
            if (ScsiQuerySupportedControlTypes < List->MaxControlType)
                List->SupportedTypeList[ScsiQuerySupportedControlTypes] = TRUE;
            if (ScsiStopAdapter < List->MaxControlType)
                List->SupportedTypeList[ScsiStopAdapter] = TRUE;
            if (ScsiRestartAdapter < List->MaxControlType)
                List->SupportedTypeList[ScsiRestartAdapter] = TRUE;
            return ScsiAdapterControlSuccess;

        case ScsiStopAdapter:
            LxDiskHost(LXDISK_FLUSH, 0, 0, 0);
            return ScsiAdapterControlSuccess;

        case ScsiRestartAdapter:
            LxDiskInitialize(DeviceExtension);
            return ScsiAdapterControlSuccess;

        default:
            return ScsiAdapterControlUnsuccessful;
    }
}

static
VOID
NTAPI
LxDiskFreeResources(_In_ PVOID DeviceExtension)
{
    UNREFERENCED_PARAMETER(DeviceExtension);
}

ULONG
NTAPI
DriverEntry(_In_ PVOID DriverObject, _In_ PVOID RegistryPath)
{
    HW_INITIALIZATION_DATA InitData;

    RtlZeroMemory(&InitData, sizeof(InitData));
    InitData.HwInitializationDataSize = sizeof(InitData);
    InitData.AdapterInterfaceType = Internal;
    InitData.FeatureSupport = STOR_FEATURE_VIRTUAL_MINIPORT;
    InitData.HwInitialize = LxDiskInitialize;
    InitData.HwStartIo = VblkHwStartIo;
    InitData.HwFindAdapter = LxDiskFindAdapter;
    InitData.HwResetBus = LxDiskResetBus;
    InitData.HwAdapterControl = LxDiskAdapterControl;
    InitData.HwFreeAdapterResources = LxDiskFreeResources;
    InitData.DeviceExtensionSize = sizeof(LXDISK_EXTENSION);
    InitData.SrbExtensionSize = sizeof(VBLK_SRB_EXTENSION);
    InitData.MapBuffers = STOR_MAP_NON_READ_WRITE_BUFFERS;
    InitData.TaggedQueuing = TRUE;
    InitData.AutoRequestSense = TRUE;
    InitData.MultipleRequestPerLu = TRUE;

    return StorPortInitialize(DriverObject, RegistryPath, &InitData, NULL);
}
