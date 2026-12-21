/*
 * PROJECT:     liberoxs (LiberNT's kernel in a macOS process)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Kernel entry from the liberoxs host, in place of the boot
 *              loader and the MMU set-up of KiArm64SystemStartupC
 */

#include <ntoskrnl.h>
#include <libernt/hal/halext.h>
#define NDEBUG
#include <debug.h>

/* What the host tells the kernel. Version 4. Keep in step with host/kstart.c and host/kmem.h. */
typedef struct _LIBEROXS_BOOT
{
    ULONG Version;
    ULONG Reserved;
    ULONG64 RamBase;        /* virtual: KSEG0_BASE + RamFirstPage * PAGE_SIZE */
    ULONG64 RamFirstPage;   /* physical page number of the first RAM page */
    ULONG64 RamPageCount;
    ULONG64 KernelBase;     /* where ntoskrnl.exe is loaded */
    ULONG64 KernelSize;
    ULONG64 KernelEntry;
    PCSTR LoadOptions;
    /* the code page and case tables */
    PVOID NlsAnsi;
    PVOID NlsOem;
    PVOID NlsCase;
    /* what each run of RAM holds: the host has put the NLS tables, the kernel
     * image and the boot page tables in it, and the rest is free */
    PVOID RegistryBase;     /* the SYSTEM hive, as a loader reads it from disk */
    ULONG64 RegistryLength;
    ULONG RunCount;
    ULONG Reserved2;
    struct
    {
        ULONG Type;         /* LIBEROXS_RAM_* */
        ULONG Reserved;
        ULONG64 BasePage;
        ULONG64 PageCount;
    } Runs[32];
} LIBEROXS_BOOT, *PLIBEROXS_BOOT;

enum { LIBEROXS_RAM_FREE, LIBEROXS_RAM_CODE, LIBEROXS_RAM_DATA, LIBEROXS_RAM_NLS, LIBEROXS_RAM_REGISTRY };

/* the host finds the entry in the export table; this also keeps the linker
 * from dropping it, since nothing in the kernel calls it */
#pragma comment(linker, "/export:LiberoxsStartKernel")

extern PVOID KiArm64P0BootStack;
DECLSPEC_NORETURN VOID KiArm64SwitchToBootStack(ULONG_PTR InitialStack,
                                                PLOADER_PARAMETER_BLOCK LoaderBlock);

#define LIBEROXS_MAX_DESCRIPTORS 32
#define LIBEROXS_STACK_SIZE (64 * 1024)

static LOADER_PARAMETER_BLOCK LiberoxsLoaderBlock;
static LOADER_PARAMETER_EXTENSION LiberoxsLoaderExtension;
static MEMORY_ALLOCATION_DESCRIPTOR LiberoxsMemory[LIBEROXS_MAX_DESCRIPTORS];
static LDR_DATA_TABLE_ENTRY LiberoxsKernelEntry;
static NLS_DATA_BLOCK LiberoxsNls;
static ETHREAD DECLSPEC_ALIGN(64) LiberoxsIdleThread;
static UCHAR DECLSPEC_ALIGN(PAGE_SIZE) LiberoxsPcrPage[2 * PAGE_SIZE];
static UCHAR DECLSPEC_ALIGN(16) LiberoxsPanicStack[LIBEROXS_STACK_SIZE];
static UCHAR DECLSPEC_ALIGN(16) LiberoxsInterruptStack[LIBEROXS_STACK_SIZE];
static UCHAR DECLSPEC_ALIGN(16) LiberoxsDpcStack[LIBEROXS_STACK_SIZE];
static CHAR LiberoxsArcBoot[] = "multi(0)disk(0)rdisk(0)partition(1)";
static CHAR LiberoxsNtBootPath[] = "\\Windows\\";
static CHAR LiberoxsNtHalPath[] = "\\Windows\\System32\\";
static CHAR LiberoxsLoadOptions[256];

/*
 * The interrupt controller: there is no GIC in a macOS process. Interrupts
 * are pending bits here; the host raises them (timer, I/O) and the kernel
 * takes them at its next safe point. One CPU.
 */
#define LIBEROXS_SPURIOUS 1023
#define LIBEROXS_INTIDS 1024
NTSTATUS HalpArm64RegisterInterruptController(_In_ const HAL_ARM64_INTERRUPT_CONTROLLER *Controller);

static volatile LONG LiberoxsPending[LIBEROXS_INTIDS / 32];
static LONG LiberoxsEnabled[LIBEROXS_INTIDS / 32];
static UCHAR LiberoxsPriority[LIBEROXS_INTIDS];
static KIRQL LiberoxsMaskIrql;

static ULONG LiberoxsIcAcknowledge(VOID)
{
    ULONG Best = LIBEROXS_SPURIOUS, i;

    for (i = 0; i < LIBEROXS_INTIDS; i++)
    {
        if ((LiberoxsPending[i / 32] & LiberoxsEnabled[i / 32] & (LONG)(1UL << (i % 32))) &&
            (Best == LIBEROXS_SPURIOUS || LiberoxsPriority[i] < LiberoxsPriority[Best]))
            Best = i;
    }
    if (Best != LIBEROXS_SPURIOUS)
        InterlockedAnd(&LiberoxsPending[Best / 32], ~(LONG)(1UL << (Best % 32)));
    return Best;
}
static VOID LiberoxsIcEnd(_In_ ULONG IntId) { UNREFERENCED_PARAMETER(IntId); }
static VOID LiberoxsIcEnable(_In_ ULONG IntId) { if (IntId < LIBEROXS_INTIDS) LiberoxsEnabled[IntId / 32] |= (LONG)(1UL << (IntId % 32)); }
static VOID LiberoxsIcDisable(_In_ ULONG IntId) { if (IntId < LIBEROXS_INTIDS) LiberoxsEnabled[IntId / 32] &= ~(LONG)(1UL << (IntId % 32)); }
static VOID LiberoxsIcSetPriority(_In_ ULONG IntId, _In_ ULONG Priority) { if (IntId < LIBEROXS_INTIDS) LiberoxsPriority[IntId] = (UCHAR)Priority; }
static VOID LiberoxsIcSetTrigger(_In_ ULONG IntId, _In_ BOOLEAN Edge) { UNREFERENCED_PARAMETER(IntId); UNREFERENCED_PARAMETER(Edge); }
static VOID LiberoxsIcSetMask(_In_ KIRQL Irql) { LiberoxsMaskIrql = Irql; }
static ULONG LiberoxsIcGetMask(VOID) { return LiberoxsMaskIrql; }
static VOID LiberoxsIcSendSgi(_In_ KAFFINITY Targets, _In_ ULONG SgiId)
{
    if ((Targets & 1) && SgiId < 16)
        InterlockedOr(&LiberoxsPending[0], (LONG)(1UL << SgiId));
}
static VOID LiberoxsIcInitializeProcessor(_In_ ULONG ProcessorNumber) { UNREFERENCED_PARAMETER(ProcessorNumber); }
static BOOLEAN LiberoxsIcPhase0(_In_opt_ PLOADER_PARAMETER_BLOCK LoaderBlock) { UNREFERENCED_PARAMETER(LoaderBlock); return TRUE; }
static BOOLEAN LiberoxsIcPhase1Mmio(VOID) { return TRUE; }

static const HAL_ARM64_INTERRUPT_CONTROLLER LiberoxsInterruptController =
{
    "liberoxs host",
    LiberoxsIcAcknowledge,
    LiberoxsIcEnd,
    LiberoxsIcEnable,
    LiberoxsIcDisable,
    LiberoxsIcSetPriority,
    LiberoxsIcSetTrigger,
    LiberoxsIcSetMask,
    LiberoxsIcGetMask,
    LiberoxsIcSendSgi,
    LiberoxsIcInitializeProcessor,
    LiberoxsIcPhase0,
    LiberoxsIcPhase1Mmio,
    NULL,
    LIBEROXS_INTIDS,
    FALSE
};

/* the host calls this to raise an interrupt (from its own thread) */
VOID
NTAPI
LiberoxsRaiseInterrupt(_In_ ULONG IntId)
{
    if (IntId < LIBEROXS_INTIDS)
        InterlockedOr(&LiberoxsPending[IntId / 32], (LONG)(1UL << (IntId % 32)));
}
#pragma comment(linker, "/export:LiberoxsRaiseInterrupt")

static VOID
LiberoxsAddMemory(ULONG *Count, TYPE_OF_MEMORY Type, PFN_NUMBER Base, PFN_NUMBER Pages)
{
    PMEMORY_ALLOCATION_DESCRIPTOR Md;

    if (Pages == 0 || *Count >= LIBEROXS_MAX_DESCRIPTORS)
        return;
    Md = &LiberoxsMemory[(*Count)++];
    Md->MemoryType = Type;
    Md->BasePage = Base;
    Md->PageCount = Pages;
    InsertTailList(&LiberoxsLoaderBlock.MemoryDescriptorListHead, &Md->ListEntry);
}

DECLSPEC_NORETURN
VOID
NTAPI
LiberoxsStartKernel(_In_ PLIBEROXS_BOOT Boot)
{
    PLOADER_PARAMETER_BLOCK Lpb = &LiberoxsLoaderBlock;
    ULONG Count = 0;
    SIZE_T i;

    DbgPrint("liberoxs: kernel entry, RAM %I64u pages at 0x%I64x, image 0x%I64x\n",
             Boot->RamPageCount, Boot->RamBase, Boot->KernelBase);

    Lpb->OsMajorVersion = 10;
    Lpb->OsMinorVersion = 0;
    Lpb->Size = sizeof(*Lpb);
    InitializeListHead(&Lpb->LoadOrderListHead);
    InitializeListHead(&Lpb->MemoryDescriptorListHead);
    InitializeListHead(&Lpb->BootDriverListHead);
    InitializeListHead(&Lpb->EarlyLaunchListHead);
    InitializeListHead(&Lpb->CoreDriverListHead);
    InitializeListHead(&Lpb->CoreExtensionsDriverListHead);
    InitializeListHead(&Lpb->TpmCoreDriverListHead);

    /* the kernel image: the first entry of the load order is ntoskrnl */
    LiberoxsKernelEntry.DllBase = (PVOID)Boot->KernelBase;
    LiberoxsKernelEntry.EntryPoint = (PVOID)Boot->KernelEntry;
    LiberoxsKernelEntry.SizeOfImage = (ULONG)Boot->KernelSize;
    RtlInitUnicodeString(&LiberoxsKernelEntry.FullDllName, L"\\SystemRoot\\system32\\ntoskrnl.exe");
    RtlInitUnicodeString(&LiberoxsKernelEntry.BaseDllName, L"ntoskrnl.exe");
    InsertTailList(&Lpb->LoadOrderListHead, &LiberoxsKernelEntry.InLoadOrderLinks);

    /* RAM, as the host describes it */
    for (i = 0; i < Boot->RunCount && i < RTL_NUMBER_OF(Boot->Runs); i++)
    {
        static const TYPE_OF_MEMORY Types[] = { LoaderFree, LoaderSystemCode, LoaderMemoryData, LoaderNlsData,
                                                LoaderRegistryData };

        if (Boot->Runs[i].Type < RTL_NUMBER_OF(Types))
            LiberoxsAddMemory(&Count, Types[Boot->Runs[i].Type], (PFN_NUMBER)Boot->Runs[i].BasePage,
                              (PFN_NUMBER)Boot->Runs[i].PageCount);
    }
    LiberoxsNls.AnsiCodePageData = Boot->NlsAnsi;
    LiberoxsNls.OemCodePageData = Boot->NlsOem;
    LiberoxsNls.UnicodeCodePageData = Boot->NlsCase;
    Lpb->NlsData = &LiberoxsNls;
    Lpb->RegistryBase = Boot->RegistryBase;
    Lpb->RegistryLength = (ULONG)Boot->RegistryLength;

    Lpb->Thread = (ULONG_PTR)&LiberoxsIdleThread.Tcb;
    Lpb->KernelStack = (ULONG_PTR)KiArm64P0BootStack;
    Lpb->KernelStackSize = 0x80000;
    Lpb->ArcBootDeviceName = LiberoxsArcBoot;
    Lpb->ArcHalDeviceName = LiberoxsArcBoot;
    Lpb->NtBootPathName = LiberoxsNtBootPath;
    Lpb->NtHalPathName = LiberoxsNtHalPath;
    for (i = 0; Boot->LoadOptions && Boot->LoadOptions[i] && i + 1 < sizeof(LiberoxsLoadOptions); i++)
        LiberoxsLoadOptions[i] = Boot->LoadOptions[i];
    Lpb->LoadOptions = LiberoxsLoadOptions;

    if (Boot->Version != 4)
    {
        DbgPrint("liberoxs: the host speaks version %lu, the kernel 4\n", Boot->Version);
        KeBugCheckEx(PHASE0_INITIALIZATION_FAILED, 'LXOS', Boot->Version, 4, 0);
    }
    LiberoxsLoaderExtension.Size = sizeof(LiberoxsLoaderExtension);
    Lpb->Extension = &LiberoxsLoaderExtension;

    Lpb->u.Arm64.PcrPage = (ULONG_PTR)LiberoxsPcrPage;
    Lpb->u.Arm64.PanicStack = (ULONG_PTR)&LiberoxsPanicStack[LIBEROXS_STACK_SIZE];
    Lpb->u.Arm64.InterruptStack = (ULONG_PTR)&LiberoxsInterruptStack[LIBEROXS_STACK_SIZE];
    Lpb->u.Arm64.DpcStack = (ULONG_PTR)&LiberoxsDpcStack[LIBEROXS_STACK_SIZE];

    HalpArm64RegisterInterruptController(&LiberoxsInterruptController);

    DbgPrint("liberoxs: loader block ready, entering KiInitializeSystem\n");
    KiArm64SwitchToBootStack(ALIGN_DOWN_BY(Lpb->KernelStack - PAGE_SIZE, 16), Lpb);
}
