# LiberNT's arm64 kernel, read for liberoxs (plan R0.6, R0.7)

Read 21 Dec 2026 at LiberNT `e2499530` (`UPSTREAM`). [V] means read in the
source; line counts are `.c`, `.h` and `.S` files. Since then: NVS's host tests
built and passed on this Mac, and `spikes/nvs-vm` ran a VM on NVS's own page
tables (no shadow tables) [V, run].

## What runs where today

LiberNT on arm64 boots from UEFI: its boot manager and Windows loader
(`bootloader/winload`, 7,069 lines; `bootloader/arch/arm64`, 9,312) set up the
MMU, load `ntoskrnl.exe` and the boot drivers, fill in the loader block and
jump to the kernel at EL1 [V].

## The kernel's entry points liberoxs would call

| What | Where | For liberoxs |
|---|---|---|
| Kernel start | `KiArm64SystemStartupC(LoaderBlock)` (`ke/arm64/boot.c`) → `KiInitializeSystem` → `KiInitializeKernel` (`ke/arm64/kiinit.c`) | the host program calls the generic part (`KiInitializeSystem`) itself, skipping the MMU and vector set-up |
| System calls | `KiSystemService(Thread, TrapFrame, Instruction)` (`ke/arm64/usercall.c`) is C and takes a trap frame [V] | the host builds the trap frame from the VM's registers and calls it: no assembly needed on this path |
| Exceptions, faults | `KiArm64HandleSynchronousException` (`ke/arm64/trapc.c`, 3,341 lines) | the same, from a VM exit or a host signal |
| Context switch | `KiSwapContext`, `KiThreadStartup` (`ke/arm64/ctxswitch.S`) | rewritten for host stacks (as UML does) |
| Per-CPU pointer | `KeGetPcr()` = x18, defined once (`sdk/include/ndk/arm64/ketypes.h`), plus one `__readx18dword` (`ke/arm64/irql.c`) [V] | one hook: read a thread-storage slot instead |

Privileged instructions in C are rare: 87 uses in the whole kernel, HAL and
headers, 42 of them in the debugger's disassembler; the rest is in assembly
(`trapvec.S` 1,936 lines, `earlyvec.S` 906, `trapret.S` 295, `ctxswitch.S` 383),
which liberoxs replaces anyway [V].

## The memory manager (NVS) fits liberoxs unusually well

NVS keeps **real arm64 page tables** and reaches them through a **direct map**
of physical memory: `MiArchMapFrame(Frame)` returns `KSEG0_BASE + Frame * 4 KiB`
(`mm/arch/arm64/cpu.c`) [V]. The self-map flag (`HasRecursiveMap`) exists in the
descriptor but no code reads it [V].

All page-table writes go through a few functions: `MiArchPteWrite` (58 calls),
`MiArchPteCompareExchange` (7), `MiArchPteReplaceTable`, `MiArchWriteBootPte`;
TLB flushes through `MiArchTlbInvalidate*` (41) [V]. The arm64 backend is 888
lines (`mm/arch/arm64`).

What that gives liberoxs:

- **Physical memory** = the guest RAM file. Mapped once in the macOS process at
  the direct-map address, it is what NVS reads and writes; mapped into the VM,
  it is the VM's RAM.
- **No shadow page tables.** The VM can use NVS's own tables for user space:
  a process's root table is already an arm64 table in guest RAM, so the VM's
  TTBR0 points at it. linoxs's VM already runs with a 4 KiB stage-1 granule
  (`linoxs-reference/hvf-trap-spike/README.md`), the same as NVS's pages.
- **Hooks for the mirror** at the PTE-write functions: when a user PTE changes,
  drop that group from the macOS-side mirror and from its prepared copy.
- **A host model already exists.** LiberNT's tests run NVS as an ordinary
  program with a simulated machine (CPUs, TLB, faults:
  `submodules/host-tests/mmcc/nvs/machine`, 835 lines; environment
  `nvs/env/mihost.h`; 30 test files) [V]. liberoxs's `mm/env/um` and
  `mm/arch/um` start from these.

Two things to change:

- **Address layout.** arm64 LiberNT gives programs 64 KiB to 128 TiB and puts
  the kernel at `0xFFFF8000'00000000` (`mm/arch/arm64/descriptor.c`,
  `include/internal/arm64/mm.h`) [V]. A macOS process can only use up to 128 TiB
  (spike), so liberoxs needs a `um` descriptor with programs below 64 TiB and
  the kernel, direct map and pools between 64 and 128 TiB. `MmHighestUserAddress`
  and `MmSystemRangeStart` are variables, but `KSEG0_BASE` and
  `MI_USER_PROBE_ADDRESS` are constants in arm64 headers, used in 24 files: the
  `um` build gets its own copies of those headers rather than edits.
- **16 KiB groups for the mirror.** macOS maps 16 KiB at a time; NVS hands out
  4 KiB frames one by one. A group of four user pages can only be mirrored if
  its frames are contiguous and aligned in guest RAM. Until NVS's frame
  allocator is taught that (a hook in NVS's core), the mirror's fault handler
  can do the access itself (decode the load or store, use the direct map):
  slow but correct, enough to start.

## The HAL

The arm64 HAL is in the kernel tree (`ntos/hal/arm64` 1,398 lines,
`ntos/hal/armcommon` 21,750: GIC, ACPI, timers, firmware, SMP start-up) [V].
liberoxs needs none of the hardware: `hal/um` gives a clock, a timer and one
interrupt source from the host.

## Size, redone on LiberNT (estimate)

| Part | What | New lines (estimate) |
|---|---|---|
| `ke/um` | start-up, context switch on host stacks, interrupts as host signals, IRQL; reusing `ke/arm64`'s C files (system service, context, user callbacks, exceptions) by building them for `um` | 4,000 to 8,000 |
| `hal/um` | clock, timer, one CPU | 1,500 to 3,000 |
| `mm/arch/um`, `mm/env/um` | descriptor, PTE functions (arm64 format kept), mirror hooks, direct map | 1,500 to 3,000 |
| NVS frame grouping | contiguous 16 KiB groups for user pages | 300 to 1,500, in NVS's core (a hook) |
| Host loader | load the kernel and boot drivers, build the loader block, reusing `winload` where it compiles for macOS | 2,000 to 5,000 |
| Two ABIs | the fixed-type boundary between Windows-ABI kernel code and macOS code | 1,000 to 3,000 |
| Drivers | disk, console, display, input, network, sound | 5,000 to 15,000 |
| **LiberNT side** | | **15,000 to 38,000**, almost all in new directories |
| Host (macOS) | VM, shim, mirror, window, sound, network | 10,000 to 15,000 |

Lower than the ReactOS estimate (20,000 to 50,000) because the arm64 port
exists and NVS needs no self-map or shadow-table work. Edits to LiberNT's own
files (the hooks): the PCR header, the NVS frame allocator, build files to add
a `um` architecture, and whatever start-up code assumes real hardware; a few
dozen places by this reading, to be counted when written.

## Licence of reused linoxs code

linoxs is GPL-2.0. Its files ported from User-mode Linux (`host/main.c`,
`host/os-darwin/` file, irq, mem, process, signal, smp, time, hostfs) are
GPL-2.0-only from their authors and **cannot** go into GPL-3.0 liberoxs; they
are rewritten. Files written for linoxs (the VM, shim, page tables, window,
sound, network glue) can be reused if the owner relicenses them for liberoxs.

## Where NVS chooses frames, and which matter to the mirror (22 Dec 2026)

The mirror maps a program's 16 KiB group only if its four 4 KiB pages sit in
four contiguous, aligned frames. NVS chooses frames in 19 places [V, grep of
`MiPfnAllocatePage` in `ntos/mm`]:

| Where | What | For the mirror |
|---|---|---|
| `fault/fault.c` demand zero | new private pages (heap, stack, data) | **done**: patch 0001 + `umframes.c` |
| `fault/fault.c` (2 more) | copy-on-write copies, pages read back from the page file | to do: the same hook, same policy |
| `proc/clone.c` (3) | copies made when a process is cloned (fork-style) | the same policy |
| `section/section.c` (5) | pages of mapped files and images (DLLs, EXEs): one frame shared by every process that maps it, chosen by file offset, not address | group by file offset (offset / 4 KiB mod 4); works when files are mapped at 16 KiB-aligned offsets, which Windows does (64 KiB) |
| `vm/awe.c`, `vm/rotate.c`, `vm/cfg.c` | AWE pages, region rotation, control-flow-guard bitmap | rare; the slow path is fine |
| `core/pagetable.c` (2) | page tables | never seen by the kernel through user addresses: no grouping |

A group that cannot be mirrored still works: the host does those accesses
the slow way (decode the load or store, use the direct map). So grouping is
about speed, and the work is worth doing in order of how often the kernel
reads those pages through user pointers: private data (done), file views
(often: buffers passed to `WriteFile` from mapped files), copy-on-write, the rest.
