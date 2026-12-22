# Plan

Written 21 Dec 2026. Starts after linoxs is finished (linoxs plan, L.1).
Background: `brainstorm.md` (how it works), `foundation.md` (why LiberNT),
`size-estimate.md` (how big), `spikes/mirror/README.md` (the memory spike).

**liberoxs:** LiberNT's NT kernel running as an ordinary macOS process on
Apple Silicon, Windows programs running in a kernel-less Hypervisor.framework
VM, the same hybrid as linoxs.

## Where things stand

**22 Dec 2026, night.** R4's command line works: `tools/liberoxs` starts
Windows in this macOS process and puts `cmd.exe` in the terminal. `dir`,
`type`, `echo`, `mkdir`, redirection to a file, Backspace and the command
history work; the program's exit code becomes the host's [V]. LiberNT's own
console tests (4.5) have not been run yet, so the exit test is not fully met.

```
tools/liberoxs                       cmd.exe in this terminal
tools/liberoxs cmd /c dir X:\        one command; exits with its exit code
```

- From start to the `cmd.exe` prompt: about 90 s (one run, M4 Pro) [V].
  Keys typed meanwhile are kept. Ctrl+] stops liberoxs at any time; Ctrl+C
  goes to Windows once the console is there. The host's own messages go to
  `build/liberoxs.log` when the output is a terminal.
- How (`host/kcon.c`, `overlay/libernt/base/system/lxcon/lxcon.c`): winlogon
  runs its first-boot command (`Setup\CmdLine`, which the host points at
  `lxcon` in the hive it loads). `lxcon.exe` creates a Windows pseudo-console,
  starts the command in it (`LIBEROXS_RUN`, else `cmd.exe`), and passes the
  console's text, with terminal escape codes, to and from the host through
  `brk #0x5ec8`, which the host answers itself without the kernel.
- Fixed: the kernel could silently read the host's own memory instead of a
  program's, wherever the two shared an address (the host has readable memory
  from 4 GiB up to about 64 GiB; macOS reserves up to 448 GiB). LiberNT
  patch 0011 keeps 4-512 GiB reserved, no access, in every process; the host
  reserves the free parts of 512 GiB-64 TiB for its mirrors. The likely cause
  of R3's rare bad image pointer; accesses done one by one because of the
  host's memory went from 1.3-2 million groups per run to 0 [V].
- The timer stops the VM for a program that computes without system calls:
  3,930 stops during a busy `cmd` loop, which finished [V].
- LiberNT patches: 11 (0010 builds `lxcon.exe`; 0011 the reservation). The
  branch rebuilds from the pin, the patches and the overlay [V].
- Not yet:
  - the user environment is empty (`%COMPUTERNAME%` is not set): winlogon's
    first-boot command runs before any logon;
  - with a pipe for output, the text still has the console's escape codes;
  - the system drive is the RAM disk `X:`, and what is written is lost at exit;
  - LiberNT ships `lxrun.exe`, `lxterm.exe` and other `lx*` programs of its
    own; `lxcon.exe` does not clash with them, but a more distinct name may be
    wiser later.

**Later the same night.**

- LiberNT's tests are now in the liberoxs image (`ENABLE_ROSTESTS=TRUE` in
  `output-Clang-arm64-debug-liberoxs`, a local build setting; they go to
  `X:\Windows\bin`). Building them found a gap in my own patch 0002: LIBEROXS
  drivers that use `KeGetCurrentPrcb()` read `KeArm64CurrentPcr`, which the
  kernel did not export. Patch 0012 exports it.
- The 32 console tests of `kernel32_apitest` ran in one boot through
  `tools/liberoxs` (about 15 minutes), none crashed or hung [V]. Failures:
  `ConsoleCtrlCRead` 2, `ConsoleInsertMode` 3, `ConsoleVirtualTerminal` 2,
  `PseudoConsoleCtrlC` 2. A few summaries were lost in the console's escape
  codes (`ConsoleAlias`, `ConsoleCP`, `ConsoleCommandHistory`,
  `PseudoConsoleDuplexPipe`, `GetNumberOfConsoleMouseButtons`). Not yet known
  whether these fail on LiberNT in QEMU too; the tests run inside a
  pseudo-console here, which some may not expect.
- A disk that keeps its changes (2.4), written, not yet checked: with
  `LIBEROXS_DISK_KEEP=1` the volume in RAM is the disk file itself, mapped
  shared, so the kernel's writes go to the file. `tools/liberoxs` now uses
  `build/disk.img`, an APFS clone of the built image made on first use
  (`--fresh` starts over), and `lxcon` flushes the system volume at the end.
  The test run above used it without trouble; that a file survives to the
  next start is not yet checked. The SYSTEM hive still comes from the build
  each start, so registry changes there do not stay.

**Next session starts here.**

1. Check the kept disk: write a file, start again, read it.
2. The console test failures: compare with LiberNT in QEMU, then fix what
   liberoxs causes; run the rest of `kernel32_apitest` (334 tests) in groups.
3. Results without escape codes when the output is not a terminal.
4. A Mac folder as a drive (4.4); start-up time (90 s to the prompt).
5. Named environments (4.6), after 4.4.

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
| 3.1 | VM and EL1 shim from linoxs: guest RAM = the "physical memory" file; the VM's TTBR0 = the process's NVS root table (no shadow tables) | Claude | R2 | done (`host/kuser.c`) |
| 3.2 | System calls: `svc` in the VM → shim → host → NT system call dispatcher with a trap frame; return to the program | Claude | 3.1 | done |
| 3.3 | Page faults from the program → NVS fault handler; exceptions → user-mode SEH dispatch (`KiUserExceptionDispatcher`) | Claude | 3.2 | done (faults [V]; SEH dispatch not yet exercised) |
| 3.4 | The mirror: the program's memory at its own addresses in the macOS process, mapped on first touch, lazy switch, prepared copies (spike parts 1-3); groups that are not contiguous handled by doing the access in the fault handler | Claude | 3.1 | to do |
| 3.4b | NVS frame allocator: user pages in contiguous, aligned groups of four, so every group can be mirrored (a hook in NVS's core) | Claude | 3.4 | demand-zero pages done early (patch 0001 + `umframes.c`; NVS tests pass; 32 of 32 groups in `spikes/nvs-vm`); other page kinds and memory pressure to do |
| 3.5 | Process and thread creation, APCs, user-mode callbacks, attaching to another process (`KeStackAttachProcess`) switching the mirror | Claude | 3.4 | works for start-up's 17 programs; not tested on its own |
| 3.6 | Test set: system call speed, fault speed, mirror correctness | Claude | 3.5 | to do |

## R4: a Windows command line

Exit test: the system boots through `smss`, `csrss` and the services to
`cmd.exe`, attached to the macOS terminal; `dir`, `type`, `echo` work, and
LiberNT's own console tests pass.

| # | Task | Who | Needs | Status |
|---|---|---|---|---|
| 4.1 | `smss`, `csrss`, `services`, `lsass` starting; fix what breaks | Claude | R3 | they start and run to idle [V] |
| 4.2 | Console: the Windows console connected to the macOS terminal (keys in, text out, window size) | Claude | 4.1 | done: keys, text, size at start [V]; resizing later not followed |
| 4.3 | A command `liberoxs run <program>` that starts one program and returns its exit code | Claude | 4.2 | done as `tools/liberoxs <command line>` [V] |
| 4.4 | Sharing a Mac folder as a drive | Claude | 4.1 | to do |
| 4.6 | Named environments: each a named APFS clone of the base disk image (for example `~/.liberoxs/envs/<name>/disk.img`), with an optional setup folder or script run on first boot and a small config (start command, shared Mac folder, memory); commands like `liberoxs env new/reset/rm` and `liberoxs run --env <name>`. No layers: a rebuilt base image does not reach existing environments (a disk layered on a read-only base would, later, if needed) | Claude | 4.3, 4.4 | to do |
| 4.7 | Layered environments (later, if needed): like a container image, an environment is a stack of layers (files plus registry changes) over a read-only LiberNT base, so a rebuilt base reaches every environment and layers (a tool set, a configuration) can be shared between environments. Our own layers only: Windows container images are Microsoft's files, licensed for Windows hosts, and against LiberNT's clean-room practice | Claude | 4.6 | idea |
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
