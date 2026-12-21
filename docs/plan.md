# Plan

Written 21 Dec 2026. Starts after linoxs is finished (linoxs plan, L.1).
Background: `brainstorm.md` (how it works), `foundation.md` (why LiberNT),
`size-estimate.md` (how big), `spikes/mirror/README.md` (the memory spike).

**liberoxs:** LiberNT's NT kernel running as an ordinary macOS process on
Apple Silicon, Windows programs running in a kernel-less Hypervisor.framework
VM, the same hybrid as linoxs.

## Where things stand

**22 Dec 2026, end of session.** LiberNT's kernel starts inside a macOS
process, and gets as far as the memory manager's phase 0.

- R0 is done apart from 0.5 (the remaining host tests) and 0.8 (the owner's
  decisions). Stock LiberNT builds on this Mac and boots in QEMU.
- The `LIBEROXS` build variant moves the kernel off x18 and below 128 TiB.
  It is 5 patches, 172 lines in 15 upstream files, and 3 new files in
  `overlay/`.
- `tools/run-kstart.sh` loads the variant's `ntoskrnl.exe` into a Mac
  process and calls `LiberoxsStartKernel`. Start-up then runs through:
  - `KiInitializeSystem`, the processor set-up, and the liberoxs interrupt
    controller registered through LiberNT's HAL extension interface
  - `KiInitializeKernel`, then `ExpInitializeExecutive` phase 0
  - the NLS tables and `HalInitSystem(0)`
  - the memory manager: the page-frame database is built
- It stops at bug check 0x1A `'ADOP'` (`ntos/mm/nt/ntinit.c`). NVS adopts the
  boot loader's page tables, read through `TTBR1_EL1`, and there are none yet.
- Kernel debug output is not visible yet: `DbgPrint` does not reach the
  `brk #0xf002` the host catches before KD is set up.

**Next session starts here.**

1. Put the kernel image in RAM: load it into RAM pages and map those pages at
   `0x7800_0000_0000` too.
2. Have the host build arm64 page tables in RAM that describe the system half
   truthfully: the image, the shared-data page and the stacks. Point the
   emulated `TTBR1_EL1` at them; check what `MiArchBootRootFrame` reads on
   arm64.
3. Describe those pages in the loader block (`LoaderSystemCode`, and
   `LoaderMemoryData` for the tables).
4. Then follow the next stop, as today: each bug check or fault names the
   next missing piece.
5. Make kernel debug output visible early: find where KD sends
   `DbgPrint` before it is set up.

## Rules

- Base: LiberNT, pinned at `e2499530` (21 Dec 2026). ReactOS is the fallback.
- Stay as close to upstream as possible: new code in new directories, edits to
  LiberNT files only as small hooks, kept as a patch series (`patches/`) that
  is re-applied at each update. AI does the updating.
- Nothing is sent upstream, and no bug reports: problems found in LiberNT are
  documented here and worked around in the fork.
- liberoxs is GPL-3.0, as LiberNT is. Keep every licence notice.
- No milestone starts until the previous one's exit test passes.
- Downloads and installs on the Mac other than docker.io images: ask first.
- Who: "Claude" does the work; "owner" decides, approves installs, and tries
  things by hand where a test cannot.

## Layout of the fork

| Where | What |
|---|---|
| `libernt/` | upstream clone at the commit in `UPSTREAM` (not in this repository), with `patches/` applied |
| `libernt/ntos/ke/um`, `ntos/hal/um`, `ntos/mm/arch/um`, `ntos/mm/env/um` | the user-mode architecture, new files |
| `host/` | the macOS program: loads the kernel, runs the VM, talks to macOS |
| `patches/libernt/` | the hooks in upstream files, one patch per purpose |
| `overlay/libernt/` | liberoxs's new files, laid out as in LiberNT's tree, copied in by `tools/upstream.sh apply` |
| `tests/`, `tools/` | liberoxs's own tests and scripts |

## R0: build what is there

Exit test: stock LiberNT for arm64 builds on this Mac, boots in QEMU, and its
host tests pass, at the pinned commit. The decisions in R0.8 are made.

| # | Task | Who | Needs | Status |
|---|---|---|---|---|
| 0.1 | Move the folder from `~/reactoxs` to `~/liberoxs`; make it a git repository; LiberNT and ReactOS as clones outside it, pinned in `UPSTREAM` | Claude | | done 21 Dec 2026 (folder moved by owner) |
| 0.2 | Install LiberNT's build toolchain (RosBE for macOS, Clang; CMake, Ninja, Flex, Bison) | owner approves, Claude | | done 22 Dec 2026: Homebrew cmake, ninja, lld, qemu, bison, flex, ccache, wget, glslang; RosBE in `~/.local/opt/rosbe` (2.3 GB); Python modules in `build/pyenv`; `. tools/libernt-env.sh` sets the paths |
| 0.3 | Build stock LiberNT for arm64 (`./configure.sh -a arm64`, `ninja liberntimg`) | Claude | 0.2 | done 22 Dec 2026: 683 s with 10 jobs (M4 Pro); 1.5 GiB `LiberNT.img` |
| 0.4 | Install QEMU; boot the arm64 image to the desktop; note how long it takes and what fails | owner approves, Claude | 0.3 | done 22 Dec 2026: `tools/run-libernt-qemu.sh` (HVF, NVMe disk, ramfb); first-boot setup on the desktop within 50 s, nothing failed (`docs/img-libernt-qemu-desktop.png`) |
| 0.5 | Build and run LiberNT's host tests on macOS (`submodules/host-tests`), especially `ke`, `mmcc`, `rtl`, `ntdll` | Claude | 0.3 | memory manager done without the toolchain (`tools/build-nvs-host.sh`): 28 areas, 0 failures in about 3 million checks; the rest need 0.3 |
| 0.5b | Spike: the VM runs on NVS's own page tables (`spikes/nvs-vm`) | Claude | 0.5 | done: works, no shadow tables needed; frames come out in descending order |
| 0.6 | Study: arm64 boot path (bootloader `winldr` → `KiSystemStartup`), system call entry, trap frames, context switch, how NVS (the memory manager) is set up; write `docs/libernt-arm64.md` | Claude | | done 21 Dec 2026 (source read, nothing built) |
| 0.7 | Redo the size estimate on LiberNT, file by file, with the seams found in 0.6 | Claude | 0.6 | done: 15,000 to 38,000 lines on the LiberNT side, almost all new directories (`libernt-arm64.md`) |
| 0.8 | Decide: (a) page size: 4 KiB pages in groups of four (route A) or 16 KiB; (b) address layout: user range, system space below 128 TiB, the ranges macOS keeps; (c) one CPU first; (d) which linoxs host code is reused, and whether its licence allows GPL-3.0 | Claude proposes, owner decides | 0.6, 0.7 | proposed below; waiting for owner |
| 0.9 | Write the fork tooling: apply `patches/` to a clean checkout, build, run tests; first trial update to a newer LiberNT commit | Claude | 0.1 | `tools/upstream.sh` done (fetch, apply, save, bump, status; trial patch saved and re-applied); `bump` to a newer commit not tried yet |

### Proposed for 0.8 (Claude, 21 Dec 2026; owner to decide)

- **(a) Page size: 4 KiB**, as LiberNT has it. The VM uses NVS's own 4 KiB
  tables directly; the macOS-side mirror needs 4 KiB pages in groups of four
  (3.4, 3.4b). 16 KiB pages would touch about 1,600 places using `PAGE_SIZE` or
  `PAGE_SHIFT` and break Windows programs built for 4 KiB.
- **(b) Address layout:** programs from 64 KiB to 64 TiB, minus macOS's own
  ranges (all below 448 GiB, reserved in every process); kernel, direct map
  and pools between 64 TiB and 128 TiB in the macOS process. Programs get half
  of Windows's 128 TiB, which almost none notice.
- **(c) One CPU** until R7.6.
- **(d) linoxs code:** reuse what was written for linoxs (VM, shim, window,
  sound, network glue), relicensed by the owner for liberoxs under GPL-3.0;
  rewrite the parts ported from User-mode Linux, which are GPL-2.0-only.

## R1: the kernel starts in a macOS process

Exit test: `host/liberoxs` loads `ntoskrnl.exe`, the kernel runs its phase 0
start-up in the macOS process and prints its first `DbgPrint` to the terminal.
No VM, no programs.

| # | Task | Who | Needs | Status |
|---|---|---|---|---|
| 1.1 | Host loader: map the kernel and boot drivers (PE files) into host memory at their system addresses, build the loader block; reuse bootloader `winldr` code where it compiles for the host | Claude | R0 | started 22 Dec 2026: `host/pe.c` loads and relocates `ntoskrnl.exe`; the loader block is built kernel-side in `overlay/libernt/ntos/ke/arm64/liberoxs.c` (NLS tables, memory list, kernel entry, stacks); next: image in RAM and boot page tables |
| 1.2 | "Physical memory": one shared memory file, as in linoxs and the spike | Claude | | to do |
| 1.3 | `ke/um`: start-up, processor block, context switch between kernel threads on host stacks, IRQL, DPCs, the timer | Claude | 1.1 | to do |
| 1.4 | The per-CPU pointer (`KeGetPcr`): off x18 | Claude | 1.3 | done 22 Dec 2026 (patch 0002): one CPU, so the existing early-boot global `KeArm64CurrentPcr`; measured: macOS clears x18 even on the way out of a signal handler, so putting it back from a fault handler cannot work |
| 1.5 | `hal/um`: clock and timer from host timers, interrupts as host signals delivered at safe points, one CPU | Claude | 1.3 | started 22 Dec 2026: LiberNT's HAL has a backend interface for boards without a GIC (`libernt/hal/halext.h`); liberoxs registers a software interrupt controller there, with no HAL patch; timer and delivery still to do |
| 1.6 | Exceptions: host faults (SIGSEGV, SIGBUS) become NT exceptions handled by SEH | Claude | 1.3 | to do |
| 1.7 | Debug output (KD / `DbgPrint`) to the terminal; crash (bugcheck) prints and exits | Claude | 1.3 | bug checks done 22 Dec 2026 (the host puts a breakpoint on `KeBugCheckEx` and prints the code, the parameters and a backtrace); `DbgPrint` output still to do |
| 1.9 | The address layout below 128 TiB, under a `LIBEROXS` build option (proposed decision 0.8 b) | Claude | | done 22 Dec 2026 (patch 0003): six headers and two C files; macOS maps everything planned except the top 2 MiB, so the HAL range moved |
| 1.10 | Privileged instructions: SIGILL emulation against virtual system registers (`host/ksys.c`); `brk #0xf002` (the NT debug service) prints | Claude | | done 22 Dec 2026: works; the stock kernel has about 1,500 such instructions in 744 functions, mostly start-up, vectors and context switch |
| 1.8 | The two ABIs: kernel built for Windows arm64 (32-bit `long`, its own varargs) calling host code built for macOS through a small fixed-type boundary, like linoxs's `os_*` | Claude | 1.1 | to do |

## R2: the kernel finishes starting

Exit test: phase 1 start-up completes in the macOS process: memory manager,
object manager, registry from a hive file, I/O manager with boot drivers and a
disk; it reaches the point of starting the session manager (`smss.exe`), and
fails there only because there is no VM yet.

| # | Task | Who | Needs | Status |
|---|---|---|---|---|
| 2.1 | NVS environment `mm/env/um`, starting from the host-test environment (`mihost.h`) | Claude | R1 | to do |
| 2.2 | NVS architecture `mm/arch/um`: descriptor (address ranges below 128 TiB), direct map = the guest RAM file, arm64 PTE format kept; PTE-write hooks for the mirror | Claude | 2.1 | to do |
| 2.3 | System space in host memory: pools, kernel stacks, mapped views; mapped from the "physical memory" file | Claude | 2.2 | to do |
| 2.4 | Disk: a block driver that reads and writes a disk image file through the host (like UML's `ubd`); LiberNT's NTFS or FAT on it; image made with LiberNT's own tools (`mkdiskimg`, `mkhive`) | Claude | R1 | to do |
| 2.5 | Registry hives and the system files on that image | Claude | 2.4 | to do |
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
