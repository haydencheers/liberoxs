# How liberoxs works

**liberoxs is an NT kernel running in macOS user space.** LiberNT's kernel is
part of an ordinary, unprivileged Mac process, and Windows programs run in a
Hypervisor.framework VM with no kernel of its own. It is the same shape as
linoxs, which does this for Linux. This document describes how each part works;
[design.md](design.md) says what was decided and why, and [using.md](using.md)
how to use it.

```
            macOS user space                          Hypervisor.framework VM
 ┌──────────────────────────────────────┐          ┌──────────────────────────────┐
 │ kstart (one process)                 │          │ Windows programs, their DLLs │
 │   NT kernel, HAL, drivers  ◄─────────┼──traps───┤ and FEX for Intel ones       │
 │   host/*.c: memory, timer, devices   ├──resume─►│ no kernel inside             │
 └───────┬──────────────┬───────────────┘          └──────────────────────────────┘
      lxview         lxsound, lxrender
   (the window)     (sound, the GPU)

kstart is in macOS' sandbox. A helper outside it, lxhelper, starts the three below it.
```

## The processes

| Program | What it is |
|---|---|
| `build/kstart` (`host/*.c`) | The kernel's machine: it loads the kernel and boot drivers, gives them memory, a timer, interrupts and devices, and runs Windows programs in the VM. One process holds all of Windows. |
| `lxhelper` (`host/ksandbox.c`) | `kstart` a second time, small and outside the sandbox: starts the window, the sound and the renderers when `kstart` asks. |
| `build/liberoxs.app` (`host/lxview.m`, called `lxview` below) | A small Mac app: the window that shows Windows' screen and sends it the keyboard and mouse, with the Mac's side of the clipboard, dropped files and the pointer. |
| `build/lxsound` (`host/lxsound.c`) | Plays Windows' sound and records the microphone. |
| `build/lxrender` | Draws on the GPU for one program ([gpu.md](gpu.md)). |
| `build/Liberoxs Manager.app` (`app/`) | Environments and programs to click on; runs `tools/liberoxs`. |
| `tools/liberoxs` | The command you run. It prepares the disk and starts `kstart`. |

## The kernel in a Mac process

LiberNT's kernel (`ntoskrnl.exe`), the HAL and the boot drivers are ordinary
Arm64 PE images. `kstart` loads them into its own memory, at the kernel
addresses LiberNT expects, binds their imports, and jumps to the kernel's entry
point on a Mac thread, with a boot block in place of the boot loader's
(`overlay/libernt/ntos/ke/arm64/liberoxs.c`).

The kernel then runs as normal code in the Mac process, at the CPU's user
level (EL0). Three things a kernel normally has to be privileged for are
provided by the host instead:

- **Privileged instructions** (system registers, the timer, TLB and cache
  maintenance, `eret`, `wfi`) trap with SIGILL. `host/ksys.c` emulates them
  against a set of virtual system registers. TLB invalidations tell the host
  which mirrors (below) to drop.
- **The interrupt mask.** Masking and unmasking interrupts happens thousands of
  times a second, and each trap costs a signal delivery. So under `LIBEROXS`
  the whole kernel keeps the mask in a word of memory (`lxdaif.h`, patch 0020).
  It traps only when it unmasks with an interrupt waiting.
- **Interrupts.** A timer thread (`host/kirq.c`) watches the kernel's timer
  deadline and signals the kernel's thread. The signal handler enters the
  kernel's IRQ vector the way the CPU would (saving the return address and
  state, masking interrupts), but only when the kernel's own code was running
  with interrupts unmasked. Otherwise the interrupt waits.

There is no GIC. The interrupt controller is a set of pending, enabled and
held bits in kernel memory (`liberoxs.c`), which the host raises and the HAL
reads through its interface for controllers without hardware
(`HAL_ARM64_INTERRUPT_CONTROLLER`).

## The sandbox

The VM holds Windows' programs, but the kernel is a Mac process with the rights of the Mac's user. A program that
finds a hole in LiberNT would have those too. So `kstart` gives up what it does not need (`host/ksandbox.c`, macOS'
`sandbox_init`), before it reads anything from Windows' disk. What is left:

- the disk, open already; next to it the list of programs, and the log;
- the shared folder; what the user drops, pastes or opens;
- the network, unless it is off, but no service of this Mac except its name server; TCP calls from outside only with
  a published port;
- reading macOS' own libraries and LiberNT's build; pictures of the screen (`.bmp`) into `build/`.

It cannot start programs, open or list other files, make links, signal or look into other processes, reach the Mac's
clipboard, or type into the terminal it was started from. It can still learn whether a file it knows the path of is
there and how large it is, because resolving a path needs that.

Three things follow from how macOS does it:

- **The helper.** A sandbox holds for all that is started from inside it. The window and the sound need more, and a
  renderer has a stricter sandbox of its own, which it cannot enter from within another. So `lxhelper` starts them.
  It is asked with a number for which one, sizes, and open descriptors, never with a path or a command.
- **Files the user gives.** The right to one comes from a program outside: `lxview`, or the second terminal that
  brings a folder, makes a token (`sandbox_extension_issue_file`) for just what is given, and `kstart` takes it up
  (`host/kgrant.h`).
- **Files others trust.** What `kstart` may write next to the disk must be a real file. A symbolic link there would
  have the next start, outside a sandbox, write where the link leads.

**Rules.** `--set network=off`, `files=read` and `clipboard=off` are in `DISK.settings`, which `kstart` cannot write.
`tools/liberoxs` turns them into `LIBEROXS_NET=none`, `LIBEROXS_FILES=read` and `LIBEROXS_CLIPBOARD=0`, whatever the
caller had set. Each is kept twice or outside `kstart`:

- network: no libslirp, and the sandbox allows no connection; `lxview` opens no web links;
- files: `kshare.c` answers "access denied" (all but `\Dropped\Copied`, a temporary folder of its own), and the sandbox
  gives these files to read only. The share driver asks before it promises a deletion, which happens only at the last close;
- clipboard: `lxview` does not look at the Mac's, and `lxagent` is told there is none.

`--update`, `--compact`, `--convert` and a larger disk start Windows without a network, whatever the rules.

`tests/sandbox.py` has `kstart` try 28 things from inside, with rules and without, and the same without the sandbox, so
that a refusal proves something. `tests/rules.py` does the same with a program in Windows. `LIBEROXS_SANDBOX=0` turns it off, to find out whether it is to blame for something.

This is one more wall, not a promise. Nobody has reviewed liberoxs' security. The window, the sound and the renderers
take data from `kstart`, and a hole in them, in macOS or in what the user shares is still a way out. Within one
Windows nothing is added: a program that breaks into the kernel has that whole disk.

## Memory

Windows' "physical" memory is one block of the process's memory (2 GB unless
set otherwise; macOS fills it in only where it is touched).

The kernel uses its own page tables, but the Mac's CPU uses macOS's page
tables for the process. So the host **mirrors** kernel addresses: where the
kernel maps a page, the host maps the same RAM at the same address in the Mac
process (`mach_vm_remap`, `host/kmem.c`). The Mac's pages are 16 KiB and
Windows' are 4 KiB, so a mirror covers a group of four Windows pages, and only
when all four are present, in order, in four RAM pages next to each other.
Under `LIBEROXS` the memory manager hands out and fills memory in whole groups
for this (patch 0019, `umframes.c`). When memory is full, mostly of cached files, it
takes back whole groups of cached pages, found through the lists of free and
cached pages. Kernel stacks matter most: they live long and are used all the
time, so they get their pages four at a time.

The table of mirrors holds 1 GiB. When it is full the oldest of the largest
part of it go, but never the copies of code.

An access to a kernel address with no mirror faults. The host then works out
the address through the kernel's page tables, performs that one access itself,
and carries on (`host/kemul.c`). This is correct but slow, so the aim is for
nearly everything to be mirrored. A run prints how many accesses were done this
way, and where.

A group gets one protection from macOS, though its four pages may differ:

- **A page still clean** (writable, but its first write is to be noticed) makes
  its group read-only. The first write to the group marks all of its clean
  pages written, so the group can be writable. At worst Windows writes back a
  page that had not changed.
- **A page of kernel constants** beside data (an image's last read-only page):
  the group is mirrored writable once the data is written. A stray write by
  the kernel to those constants would then not be caught.

The memory of programs is never mirrored (with one processor `LIBEROXS_USERMIRROR=1` still does
it, to compare: each switch between programs then throws those mirrors away). One address means another page for each
program, and a Mac process has one meaning for an address, so two processors
could not run the kernel for two programs at once. Instead an instruction that
keeps needing the host is replaced by a branch to a small stub, which looks the page up
in a table and does the access at the page's place in RAM (`host/kfast.c`). The table is
kept as a CPU's TLB is: filled by the host, emptied by the kernel's own TLBI
instructions. Only private copies of code are changed, and in this mode the boot
images run from private copies too, so no page of Windows' RAM is ever code in the
Mac process.

The stubs must be within 128 MB of the code that branches to them. The kernel keeps a few
ranges of 4 MB near its drivers out of use for them (`MiUmHostRoom`). Just taking
addresses that are free is not enough: macOS lets any page of code be read, so if the kernel
used the place later, it would read stubs for data and nothing would notice.

Copies are a special case. The kernel's `memcpy`, `memmove` and `memset`
(`lxcopy.S`) always hold in their registers what is left to do, so when one
faults the host finishes it in one go (`km_copy`, `km_fill`), not a word at a
time.

When the kernel switches address space (a new page-table root), the host keeps
the mirrors under the top-level entries the two roots share (kernel memory),
and those the new root has no entry for. It drops only those that differ. A
flush of the whole TLB makes the host compare each mirror with the page tables
and drop only the ones that are no longer right.

**Privileged instructions are rewritten at load** (`host/kpatch.c`). Each would
trap, at a few microseconds. Reads and writes of most system registers become
loads and stores in memory the host shares; invalidating a page first looks in
a table of what is mirrored or looked up, and only if that page might be there
calls the host. For this, and for a new page-table root, the host's C code is called where it is, on
its own stack, without a signal (`ktrap_asm.S`; `LIBEROXS_NODIRECT=1` for the trap).
What else needs the host still traps. `LIBEROXS_NOPATCH=1` turns this off.

**Code is never run from a mirror.** macOS keeps one type per physical page,
and a page used as code in the Mac process must not also be RAM the VM uses
(one such mapping stopped the Mac: see [upstream-bugs.md](upstream-bugs.md)).
So mirrors are never executable. Kernel code outside the boot images runs from
private copies.

## Windows programs

User mode runs in a Hypervisor.framework VM on the kernel's own thread
(`host/kuser.c`). The VM has no kernel: its memory is Windows' RAM, its page
tables are the process's own, and it enters at the program's code at EL0.

When the program makes a system call, faults, or an interrupt is due, the VM
exits. A few instructions of the host's in the VM (`kuser_shim`), at EL1, store the thread's registers in a page
the two share, and load them on the way in: asking macOS for each of some 70 registers, and giving
each back, took longer than entering and leaving the VM. The host hands the event to the kernel as the trap it would have been on
real hardware, and the kernel handles it on its own stack. When the kernel
returns to user mode, the host enters the VM again with the thread's
registers.

Intel programs (x64 and x86) run through FEX, a translator that LiberNT
includes; it works inside the VM like any other Windows code. Most x64 programs
are linked for the address `0x140000000`, in a range macOS uses for itself, and
some cannot be moved. FEX has a fault, a race over the memory for translated
code, that liberoxs works round by building a changed copy of one of its files
(`overlay/libernt/submodules/liberoxs-fex.cmake`). The host claims `0x140000000`-`0x150000000` as
the first thing it does, and starts itself again if macOS already has something
there. The rest of 4 to 512 GiB stays closed to programs.

## Threads

Each Windows processor is one Mac thread with a virtual CPU of its own, two
by default (`--set cpus=N`, 1 to 8): LiberNT's scheduler switches Windows'
threads on them, and each enters the VM for user-mode threads. Other Mac threads are
helpers that never run Windows code:

- the timer, which wakes the kernel's thread at deadlines;
- with a window, the screen copier, which copies the frame buffer to `lxview`
  about 60 times a second, and the watcher, which takes the keyboard and
  mouse events `lxview` sends;
- the network's, which waits on libslirp's Mac sockets;
- in tests, the typist and the scripter (`LIBEROXS_TYPE`, `LIBEROXS_SCRIPT`).

A thread reads the terminal's keys and looks at its size, once `lxcon` has asked for the first; each terminal that joins has one too (`host/kterm.c`).

When Windows has nothing to do, its idle loop runs `wfi`. The host waits about
2 ms (work usually comes back quickly while something is being drawn), then
sleeps until the next timer deadline or a device interrupt.

## Several processors

Windows has two processors; `LIBEROXS_CPUS` gives it 1 to 8. Each is a Mac thread with
a virtual CPU of its own in the one VM, and the kernel runs on all of them at once.

- **What each has of its own** (`host/kcpu.h`): system registers, interrupt mask, look-up table,
  the kernel's processor block. The kernel's code finds it through the thread: `TPIDRRO_EL0`
  points to the thread's pthread values, and two of those are liberoxs's (`lxdaif.h`). An interrupt in the middle
  of such a look-up goes back to its start (`kirq.c`, `restart`).
- **Programs' memory** is never mapped in the Mac process, and kernel memory only where it
  is the same for all processors (`differs` in `kmem.c`): each processor looks up the rest by its own tables.
- **A page that goes away.** The kernel's TLBI empties the look-up tables of all processors, and
  waits until none is between look-up and access (`kcpu_settle`). It stops the others' threads to
  look where they are, and never changes them. Programs' TLBs are emptied once for all
  TLBIs before a DSB, by a broadcast from the VM (`kuser_flush`).
- **Nothing temporary at a kernel address.** Another processor may use it at that moment, so
  mirrors and copies of code are made elsewhere and put in place in one step (`kfast_place`).
- **One lock** for mirrors, look-up tables and stubs, and one for devices.
- **"Which thread am I?"** takes two steps, the processor and then its thread, and a thread can move to
  another processor in between. It is done in one short piece of code that the host starts again if it
  was interrupted inside it (`LX_THREAD` in `lxdaif.h`, `restart()` in `host/kirq.c`). It must not use x18: macOS
  clears that register whenever it interrupts a thread.
- **Changing address space** happens at every hand-over between threads on different
  processors, since an idle processor uses the System process's. The kernel's writes to TTBR0 and TTBR1
  therefore call the host's code directly (`kx_msr_ttbr0` in `ktrap_asm.S`), on the host's stack,
  instead of by a trap: a trap is a macOS signal, over 1 us, and the kernel holds a lock meanwhile.
- **The session's memory** (win32k's) is another for each login session, at the same address, so it
  is looked up, not mapped. It is what drawing text costs more by (33 us a line, 10 with one processor).

## Devices

**The registry's SYSTEM hive** must be in memory before the kernel starts, as a
boot loader would put it. The host reads it from Windows' own disk, with a
small read-only NTFS reader (`host/kntfs.c`), and applies the hive's log, so
changes Windows made last time are there. It also sets how Windows starts:
`--desktop` lets winlogon log Administrator on (the first time, Windows sets
itself up first); the terminal and `--window` start one program instead.
Both run it as Windows' user where they can ("Who a terminal runs as").

Each device is a small driver in `overlay/libernt/` that talks to the host
through a `brk` instruction (a call the host answers itself).

| Device | Windows side | Mac side |
|---|---|---|
| Disk | `lxdisk.sys`: a StorPort miniport, with the SCSI half of LiberNT's `vioblk` driver | `host/kdisk.c`: reads and writes between the disk file and Windows' RAM, with no copy in between; a flush is a write barrier (`F_BARRIERFSYNC`), a trim makes a hole in the file |
| Disk, made before 24 Dec 2026 | LiberNT's RAM-disk driver; the volume is part of RAM, drive `X:` | The image file mapped into that RAM. The host sees from the registry on the disk which kind it is. `tools/liberoxs --convert` turns one into a hard disk that keeps the letter `X:` |
| Console | `lxcon.exe`, one for each Mac terminal: a pseudo-console for the program | `host/kcon.c`: the terminal, raw; `host/kterm.c`: the others |
| Screen | LiberNT's basic display driver, on a frame buffer the host describes as the firmware's | `host/kscreen.c` and `lxview`. The host asks `lxview` for the Mac's size and pixels, and sets Windows' scale in the registry before the start. Only rows that changed are copied, and the window redraws only then |
| Keyboard and mouse | `lxinput.c`: a keyboard and a mouse as win32k finds them; the host raises interrupt 48 while events wait | `lxview` sends events to `kstart` |
| Mac folder (`--share`) | `lxshare.c`: a file system driver for drive `M:` | `host/kshare.c`: the Mac folder, read and written in place |
| Sound | `lxaudio.sys`: the Windows half of LiberNT's `k1xaudio` driver with a liberoxs backend. The kernel adds the device at start (`liberoxs.c`), Plug and Play installs it | `host/ksound.c`: a clock that reads the buffer every 10 ms and raises interrupt 50; `lxsound`, a program of its own, plays it |
| Random numbers | LiberNT's `ksecdd.sys` | (seeded from the kernel's own entropy sources) |
| Network | `lxnet.sys`: LiberNT's simple Ethernet adapter (`basicnet`) with a liberoxs backend, set up in the registry as an installed adapter with TCP/IP bound to it; the host raises interrupt 49 when frames arrive for a quiet adapter | `host/knet.c`: libslirp as the router |

The network is the usual one for a virtual machine: Windows is 10.0.2.15 on
its own small network, the router is 10.0.2.2 and DNS is 10.0.2.3. libslirp
makes Windows' connections with the Mac's own sockets, so they go wherever
the Mac's would (VPN included), and answers DNS with the Mac's resolver. Nothing
connects in to Windows but to the ports published with `--publish` or
`--set publish=` (`LIBEROXS_PUBLISH`; TCP, and UDP from addresses other than
127.x, on the Mac's `127.0.0.1` unless another is given), and Windows can't reach services on the Mac's
loopback address. The address is fixed in the registry, since the image has
no DHCP service.

Windows' mixer expects a sound chip to read its buffer at a steady pace. The
chip here is a thread in `kstart` with macOS's real-time priority. It takes
10 ms at a time into a ring shared with `lxsound`, which hands it to the Mac's
current output (Audio Queue Services). The two clocks are never quite equal,
so the thread runs up to 0.5% faster or slower to keep about 25 ms ready.
`lxsound` is separate so that macOS's sound framework stays out of the process
that is Windows' kernel; it starts with the first sound and ends with liberoxs.

Recording is the same the other way round, with a second ring and a second
clock thread. `lxsound` opens the Mac's input only while Windows records, so
macOS's microphone light means what it says. macOS asks the user before the
first recording, in the name of the app liberoxs was started from (Terminal,
liberoxs, the Manager or a program's own app); if refused, Windows records
silence. A run that is not heard (`LIBEROXS_SOUND` set, or no window) has no
Mac microphone.

### Several terminals

One `kstart` has the disk, and is Windows. Another for the same disk finds it locked and joins instead (`host/kterm.c`): over a
socket in the user's private temporary folder it passes on its keys and size, and writes what comes back. In Windows each
terminal has an `lxcon` with a number. `lxagent` starts it, so it runs as the desktop's user; without a desktop
the first terminal's `lxcon` does, and each logs on for itself (below). Each sleeps on its own kernel event (`\LiberoxsConsole<n>`) until there are
keys or a new size. A terminal that is held up never blocks a processor of Windows: the host takes only what fits, and `lxcon` asks again.
When the first terminal's program ends while others are there, Windows goes on until the last has left.
Up to 15 can join. Test: `tests/terms.py DISK [desktop]`.

### Who a terminal runs as

Without a desktop `lxcon` itself is SYSTEM. If Windows is set to log its user on without asking (`AutoAdminLogon`, which
its setup sets for an account without a password), `lxcon` logs that user on, loads their profile and starts the program as them, in
their folder. Otherwise the program is SYSTEM's, and an interactive terminal says so. `--login` asks for the
password in the terminal, does not show it, and starts nothing if Windows refuses it; no password is tried unasked. `--system` keeps
SYSTEM. In a new Windows whose desktop was never opened there is no user yet: SYSTEM. `--core` has no logon service: always SYSTEM
(asking it to log on ended Windows, so the host answers "SYSTEM" there).

`--window` does the same (`lxcon/lxlogon.h` is shared), without `--login`: the SYSTEM `lxagent` starts another as the user, which runs the
program and does all the rest, and waits for it. A new logon belongs to session 0, whose desktop nobody sees, so the token
is moved to the session of the screen first. Test: `tests/login.py DISK`.

### The window and `lxagent`

`lxagent.exe` (`overlay/libernt/base/system/lxagent`) runs in the user's session. It is what turns the
Mac's wishes into ordinary Windows calls. A kernel event, `\LiberoxsHost`, wakes it, so it uses no
processor time while nothing happens. Messages go through host calls (`host/kagent.c`) to `kstart`, and
from there over the socket to `lxview`. `host/kagent.h` lists them.

- **Size.** The frame buffer is reserved for the Mac's largest screen; macOS gives memory only to what is
  used. The display driver's first two modes hold whatever size the window has: the one not in use takes
  the next. `lxview` reports the window's size 0.2 s after it last changed, `lxagent` asks Windows
  for it, and the driver tells the host once it is set. Windows does not store the size: it starts with the window's.
- **Pointer.** The driver says that the hardware draws the pointer and passes its picture to the
  host; `lxview` makes it the Mac's own pointer over the window.
- **Clipboard.** Text, pictures and files both ways. `lxview` looks at the Mac's clipboard only while its window is in front.
- **Files copied in Windows** are on a disk the Mac cannot read, so `lxagent` copies them to a temporary folder of the Mac
  (`M:\Dropped\Copied\<n>\`), and the Mac's clipboard gets those. Up to 64 MB and 1000 files at once; more only when the user
  leaves the window for another app, with Windows' own progress window; until that is done the Mac's clipboard is empty. Files
  on `M:` are given as they are. The last four copies are kept while Windows runs, the last one after it, until a start more than a day later.
  Not files inside a ZIP folder (they have no path). Test: `tests/files.py DISK`.
- **Files** dropped or pasted appear at `M:\Dropped\<folder>\`, where they are on the Mac, not copies (`host/kshare.c`).
  Windows then reaches the folder of the file; when that is the home folder, Desktop, Documents, Downloads or a folder of the system, only the file itself.
- **Clock.** Windows counts time with a counter that stops while the Mac sleeps. The host compares
  its clocks each second and has the input driver set Windows' when they drift apart.
- **Ends.** Closing the window asks Windows to shut down. A restart ends the process, and `tools/liberoxs`
  starts another: a process with a virtual machine never replaces itself (`upstream-bugs.md`, entry 2).
- **One Windows for a disk.** `kstart` locks the disk image; a second one is refused.

### A Mac window for each of Windows'

`tools/liberoxs --app PROGRAM` (`LIBEROXS_WINDOWS=1`). Windows' screen is as large as the Mac's room beside the menu bar and the
Dock, and is not shown. `lxagent` listens to Windows' own announcements (`SetWinEventHook`) and after each change
sends the list of visible windows, the top one first: place, title, in front, minimised, a menu or tip (`struct agent_window`). `lxview`
keeps a borderless Mac window for each, at the same place, that shows that window's own pixels (below). Windows still draws
the frames, moves and sizes the windows; a Mac window that gets the keyboard by other ways than a click (the Dock, the Window menu) tells
Windows to bring it to the front. Test: `tests/windows.c`, with `LIBEROXS_VIEW_SCRIPT="SECONDS windows FOLDER"`.

**Full screen** (Ctrl+Cmd+F, or Window > Full Screen): macOS cannot make these borderless windows full, so `lxview`
enlarges the window's picture to the screen, in its shape, on black, and places the program's menus and other windows
to match. Windows knows nothing of it: the program draws as many pixels as before. Test: `full` in
`LIBEROXS_VIEW_SCRIPT`.

Each program is an app of its own on the Mac. `lxagent` tells the program of each window, by its file: the name in the file's description
and its icon (`struct agent_program`). The `lxview` that kstart starts (`Hub` in `host/lxview.m`) then has no window and is not in the Dock. It makes an app
for each program, a copy of itself with that name and that icon on liberoxs' green-blue ground (`~/.liberoxs/programs`), and
starts it with a socket of its own. It gives each app its windows, and passes on what the apps send. The clipboard, web addresses and
the keyboard's layout stay with the hub. Quit closes the program's windows as their X does, so the program can ask about what is not
saved. An app that is forced to quit has its windows closed in Windows. When Windows turns to another program, the app in front gives
way to that program's, but never when the user is at another app of the Mac's.

The order of windows: when the user turns to a window on the Mac, the hub reads the Mac's order of all these windows and Windows takes it.


Each window's own pixels. LiberNT's `win32k` can keep every window's pixels apart, for a compositor (`dwm`) to put together. `dwm`
needs Direct3D and does not run here. `lxagent` attaches in its place (`Pictures`, only with `--app`) and puts nothing together: for each
window that changed it opens the window's memory, and the host copies the changed rectangle (`brk #0x5ec8`, 21; `kscreen_pixels`) to that window's
place in the memory shared with `lxview` (`struct agent_picture`). So a window is whole in Mission Control and in the Dock, whatever
covers it, and windows that are see-through, have a colour key, an alpha for each pixel or a shape are so on the Mac (`tests/shapes.c`).
Windows then draws nothing on its screen, so the host does not look through the screen for changes any more: with an idle Notepad, `kstart` took 1.6 %
of a processor instead of 18.5 % [V]. Patch 0053: `lxagent` may attach; it draws no frames, so Windows does
(`gbCompositionPlain`), and programs hear that there is no composition. A Windows disk from before this, or a window beyond the 64th: `lxview` cuts
the window out of the screen as before (the 65th and later stay black when others have their own). Not done: blur behind windows, and pictures that programs give straight to a compositor (Direct3D, DirectComposition; there is no
Direct3D 10 or 11 on the GPU here). An idle nearly full-screen window costs its Mac app 6 %: macOS converts the colours of all of it at each blink of the
text cursor.

From the Dock. A program's app stays in `~/.liberoxs/programs` and knows its program's file, its Windows' disk and `tools/liberoxs`
(`Info.plist`, `Liberoxs...`; only when `tools/liberoxs` started that Windows). Clicked, macOS starts it without arguments (`Starter` in
`host/lxview.m`). It runs `tools/liberoxs --app` for its program, which starts Windows or has the running one start the program
(`AGENT_RUN`), and waits at a socket. When the program's first window comes, the hub finds it there and hands it the shared memory and
its socket, so the process that was clicked is the program's app, with one icon. A click while Windows is ending waits for the end and starts
it again (`kagent_end`: Windows ends or takes one more program, never both). One folder for each program and Windows, so the Dock's icon goes
on working when the program or liberoxs is updated (`tools/viewer.sh` puts the new `lxview` in them).

Several screens. The hub tells the room of each of the Mac's screens (`struct agent_screens`), the first the one in use when Windows starts, and again
after each change. `lxagent` gives them to `win32k` (`LX_ROUTINE_SCREENS`), which makes a monitor for each, all of the one display device:
nothing is drawn on it, so it need not be as large (patch 0054). Then `lxagent` says so, and only then places of the mouse are over all of them, so a
Windows disk from before this goes on with one. Windows go with their screen when it moves, and to the main one when it is gone.
Windows' pixels are as many to a point on every screen. A program that fills a screen stays beside the menu bar and the Dock.
Tests: `screens` in `LIBEROXS_SCRIPT`, `click` in `LIBEROXS_VIEW_SCRIPT`.

### Liberoxs Manager

`app/Manager.swift` (SwiftUI, built by `tools/manager.sh`) shows the environments and the programs of each, and does everything by running `tools/liberoxs`,
in a session of its own: Windows goes on when the app is quit. It knows of an environment from

- `tools/liberoxs --envs --plain`: name, state, how it was started, size, last use, whether it is from the latest build. `DISK.mode`, written by
  `kstart`, holds its process and `desktop`, `apps`, `window` or `terminal`;
- `DISK.programs`: the Start menu. An idle thread of `lxagent` reads the shortcuts 3 s after the start and whenever one is added or
  removed, and sends each with its icon (`AGENT_MENU`); `kscreen.c` keeps them in this file, so they are there with Windows off.

`--stop` sends `kstart` SIGUSR1: Windows shuts down as from its Start menu, and programs ask about unsaved work; `--stop --now` sends
SIGTERM, which only writes the disk.

It is made to look like Linoxs Manager (linoxs, `app/Linoxs.swift`): the same list, page, sheets and menu bar item. A sheet shows the
command that it runs. The menu bar's icon is filled while an environment runs, and the app stays there with its window closed. Tests: `LIBEROXS_MANAGER_SCRIPT` (the head of the file); it does nothing unless `LIBEROXS_HOME` names a folder of the test's own.

Whether a program started, `lxagent` tells for each (`AGENT_STARTED`); then the command that asked for it says why not and ends with an error. A name
that is no file is looked up as the Start menu's Run does (App Paths, documents, folders).

**What a Windows gets.** `--set cpus=, memory=, disk=` (Settings in the app) keeps processors and memory in `DISK.settings`, with the rules ("The sandbox", above); `LIBEROXS_CPUS` and
`LIBEROXS_RAM` win over it for one start. A larger disk is made on an APFS clone (`tools/grow`): the file gets longer, a program in Windows grows the
partition and NTFS over it, a second start checks the size from the disk, and only then does the clone take the disk's name.

### The pointer

The Mac draws it. Windows' display driver hands over its picture (`cdd`, `dxgkrnl`, `softgpu`; patch 0055), up to 128 x 128: the text cursor is
66 x 66 at 200%. What it cannot hand over GDI draws on the screen itself, which nobody sees with `--app`. The Mac cannot invert what is under
a pointer: such pixels are black with a white edge. Test: `tests/cursors.c`, `LIBEROXS_POINTER=file`.

## The fork

liberoxs pins one LiberNT commit (`UPSTREAM`). Changes to LiberNT's own files
are a patch series (`patches/libernt/`), each small and under `#ifdef
LIBEROXS` where possible. New files are in `overlay/libernt/`, copied in.
`tools/upstream.sh` applies them, saves them back as patches, and moves the
pin. The aim is to stay as close to upstream as possible, so that moving to a
newer LiberNT is a matter of re-applying a short series.
