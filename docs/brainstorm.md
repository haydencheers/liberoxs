# liberoxs: how it could work

21 Dec 2026, first brainstorm. Nothing is built or tried. [V] checked, [I]
from memory, still to check.

## The idea in one picture

```
 Windows program (arm64 PE, or x64 through FEX)   EL0, in the VM (HVF)
        | svc #n / page fault
        v
 shim at EL1 (linoxs's, unchanged)  --hvc-->  host thread
                                                  |
 macOS process "liberoxs":                        v
   ReactOS ntoskrnl, HAL, boot drivers, win32k   native arm64 code
   a host layer: VM, page tables, timers, files, the Mac's windows
```

The same split as linoxs: the kernel is ordinary code in a macOS process, the
programs' code runs in a VM with no kernel inside, and every system call is a
VM exit (about 0.7 to 0.8 us on the M4 Pro, measured for linoxs:
`linoxs-reference/m0-report.md`).

## What exists to start from

- **ReactOS on arm64, experimental, 2026** [V: search results, not read in
  full]. It boots in QEMU on Apple Silicon and on a Raspberry Pi; later a
  developer ran x64 Windows games through the FEX emulator on it. The work is
  being merged into ReactOS's main branch piece by piece: in Nov and Dec 2026,
  pull requests for arm64 structures, assembly, the C runtime, a GICv2 HAL,
  Clang 21 builds and modules above 4 GB were merged. Syscall generation for
  arm64 (#9810) and arm64 unwinding (#9809) are still open [V: GitHub API].
  In the main branch today there are arm64 headers for the kernel
  (`ntoskrnl/include/internal/arm64`, about 700 lines) but no `ke/arm64` yet.
- **linoxs**: the VM, the EL1 shim, stage-1 tables with a 4 KiB granule,
  trap decoding, several CPUs, measured costs. All in `linoxs-reference/`.
- **No user-mode NT kernel exists** that I could find. User-mode Linux had
  `arch/um` (37,000 lines) for 20 years before linoxs; ReactOS has nothing
  like it. The nearest thing is `userspace-ntos`, an NT-like kernel of its own
  on seL4 that runs ReactOS's programs, not its kernel [V: search result].

## How each part would map

| NT part | On a PC | In liberoxs |
|---|---|---|
| Boot loader (freeldr, `winldr`) | loads ntoskrnl, HAL, boot drivers, SYSTEM hive; builds the LOADER_PARAMETER_BLOCK | the macOS program does it: loads the PE files into its own memory and calls the kernel's entry. `winldr`'s C code may be reusable. linoxs did the same for an ELF kernel in a Mach-O program (decision 0003) |
| HAL | timers, interrupt controller, IRQL, buses | `halum`: a host timer (kqueue, as linoxs), "interrupts" as host events, IRQL in software. No buses |
| `ke` (traps, context switch, APCs, DPCs, user callbacks) | assembly per processor | `ke/um`: entry from the host when the VM exits; a kernel thread is a host stack, switching is a stack switch (as UML does); `KeUserModeCallback` runs the program in the VM until it calls back |
| Exceptions in the kernel (SEH) | the CPU raises them | host signals (SIGSEGV, SIGBUS) turned into an EXCEPTION_RECORD and CONTEXT, then the kernel's own dispatcher and unwinder (arm64 unwinding is being written upstream, #9809) |
| `mm` (memory manager, ARM3) | hardware page tables of the whole machine | **the hard part, below** |
| Drivers | hardware | a few for the host: disk (a file on the Mac), network, display and input, later sound and Mac folders. Most ReactOS drivers are not needed |
| win32k, csrss, ntdll, user32 and the rest | unchanged | unchanged in principle (that is the point) |
| x64 programs | (on arm64 Windows: emulation) | FEX, as ReactOS on arm64 is beginning to do; its JIT runs inside the VM, where macOS's rules on writable code do not apply |

## The hard problems

### 1. The NT kernel reads user memory directly

Linux reaches a program's memory only through helpers (`copy_from_user` and
the like), so UML and linoxs can redirect them. NT does not: the kernel,
win32k and drivers check a user pointer (`ProbeForRead`) and then use it
directly, inside `__try`. In liberoxs the kernel is a macOS process and the
program's memory is in the VM, so **the current program's memory must also
appear in the macOS process at the same addresses**.

A possible way: keep the Windows user range free in the macOS process, and map
the current program's pages there when the kernel first touches them (a host
fault handler that looks in the program's page tables), and drop them all at a
process switch. After the first touch the kernel reads at full speed.

The source confirms the scale: about 750 places check a user pointer and
then use it, and 1,500 `__try` blocks, across ntoskrnl, win32k and drivers.

**Tried, 21 Dec 2026** (`spikes/mirror/`): it works. Mapped on first touch
(about 4 us), then ordinary memory; switching costs about 0.7 us per mirrored
16 KiB group. macOS uses 415 GiB of the 8 TiB range (three ranges below
448 GiB) and nothing below 4 GiB can be mapped. These limit only the kernel's
mirror, not the programs in the VM: kernel accesses below 4 GiB fault and could
be done by the handler; macOS's own ranges do not fault, so programs are kept
out of them (EXEs based at 0x140000000 are moved). See the spike README.

Lazy switch tried (`spikes/mirror/lazy.c`): drop the mirror only at the next
system call from a different process. Correct (0 wrong values, every foreign
pointer faulted); 3.5x to 20x less overhead when one process does most of the
work; no gain when processes alternate at every call, where re-faulting
(about 6 us of the 8.5 us per switch) is the cost left to fix.

Prepared mirror tried (`spikes/mirror/prep.c`): keep a copy of each process's
mirror at a staging address and put it back with one `mach_vm_remap`. About
2.5x cheaper than refaulting, but still about 1.2 us per group plus 2.5 us per
switch, all inside macOS's VM: about the floor while one macOS address space
shows one process at a time. A switch with a few groups costs 4-8 us when
processes alternate at every call. Further option, untried: one macOS process
per Windows process, the kernel's memory shared between them (like UML's old
skas modes).

Before the spike: whether the macOS process can keep a large low range free (its own
binary, dyld's shared region and the heap have fixed places [I]), and whether
ReactOS's memory manager can keep programs out of the parts it cannot have.

### 2. 4 KiB pages against macOS's 16 KiB

Windows on arm64 uses 4 KiB pages. The VM's own page tables can do that
(linoxs's prototype uses a 4 KiB granule [V]). But everything the kernel itself
maps in the macOS process, including the mirror of problem 1, can only be
mapped by macOS in 16 KiB pieces. linoxs hit exactly this wall with 4 KiB
Linux pages (`linoxs-reference` has no copy; see `~/linoxs/docs/m5-4k-pages.md`).
NT maps single 4 KiB pages at other addresses far more than Linux does: MDLs,
system PTEs, hyperspace, the page table self-map (`MiAddressToPte`).

Two routes:

- **A. 4 KiB pages, handled in groups of four.** The memory manager makes sure
  that each 16 KiB-aligned range of addresses holds four physical pages that
  are consecutive and in order, or nothing. Then every mapping the host needs
  is one 16 KiB mapping. Copy-on-write would copy four pages at once; page
  protection inside the VM stays 4 KiB, while the macOS side uses one for all
  four. Single-page allocations waste up to 12 KiB.
- **B. NT with 16 KiB pages.** The VM uses the 16 KiB granule (the M4 has it
  [V]); page tables, the self-map and all kernel mappings match the host. But
  Windows never had 16 KiB pages: every `PAGE_SHIFT 12` assumption in ReactOS
  must go, the pool's block sizes change, and programs see 16 KiB pages
  (`GetSystemInfo`). PE images have 4 KiB sections, so a page may need two
  protections at once and gets the looser one.

Neither is small. A spike should measure first: how much of ReactOS assumes
4 KiB (a count in the source), and how often NT maps single pages.

### 3. Two ABIs in one process (x18 tested, the rest [I])

**Tested, 21 Dec 2026** (M4 Pro, macOS 26.7.3, `tests/x18-kept.c` and
`tests/tpidr-kept.c`: set the register, 16 busy threads, a signal every
millisecond, sleeps; check 2,000 times): macOS **clears x18** (changed 1,124
times, to 0) and **overwrites TPIDR_EL0** (842 times, with a small number,
likely the processor's). Neither can hold NT's KPCR. What macOS keeps per
thread is its thread storage, reached through TPIDRRO_EL0: the kernel's
`KeGetPcr()` and the two functions beside it would read the KPCR from a slot
there, one load more than reading x18.


ReactOS is built for Windows on arm64; the host layer for macOS. Where they
call each other:
- **x18**: Windows keeps the current processor's KPCR (and in user mode the
  TEB) in x18; macOS reserves x18 and may clear it. The kernel's
  `KeGetPcr()` would have to read a thread-local value instead.
- `long` is 32 bits on Windows and 64 on macOS; functions with variable
  arguments are passed differently by Apple. So the boundary should be narrow,
  with fixed-size types and no varargs: as linoxs's `os_*` layer (decision
  0004).
- The kernel is a PE image loaded at run time, not linked into the Mach-O
  program.

### 4. Graphics

First step: one Mac window showing the whole ReactOS desktop, as a VM's screen
would (a display driver for win32k that draws into shared memory). Later,
each Windows window as a Mac window, as linoxs does for Wayland; that needs
win32k's window manager to tell the Mac about windows, which is new work.

### 5. NT's page tables, and where the kernel's addresses go

Two findings from the source (`size-estimate.md`, "Counted in the source"):

- NT's memory manager reads and writes its page tables through a self-map
  (`MiAddressToPte`): the page tables appear at a fixed range of addresses. In
  liberoxs they need not be the VM's real tables. NT's entries can live in
  ordinary, sparse memory of the macOS process at that range, and the host
  keeps the VM's own tables in step with them, catching the 95 places where
  entries are written, as linoxs already keeps shadow tables (decision 0002).
  Then the self-map needs no aliasing at all.
- On arm64 ReactOS puts system space at `0xFFFF8000...`, the top half, which a
  macOS process cannot use. System space has to move below that, above the
  Windows user range. ReactOS names these addresses almost everywhere, so this
  is mostly a header change, but both ranges must be free in the macOS process.

## Why liberoxs, against Wine

Wine (and CrossOver, Apple's Game Porting Toolkit) already runs most Windows
programs on macOS without any Windows kernel: what Carrick is to linoxs. What
liberoxs would add is a real NT kernel: kernel objects, the registry, services,
security and system calls as Windows does them, for programs that Wine gets
wrong. Fidelity is limited by ReactOS's own, which is lower than Linux's for
linoxs. It does not bring kernel drivers for hardware or anti-cheat systems.

## Order of work, if it goes ahead

1. A source study: the counts above (needs a copy of ReactOS's source),
   route A or B, problem 1's address ranges, x18.
2. Follow ReactOS's arm64 port to the point where `ke/arm64` and ntdll for
   arm64 exist in the main branch; liberoxs builds on them.
3. Spike: ntoskrnl loaded in a macOS process, reaching its first DbgPrint
   with a `halum` that only has a timer (as linoxs's M2: kernel boots).
4. The first program in the VM: a system call, a page fault, problem 1.
5. smss, csrss, a console program. Then win32k and a desktop in one window.

## Assessment after the spikes (21 Dec 2026)

Feasible: no blocker found. Kept limits and risks:

- **One mirror per macOS address space means one process at a time across all
  CPUs** [reasoned, not tested]. With several kernel CPUs serving different
  processes at once, they would fight over the mirror. So: start uniprocessor
  (ReactOS's SMP is itself young); for SMP, one macOS process per Windows
  process sharing the kernel's memory (spike part 3's untried option), or
  serialise user-memory access.
- Depends on ReactOS arm64 landing upstream (`ke/arm64`, `mm/arm64` not in
  master yet); liberoxs would be built on top, not alongside.
- Size: about 20k-50k lines changed or new in ReactOS plus 10k-15k host code
  (`size-estimate.md`), similar to or larger than linoxs.
- Open choices: 4 KiB pages in groups of four or NT with 16 KiB pages; the
  x18/KPCR move to a thread-storage slot; the low and macOS-occupied address
  rules.
- Switch cost 4-8 us only when processes alternate at every call; judged
  acceptable.

First milestone: the NT kernel started in a macOS process printing its first
DbgPrint, before any VM work.

## Another foundation: LiberNT (looked at 21 Dec 2026)

LiberNT (github.com/LiberNT/LiberNT) is a ReactOS fork, started May 2026,
written largely with AI coding agents under human review, aiming at Windows 11
compatibility on amd64, arm64 and riscv64. From its GitHub data and README [V]:

- Very active (commits the same day), about 44,600 files, GPL-3.0.
- arm64 is complete enough to boot to a desktop in QEMU, by its README, with
  FEX and ARM64EC. Kernel in `ntos/` (not `ntoskrnl/`): `ke/arm64` 36 files
  (651 KiB), `mm/arch/arm64`, `hal/arm64`, `ps/arm64`; ReactOS master has none of these yet.
- macOS on Apple Silicon is a supported build host (Clang).
- `submodules/host-tests/hostwdk` already builds real kernel sources as
  ordinary host programs, against the real SDK/DDK headers, with headers
  rewritten so `long` is 32-bit as on Windows. That is a first piece of
  liberoxs's "two ABIs" problem, already solved for tests.

Against it: a rewritten kernel and memory manager, so the counts in
`size-estimate.md` (taken on ReactOS) must be redone; GPL-3.0, so liberoxs on it
is GPL-3.0 and cannot take GPL-2.0-only code; a fast-moving target to follow.

Cloned and compared 21 Dec 2026: see `foundation.md`. Recommendation: start
from LiberNT `e2499530`; its new memory manager already has architecture and
host-environment layers, which fit liberoxs.
