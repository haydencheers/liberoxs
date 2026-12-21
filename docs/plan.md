# Plan

Written 21 Dec 2026. Starts after linoxs is finished (linoxs plan, L.1).
Background: `brainstorm.md` (how it works), `foundation.md` (why LiberNT),
`size-estimate.md` (how big), `spikes/mirror/README.md` (the memory spike).

**liberoxs:** LiberNT's NT kernel running as an ordinary macOS process on
Apple Silicon, Windows programs running in a kernel-less Hypervisor.framework
VM, the same hybrid as linoxs.

## Where things stand

**22 Dec 2026, evening.** R2's exit test is met: LiberNT's kernel starts
completely as an ordinary macOS process, runs the rest of Windows' start-up
from a disk image, and stops at the first program, `smss.exe`, only because
programs need the VM.

- `tools/run-kstart.sh` (Apple M4 Pro, 24 GB, macOS 26.7.3, otherwise idle;
  one run, `time -p`): about 16 s from start to `smss.exe` [V]. It prints
  `user mode: the first program is ready to run: smss.exe`.
- On the way [V], from the kernel's own log:
  - the boot disk is the liberoxs build's `LiberNT.img`: its NTFS volume
    (1,471 MiB) goes into the kernel's RAM, and the kernel boots from it as a
    RAM disk (`ramdisk(0)`), with LiberNT's own `ramdisk.sys` and `ntfs.sys`;
  - the host loads `hal.dll`, `bootvid.dll`, `kdcom.dll` and the boot drivers
    (`mountmgr`, `ramdisk`, `ntfs`) as LiberNT's boot loader would
    (`host/kload.c`);
  - Plug and Play then loads drivers from the disk itself: the display stack
    (`dxgkrnl`, a headless 1024x768 software screen), keyboard, network;
  - 43 address-space switches (processes), about 5,000 timer interrupts,
    2,447 exceptions, all resumed.
- Drivers on the disk must come from the liberoxs build: the normal build's
  drivers read the shared-data page at its standard address
  (`0xFFFFF78000000000`), which a macOS process cannot have. The whole image
  is built in the liberoxs variant (`ninja liberntimg` in
  `output-Clang-arm64-debug-liberoxs`, about 11 minutes for a full build).
  None of the drivers checked uses x18 [V].
- LiberNT patches: 8 (0008: no ACPI device when there are no ACPI tables),
  plus 3 new files in `overlay/`. They re-apply cleanly onto the pinned commit.
- Bugs found in my own code and fixed: kernel stacks overlapped (patch 0007);
  a group mixing code and data could not run; cache maintenance on read-only
  pages was refused.
- Assertions the kernel reports, not yet looked into (none stops it):
  `(EmptyRootPar & 1) == 0` once, `KiArm64EmptyUserRootPhysical != 0` once
  per process (22). The second matters for the VM step.
- Not checked: the user-mode start address the host prints for `smss.exe`
  (`pc 0x484b0`) looks low for `ntdll`; the trap-frame offset it reads may be
  wrong.

**Next session starts here.**

1. R3, the first Windows program: run `smss.exe`'s thread in a
   Hypervisor.framework VM (as linoxs runs Linux programs), with system calls
   coming back to the kernel in this process.
2. Look into `KiArm64EmptyUserRootPhysical != 0` (each new process) first.
3. A writable disk that keeps its changes (task 2.4): the RAM disk is lost at
   exit.
4. Speed: the host spends most of the 16 s in the macOS kernel (`sys` time),
   mapping and unmapping 16 KiB groups.

## R1: the kernel starts in a macOS process

Exit test: `host/liberoxs` loads `ntoskrnl.exe`, the kernel runs its phase 0
start-up in the macOS process and prints its first `DbgPrint` to the terminal.
No VM, no programs.

**Met 22 Dec 2026** [V]: phase 0 completes and the kernel's prints reach the
terminal (shown from KD's log at the end of the run). The loader is
`tools/run-kstart.sh` (`host/kstart.c`), not yet a `host/liberoxs` program.

| # | Task | Who | Needs | Status |
|---|---|---|---|---|
| 1.1 | Host loader: map the kernel and boot drivers (PE files) into host memory at their system addresses, build the loader block; reuse bootloader `winldr` code where it compiles for the host | Claude | R0 | started 22 Dec 2026: `host/pe.c` loads and relocates `ntoskrnl.exe`; the loader block is built kernel-side in `overlay/libernt/ntos/ke/arm64/liberoxs.c` (NLS tables, memory list, kernel entry, stacks); next: image in RAM and boot page tables |
| 1.2 | "Physical memory": one shared memory file, as in linoxs and the spike | Claude | | done 22 Dec 2026 (`host/kmem.c`): 512 MiB at physical 1 GiB, mapped at KSEG0 and the physical map |
| 1.3 | `ke/um`: start-up, processor block, context switch between kernel threads on host stacks, IRQL, DPCs, the timer | Claude | 1.1 | done 22 Dec 2026: LiberNT's own context switch and IRQ code run unchanged; kernel stacks are kernel memory mirrored into the process |
| 1.4 | The per-CPU pointer (`KeGetPcr`): off x18 | Claude | 1.3 | done 22 Dec 2026 (patch 0002): one CPU, so the existing early-boot global `KeArm64CurrentPcr`; measured: macOS clears x18 even on the way out of a signal handler, so putting it back from a fault handler cannot work |
| 1.5 | `hal/um`: clock and timer from host timers, interrupts as host signals delivered at safe points, one CPU | Claude | 1.3 | started 22 Dec 2026: LiberNT's HAL has a backend interface for boards without a GIC (`libernt/hal/halext.h`); liberoxs registers a software interrupt controller there, with no HAL patch; done 22 Dec 2026: the generic virtual timer, watched by a host thread, and IRQs delivered when the kernel runs with them unmasked (`host/kirq.c`) |
| 1.6 | Exceptions: host faults (SIGSEGV, SIGBUS) become NT exceptions handled by SEH | Claude | 1.3 | done 22 Dec 2026 for kernel mode (`host/ktrap.c`): page faults go to `KiArm64HandleSynchronousException` |
| 1.7 | Debug output (KD / `DbgPrint`) to the terminal; crash (bugcheck) prints and exits | Claude | 1.3 | bug checks done 22 Dec 2026 (the host puts a breakpoint on `KeBugCheckEx` and prints the code, the parameters and a backtrace); `DbgPrint` output: done 22 Dec 2026, the host prints KD's log buffer at the end of a run |
| 1.9 | The address layout below 128 TiB, under a `LIBEROXS` build option (proposed decision 0.8 b) | Claude | | done 22 Dec 2026 (patch 0003): six headers and two C files; macOS maps everything planned except the top 2 MiB, so the HAL range moved |
| 1.10 | Privileged instructions: SIGILL emulation against virtual system registers (`host/ksys.c`); `brk #0xf002` (the NT debug service) prints | Claude | | done 22 Dec 2026: works; the stock kernel has about 1,500 such instructions in 744 functions, mostly start-up, vectors and context switch |
| 1.8 | The two ABIs: kernel built for Windows arm64 (32-bit `long`, its own varargs) calling host code built for macOS through a small fixed-type boundary, like linoxs's `os_*` | Claude | 1.1 | to do |

## R2: the kernel finishes starting

Exit test: phase 1 start-up completes in the macOS process: memory manager,
object manager, registry from a hive file, I/O manager with boot drivers and a
disk; it reaches the point of starting the session manager (`smss.exe`), and
fails there only because there is no VM yet.

**Met 22 Dec 2026** [V], with a RAM disk (the image's NTFS volume in the
kernel's RAM) instead of a disk driver; a disk that keeps its changes is
still to do (2.4).

| # | Task | Who | Needs | Status |
|---|---|---|---|---|
| 2.1 | NVS environment `mm/env/um`, starting from the host-test environment (`mihost.h`) | Claude | R1 | to do |
| 2.2 | NVS architecture `mm/arch/um`: descriptor (address ranges below 128 TiB), direct map = the guest RAM file, arm64 PTE format kept; PTE-write hooks for the mirror | Claude | 2.1 | to do |
| 2.3 | System space in host memory: pools, kernel stacks, mapped views; mapped from the "physical memory" file | Claude | 2.2 | started 22 Dec 2026: pools and stacks work through the mirror |
| 2.4 | Disk: a block driver that reads and writes a disk image file through the host (like UML's `ubd`); LiberNT's NTFS or FAT on it; image made with LiberNT's own tools (`mkdiskimg`, `mkhive`) | Claude | R1 | started 22 Dec 2026: boots from the image as a RAM disk with LiberNT's own drivers; changes are not kept. Options for a kept disk: our own small driver, or the host imitating a virtio disk for LiberNT's existing `vioblk` (which needs a PCI bus too) |
| 2.5 | Registry hives and the system files on that image | Claude | 2.4 | done 22 Dec 2026: the liberoxs build's own `LiberNT.img` |
| 2.6 | Test set: start-up to the smss point, on every build | Claude | 2.5 | to do |

## R3: the first Windows program

Exit test: a native arm64 NT program (no Win32), started as the session
manager would be, runs in the VM and prints through the kernel
(`NtDisplayString` or a debug print), then exits cleanly.

| # | Task | Who | Needs | Status |
|---|---|---|---|---|
| 3.1 | VM and EL1 shim from linoxs: guest RAM = the "physical memory" file; the VM's TTBR0 = the process's NVS root table (no shadow tables) | Claude | R2 | to do |
| 3.2 | System calls: `svc` in the VM → shim → host → NT system call dispatcher with a trap frame; return to the program | Claude | 3.1 | to do |
| 3.3 | Page faults from the program → NVS fault handler; exceptions → user-mode SEH dispatch (`KiUserExceptionDispatcher`) | Claude | 3.2 | to do |
| 3.4 | The mirror: the program's memory at its own addresses in the macOS process, mapped on first touch, lazy switch, prepared copies (spike parts 1-3); groups that are not contiguous handled by doing the access in the fault handler | Claude | 3.1 | to do |
| 3.4b | NVS frame allocator: user pages in contiguous, aligned groups of four, so every group can be mirrored (a hook in NVS's core) | Claude | 3.4 | demand-zero pages done early (patch 0001 + `umframes.c`; NVS tests pass; 32 of 32 groups in `spikes/nvs-vm`); other page kinds and memory pressure to do |
| 3.5 | Process and thread creation, APCs, user-mode callbacks, attaching to another process (`KeStackAttachProcess`) switching the mirror | Claude | 3.4 | to do |
| 3.6 | Test set: system call speed, fault speed, mirror correctness | Claude | 3.5 | to do |

## R4: a Windows command line

Exit test: the system boots through `smss`, `csrss` and the services to
`cmd.exe`, attached to the macOS terminal; `dir`, `type`, `echo` work, and
LiberNT's own console tests pass.

| # | Task | Who | Needs | Status |
|---|---|---|---|---|
| 4.1 | `smss`, `csrss`, `services`, `lsass` starting; fix what breaks | Claude | R3 | to do |
| 4.2 | Console: the Windows console connected to the macOS terminal (keys in, text out, window size) | Claude | 4.1 | to do |
| 4.3 | A command `liberoxs run <program>` that starts one program and returns its exit code | Claude | 4.2 | to do |
| 4.4 | Sharing a Mac folder as a drive | Claude | 4.1 | to do |
| 4.5 | Run LiberNT's user-mode tests (rostests apitests) in liberoxs; record what fails and why | Claude | 4.2 | to do |

## R5: x64 programs

Exit test: an x64 console program (for example a common command-line tool)
runs through FEX in the VM.

| # | Task | Who | Needs | Status |
|---|---|---|---|---|
| 5.1 | FEX and ARM64EC as LiberNT builds them, inside the VM | Claude | R4 | to do |
| 5.2 | x64 programs that ask for a fixed address inside macOS's ranges are moved at load | Claude | 5.1 | to do |
| 5.3 | A set of x64 console programs as tests | Claude, owner picks | 5.1 | to do |

## R6: windows on the Mac screen

Exit test: Notepad and the file explorer open in a macOS window, take keyboard
and mouse input, and redraw correctly.

| # | Task | Who | Needs | Status |
|---|---|---|---|---|
| 6.1 | A display driver that draws to a shared buffer shown in a macOS window (Metal), like linoxs's Wayland proxy | Claude | R4 | to do |
| 6.2 | Keyboard and mouse from macOS into the Windows input queue | Claude | 6.1 | to do |
| 6.3 | One window first; each Windows top-level window as its own macOS window later | Claude, owner decides | 6.2 | to do |
| 6.4 | GPU acceleration (LiberNT's D3D path to Metal) | Claude | 6.3 | idea |

## R7: the rest of the desktop

| # | Task | Who | Needs | Status |
|---|---|---|---|---|
| 7.1 | Network through the host (as linoxs) | Claude | R4 | to do |
| 7.2 | Sound to Core Audio (as linoxs) | Claude | R6 | to do |
| 7.3 | Clipboard with macOS | Claude | R6 | to do |
| 7.4 | Dock and menu bar for Windows programs | Claude | R6 | to do |
| 7.5 | Performance suite: system calls, process switch, file I/O, start-up time; against LiberNT in QEMU | Claude | R4 | to do |
| 7.6 | More than one CPU (one macOS process per Windows process, or serialised mirror) | Claude, owner decides | 7.5 | idea |

## F: keeping the fork

| # | Task | Who | Needs | Status |
|---|---|---|---|---|
| F.1 | Update procedure: fetch LiberNT, move the pin, re-apply `patches/`, rebuild, run all test sets; written down as a script and a checklist | Claude | 0.9 | to do |
| F.2 | Update on a schedule (monthly to start); each update is one session's work with a short report | Claude | F.1 | to do |
| F.3 | Count the hooks: lines changed in upstream files, kept as small as possible and reported at each update | Claude | F.1 | to do |

## Already done (before this plan)

- Brainstorm, size estimate, foundation choice (`docs/`).
- Spike: x18 and TPIDR_EL0 are overwritten by macOS (`tests/`).
- Spike: the mirror, lazy switch and prepared copies (`spikes/mirror/`).
