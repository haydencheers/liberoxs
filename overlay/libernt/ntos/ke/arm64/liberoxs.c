/*
 * PROJECT:     liberoxs (LiberNT's kernel in a macOS process)
 * LICENSE:     GPL-3.0-or-later (https://spdx.org/licenses/GPL-3.0-or-later)
 * PURPOSE:     Kernel entry from the liberoxs host, in place of the boot
 *              loader and the MMU set-up of KiArm64SystemStartupC
 */

#include <ntoskrnl.h>
#include <libernt/hal/halext.h>
#include <libernt/hal/halrtc.h>
#define NDEBUG
#include <debug.h>

/* What each processor has of its own (the interrupt mask, the user thread's TPIDR_EL0...)
 * is in the host's block for it: see lxdaif.h. */
#define LIBEROXS_CPUS 8    /* host/kcpu.h, KCPUS */

/* the two root page tables each processor uses, user and kernel, in the map of all RAM: the host
 * writes them; MiArchPteWrite flushes when it fills in an entry of one (kmem.c, switch_root) */
volatile ULONG64 KiLiberoxsRoots[LIBEROXS_CPUS][2];

BOOLEAN
KiLiberoxsRootInUse(_In_ ULONG_PTR Table)
{
    ULONG i, Count = KeNumberProcessors;

    for (i = 0; i < Count && i < LIBEROXS_CPUS; i++)
        if (Table == KiLiberoxsRoots[i][0] || Table == KiLiberoxsRoots[i][1])
            return TRUE;
    return FALSE;
}

/* the host starts another processor: a thread that begins at Pc; FALSE when it has no more */
BOOLEAN
NTAPI
KiLiberoxsStartProcessor(_In_ ULONG64 Pc, _In_ ULONG64 Sp, _In_ PVOID Argument)
{
    register ULONG64 X0 __asm__("x0") = 1;
    register ULONG64 X1 __asm__("x1") = Pc;
    register ULONG64 X2 __asm__("x2") = Sp;
    register ULONG64 X3 __asm__("x3") = (ULONG64)Argument;

    __asm__ __volatile__("brk #0x5ecd" : "+r"(X0) : "r"(X1), "r"(X2), "r"(X3) : "memory");
    return X0 != 0;
}

/* What the host tells the kernel. Version 9. Keep in step with host/kstart.c and host/kmem.h. */
#define LIBEROXS_MAX_MODULES 32
#define LIBEROXS_NAME_CHARS 160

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
    } Runs[64];
    PCSTR ArcBootDevice;    /* "ramdisk(0)" when the host put a disk in RAM; NULL for none */
    ULONG ModuleCount;
    ULONG Reserved3;
    struct                  /* after the kernel: the HAL and the boot drivers, in load order */
    {
        ULONG64 Base;
        ULONG64 Size;
        ULONG64 Entry;
        CHAR BaseName[32];
        CHAR FilePath[96];  /* relative to the system root */
        CHAR Service[32];   /* the key under Services; empty for the HAL */
        CHAR Group[48];
    } Modules[LIBEROXS_MAX_MODULES];
    ULONG64 LocalTime;      /* the Mac's local time at start, in 100 ns units since 1601 */
    ULONG64 CounterAtTime;  /* CNTVCT_EL0 at that moment */
    ULONG64 CounterFrequency; /* its ticks per second (CNTFRQ_EL0 traps here) */
    ULONG64 ScreenPage;     /* a framebuffer in RAM (LIBEROXS_RAM_SCREEN), shown by the host; 0: none */
    ULONG ScreenWidth;      /* 32-bit pixels, B G R x in memory, rows of ScreenWidth */
    ULONG ScreenHeight;
    struct                  /* the Mac's time zone, as Control\TimeZoneInformation keeps one (host/ktime.h) */
    {
        LONG Bias;
        LONG StandardBias;
        LONG DaylightBias;
        ULONG Valid;
        USHORT StandardStart[8];
        USHORT DaylightStart[8];
        WCHAR Key[128];
    } Zone;
    ULONG DiskSignature;    /* of the hard disk Windows is on (lxdisk), and what makes its first sector add up to 0 */
    ULONG DiskCheckSum;
    ULONG64 SmbiosPage;    /* the physical page with the firmware's table about the computer (ksmbios.c) */
} LIBEROXS_BOOT, *PLIBEROXS_BOOT;

enum { LIBEROXS_RAM_FREE, LIBEROXS_RAM_CODE, LIBEROXS_RAM_DATA, LIBEROXS_RAM_NLS, LIBEROXS_RAM_REGISTRY,
       LIBEROXS_RAM_HAL, LIBEROXS_RAM_DRIVER, LIBEROXS_RAM_DISK, LIBEROXS_RAM_SCREEN };

/*
 * The way into KiArm64HandleSynchronousException for an exception the host
 * delivers. The host's trampoline calls this with x0 = the exception context
 * and, at [sp], the interrupted SP and PC: a machine frame, as the CPU's own
 * vector (trapvec.S) describes with .seh_pushframe. So the kernel's unwinder
 * can walk from a handler back into the code that faulted, which a
 * try/except around a probe of a caller's buffer needs (RtlUnwindEx); the
 * host's code has no unwind data. x19 to x30 are the interrupted ones on
 * the way in, so the frames above hold their true values.
 * Offsets: x0 at 0x28 in the context, SP at 0x120 (host/ktrap.c, C_X, C_SP).
 */
__asm__(
    "    .text\n"
    "    .p2align 2\n"
    "    .globl KiLiberoxsSyncEntry\n"
    "    .seh_proc KiLiberoxsSyncEntry\n"
    "KiLiberoxsSyncEntry:\n"
    "    .seh_pushframe\n"
    "    str x30, [sp, #-16]!\n"            /* the host's return address */
    "    .seh_stackalloc 16\n"
    "    ldp x19, x20, [x0, #0xc0]\n"
    "    .seh_nop\n"
    "    ldp x21, x22, [x0, #0xd0]\n"
    "    .seh_nop\n"
    "    ldp x23, x24, [x0, #0xe0]\n"
    "    .seh_nop\n"
    "    ldp x25, x26, [x0, #0xf0]\n"
    "    .seh_nop\n"
    "    ldp x27, x28, [x0, #0x100]\n"
    "    .seh_nop\n"
    "    ldp x29, x30, [x0, #0x110]\n"
    "    .seh_nop\n"
    "    stp x29, x30, [sp, #-16]!\n"
    "    .seh_save_fplr_x 16\n"
    "    .seh_endprologue\n"
    "    bl KiArm64HandleSynchronousException\n"
    "    add sp, sp, #16\n"
    "    ldr x30, [sp], #16\n"
    "    ret\n"
    "    .seh_endproc\n"
);

/* the host finds the entry in the export table; this also keeps the linker
 * from dropping it, since nothing in the kernel calls it */
#pragma comment(linker, "/export:LiberoxsStartKernel")

extern PVOID KiArm64P0BootStack;
DECLSPEC_NORETURN VOID KiArm64SwitchToBootStack(ULONG_PTR InitialStack,
                                                PLOADER_PARAMETER_BLOCK LoaderBlock);

#define LIBEROXS_MAX_DESCRIPTORS 96
#define LIBEROXS_STACK_SIZE (64 * 1024)

static LOADER_PARAMETER_BLOCK LiberoxsLoaderBlock;
static LOADER_PARAMETER_EXTENSION LiberoxsLoaderExtension;
static MEMORY_ALLOCATION_DESCRIPTOR LiberoxsMemory[LIBEROXS_MAX_DESCRIPTORS];
static LDR_DATA_TABLE_ENTRY LiberoxsKernelEntry;
/* the HAL and boot drivers: their entries, names, and the boot driver list */
static LDR_DATA_TABLE_ENTRY LiberoxsModuleEntry[LIBEROXS_MAX_MODULES];
static BOOT_DRIVER_NODE LiberoxsDriverNode[LIBEROXS_MAX_MODULES];
static WCHAR LiberoxsNames[LIBEROXS_MAX_MODULES][5][LIBEROXS_NAME_CHARS];
static CHAR LiberoxsArcBootDevice[64];
static NLS_DATA_BLOCK LiberoxsNls;
static ETHREAD DECLSPEC_ALIGN(64) LiberoxsIdleThread;
static UCHAR DECLSPEC_ALIGN(PAGE_SIZE) LiberoxsPcrPage[2 * PAGE_SIZE];
static UCHAR DECLSPEC_ALIGN(16) LiberoxsPanicStack[LIBEROXS_STACK_SIZE];
static UCHAR DECLSPEC_ALIGN(16) LiberoxsInterruptStack[LIBEROXS_STACK_SIZE];
static UCHAR DECLSPEC_ALIGN(16) LiberoxsDpcStack[LIBEROXS_STACK_SIZE];
static ARC_DISK_INFORMATION LiberoxsDisks;
static ARC_DISK_SIGNATURE LiberoxsDisk;
static CHAR LiberoxsArcDisk[] = "multi(0)disk(0)rdisk(0)";
static CHAR LiberoxsArcBoot[] = "multi(0)disk(0)rdisk(0)partition(1)";
static CHAR LiberoxsNtBootPath[] = "\\Windows\\";
static CHAR LiberoxsNtHalPath[] = "\\Windows\\System32\\";
static CHAR LiberoxsLoadOptions[256];

/*
 * The interrupt controller: there is no GIC in a macOS process. Interrupts
 * are pending bits here; the host raises them (timer, I/O) and the kernel
 * takes them at its next safe point. As with a GIC, INTIDs below 32 (the kernel's
 * own between processors, and each one's timer) belong to one processor; the
 * others, devices', all go to the first.
 */
#define LIBEROXS_SPURIOUS 1023
#define LIBEROXS_INTIDS 1024
NTSTATUS HalpArm64RegisterInterruptController(_In_ const HAL_ARM64_INTERRUPT_CONTROLLER *Controller);

static volatile LONG LiberoxsPending[LIBEROXS_INTIDS / 32];
static volatile LONG LiberoxsEnabled[LIBEROXS_INTIDS / 32];
/* those between processors are fixed (halext.h); nobody sets them on a controller like this */
static UCHAR LiberoxsPriority[LIBEROXS_INTIDS] =
{
    [HAL_ARM64_SGI_IPI] = HAL_ARM64_SGI_IPI_PRIORITY, [HAL_ARM64_SGI_APC] = HAL_ARM64_SGI_APC_PRIORITY,
    [HAL_ARM64_SGI_DPC] = HAL_ARM64_SGI_DPC_PRIORITY, [HAL_ARM64_SGI_FREEZE] = HAL_ARM64_SGI_FREEZE_PRIORITY,
};
/* INTIDs 0 to 31 of each processor; word 0 of the two above is not used */
static volatile LONG LiberoxsOwnPending[LIBEROXS_CPUS];
static volatile LONG LiberoxsOwnEnabled[LIBEROXS_CPUS] = { [0 ... LIBEROXS_CPUS - 1] = 0xFFFF };    /* those between processors always are */

/* of these, the ones between processors, which are held while the mask blocks them */
#define LIBEROXS_CALLS 0xFFFFUL
static LONG LiberoxsOwnHeld[LIBEROXS_CPUS];

/*
 * As a GIC: only a source whose priority is numerically below the mask is
 * delivered (halext.h). A blocked one moves from the pending bits, which the
 * host watches, to the held bits, and back when the mask rises above it; the
 * HAL would otherwise drop it (it re-raises only SGIs on a backend like this).
 * Device lines, and all those between processors: these the HAL would send again
 * itself, at once, and the interrupted code would never go on (an APC for a thread
 * on another processor, SuspendThread, did that). Not the timer: the HAL disables its
 * line until it can be taken.
 */
static const UCHAR LiberoxsIrqlToPmr[HIGH_LEVEL + 1] =
{
    0xFF, 0xE0, 0xD0, 0xC0, 0xB0, 0xA0, 0x90, 0x80,
    0x70, 0x60, 0x50, 0x40, 0x30, 0x20, 0x10, 0x00
};
static volatile LONG LiberoxsHeld[LIBEROXS_INTIDS / 32];
static LONG LiberoxsHeldAny;

static ULONG LiberoxsIcAcknowledge(VOID)
{
    ULONG Best = LIBEROXS_SPURIOUS, i, Word;
    ULONG Cpu = KeGetCurrentProcessorNumber(), Mask = (ULONG)LX_READ(LX_SLOT_CPU, LX_CPU_MASK);
    UCHAR Pmr = LiberoxsIrqlToPmr[Mask > HIGH_LEVEL ? HIGH_LEVEL : Mask];
    LONG Bits = LiberoxsOwnPending[Cpu] & LiberoxsOwnEnabled[Cpu];

    while (Bits)
    {
        i = (ULONG)__builtin_ctz((unsigned)Bits);
        Bits &= Bits - 1;
        if ((LIBEROXS_CALLS & (1UL << i)) && LiberoxsPriority[i] >= Pmr)
        {
            InterlockedAnd(&LiberoxsOwnPending[Cpu], ~(LONG)(1UL << i));
            LiberoxsOwnHeld[Cpu] |= (LONG)(1UL << i);
            continue;
        }
        if (Best == LIBEROXS_SPURIOUS || LiberoxsPriority[i] < LiberoxsPriority[Best])
            Best = i;
    }
    for (Word = 1; Cpu == 0 && Word < LIBEROXS_INTIDS / 32; Word++)
    {
        Bits = LiberoxsPending[Word] & LiberoxsEnabled[Word];
        while (Bits)
        {
            i = Word * 32 + (ULONG)__builtin_ctz((unsigned)Bits);
            Bits &= Bits - 1;
            if (LiberoxsPriority[i] >= Pmr)
            {
                /* blocked: hold it until the mask rises */
                InterlockedAnd(&LiberoxsPending[Word], ~(LONG)(1UL << (i % 32)));
                InterlockedOr(&LiberoxsHeld[Word], (LONG)(1UL << (i % 32)));
                LiberoxsHeldAny = 1;
                continue;
            }
            if (Best == LIBEROXS_SPURIOUS || LiberoxsPriority[i] < LiberoxsPriority[Best])
                Best = i;
        }
    }
    if (Best < 32)
        InterlockedAnd(&LiberoxsOwnPending[Cpu], ~(LONG)(1UL << Best));
    else if (Best != LIBEROXS_SPURIOUS)
        InterlockedAnd(&LiberoxsPending[Best / 32], ~(LONG)(1UL << (Best % 32)));
    return Best;
}
static VOID LiberoxsIcEnd(_In_ ULONG IntId) { UNREFERENCED_PARAMETER(IntId); }
static volatile LONG *LiberoxsIcEnabledWord(_In_ ULONG IntId) { return IntId < 32 ? &LiberoxsOwnEnabled[KeGetCurrentProcessorNumber()] : &LiberoxsEnabled[IntId / 32]; }
static VOID LiberoxsIcEnable(_In_ ULONG IntId)
{
    if (IntId >= LIBEROXS_INTIDS) return;
    InterlockedOr(LiberoxsIcEnabledWord(IntId), (LONG)(1UL << (IntId % 32)));
    /* one that the HAL could not take and has put back (HalBeginSystemInterrupt) */
    if (IntId >= 32 && (LiberoxsPending[IntId / 32] & (LONG)(1UL << (IntId % 32)))) LX_WRITE(LX_SLOT_CPU, LX_CPU_WAITING, 1);
}
static VOID LiberoxsIcDisable(_In_ ULONG IntId) { if (IntId < LIBEROXS_INTIDS) InterlockedAnd(LiberoxsIcEnabledWord(IntId), ~(LONG)(1UL << (IntId % 32))); }
static VOID LiberoxsIcSetPriority(_In_ ULONG IntId, _In_ ULONG Priority) { if (IntId < LIBEROXS_INTIDS) LiberoxsPriority[IntId] = (UCHAR)Priority; }
static VOID LiberoxsIcSetTrigger(_In_ ULONG IntId, _In_ BOOLEAN Edge) { UNREFERENCED_PARAMETER(IntId); UNREFERENCED_PARAMETER(Edge); }
static VOID LiberoxsIcSetMask(_In_ KIRQL Irql)
{
    ULONG Word, i, Cpu = KeGetCurrentProcessorNumber();
    UCHAR Pmr = LiberoxsIrqlToPmr[Irql > HIGH_LEVEL ? HIGH_LEVEL : Irql];
    LONG Bits, Back;

    LX_WRITE(LX_SLOT_CPU, LX_CPU_MASK, Irql);
    for (Bits = LiberoxsOwnHeld[Cpu]; Bits; Bits &= Bits - 1)
    {
        i = (ULONG)__builtin_ctz((unsigned)Bits);
        if (LiberoxsPriority[i] >= Pmr) continue;
        LiberoxsOwnHeld[Cpu] &= ~(LONG)(1UL << i);
        InterlockedOr(&LiberoxsOwnPending[Cpu], (LONG)(1UL << i));
        LX_WRITE(LX_SLOT_CPU, LX_CPU_WAITING, 1);
    }
    if (!LiberoxsHeldAny || Cpu != 0) return;
    LiberoxsHeldAny = 0;
    for (Word = 0; Word < LIBEROXS_INTIDS / 32; Word++)
    {
        Bits = LiberoxsHeld[Word];
        Back = 0;
        while (Bits)
        {
            i = Word * 32 + (ULONG)__builtin_ctz((unsigned)Bits);
            Bits &= Bits - 1;
            if (LiberoxsPriority[i] < Pmr) Back |= (LONG)(1UL << (i % 32));
        }
        if (Back)
        {
            InterlockedAnd(&LiberoxsHeld[Word], ~Back);
            InterlockedOr(&LiberoxsPending[Word], Back);
            LX_WRITE(LX_SLOT_CPU, LX_CPU_WAITING, 1);    /* the host delivers it at the next unmask */
        }
        if (LiberoxsHeld[Word]) LiberoxsHeldAny = 1;
    }
}
static ULONG LiberoxsIcGetMask(VOID) { return (ULONG)LX_READ(LX_SLOT_CPU, LX_CPU_MASK); }
static VOID LiberoxsIcSendSgi(_In_ KAFFINITY Targets, _In_ ULONG SgiId)
{
    ULONG Cpu, Self = KeGetCurrentProcessorNumber();
    KAFFINITY Others = 0;

    if (SgiId >= 16) return;
    for (Cpu = 0; Cpu < LIBEROXS_CPUS; Cpu++)
    {
        if (!(Targets & ((KAFFINITY)1 << Cpu))) continue;
        InterlockedOr(&LiberoxsOwnPending[Cpu], (LONG)(1UL << SgiId));
        if (Cpu != Self) Others |= (KAFFINITY)1 << Cpu;
    }
    if (Others)    /* the host wakes them: they may sleep, or run a program */
    {
        register ULONG64 X0 __asm__("x0") = 0;
        register ULONG64 X1 __asm__("x1") = Others;

        __asm__ __volatile__("brk #0x5ecd" : "+r"(X0) : "r"(X1) : "memory");
    }
}
static VOID LiberoxsIcInitializeProcessor(_In_ ULONG ProcessorNumber) { UNREFERENCED_PARAMETER(ProcessorNumber); }
static BOOLEAN LiberoxsIcPhase0(_In_opt_ PLOADER_PARAMETER_BLOCK LoaderBlock) { UNREFERENCED_PARAMETER(LoaderBlock); return TRUE; }
/*
 * The real-time clock: the Mac's local time at start (as a PC's clock holds
 * local time for Windows), moved on by the CPU's counter, which runs here.
 * Setting it is not supported: the Mac's clock is the Mac's.
 */
static ULONG64 LiberoxsLocalTime;
static ULONG64 LiberoxsCounterAtTime;
static ULONG64 LiberoxsCounterFrequency;

static
NTSTATUS
NTAPI
LiberoxsClockQuery(_Out_ PTIME_FIELDS TimeFields)
{
    ULONG64 Frequency = LiberoxsCounterFrequency;
    ULONG64 Elapsed = ARM64_READ_SYSREG(CNTVCT_EL0) - LiberoxsCounterAtTime;
    LARGE_INTEGER Now;

    if (LiberoxsLocalTime == 0 || Frequency == 0)
        return STATUS_UNSUCCESSFUL;
    Now.QuadPart = (LONGLONG)(LiberoxsLocalTime + (Elapsed / Frequency) * 10000000ULL +
                              (Elapsed % Frequency) * 10000000ULL / Frequency);
    RtlTimeToTimeFields(&Now, TimeFields);
    return STATUS_SUCCESS;
}

static const HAL_ARM64_REAL_TIME_CLOCK LiberoxsClock = { "liberoxs host (the Mac's local time)", LiberoxsClockQuery, NULL };

/*
 * Windows takes the clock above for local time, so its time zone has to be the
 * Mac's: put it in the registry at each start, before the kernel reads it there.
 */
static __typeof__(((PLIBEROXS_BOOT)0)->Zone) LiberoxsZone;

/*
 * The sound card (drivers/wdm/audio/drivers/lxaudio): a root device, which Plug and
 * Play then installs from lxaudio.inf. Made here and not in the image's registry, so
 * that a disk made earlier gets it too (tools/liberoxs --update keeps its registry).
 */
static VOID
LiberoxsAddSoundCard(VOID)
{
    static const PCWSTR Paths[] =
    {
        L"\\Registry\\Machine\\System\\CurrentControlSet\\Enum\\Root\\LXAUDIO",
        L"\\Registry\\Machine\\System\\CurrentControlSet\\Enum\\Root\\LXAUDIO\\0000",
    };
    static const WCHAR Id[] = L"ROOT\\LXAUDIO\0", Description[] = L"liberoxs Sound";
    UNICODE_STRING Path, IdName = RTL_CONSTANT_STRING(L"HardwareID"), DescriptionName = RTL_CONSTANT_STRING(L"DeviceDesc");
    UNICODE_STRING ServiceName = RTL_CONSTANT_STRING(L"Service"), FlagsName = RTL_CONSTANT_STRING(L"ConfigFlags");
    struct { KEY_VALUE_PARTIAL_INFORMATION Info; UCHAR Room[64]; } Value;
    ULONG Length;
    OBJECT_ATTRIBUTES Attributes;
    ULONG i, Disposition = 0;
    HANDLE Key;
    NTSTATUS Status = STATUS_SUCCESS;

    for (i = 0; i < RTL_NUMBER_OF(Paths); i++)
    {
        RtlInitUnicodeString(&Path, Paths[i]);
        InitializeObjectAttributes(&Attributes, &Path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
        Status = ZwCreateKey(&Key, KEY_ALL_ACCESS, &Attributes, 0, NULL, REG_OPTION_NON_VOLATILE, &Disposition);
        if (!NT_SUCCESS(Status))
            break;
        if (i == 1 && Disposition == REG_CREATED_NEW_KEY)
        {
            Status = ZwSetValueKey(Key, &IdName, 0, REG_MULTI_SZ, (PVOID)Id, sizeof(Id));
            if (NT_SUCCESS(Status))
                Status = ZwSetValueKey(Key, &DescriptionName, 0, REG_SZ, (PVOID)Description, sizeof(Description));
        }
        else if (i == 1 && !NT_SUCCESS(ZwQueryValueKey(Key, &ServiceName, KeyValuePartialInformation, &Value, sizeof(Value), &Length)))
        {
            /* No driver yet. An update starts the old disk with this kernel before the
             * driver is on it; Windows then marks the device as failed for ever. Look again. */
            ZwDeleteValueKey(Key, &FlagsName);
        }
        ZwClose(Key);
    }
    if (!NT_SUCCESS(Status))
        DbgPrint("liberoxs: the sound card was not added (0x%08lx)\n", Status);
}

VOID
NTAPI
KeLiberoxsSetTimeZone(VOID)
{
    UNICODE_STRING Path = RTL_CONSTANT_STRING(L"\\Registry\\Machine\\System\\CurrentControlSet\\Control\\TimeZoneInformation");
    OBJECT_ATTRIBUTES Attributes;
    WCHAR Daylight[RTL_NUMBER_OF(LiberoxsZone.Key)];
    PWCHAR Found;
    HANDLE Key;
    NTSTATUS Status;
    ULONG i;

    LiberoxsAddSoundCard();    /* the first moment the registry can be written */
    if (!LiberoxsZone.Valid)
        return;
    InitializeObjectAttributes(&Attributes, &Path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    Status = ZwOpenKey(&Key, KEY_SET_VALUE, &Attributes);
    if (!NT_SUCCESS(Status))
    {
        DbgPrint("liberoxs: the time zone was not set (0x%08lx)\n", Status);
        return;
    }

    /* "... Standard Time" in winter, "... Daylight Time" in summer */
    RtlCopyMemory(Daylight, LiberoxsZone.Key, sizeof(Daylight));
    Found = wcsstr(Daylight, L"Standard");
    if (Found && LiberoxsZone.DaylightStart[1])
        RtlCopyMemory(Found, L"Daylight", 8 * sizeof(WCHAR));

    struct { PCWSTR Name; ULONG Type; PVOID Data; ULONG Size; } Values[] =
    {
        { L"Bias", REG_DWORD, &LiberoxsZone.Bias, sizeof(ULONG) },
        { L"StandardBias", REG_DWORD, &LiberoxsZone.StandardBias, sizeof(ULONG) },
        { L"DaylightBias", REG_DWORD, &LiberoxsZone.DaylightBias, sizeof(ULONG) },
        { L"StandardStart", REG_BINARY, LiberoxsZone.StandardStart, sizeof(LiberoxsZone.StandardStart) },
        { L"DaylightStart", REG_BINARY, LiberoxsZone.DaylightStart, sizeof(LiberoxsZone.DaylightStart) },
        { L"StandardName", REG_SZ, LiberoxsZone.Key, (ULONG)(wcslen(LiberoxsZone.Key) + 1) * sizeof(WCHAR) },
        { L"DaylightName", REG_SZ, Daylight, (ULONG)(wcslen(Daylight) + 1) * sizeof(WCHAR) },
        { L"TimeZoneKeyName", REG_SZ, LiberoxsZone.Key, (ULONG)(wcslen(LiberoxsZone.Key) + 1) * sizeof(WCHAR) },
    };
    for (i = 0; i < RTL_NUMBER_OF(Values); i++)
    {
        UNICODE_STRING Name;

        RtlInitUnicodeString(&Name, Values[i].Name);
        Status = ZwSetValueKey(Key, &Name, 0, Values[i].Type, Values[i].Data, Values[i].Size);
        if (!NT_SUCCESS(Status))
            DbgPrint("liberoxs: time zone %S was not set (0x%08lx)\n", Values[i].Name, Status);
    }
    ZwClose(Key);
}

/* phase 1, at PASSIVE_LEVEL: a good time to give the HAL its clock too */
static BOOLEAN LiberoxsIcPhase1Mmio(VOID)
{
    NTSTATUS Status = HalArm64RegisterRealTimeClock(&LiberoxsClock);

    if (!NT_SUCCESS(Status))
        DbgPrint("liberoxs: the clock was not registered (0x%08lx)\n", Status);
    return TRUE;
}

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
    if (IntId < 32)
        InterlockedOr(&LiberoxsOwnPending[0], (LONG)(1UL << IntId));
    else if (IntId < LIBEROXS_INTIDS)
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


/* a UNICODE_STRING in Buffer from an ASCII prefix and text */
static VOID
LiberoxsName(_Out_ PUNICODE_STRING String, _Out_writes_(LIBEROXS_NAME_CHARS) PWCHAR Buffer, _In_ PCSTR Prefix, _In_ PCSTR Text)
{
    SIZE_T n = 0, i;

    for (i = 0; Prefix[i] && n + 1 < LIBEROXS_NAME_CHARS; i++)
        Buffer[n++] = (WCHAR)(UCHAR)Prefix[i];
    for (i = 0; Text[i] && n + 1 < LIBEROXS_NAME_CHARS; i++)
        Buffer[n++] = (WCHAR)(UCHAR)Text[i];
    Buffer[n] = UNICODE_NULL;
    String->Buffer = Buffer;
    String->Length = (USHORT)(n * sizeof(WCHAR));
    String->MaximumLength = (USHORT)((n + 1) * sizeof(WCHAR));
}

/* the HAL and boot drivers the host loaded, as LiberNT's loader lists them */
static VOID
LiberoxsAddModules(_Inout_ PLOADER_PARAMETER_BLOCK Lpb, _In_ PLIBEROXS_BOOT Boot)
{
    ULONG i;

    for (i = 0; i < Boot->ModuleCount && i < LIBEROXS_MAX_MODULES; i++)
    {
        PLDR_DATA_TABLE_ENTRY Entry = &LiberoxsModuleEntry[i];
        PBOOT_DRIVER_NODE Node = &LiberoxsDriverNode[i];

        Entry->DllBase = (PVOID)Boot->Modules[i].Base;
        Entry->EntryPoint = (PVOID)Boot->Modules[i].Entry;
        Entry->SizeOfImage = (ULONG)Boot->Modules[i].Size;
        Entry->Flags = LDRP_ENTRY_PROCESSED;
        LiberoxsName(&Entry->BaseDllName, LiberoxsNames[i][0], "", Boot->Modules[i].BaseName);
        LiberoxsName(&Entry->FullDllName, LiberoxsNames[i][1], "\\SystemRoot\\", Boot->Modules[i].FilePath);
        InsertTailList(&Lpb->LoadOrderListHead, &Entry->InLoadOrderLinks);

        if (Boot->Modules[i].Service[0] == ANSI_NULL)
            continue;
        LiberoxsName(&Node->ListEntry.FilePath, LiberoxsNames[i][2], "", Boot->Modules[i].FilePath);
        LiberoxsName(&Node->ListEntry.RegistryPath, LiberoxsNames[i][3],
                     "\\Registry\\Machine\\System\\CurrentControlSet\\Services\\", Boot->Modules[i].Service);
        LiberoxsName(&Node->Name, LiberoxsNames[i][4], "", Boot->Modules[i].Service);
        RtlInitEmptyUnicodeString(&Node->Group, NULL, 0);
        Node->ListEntry.LdrEntry = (PKLDR_DATA_TABLE_ENTRY)Entry;
        Node->ErrorControl = 1;
        InsertTailList(&Lpb->BootDriverListHead, &Node->ListEntry.Link);
    }

    if (Boot->ArcBootDevice != NULL)
    {
        for (i = 0; Boot->ArcBootDevice[i] && i + 1 < sizeof(LiberoxsArcBootDevice); i++)
            LiberoxsArcBootDevice[i] = Boot->ArcBootDevice[i];
        Lpb->ArcBootDeviceName = LiberoxsArcBootDevice;
    }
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
                                                LoaderRegistryData, LoaderHalCode, LoaderBootDriver,
                                                LoaderXIPRom, LoaderFirmwarePermanent };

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

    if (Boot->Version != 10)
    {
        DbgPrint("liberoxs: the host speaks version %lu, the kernel 10\n", Boot->Version);
        KeBugCheckEx(PHASE0_INITIALIZATION_FAILED, 'LXOS', Boot->Version, 10, 0);
    }
    LiberoxsLocalTime = Boot->LocalTime;
    LiberoxsZone = Boot->Zone;
    LiberoxsCounterAtTime = Boot->CounterAtTime;
    LiberoxsCounterFrequency = Boot->CounterFrequency;
    LiberoxsAddModules(Lpb, Boot);
    if (Boot->DiskSignature || Boot->DiskCheckSum)
    {
        InitializeListHead(&LiberoxsDisks.DiskSignatureListHead);
        LiberoxsDisk.Signature = Boot->DiskSignature;
        LiberoxsDisk.CheckSum = Boot->DiskCheckSum;
        LiberoxsDisk.ArcName = LiberoxsArcDisk;
        LiberoxsDisk.ValidPartitionTable = TRUE;
        InsertTailList(&LiberoxsDisks.DiskSignatureListHead, &LiberoxsDisk.ListEntry);
        Lpb->ArcDiskInformation = &LiberoxsDisks;
    }
    LiberoxsLoaderExtension.Size = sizeof(LiberoxsLoaderExtension);
    if (Boot->ScreenPage)
    {
        /* the host's framebuffer, as a firmware (GOP) one: Basic Display uses it */
        PLOADER_PARAMETER_FRAMEBUFFER Fb = &LiberoxsLoaderExtension.GopFramebuffer;
        Fb->FrameBufferBase.QuadPart = (LONGLONG)Boot->ScreenPage * PAGE_SIZE;
        Fb->FrameBufferSize = Boot->ScreenWidth * Boot->ScreenHeight * 4;
        Fb->HorizontalResolution = Boot->ScreenWidth;
        Fb->VerticalResolution = Boot->ScreenHeight;
        Fb->PixelsPerScanLine = Boot->ScreenWidth;
        Fb->PixelFormat = 32;
        Fb->RedMask = 0x00FF0000;
        Fb->GreenMask = 0x0000FF00;
        Fb->BlueMask = 0x000000FF;
        Fb->Dpi = LOADER_PARAMETER_FRAMEBUFFER_DPI_DEFAULT;
    }
    if (Boot->SmbiosPage) LiberoxsLoaderExtension.SMBiosEPSHeader = (PVOID)(ULONG_PTR)(Boot->SmbiosPage * PAGE_SIZE);
    /* the boot entry's name, which programs may ask for: there is one entry, always the same */
    static const GUID BootEntry = { 0x6c69626f, 0x726f, 0x7873, { 0x9d, 0x1a, 0x62, 0x6f, 0x6f, 0x74, 0x00, 0x01 } };
    LiberoxsLoaderExtension.BootIdentifier = BootEntry;
    Lpb->Extension = &LiberoxsLoaderExtension;

    Lpb->u.Arm64.PcrPage = (ULONG_PTR)LiberoxsPcrPage;
    Lpb->u.Arm64.PanicStack = (ULONG_PTR)&LiberoxsPanicStack[LIBEROXS_STACK_SIZE];
    Lpb->u.Arm64.InterruptStack = (ULONG_PTR)&LiberoxsInterruptStack[LIBEROXS_STACK_SIZE];
    Lpb->u.Arm64.DpcStack = (ULONG_PTR)&LiberoxsDpcStack[LIBEROXS_STACK_SIZE];

    HalpArm64RegisterInterruptController(&LiberoxsInterruptController);

    DbgPrint("liberoxs: loader block ready, entering KiInitializeSystem\n");
    KiArm64SwitchToBootStack(ALIGN_DOWN_BY(Lpb->KernelStack - PAGE_SIZE, 16), Lpb);
}

/*
 * Make code just written visible to instruction fetches. The host does each
 * access to memory it has no mirror of by itself, a cache line at a time here;
 * the map of all RAM is always there, and names the same lines. Programs' own
 * instruction cache is emptied at each entry to the VM. A page not present has
 * nothing to clean.
 */
VOID
KiLiberoxsSweep(
    _In_ ULONG_PTR Address,
    _In_ SIZE_T Length)
{
    ULONG_PTR End = Address + Length;
    BOOLEAN Kernel = Address >= (ULONG_PTR)MmSystemRangeStart;

    while (Address < End)
    {
        ULONG_PTR Next = min((Address & ~(ULONG_PTR)(PAGE_SIZE - 1)) + PAGE_SIZE, End);
        PMMPTE Pte = Kernel ? MiArm64KernelPteKseg0((PVOID)Address) : MiArm64UserPteKseg0((PVOID)Address);

        if (Pte != NULL && (Pte->u.Long & 1))
        {
            ULONG_PTR Alias = MI_ARM64_PHYS_TO_VA((Pte->u.Long & ARM64_PTE_ADDR_MASK) | (Address & (PAGE_SIZE - 1)));
            ULONG_PTR Last = Alias + (Next - Address);

            for (Alias &= ~(ULONG_PTR)63; Alias < Last; Alias += 64)
                __asm__ __volatile__("dc cvau, %0" :: "r"(Alias) : "memory");
        }
        Address = Next;
    }

    __asm__ __volatile__("dsb ish" ::: "memory");
    /* for a program too: the host empties the VM's instruction cache when it sees one */
    __asm__ __volatile__("ic ialluis\n\tdsb ish" ::: "memory");
    __asm__ __volatile__("isb" ::: "memory");
}
