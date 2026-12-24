# Plan

Written 21 Dec 2026. Starts after linoxs is finished (linoxs plan, L.1).
Background: `brainstorm.md` (how it works), `foundation.md` (why LiberNT),
`size-estimate.md` (how big), `spikes/mirror/README.md` (the memory spike).

**liberoxs:** LiberNT's NT kernel running as an ordinary macOS process on
Apple Silicon, Windows programs running in a kernel-less Hypervisor.framework
VM, the same hybrid as linoxs.

## Goals

- **Aim for closer macOS integration than linoxs** (owner, 22 Dec 2026).
  What that could mean, roughly from easiest to hardest (estimates):
  1. Terminal: Windows command-line programs run in the Mac terminal. Done (R4).
  2. Files: Mac folders as Windows drives (4.4), so Windows tools work on
     the real files without copying.
  3. Clipboard, environment variables and the current folder shared both
     ways, so `tools/liberoxs dir` in a Mac folder lists that folder (4.8, 7.3).
  4. Networking: the Mac's own connections, VPN and DNS (7.1).
  5. Each Windows program's windows as real Mac windows, each in the Dock,
     like Parallels' Coherence or CrossOver (6.3, 7.4). By far the biggest job.
- **Preserve Windows behaviour as much as possible** (owner, earlier). This
  pulls against integration in places; networking is the clearest case: a
  separate computer behind a router keeps Windows' behaviour, while using the
  Mac's connections directly is integrated but less like real Windows.
- **The rule between the two** (owner, 22 Dec 2026): keep Windows'
  behaviour inside the system and integrate at the edges (files, terminal,
  clipboard, later windows). Networking stays a separate computer behind a
  router for now, revisited later.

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

**22 Dec 2026, later still: start-up time.**

- `cmd /c exit 0` from start to exit: 94 s → about 17 s (M4 Pro, one run
  each step) [V]. A session with three commands: about 23 s [V]. The 32
  console tests: 15 min → 3.4 min [V].
- Where the time went [V]: about 80% was macOS delivering signals. The host
  mirrors the kernel's memory 16 KiB at a time (four 4 KiB pages), and only a
  group whose four pages are all mapped, in four contiguous, aligned frames;
  every other access is done one by one through a signal (36 million per
  start). The rest was the interrupt mask: every DAIF access traps at EL0
  (3.6 million per start).
- LiberNT patch 0013 (memory manager, all under `LIBEROXS`): section pages go
  next to their group's other pages; a group's committed zero pages are made
  and mapped together; I/O, MDL and contiguous mappings start at the same
  place in a group as their first frame; large system PTE ranges start on a
  group; pool page runs and kernel heap commits cover whole groups. One-by-one
  accesses: 36 million → 5 million.
- LiberNT patch 0014: where IRQL changes (`HalSetGicPriorityMask`,
  `KiShouldDeliverApcOnLower`, the HAL's interrupt-state lock), DAIF is read
  and written in kernel memory (`KiLiberoxsDaif`, overlay `lxdaif.h`), which
  is also where the host keeps it; while an interrupt waits, the kernel's next
  unmask uses the real instruction, so the host gets to deliver it. The
  instruction-cache loop after a program's instruction fault is dropped: every
  VM entry invalidates the whole I-cache. Traps: 3.6 million → 0.55 million.
- What is left: 5 million one-by-one accesses (half `memcpy` into session and
  image memory), about 0.55 million traps, about 290,000 mirror changes.
  `LIBEROXS_SHOWMISSING=1` and the end-of-run report say where.
- The kept disk works: a file written in one run is there in the next [V].
- Console tests again (4.5): 31 of 32 pass [V]. The earlier failures in
  `ConsoleCtrlCRead`, `ConsoleInsertMode` and `PseudoConsoleCtrlC` are gone;
  they were probably timing (the system was 5 times slower). Four tests
  (`ConsoleCP`, `ConsoleCommandHistory`, `GetNumberOfConsoleMouseButtons`,
  `PseudoConsoleDuplexPipe`) print nothing to our console because they call
  `FreeConsole`/`AllocConsole`; with output to a file they pass. Left:
  `ConsoleVirtualTerminal`, 2 failures, both bracketed paste through the
  console window and the clipboard, a ReactOS-only GUI path; not compared
  with QEMU yet.
- Noticed: Windows' clock starts at 3 Jan 2026, not the Mac's date.

**22 Dec 2026, evening: the clock, kernel32 tests, and a Mac crash.**

- **The Mac crashed (a kernel panic, 15:12) while liberoxs ran tests [V].**
  The report names `kstart`; macOS's page-table monitor (SPTM) refused to
  map a page into the VM (`VIOLATION_ILLEGAL_MAPPING_TYPE`, address
  `0xa8774000`, inside the VM's RAM). An ordinary program should never be
  able to do this, so it is also a macOS bug: documented here, not reported.
  The likely cause [I]: the host showed some RAM pages to itself as code
  (mirrors of kernel memory could be executable, and they were shared views
  of the same RAM the VM uses); macOS keeps one type per physical page and
  stops the Mac when a page typed as code is mapped into a VM.
  **The guard (host/kmem.c):** a view of RAM is never executable. Kernel
  code outside the boot images runs from a private copy (`copy_code`), which
  the VM cannot reach; a write through the copy's address removes it, as
  does a TLBI. The boot images still run from RAM, but LiberNT never frees
  them (`MiMemoryTypeIsFree` in `ntos/mm/nt/ntinit.c`), so no program gets
  their pages. Checked: `cmd /c "echo ok & exit 5"` gives exit 5 in 18.4 s,
  as fast as before, with 26,124 copies and no executable views [V]. Not
  proved: the crash was rare (once in many hours), so one clean run shows
  the guard works, not that the cause is gone.
- **The clock [V]:** the host passes the Mac's local time and the CPU
  counter at start (boot block version 6); `liberoxs.c` registers them as
  the HAL's real-time clock. Windows showed 14:22:42 when the Mac said
  14:22:43. On the way: `;` starts a comment in the Mac's assembler, so
  `"isb; mrs ..."` silently dropped the `mrs`; and only `DPRINT1` reaches the
  log the host shows, not plain `DbgPrint`.
- **Long commands:** `tools/liberoxs` took 1,023 characters and cut the
  rest; now up to Windows' 32,767, and longer is an error, not a cut.
- **`TPIDR_EL0` [V]:** `Arm64ThreadIdRegister` failed 16 of 44: a thread's
  `TPIDR_EL0` leaked into the next. The kernel's context switch saves it
  with ordinary instructions, which here act on the Mac thread's register;
  macOS rewrites that register itself (it held values like `0x2008`), and
  the VM has its own. Now (patch 0015) the context switch keeps it in
  `KiLiberoxsTpidr`, and `host/kuser.c` gives that to the VM on entry and
  takes it back on every exit. 44 of 44 pass.
- **The rest of `kernel32_apitest` (4.5), about 301 tests beyond the console
  ones [V]:** 269 clean (with `Arm64ThreadIdRegister` fixed), 275 with the
  six below; 29 with some failures; 6 hung, now fixed (below) (`JobObjectUI`, `ProcessMitigationPolicy`,
  `ThreadPowerThrottling`, `ReadFile`, `RemoteThreadInit`,
  `WriteFileBadBuffer`). Sorted so far:
  - Our setup, not bugs: `GetVolumeInformation`, `GetCurrentDirectory`,
    `SetCurrentDirectory`, very likely `GetDriveType` (they expect `C:`; we
    have only `X:`); `GetComputerNameEx`, `SetComputerNameExW` (no host name
    in the registry); the disk tests (`DiskAttributes`,
    `DiskSignatureCollision`, `DeviceIoControl`: a RAM disk, not a real
    one); `SystemFirmware`/`SystemFirmwareAcpi` (no firmware tables);
    `RenameReplaceRestore`, `NumaApis` (privilege names fail with 1766 [I]:
    probably because liberoxs starts `cmd` without Windows' services); and
    probably `GetTempPath2` (paths our disk lacks). To confirm against
    LiberNT in QEMU.
  - Ours: `ProcessAddressSpaceIsolation` started only 13 of 300 processes
    (isolation itself held: no process saw another's data); likely the
    512 MB of RAM, error code not seen yet.
  - Not looked at yet: `FindFiles` (46 of 387), `EmulatedProcess`,
    `FileIoOverlappedRange`, `GetFinalPathNameByHandle`,
    `ProcessIdToSessionId`, `ProcessorFeatures`, `ProgramFilesShortName`,
    `CreateSymbolicLinkDevMode`, `WorkingSetPressure`, the three `Wer*`
    tests.

- **The 6 hangs: one cause, ours, fixed [V].** A system call given a bad
  pointer (`ReadFile` into a `NULL` buffer) faults in `ProbeForWrite`, inside
  `NtReadFile`'s `try`/`except`. The kernel's unwinder (`RtlUnwindEx`) walks
  from the handler back to `NtReadFile` through the code that took the
  exception; on real hardware that is the CPU's vector, whose unwind data
  says where the interrupted SP and PC are (`.seh_pushframe`), but here it
  was the host's trampoline, which has none. So the unwind gave up, the
  dispatcher resumed at the faulting instruction, and it faulted again,
  millions of times. Now the host calls the kernel's handler through
  `KiLiberoxsSyncEntry` (overlay `liberoxs.c`), which has that unwind data
  and takes x19 to x30 from the interrupted context. All six pass:
  `ReadFile` 80, `WriteFileBadBuffer` 62, `RemoteThreadInit` 30,
  `ProcessMitigationPolicy` 18, `ThreadPowerThrottling` 19, `JobObjectUI`
  113 checks, no failures. One thing for LiberNT, documented and not
  reported: when `RtlUnwindEx` does return, `__C_specific_handler`
  (`ntos/rtl/arm64/ehandler.c`) sets the target in the unwind copy of the
  context, not the one the dispatcher resumes from, so a failed unwind
  becomes an endless retry rather than a stop.
- **Start-up 18.4 s → 15.0 s [V]: 140,000 system calls gone (patch 0016).**
  Every run made about 140,000 calls of service `0xbd`, which is
  `NtQueryVirtualMemory` (first taken for `NtQuerySystemInformation`: read
  a stub's number from the `svc` inside it, not from the name after it).
  The loader asks, for each import it resolves, what machine the DLL is
  for and whether the function has an ARM64EC version; each asks the
  kernel whether the address is a mapped image (`ChpepGetImageNtHeader` in
  `dll/ntdll/chpe.c`), about three system calls per import in every
  process. Each one leaves the VM here. Now, under LIBEROXS, an address
  that is the base of an image in the loader's own table is answered from
  the table; anything else still asks the kernel. The loader tests
  (`LoaderForwards`, `LoadLibraryExW`, `LoaderLock`, `KnownDlls`, ...)
  give the same results as before. Tools: `LIBEROXS_SYSCALLS=1` lists the
  busiest system calls at the end of a run; with
  `LIBEROXS_SYSCALL_WATCH=0xbd` also that call's first argument and its
  callers three frames up (resolve with `llvm-symbolizer --pdb`, from the
  DLL's base: its addresses are 64 KiB aligned).

- **A Mac folder as a drive (4.4) [V].** `tools/liberoxs --share DIR ...`
  (or `LIBEROXS_SHARE=DIR`; `LIBEROXS_SHARE_DRIVE` picks the letter, default
  `M`). A small file system in the kernel, liberoxs's own
  (`overlay/libernt/ntos/io/liberoxs/lxshare.c`, started by patch 0017),
  passes each request to the host (`brk #0x5ec9`), which does it with Mac
  file calls (`host/kshare.c`). No copy and no cache: the Mac sees writes at
  once. Paths with `..`, `:` or symbolic links are refused, so programs stay
  inside the folder. Tried: `dir`, `type`, `copy` both ways, `mkdir`, `ren`,
  `del`, `rmdir` (and "not empty"), and programs run from the folder
  (`find.exe` copied in, then run from `M:`). kernel32 file tests with their
  temp folder on `M:`, against the same on `X:`: 10 of 21 pass on both;
  `FindFiles` does better (40 failures vs 46); the rest fail on what the
  first version leaves out: byte-range locks and sharing modes (each open
  has its own record, so neither is kept), alternate data streams, extended
  attributes, hard links, sparse and compressed files, per-folder case
  sensitivity, and renaming onto a read-only file.
- Seen: file times in `dir` are the Mac's in UTC, 11 hours behind the Mac's
  clock: Windows here has no time zone, and takes the clock the host gives
  (the Mac's local time) as its local time. Wants the Mac's time zone in the
  registry.

- **The window was slow and laggy; now about one or two screen refreshes
  per key [V] (22 Dec 2026).** The cause: macOS maps memory 16 KiB at a
  time, Windows 4 KiB, and the host can show the kernel a 16 KiB group only
  when all four of its 4 KiB pages are there, in four frames next to each
  other in order; until then the host does every kernel access to the group
  itself, one at a time. Many allocations left groups part-filled: win32k's
  memory in each program (GDI pool, bitmaps from `EngAllocUserMem`, a page
  each), the TEB (where GDI batches its drawing), pool metadata (the pool's
  per-processor counters, touched on every allocation), and the first 4 MB
  of non-paged pool, whose frames came in falling order (early in start-up
  the frame chooser's search started where all frames were in use).
  Fixed under `LIBEROXS` without changing the page size (16 KiB pages would
  break Windows programs, which lay out their images in 4 KiB pieces, and
  x64 programs later): patch 0019 (a fault brings in the rest of its group
  where committed; new user reservations end on a 16 KiB boundary, inside
  the 64 KiB they start on anyway; PEB/TEB a whole group; pool metadata and
  win32k's GDI pool in whole groups) and the overlay `umframes.c` (search
  for free aligned frames where free memory is). Typing one sentence (43
  keys, headless, `LIBEROXS_TYPE`):

  | | before | after |
  |---|---|---|
  | key to first change on screen, median / worst | 26 / 466 ms | 19 / 32 ms |
  | key to screen settled (100 ms quiet), median / worst | 79 / 507 ms | 30 / 55-78 ms |
  | kernel accesses done by the host one by one | 1.5-2.3 million | 28-38 thousand |

  Start-up (`tools/liberoxs cmd /c "exit 0"`) went from 15.0 s to 9.2 s
  with it. kernel32 tests, all 330 that report, against the last full run:
  none worse; `ThreadKernelStack` fails only as the first program after
  start-up (it counts commit across the whole system, and start-up
  services are still allocating), and passes on every later run in the
  same boot. The typing test reports both times
  (`typing: key to screen ...`).
- **Mirrors across address-space switches, and the interrupt mask without
  traps [V] (22 Dec 2026).** A switch dropped every mirror; nearly all were
  kernel memory (a Notepad run: 837,000 kernel, 6,600 user), because the
  kernel's half also gets a new root per process. Now `host/kmem.c` compares
  the old and new top-level tables and drops only mirrors under entries that
  differ (the process's own memory; session space). `LIBEROXS_CHECK=1`
  finds no stale mirror after a switch (its messages after TLBIs are the
  same with the old way: the kernel clears several entries, then
  invalidates them one by one). Mirrors made while typing: 117,000 to
  43,000. A profile (`sample`) then showed the kernel's thread about 70% in
  signal delivery for trapped instructions, mostly the interrupt mask
  (`msr daifset/daifclr`, `mrs daif`: 1.7 million a minute, the idle loop
  and `KeIsExecutingDpc` first). Patch 0020 makes the whole kernel use the
  host's in-memory mask (lxdaif.h, from patch 0014); unmasking traps only
  when an interrupt waits, and the host looks again every 0.5 ms while one
  does. `msr #imm` traps 1.68 million to 84,000, `mrs` 618,000 to 164,000.
  Typing: first change median 15 ms (worst 22), settled median 26 ms (worst
  51). Start-up 9.2 s to 8.1 s. kernel32 tests: all 330 as before.
- **Idle, and keys by interrupt [V] (22 Dec 2026).** `wfi` used to wait
  100 us and return, so an idle Windows went round its idle loop about
  3,000 times a second. Now (`host/kirq.c`) it waits as before for the
  first 2 ms of an idle stretch, then sleeps until the timer's deadline (at
  most 10 ms), woken early by the timer thread or a device. Sleeping at
  once cost about 7 ms a key (work comes back within a few ms while
  something is drawn). The input driver took the window's events every
  8 ms; now the host raises interrupt line 48 (level-triggered: raised again
  while events wait) and the driver's ISR queues a DPC that takes them.
  That found a fault in our interrupt controller (liberoxs.c): it delivered
  sources the priority mask blocks, which the HAL then drops (halext.h says
  a backend must hold them); now it holds them and gives them back when the
  mask rises. An idle desktop, 40 s: 15.7 s of CPU in the process's own
  code before, 6.9 s now. Typing: first change median 15 to 8 ms, settled
  median 26 to 17-23 ms (worst 82-87 ms, a few keys). Start-up 8.0 s.
  kernel32 tests as before (WorkingSetPressure fails about half the time
  with the old idle too: timing).
  To compare: `LIBEROXS_WFI_SPIN=1` (the old 100 us wait),
  `LIBEROXS_DROP_ALL=1` (drop every
  mirror on a switch); `LIBEROXS_KEYTIMES=1` prints each typed key's times.
- **PowerShell 7 and .NET [V] (22 Dec 2026).** PowerShell 7.7.1 for Windows
  on Arm64 (downloaded with the owner's approval; checksum checked against
  the release notes) runs: `tools/liberoxs --pwsh` copies it from
  `build/pwsh` onto `X:\Program Files\PowerShell\7` once, then starts it
  (about 17 s after Windows is up). Dates, the en-US culture, text, files on
  `M:` and `Get-Process` work. It took three things:
  - `ksecdd.sys` was never loaded. It is a boot driver (Start 0), and the host
    loads only the boot drivers on its list; without `\Device\KsecDD`,
    `RtlGenRandom` and `BCryptGenRandom` fail and .NET stops. Now on the list
    (the TODO stays: every Start 0 service, as a boot loader does).
  - ICU: LiberNT's image has a small stand-in `icu.dll` (29 functions); its
    second stage installs the full one, which liberoxs never runs. The
    liberoxs image now gets the full ICU 72.1 that LiberNT's build already
    downloads (`dll/win32/icu/CMakeLists.txt`, under `LIBEROXS`).
  - Disk space: the image is 3 GiB under `LIBEROXS` (was 1.5 GiB, too small
    for PowerShell's 280 MiB); the Mac stores only what is written.
  Not yet: typing into it from the terminal (below).
- **A start-up hang, from the controller change above [V cause, I fix].** Two
  boots in about 45 stopped early with the timer interrupt taken over and
  over (15 million times). The new holding of masked interrupts held the
  timer too: the host saw the timer still due and not pending, raised it
  again, and it was held again. Now only device lines (32 and up) are held;
  the HAL defers the timer and SGIs itself. Only a few boots since, and it
  was rare before. The host's timeout report now also prints where the last
  interrupt came in and the timer's state.
- **Networking [V] (22 Dec 2026, plan 7.1).** Windows is 10.0.2.15 behind
  libslirp (4.9.8, Homebrew) as the router (10.0.2.2, DNS 10.0.2.3).
  `ping`, `nslookup` and HTTP/HTTPS from PowerShell work; the desktop shows
  the network. Pieces:
  - `lxnet.sys`: LiberNT's basicnet miniport with a liberoxs backend
    (overlay `lxnet.c`), the third beside its hardware and kdnic backends.
    `brk #0x5ecb`: the MAC, send a frame, take a received frame. The host
    raises interrupt 49 when the first frame waits, and the interrupt starts
    basicnet's poll; while quiet it polls once a second (patch 0022 lets a
    driver set that), not every 4 ms, which had halved the time asleep.
  - `lxnet_reg.inf`: the registry an installed adapter would have (ROOT\LXNET,
    its Net class entry and NetCfgInstanceId, the Linkage NDIS reads for the
    adapter's name, TCP/IP's Linkage\Bind and a fixed address: no DHCP
    service in the image).
  - The host had been loading the SYSTEM hive of the stock build, so none of
    the liberoxs build's registry changes reached Windows. It now prefers the
    liberoxs build's hive (`LIBEROXS_HIVE` still chooses).
  - `host/knet.c`: written from libslirp's header (linoxs's is GPL-2.0-only,
    not copied). libslirp's config version must be 6 for its socket
    callbacks; version 1 calls the old `register_poll_fd`, which is not
    there, and the host crashed on the first UDP packet.
  - Speed: 2.2–2.9 MB/s, CPU-bound in one-by-one memory accesses (network
    buffers in scattered 16 KiB groups), not in the network. To do: that, and
    forwarding ports in to Windows.
- **Console input that came late was lost [V, fixed].** Keys sent while
  Windows started, or all at once, reached `cmd`; keys sent 15 s after the
  start never did. The host writes keys straight into `lxcon`'s buffer, and
  it cannot bring in a page that isn't there: the buffer (a static array)
  had never been written, so Windows had not yet given it a page. The copy
  failed, the host answered -1, and `lxcon` took that as the end of the
  input. (Keys sent early arrived after the buffer had been used once.) Now
  `lxcon` writes to both ends of the buffer before each read, and the host
  checks that it can write there before it takes keys from the terminal
  (else it answers "nothing yet", so no keys are lost). Typing into `cmd`
  and into PowerShell (with PSReadLine) in a terminal works [V, through
  `script`, keys 8 s apart]. kernel32 tests: 306 of 330 pass (300 before;
  `WerCrashPrompt` failed once in the batch, a child slow to exit, and
  passes alone).
- Left in the GUI path: session space (win32k) is dropped on switches to a
  process without one (the System process) and back, about two thirds of
  its drops; TLB invalidations trap (needed: they tell the host what
  changed); the one-page alias of the shared time page; font code
  (`ftfd.dll`) on a group with a page missing.

- **A real logon (R7), and the speed of everyday tasks [V] (23 Dec 2026).**
  - `--desktop` logs Administrator on through winlogon, with a profile,
    wallpaper and theme. The SYSTEM hive now comes from Windows' own disk
    (`host/kntfs.c`), so its changes stay. Windows gets 2 GB.
  - A benchmark against LiberNT in QEMU (plan 7.5, `tools/bench.sh`; results in
    `performance.md`). The large gaps were faults, now fixed: copies
    (`lxcopy.S`), privileged instructions (`kpatch.c`), mirrors dropped on every
    flush, half-filled groups in large pool blocks and bitmaps, groups with
    mixed protection, and a signal on every return to a program.
  - Start-up 8.0 → 3.2 s; PowerShell 26 → 8 s.
  - A LiberNT bug found and worked around (patch 0027, `upstream-bugs.md`).
  - kernel32 tests: 308 of 330 pass. `WorkingSetPressure` passed once before
    and now fails (which pages go first when memory is short; timing on one
    processor is the likely reason, not proven). `ProgramFilesShortName` fails
    only on a disk Windows has not set up yet.
- **Files, threads and downloads [V] (23 Dec 2026).** Most of what was left was
  the kernel touching programs' memory to check it, at a signal a touch.
  - A write probe (`ProbeForWrite`) looks the page up in the page tables, and
    `KeSweepICache` goes by way of the map of all RAM (patch 0028).
  - User stacks begin and grow in 16 KiB groups, as nearly every system call
    has something on the stack (patch 0029). Near the end of a stack, and with
    a stack guarantee, sizes are as elsewhere.
  - The rounding of every reservation to 16 KiB (part of patch 0019) is undone:
    programs could see it. win32k rounds its own (patch 0030).
  - Reading 16 MB: 18.2 → 0.8 ms; a thread: 728 → 256 µs; PowerShell: 8 → 4 s;
    downloads: 2.2–2.9 → 52–59 MB/s.
  - kernel32 tests: 307 of 330 pass; `ThreadKernelStack` failed once in the
    batch and passes 12 of 12 alone. ntdll's `StackOverflow`,
    `NtAllocateVirtualMemory` and `NtFreeVirtualMemory` pass fully;
    `NtAllocateVirtualMemoryReset` fails 8 checks, not looked into (ours or
    LiberNT's).

- **Intel programs, first trial [V] (23 Dec 2026).** The build already had FEX.
  Own test programs run, x64 and x86: C++ exceptions, threads, AVX2 (x64), code
  made at run time, windows, child programs.
  - An x64 program that opened a window hung: our loader shortcut
    (`ChpepIsLoadedImageBase`) waited for a lock its own thread held. It now
    tries the lock, and asks the kernel if that fails.
  - LiberNT bug, resuming after a fault: see `upstream-bugs.md`.
  - 0x140000000, the usual address of x64 programs: the host claims 256 MB
    there first thing, and starts itself again when macOS has something in it
    (60 of 60 starts got it). Other fixed addresses from 4 to 512 GiB are
    still not available (before this, a program fixed there hung, no message).
  - Not tried: real Intel software, and memory order between processors (one
    processor so far, so the check cannot fail).
  - kernel32 tests: 308 of 330 pass (`EmulatedProcess` now does). Open: in that
    run a child of `ConsoleServerProtocol` ended once with an access violation
    (line 1565); not seen in earlier runs nor in some 40 repeats. Probably one of the
    two host bugs below; not seen since they were fixed.

- **Real Intel software [V] (23 Dec 2026).** x64 builds of Python 3.15.3
  (scripts, `pip list`, a tkinter window), Java 21 (`-version`, `keytool`) and Go
  (`go build` from nothing, about 7 minutes with five at once, then the
  program it built).
  - **Our bug: work done twice.** When the timer stopped the VM just after a
    thread had made a system call or faulted, and before the vector's HVC had
    run, the host started the thread again from its registers at the last
    entry (`host/kuser.c`). Everything since then ran a second time. It hit
    about one stop in several hundred, any program, and showed as a lock
    released twice in FEX and probably as rare heap damage elsewhere. Found
    by Go: 4 of 5 full builds crashed; after the fix 5 of 5 finished, with 1
    to 3 such stops in each (the report counts them).
  - **Our bug, from the speed work:** mirrors of the process before were kept
    when the next had no memory there yet, so the kernel clearing a new
    process's PEB cleared another's (`switch_root` in `host/kmem.c`). Hidden
    until timing changed. 32 of 32 cold starts since, several times.
  - **Our bug, from the speed work:** a stack guard smaller than 16 KiB broke
    stack growth, and with it the tkinter window (patch 0033).
  - Two LiberNT bugs, pausing and ending Intel programs (patches 0034, 0035;
    `upstream-bugs.md`).
  - After all of it: 1,152 starts of `go` with no crash or hang; kernel32 tests
    308 of 330, and no program ended by a fault during them.
    `ThreadKernelStack` failed once in the batch and passes 6 of 6 alone;
    `ProcessAddressSpaceIsolation` fails 4 checks (2 before), not looked into.
  - `LIBEROXS_CHECK=1` now leaves out mirrors kept on purpose, so what it prints
    about programs' memory is worth reading.
  - Not looked into: Python prints "Failed to find real location", Java warns
    about process group affinity.

**Next session starts here.**

0. Firefox (Arm64) "struggled to open" (Hayden, 23 Dec 2026): done [V]. The main
   cause was LiberNT compiled without optimisation, its default; now `-O2` (patch
   0038). First start about 8 s; later ones show a page 3.7-4.1 s after starting
   liberoxs. Wikipedia, GitHub, the BBC, Hacker News and OpenStreetMap load. Found on
   the way and fixed:
   - Programs' clock was wrong once the Mac had slept since it started
     (`Date.now()` in the year 26383): the VM's counter leaves out sleep, the kernel's
     does not. `same_counter` in `host/kuser.c` lines them up. Not tried: the Mac
     sleeping while liberoxs runs.
   - Windows' time zone is now the Mac's, daylight saving included (`host/ktime.c`,
     patch 0040), set at each start; a zone chosen inside Windows lasts until then.
   - The network libraries asked for the adapter list for each entry (patch 0039): less
     than half the calls, about 5-10% less CPU with Firefox open.
   Not tried: downloads, signing in, long sessions.
   kernel32 tests: 309 of 330 pass. `WerCrashReport` failed once in the full run, then
   passed 18 times of 18.
0. Updating a disk without erasing it (Hayden, 23 Dec 2026): done [V].
   `tools/liberoxs --update` (`tools/update/`): a clone of the disk, Windows' files that
   differ replaced by a program inside Windows that keeps their owner and permissions,
   a restart, every file compared, then the clone takes the disk's place. About 12 s.
   Checked on copies of older disks: an account, programs, files, settings, `hosts` and
   Firefox stay; with Windows running, Ctrl-C at four moments, `kill -9`, a full disk,
   the disk changed meanwhile and two updates at once, the disk is never half done.
   The registry stays as it is, so new default settings do not arrive; files a build no
   longer has are not removed.
   Found on the way and fixed: **the last changes could be lost at the end.** A setting
   is written to disk some seconds late, and liberoxs stopped before that; closing the
   window lost files too. Now the end of a command (`lxcon`), closing the window and
   Ctrl-C with a window write everything first (`lxinput.c`, `LxiClose`), and Shut down
   and Restart end liberoxs instead of waiting for ever (patch 0041; since 24 Dec Restart
   starts it again and Ctrl+] writes first). `kill -9` can still lose the last seconds.
   `--window PROGRAM` as the first start of a new disk showed the desktop's setup when the command was too long for
   its place in the registry; fixed the same day (`lxcon` then asks the host for it).
   Test programs are not in the optimised image: the kernel32 run copied them
   from the `-O0` one onto a copy of the disk.
0. Sound (Hayden, 23 Dec 2026): done [V], except by ear. Windows' sound system is
   LiberNT's own; new are a sound card (`lxaudio.sys`: the Windows half of LiberNT's
   `k1xaudio` driver over calls to the host), the clock that reads its buffer
   (`host/ksound.c`) and the player (`host/lxsound.c`, a program of its own).
   Checked by recording (`LIBEROXS_SOUND=FILE.wav`) and measuring: a 440/660 Hz tone comes
   out at the right pitch, level, side and length with no breaks, from an Arm and an
   Intel program, at 44.1 and 48 kHz, two programs at once, with Windows busy, and in
   Firefox (a file and Web Audio); volume and mute work. On the Mac's real output, with a
   tone too quiet to hear: 25 s with Windows busy, no gap, 25 ms kept ready.
   To know: the driver is installed by Plug and Play, which waits for Windows' first
   start of the desktop, so a disk that has only been used in the terminal has no sound.
   The first sound of a session starts about 0.8 s late (the Mac's output wakes up).
   Not tried: changing the Mac's output while it plays, the Mac sleeping.
   Left: the microphone (needs the owner's permission in macOS).
   kernel32 tests: 309 of 330 pass. `ThreadKernelStack` fails now and then (6 of 60 runs;
   also in runs before sound): it counts memory committed in all of Windows.
0. Video in Firefox, and whether to add processors (Hayden, 23 Dec 2026): measured [V].
   Own VP9 clips with Opus sound, in the page (not full screen): 360p, 720p, 1080p at 30
   frames a second, and 1080p at double speed: no dropped frames, sound without a gap.
   About a fifth fewer frames were reported to the page than decoded (330 of 413) at
   every size; not looked into. Not tried: YouTube, H.264, full screen, 4K.
   Where the one processor's time goes: 1080p30: programs 20-22%, idle about half.
   1080p60: programs 33%, idle about 40%. Firefox starting: programs 37%, nearly all the
   rest the kernel and the host.
   **Decision then: no second processor for now** (changed the same day, next entry). Only programs could run side by side (7.6),
   video does not need it, and Firefox's start could at the very best be 1.6 times
   faster. Making the kernel's share cheaper helps start-up more, at less risk. Look
   again if a load turns up that is mostly programs' own work. LiberNT is no
   obstacle: its kernel is built for several processors (`CONFIG_SMP`).
   Found on the way and fixed: an idle Windows polled for 0.1 ms before each sleep
   (patch 0043). While a 1080p video plays, `kstart` went from 49% to 28% of a core.
0. **A real virtual disk, with `C:`: done, 23 Dec 2026.** `lxdisk.sys` and `host/kdisk.c`; a raw, sparse file of
   64 GB. Disks from before go on as RAM disks with `X:`; `--update` does not change that. Measured in
   [performance.md](performance.md).
   Large files filled Windows' memory for the first time, and that showed faults of our own, now fixed:
   - The table of mirrors was full, and what went first was win32k's code, over and over (stop 0x101).
   - Four pages in a row were looked for one group at a time and rarely found.
   - Kernel stacks got pages that were apart, so every access to them went through the host: 20 million in a minute,
     most of them in the interrupt handler. Firefox then took nearly two CPUs on a quiet page.
     Not shown to be what Hayden saw as Firefox and `dwm` taking all the CPU: that was gone after `--update`
     (Hayden, 23 Dec 2026), and the disk was updated at 18:37, before this fix. The update brought the second processor,
     the likelier reason.
   `ThreadKernelStack` and the other known tests aside, 321 of 330 kernel32 tests pass (311 before).
0. **A larger and sharper desktop: done, 23 Dec 2026.** Sizes up to the whole screen, real pixels at 200% on a
   Retina screen (Hayden asked for it), a window that can be resized and fill the screen. How: `docs/getting-started.md`.
   Works on disks from before too. Also fixed: Cmd-Tab left Ctrl down in Windows.
   Found by it, an old fault of ours: Windows could use an address where the host had put stubs, and read
   them as its data (a line of rubbish across the screen). The kernel now keeps such places free (`MiUmHostRoom`).
   Not done: Windows' screen following the window's size; two screens of different sharpness (it takes the one that is
   in use at the start).
0. **Next (Hayden, 23 Dec 2026):**
   - The waiting Windows for `--core` (below), if wanted.
0. **Several processors: Hayden's priority (23 Dec 2026).** Two are the default since the same evening.
   What helps: LiberNT is built for several (`CONFIG_SMP`), and finds the current one
   through one global (`KeArm64CurrentPcr`).
   Design A, tried outside liberoxs (`spikes/many-cpus`): one VM with a virtual CPU per
   processor, the kernel entered by one at a time. Programs do run side by side with their
   own memory [V]: 4.05 times the work with 4, when they rarely call the kernel; 3.35
   times at a call every 100 us; 2.2 at every 30 us; **about 1.1 at every 10 us**, with 2,
   4 or 6 (the Mac was busy, and 4 `mmap` calls a turn stand in for changing the
   kernel's view of memory). Firefox calls about that often, so A is not enough.
   Its third test, whether a page table changed for one processor reaches another by a
   broadcast TLBI, failed in the second round; not looked into.
   Design B, not tried: one Mac process per Windows processor, all sharing the RAM, each
   with its own VM and its own view of the kernel's memory. The kernel then runs on
   several at once and the 1.6 times above is no limit. To solve: telling the other
   processes when a mapping goes (Firefox: thousands of TLBIs a second), interrupts
   between processors, a private `KeArm64CurrentPcr`, host devices in one process.
   Design C, as linoxs (Hayden asked why this differs): one process, one VM, a virtual CPU
   per processor, the kernel on several at once. Linux reaches a program's memory only
   through a few copy routines, which find the page themselves, so its kernel never needs
   the program mapped. Windows' kernel and win32k use the program's pointers directly, at
   addresses that mean something else for each program, and a Mac process has one meaning
   for an address. C means never mapping programs' memory in the kernel's process.
   `LIBEROXS_NOUSERMIRROR=1` does that on one processor (each access then goes through
   the host one by one) [V]: Windows runs and the whole benchmark completes, at a price.
   Two runs each, us, today and without: system call 1.9, 6.1-6.4; small file 67-69,
   211-222; program start 8.0-8.6 ms, 11.6-12.6 ms; registry read 7.4, 64-67; a line
   of text 10, 321-337; a window 3.4 ms, 141-148 ms; reading and writing big files the same.
   So C needs those places to find the page themselves, as Linux does. No new kind of
   mapping, so B's risk is not there. **C is the way to try first.**
   **C, step 1: done, 23 Dec 2026 (`host/kfast.c`, `kfast_asm.S`): the speed is back on one
   processor.** An instruction whose access had to be done by hand a few times becomes a
   branch to a stub that looks the page up in a table, a TLB in software. Copies look up each
   page once, also in drivers with their own `memcpy`. About 1,600 instructions in
   the whole kernel get a stub. On with `LIBEROXS_NOUSERMIRROR=1`; `LIBEROXS_FAST=1` alone
   keeps programs' memory mapped too, to compare. The default is as before.
   Today (two runs) and this (one run) [V], us:

   | | today | not mapped, looked up |
   |---|---|---|
   | system call | 1.9 | 1.8 |
   | process round trip | 33.9 | 18.7 |
   | program start and end | 7,704, 7,813 | 4,352 |
   | small file | 68, 66 | 64 |
   | list system32 | 268, 242 | 256 |
   | registry read | 7.5, 7.4 | 7.4 |
   | a line of text | 10.2, 10.1 | **12.2** |
   | 800x600 to the screen | 64 | 62 |
   | a window made and destroyed | 3,415, 3,298 | 2,853 |

   Firefox's page is on the screen after 5.5, 5.5 s today and 5.0, 4.5 s with this
   (pictures each half second); 1080p video drops no frame in either.
   Audit (`LIBEROXS_CHECK=1`): after every TLBI and address-space switch each entry of the
   table against the kernel's page tables. 11.6 million looked at, none at a wrong page;
   entries for writes to pages just made read-only were behind for up to 142 looks, until
   the kernel's own TLBI for them, as on a CPU.
   Tests in this mode, all as today: 16 starts, Intel programs, 576 starts of Go programs,
   Python, Java, a recorded tone, kernel32 (309 clean of 330; `ProcessAddressSpaceIsolation`
   fails 2 or 4 checks in either mode, as Windows runs out of memory at about 95 of its 300
   programs; none saw another's memory). Not tried, as it never came up: the kernel wanting
   the place where stubs are (`kfast_evict`).
   For step 2: exclusives (LDXR/STXR), CASP, DC ZVA and LD1-4 are still done by hand, as
   plain reads and writes, which is wrong with a second processor; the table must be
   per processor; a TLBI must reach the other processors' tables; an interrupt must
   not come between look-up and access (`kfast_in`).
   **C, step 2: done, 23 Dec 2026: Windows runs on several processors** (`LIBEROXS_CPUS=2` to
   `8`; 2 and 4 tested; one stays the default). One Mac process, one VM, a Mac thread and a virtual
   CPU for each Windows processor (`host/kcpu.c`), the kernel on all of them at once.
   `bench/threads.c`, as many threads as processors against one thread, [V]:

   | | 2 processors | 4 processors |
   |---|---|---|
   | arithmetic | 1.94-1.99 | 3.95-3.99 |
   | system calls | 1.7 | 2.3-2.9 |
   | getting and giving back memory | 1.8-2.6 | 1.6-2.0 |
   | small files | 1.3 | 0.5-0.8 |
   | starting programs | 1.4 | 1.2-1.4 |
   | all wanting one lock | 0.48 | 0.2-0.4 |

   So 2 gain everywhere except on one lock; with 4, small files are slower than with one.

   Firefox's page is on the screen after 3.5 s with 2 and with 4, against 5.5 s today
   (pictures each half second). In the desktop benchmark a window is made and
   destroyed in 1.7 ms (2.5-3.4 ms with one). **Dearer:** waking a thread on another processor
   (33 us for a round trip, 8 with one), a line of text (30-34 us, 10-12), a small file (67-83, 65-68).
   The cause of the first two is not known; looking for work for 30 us before sleeping did not help.
   (The Firefox figures are from the last build, the desktop ones from before the last fixes below.)
   Tests on the last build [V], each on a disk from the same build: 24 of 24 Firefox starts (15 with 4,
   9 with 2, three at a time); starts of Windows 40 of 40 with 1, 40 of 40 with 2, 80 of 80 with 4;
   Intel programs 0 failed with 1, 2 and 4; a 1080p video with 2; kernel32 tests clean, of 330:
   308 with one, 311 with 2, 310 with 4, and none that is clean with one fails with 2 or 4
   (`ConsoleHostStart`, `ThreadKernelStack` and, with 2, `WorkingSetPressure` pass only then). The 309
   given in earlier entries counted `ProcessorFeatures` as clean: it always failed, and
   the script that adds up the results misread its broken-up line.
   Mistakes found on the way, each only possible with several processors:
   - `thread_set_state` on another processor's thread damages it, even with the state just
     read from it (0 clean runs of 9 against 16 of 16 without). Why is not known: a small
     program outside liberoxs did not show it. Now other threads are only looked at.
   - A private copy of code was put in place in two steps. For about 30 us an empty,
     writable page was at the kernel's address, and another processor's stores were lost in it: part of
     a driver was zeros (about 1 in 7 Firefox starts). Now it is one step.
   - macOS clears x18 when it stops a thread, and the stub for `mrs x18, tpidr_el1` looked
     its block up through x18.
   - A new session's memory counted as shared until its first page table existed.
   - Two processors could choose the same four free frames (`umframes.c`), which left a kernel stack
     that could not be mapped: a million accesses by hand in one benchmark run.
   - **Memory given to one thread still held another's data** (4 processors, about half of the runs of
     the memory test). A DSB after the TLBIs is where the host empties the TLBs of the others, but
     `kpatch.c` passed over the DSB instructions, so they had no stub: 215 in the kernel. A
     page was used again while another processor could still reach it. Now 18 of 18 runs are
     right, and the host says so if a DSB is left without its stub.
   - The line for APCs had the highest priority and was not held back while masked, so
     its interrupt came again without end (`SuspendThread`, bug check 0x101).
   - Processors told to flush while on their way back into the VM were missed (`in_guest`).
   - LiberNT stops waiting for a new processor after a fixed count (`upstream-bugs.md`).
   **Two processors as the default (23 Dec 2026, evening).**
   What had got slower [V]: a change of address space trapped to the host, over 1 us each, with the
   kernel holding a lock. The kernel's writes to TTBR0/1 now call the host directly. Waking a thread on another
   processor: 31.9 to 5.6 us for a round trip (7.6 with one); between programs 33.6 to 7.5 us (25 with one). A
   line of text stays at 33 us (10 with one): the session's memory is looked up, not mapped.
   Starting programs side by side gains 1.25-1.4 with 2.
   **First long run (four kinds of work, up to half an hour): every copy failed**, one crash and two standstills. One of
   them had looked healthy for a while: the check only looked at the process, not at whether it got on.
   `soak.sh` now says STUCK. Two causes, both LiberNT's (`upstream-bugs.md`), fixed in patch 0045:
   - "which thread am I?" asked in two steps, with a move to another processor in between: another thread's record was
     changed (bug check 0x4A, standstills). Before: 2-3 of about 12 copies stopped each minute under a test made for
     it; after: none in about 3,700 passes, once the next one was fixed too;
   - 32-bit Intel programs: the emulator's library took wake-ups meant for the program's. Before: 2 of 3 runs
     of `tests/soak/jit.c` stuck; after: none of 8.
   The host now reports a program entered or left with interrupts held off, and a Windows stopped in its own debugger.
   Tests on the last build, 2 processors unless said [V]: starts 144 of 144 (1, 2 and 4 processors, new and
   used disks, normal and core); Intel programs 0 failed with 1, 2 and 4; 12 of 12 Firefox starts; kernel32
   311 clean of 330 (309 with one), and none that is clean with one fails with 2; a 1080p video, 0 of 415 frames dropped; the desktop on a new disk with 1 and 2.
   `tools/liberoxs --update` failed with 2 processors: it read its result off the console, which
   leaves gaps for blanks already on the screen. The result goes through a file now, and the old Windows runs with one
   processor. Tried from a disk of this morning.
   **Second long run, with the fixes: clean** [V] (four copies at once; the build just before core mode was added,
   same kernel). Terminal, with 2 and with 4 processors: 3,600 of 3,600 passes each, in 37 and 38 minutes, nothing wrong.
   Firefox, with 2 and with 3: 55 minutes, 7,107 and 7,947 checked passes, nothing wrong. No more than an hour has been tried.
   **Core mode, a spike (Hayden's idea, 23 Dec 2026): `tools/liberoxs --core`.** Only what a terminal needs:
   no disk check, no services, no logon, one session instead of two; the terminal's program runs in it
   (patch 0046, `LIBEROXS_CORE`). Times are in `performance.md`. Works [V]: cmd with typing, Ctrl+C and exit codes, files,
   the Mac-folder drive, the network with names, PowerShell 7, the Intel checks (x64 and x86, windows included),
   `tasklist`, `reg`, `wmic`. Does not: anything that needs a service (`sc`, `net start`: an error at once, after
   `lxcon` says in the service manager's place that it has started; else 3 minutes' wait). The disk is never checked for errors in this mode.
   Where the rest of the time goes (0.69 s): 0.3 s the kernel and its drivers before the first program, 0.16 s
   the session manager, 0.12 s csrss and the desktop, the rest the terminal, `cmd` and ending.
   **Ready ahead of time** (`LIBEROXS_STANDBY=FILE`, trial only): a Windows that has started waits for its command,
   which comes in FILE. `cmd /c ver`: first text after 0.05 s, all done after 0.16 s [V]. Costs about 320 MB while it waits, and about 12% of a processor, since it asks every 5 ms.
   To make it real: a small helper on the Mac that keeps one waiting, hands over the terminal, folder and
   settings, and starts the next; and waiting without asking. A saved picture of a started Windows, loaded each time, would need
   no waiting copy, but the host's own state, the virtual CPUs, the clock, random seeds and the network
   would have to be saved or made again: weeks, not days (a judgement).
   Open: why 4 gain less than 2 on files and memory; two sessions with different
   drivers at one address (code is mapped once for all; today both have the same ones); more than 4.
   **Risk of B: it maps the same RAM into several VMs, executable in each. An odd mapping has
   stopped the whole Mac before (`upstream-bugs.md`, 1). Ask Hayden before running it.**
0. Speed still to
   gain: windows (3.8 times QEMU), writing to disk (2.9 times), and TLB
   invalidations and address-space switches (about 1.2 and 0.7 million traps in
   20 s of thread starts).
   Test driver: `LIBEROXS_SCRIPT="wait 35; dclick X Y; type text; drag X Y X2 Y2;
   shot name"` (pixels; `shot` saves build/NAME.bmp).

1. The Mac-folder drive, second version: one record per file shared by its
   opens, so sharing modes (`IoCheckShareAccess`) and byte-range locks
   (`FsRtl` file locks) work.
2. More start-up time: with the system calls gone, the remaining costs are
   the one-by-one memory accesses and the traps (see above).
2. Compare the failing tests with LiberNT in QEMU to split ours from
   upstream's; `ProcessAddressSpaceIsolation`'s error code.
3. `ConsoleVirtualTerminal`'s paste: compare with LiberNT in QEMU.
4. Results without escape codes when the output is not a terminal.
5. A Mac folder as a drive (4.4); named environments (4.6) after it.
6. More start-up time if it matters: the remaining one-by-one accesses
   (session memory, image loading), the remaining traps, keeping mirrors
   across address-space switches.

Long test runs: one group at a time, each with a time limit; a test that
hangs holds its group until the limit.

### 24 Dec 2026: a window that behaves like a Mac's

Hayden asked for the conveniences linoxs has. Done; how in `architecture.md`, "The window and `lxagent`".

| What | Checked |
|---|---|
| Text both ways | [V] headless, and through the real window with a pasteboard of its own |
| Pictures both ways | [V] headless with Paint. Paint does not copy a picture right after pasting it, until it is selected again: Paint's own |
| Files pasted, dropped on the desktop or on Notepad, opened | [V] headless; dragging by hand from the Finder not tried |
| Size follows the window, full screen (5120x2880 on Hayden's screen) and back | [V] real window |
| Pointer drawn by the Mac | [V] its picture arrives; not judged by eye |
| Keyboard layout | [V] German, headless; the change with the Mac's own setting not tried |
| Web addresses to the Mac's browser | [V] that the address arrives at the host; opening the browser itself not tried |
| Close = shut down; Restart starts again; Ctrl+] writes to the disk first | [V] |
| `--window` ends with its program, with its exit code (it stayed for ever before) | [V] |
| The clock after sleep | [V] with a clock set two hours ahead; a real sleep not tried |
| Two Windows on one disk refused | [V] |

Checked as a whole: 96 starts of 96, Intel programs 0 failures, `kernel32_apitest` 320 of 330 clean on updated files,
four minutes of terminal and Firefox at once with no error, an old disk updated.

**The Mac stopped once** (23 Dec, 21:32), most likely through the first version of Restart: `upstream-bugs.md`, entry 2.

Left: the microphone (needs macOS's permission), ports open to the Mac (`-p`), files from Windows to the Mac's
clipboard.

**Where this goes (Hayden, 23 Dec 2026):** separate environments, each its own Windows with its own disk and process.
Each has one graphical session and may have several terminals. `lxagent`'s channel belongs to one running
Windows, and terminals join it (below). A Mac app to manage environments comes after that (profiles, below).

### 24 Dec 2026: several terminals in one Windows

Done [V]: `tools/liberoxs` in another terminal joins the Windows that is running; how in `architecture.md`, "Several terminals".
`tests/terms.py`, with and without a desktop, 0 failures: joining (0.04 s), typing, exit codes, letters beyond ASCII, a pipe
as input, a new size, ten at once, twenty in turn, Ctrl+], a killed terminal, a held-up terminal, the first one ending before the others.
Also: a terminal's new size now reaches Windows (it was read only at the start); a program gets the end of piped input
(as Ctrl+Z; `sort` waited for ever before); `--fresh` refuses while Windows runs (the check tried, the refusal itself not).
As a whole: 72 starts of 72, Intel 0 failures, `kernel32_apitest` 321 of 330 clean, two minutes of soak without an error.

### 24 Dec 2026: a quiet idle, and terminals as Windows' user

An idle Windows took about 17% of one Mac processor; now 2 to 3% (LiberNT patch 0051; `performance.md`, "An idle desktop").
Terminals without a desktop run as Windows' user [V]; how in `architecture.md`, "Who a terminal runs as". `tests/login.py` 0 failures: settings
and files kept, exit codes, core mode, an account with a password (made up, on a copy) with `--login` right, wrong and given up.
After both: `tests/terms.py` 0 failures with and without a desktop and on an updated older disk, 48 starts of 48, Intel 0 failures,
`kernel32_apitest` 321 of 330 clean as before, two minutes of soak without an error. Firefox (2 minutes, 0 wrong) ran after the idle work, before the terminal work.

### 24 Dec 2026: `--window` as the user, and files from Windows to the Mac

Done [V]: `--window` without a desktop runs as Windows' user, on the desktop that is seen (`tests/login.py`). Terminals had the same fault
from this morning, unseen there: their windows went to session 0. Files copied in Windows reach the Mac's clipboard (`tests/files.py`, 0 failures
on a `C:` and an older `X:` disk; Ctrl+C in Explorer; 600 MB through the real window to a clipboard for tests). Not tried: pasting in the Finder by hand.
A program that ran with `--window` before has its settings in SYSTEM's profile, and starts anew in the user's: Firefox shows its welcome page.
After it: `tests/terms.py` twice, Intel, two minutes of soak, two minutes of Firefox (0 wrong), 36 starts of 36.
`kernel32_apitest`: 320 of 330 clean. It was so before too: the 321 noted above missed `ProcessorFeatures`, whose text the terminal had split;
it wants three registers of the kernel's (`SCTLR_EL1`, `MAIR_EL1`, `ID_AA64DFR0_EL1`) that a kernel in a Mac process does not have.

### 24 Dec 2026: opening windows and writing files

Done [V] (LiberNT patch 0052, the overlay's `win32k/arm64/lxcopy.S`, and the host's `KiTrapReturn` and file cache copies; what and why in
`performance.md`, "Windows and file writes"): a window opened and closed 1.37 to 0.85 ms, 16 MB written and flushed 13.4 to 5.4 ms.
Against the same LiberNT with the same optimisation in QEMU: files are equal, a window still takes 3.5 times as long.
Tried and left out: a second flush with nothing new since the first (half of them are) can be skipped, which gained nothing.
After it: `login.py`, `files.py`, `terms.py` twice, timers twice and Intel 0 failures; `kernel32_apitest` 320 of 330 as before; three minutes of
soak and three of Firefox (0 wrong), 36 starts of 36, idle 2.7%.

### 24 Dec 2026: threads, memory and every system call

Done [V] (host only; what and why in `performance.md`, "Threads, memory and every system call"): with two processors a system call 1.9 to 1.1 µs,
a thread started and ended 335 to 101, 64 KB allocated and freed 12.0 to 7.1, a program 5.1 to 3.1 ms (QEMU 3.3), a window 0.88 to 0.67.
Windows is up in 0.95 s (1.1 before), core mode in 0.62. `tools/bench.sh` ran liberoxs with two processors against QEMU with one; now the same (`SMP=n`).
After it: `login.py`, `files.py`, `terms.py` twice, timers twice, Intel and two updates of older disks 0 failures; `kernel32_apitest` 320 of 330 as before;
four minutes of soak with one and with four processors, and of Firefox (0 wrong); 36 starts of 36; idle 3.0%.

**Decided (Hayden, 24 Dec 2026):** profiles, as minikube has, not many environments side by side as linoxs has. One default Windows is
normally used; `--env NAME` is another when one is wanted. Every one is the same LiberNT, and Windows programs are made to live together in one.
**Liberoxs Manager** is that app (first version 24 Dec 2026 [V]; `architecture.md`): people who use Windows expect to click, not to type (Hayden). It is meant as the normal way in:
start Windows or one of its programs, and make, copy, update and remove profiles, all without a terminal.

### 24 Dec 2026: a game, and what it needs

Hayden's test case: 0 A.D. (free; release 28, 64-bit Intel installer, 1.54 GB; Windows 10, OpenGL 2.1 with hardware, 2 GB of memory, 4 GB of disk).

**What programs get today** [V, a small test program for each of Arm, x64 and x86]: OpenGL 1.1, drawn by the processor (300 triangles in a 640x480 window:
86, 70 and 16 frames a second). `vulkan-1.dll` is there, with no driver behind it. So 0 A.D. cannot start its graphics: 6.4 is needed.

**The way**, after linoxs (`docs/gpu.md` there), whose GPU work is done:

1. *Windows' side:* Mesa's Venus as a Vulkan driver DLL. LiberNT's Mesa tree (`submodules/mesa`, 26.2.2) has its source and already builds other
   Vulkan drivers and Zink for Windows. Venus reaches the outside through one file (`vn_renderer.h`); ours would call a small driver of our own.
2. *Memory both sides have:* a piece of shared memory behind Windows' RAM that the VM maps once; the driver maps pieces of it into the program.
3. *The Mac's side:* a renderer process for each program (virglrenderer's Venus part, on KosmicKrisp, which is Vulkan on Metal), in a sandbox, apart from `kstart`,
   so that a crash in a graphics driver ends one program and not Windows.
4. *Windows on screen:* a finished picture goes to the window's picture slot, by a copy at first.
5. *Then OpenGL* by Zink on it (linoxs: 2.1 is what KosmicKrisp allows, 3.3 with a trick), and Direct3D later.

Done the same day, in this way [V]: `gpu.md`. 0 A.D. plays a match on the Mac's GPU.

### 24 Dec 2026: environments by name

Done [V], all in `tools/liberoxs`: `--env NAME`, `--from`, `--envs`, `--remove`; how in `getting-started.md`. Tried: a file written in one is
not in another and is in a copy; two desktops at once, a terminal joining each and reaching the right one; refusals for a bad name, a copy over
an existing one, and copying, removing, updating, compacting or erasing one that runs. The window's title has the name (built, not looked at).
Apart are the disk and Windows' memory. Shared by all: the Mac's clipboard while a window is open, folders given with `--share`, and the Mac's network.
All have the same computer name, `LBRNT`. Each running one takes up to 2 GB of the Mac's memory (`LIBEROXS_RAM`).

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
| 4.4 | Sharing a Mac folder as a drive | Claude | 4.1 | done, first version [V]: `tools/liberoxs --share DIR` shows DIR as `M:`; programs run from it; locks, sharing modes and NTFS extras to do |
| 4.6 | Named environments: each a named APFS clone of the base disk image (for example `~/.liberoxs/envs/<name>/disk.img`), with an optional setup folder or script run on first boot and a small config (start command, shared Mac folder, memory); commands like `liberoxs env new/reset/rm` and `liberoxs run --env <name>`. No layers: a rebuilt base image does not reach existing environments (a disk layered on a read-only base would, later, if needed) | Claude | 4.3, 4.4 | to do |
| 4.7 | Layered environments (later, if needed): like a container image, an environment is a stack of layers (files plus registry changes) over a read-only LiberNT base, so a rebuilt base reaches every environment and layers (a tool set, a configuration) can be shared between environments. Our own layers only: Windows container images are Microsoft's files, licensed for Windows hosts, and against LiberNT's clean-room practice | Claude | 4.6 | idea |
| 4.8 | Environment variables and the current folder from the Mac: `tools/liberoxs <command>` in a Mac folder runs in that folder (as a drive from 4.4) with the Mac's variables passed in | Claude | 4.4 | to do |
| 4.5 | Run LiberNT's user-mode tests (rostests apitests) in liberoxs; record what fails and why | Claude | 4.2 | all 4,105 run 24 Dec 2026 and compared with plain LiberNT (`tests.md`); ours left to fix |

## R6: windows on the Mac screen (before R5)

Order (owner, 22 Dec 2026): graphical programs come before x64 support, so
R6 is done before R5. Needs R4 only.

Exit test: Notepad and the file explorer open in a macOS window, take keyboard
and mouse input, and redraw correctly.

| # | Task | Who | Needs | Status |
|---|---|---|---|---|
| 6.1 | A display driver that draws to a shared buffer shown in a macOS window (Metal), like linoxs's Wayland proxy | Claude | R4 | started 22 Dec 2026: no new driver needed. The host puts a 1024x768 framebuffer in RAM and the kernel describes it as the firmware's (UEFI GOP); LiberNT's own Basic Display driver and win32k draw into it. `LIBEROXS_GUI=1 tools/liberoxs notepad.exe` draws Notepad, saved as a picture at the end of the run (`docs/first-screen.png`) [V]. The Mac window: `build/lxview` (host/lxview.m), a separate small Mac app the host starts; the host copies the screen into memory shared with it about 60 times a second; closing the window ends the run [V: Notepad shown]. `LIBEROXS_GUI=headless` for no window |
| 6.2 | Keyboard and mouse from macOS into the Windows input queue | Claude | 6.1 | first version 22 Dec 2026: lxview sends keys (as PC scan codes, US positions; Command and Control both Ctrl, Option Alt) and the mouse (absolute) over its socket; the kernel's input driver (overlay `lxinput.c`, patch 0018) announces a keyboard and a mouse the way win32k finds them (device interfaces) and polls the host every 8 ms (`brk #0x5eca`). Typing [V] (`LIBEROXS_TYPE=text` types into Windows, `docs/first-typing.png`); the mouse to be tried by hand |
| 6.2a | The whole desktop | Claude | 6.2 | first version 22 Dec 2026: `tools/liberoxs --desktop` starts explorer.exe in the Mac window: desktop icons, taskbar and clock; double-clicking This PC opens File Explorer, double-clicking the drive opens it, and a window dragged by its title bar redraws the desktop behind it (`docs/first-desktop.png`) [V, headless, by `LIBEROXS_SCRIPT`]. `--window PROGRAM` for one program in the window. Differs from LiberNT in QEMU: no wallpaper, File Explorer light with a dark column header and status bar (QEMU: all dark), a list instead of tiles; very likely because liberoxs runs explorer as SYSTEM without a user profile or logon, not drawing faults [I: not yet proved] |
| 6.3 | One window first; each Windows top-level window as its own macOS window later | Claude, owner decides | 6.2 | trial works [V] 24 Dec 2026: `tools/liberoxs --app notepad` (`architecture.md`, "A Mac window for each of Windows'"). Each program is a Mac app with its own name and icon [V]: Notepad, Paint, Task Manager, Firefox (video plays, 0 errors; its app takes 33% of a processor, one large window 55%). Each window has a picture of its own, whole when covered, also see-through and shaped ones [V]. The keyboard follows between programs, both ways [V]; real clicks and Cmd-Tab are for the owner to try. To do: Mac title bars or not (owner). All of the Mac's screens [V, two of 5K]. A program's icon can stay in the Dock and starts it, and Windows if need be: 1 to 2 s [V] |
| 6.4 | GPU acceleration: Vulkan first, by Venus and a renderer on the Mac, as linoxs; then OpenGL and Direct3D on it | Claude | 6.3 | Vulkan 1.3, OpenGL 2.1 and Direct3D 9 done [V], 0 A.D. plays (`gpu.md`); Direct3D 10 and later open |

## R5: x64 programs (after R6)

Exit test: an x64 console program (for example a common command-line tool)
runs through FEX in the VM.

| # | Task | Who | Needs | Status |
|---|---|---|---|---|
| 5.1 | FEX and ARM64EC as LiberNT builds them, inside the VM | Claude | R4 | done [V] 23 Dec 2026: x64 and x86, console and windows |
| 5.2 | x64 programs with a fixed address inside macOS's ranges | Claude | 5.1 | done [V] for the usual one: the host keeps 0x140000000-0x150000000 for programs |
| 5.3 | A set of x64 console programs as tests | Claude, owner picks | 5.1 | done [V] 23 Dec 2026: Python 3.15, Java 21 and the Go compiler run; own checks in `tools/test-intel.sh` |
| 5.4 | Faster start of Intel programs and threads | Claude | 5.1 | starts done 23 Dec 2026 (patches 0036, 0037): x64 0.4 s to 0.05 s, x86 0.24 s to 0.11–0.14 s. Left: threads (3 ms), and the emulator's allocator giving memory back too eagerly (in FEX, a submodule our patches do not cover) |

## R7: the rest of the desktop

| # | Task | Who | Needs | Status |
|---|---|---|---|---|
| 7.1 | Network through the host (as linoxs) | Claude | R4 | done [V]: lxnet + libslirp; faster downloads (one-by-one accesses) and port forwarding to do |
| 7.2 | Sound to Core Audio (as linoxs) | Claude | R6 | done [V] 23 Dec 2026: `lxaudio` + `ksound.c` + `lxsound`; the microphone to do |
| 7.3 | Clipboard with macOS | Claude | R6 | done [V] 24 Dec 2026: text and pictures both ways, files both ways |
| 7.4 | Dock and menu bar for Windows programs | Claude | R6 | the desktop's window has them (24 Dec 2026); each program its own: with 6.3 |
| 7.5 | Performance suite: system calls, process switch, file I/O, start-up time; against LiberNT in QEMU | Claude | R4 | done [V] 23 Dec 2026: `tools/bench.sh`, `performance.md` |
| 7.6 | More than one CPU (one macOS process per Windows process, or serialised mirror) | Claude, owner decides | 7.5 | under way (23 Dec 2026, see above): taking turns in the kernel gains too little; design C works: 2 and 4 processors (`LIBEROXS_CPUS`), 2 are the default |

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
