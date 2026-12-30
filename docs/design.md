# Design

**liberoxs is an NT kernel running in macOS user space.** The kernel is LiberNT's (a fork of ReactOS), built for
Arm64 and loaded into an ordinary, unprivileged Mac process, where it runs as that process's own code. There is no
firmware, no boot loader, no virtual machine around the kernel, no kernel extension and no administrator rights.
Windows *programs* run in a Hypervisor.framework VM that has no operating system inside: it exists so that their
system calls and page faults come back to the kernel.

```
 macOS
 ├── liberoxs  (one unprivileged process, build/kstart)
 │     ├── the NT kernel, HAL, drivers          Mac threads, running natively at user level
 │     └── one Hypervisor.framework VM
 │           └── Windows programs (ntdll, win32k calls, FEX for Intel)   no kernel in here
 ├── lxview    the window on the screen
 ├── lxsound   sound and the microphone
 └── lxrender  drawing on the GPU, one for each program that uses it
```

This page says what was decided and why. [architecture.md](architecture.md) says how each part works, and
[using.md](using.md) how to use it.

## What it is for

It is an experiment: can the NT kernel live as a user-space process, as User-mode Linux and
[linoxs](https://github.com/haydencheers/linoxs) show the Linux kernel can? The wish behind it is Windows programs
that start in seconds and sit close to the Mac.

The rule when the two pull apart: **keep Windows' behaviour inside the system, and integrate at the edges**
(terminal, files, clipboard, windows). Where sharing something with the Mac would make Windows behave unlike
Windows, it is not shared.

liberoxs is not a product and not a replacement for Parallels, UTM or CrossOver.

## How it compares

Against the same LiberNT in a virtual machine (QEMU) on the same Mac ([performance.md](performance.md), 24 December
2026): computing, memory, drawing, disk and starting programs are about equal; work made of many small calls into
the kernel is slower (a system call about 15 times, a registry read 3, a thread 5), because each leaves and enters
the program's VM. That is the standing cost of decision 2. Nothing has been compared with Microsoft's Windows.

## The decisions

### 1. The kernel is a Mac process, not the guest of a virtual machine

**Why.** It is the point of the project. It also means Windows starts in seconds, its memory is ordinary process
memory that macOS provides as it is used, and its devices can be plain functions on the Mac's side.

**Instead of.** A virtual machine (QEMU, as LiberNT is normally run): works, and is what LiberNT supports, but is a
whole computer beside the Mac. Wine: runs Windows programs with no Windows kernel at all; what liberoxs adds is a
real NT kernel, with its own objects, registry, services and security.

**Cost.** Everything a kernel needs privilege for has to be provided another way (decisions 3 to 7).

### 2. Programs run in a VM with no kernel in it

**Why.** A program's system call on the CPU goes to whoever owns the exception level, which in a Mac process is
macOS. A Hypervisor.framework VM gives liberoxs that level for the program's code: a system call or a page fault
leaves the VM and reaches the NT kernel. The VM also gives each program its own address space with Windows' 4 KiB
pages.

**Instead of.** Rewriting programs' system calls, or running them as Mac processes: programs would have to be
changed or trusted not to make macOS system calls, and could not have Windows' address space.

**The shape** is linoxs's, and some of its own host code (the graphics renderer) is shared.

### 3. LiberNT, not ReactOS

**Why** ([foundation.md](foundation.md)). LiberNT had a working Arm64 kernel, which ReactOS's main branch did not,
and its new memory manager separates the processor's and the environment's parts, with tests that already ran it as
a host program. It builds on a Mac.

**Cost.** It moves fast and is young. Faults found in it are written down in
[upstream-bugs.md](upstream-bugs.md) and worked around.

### 4. A small patch series, kept close to upstream, and nothing sent upstream

**Why.** The owner does not write systems code, and keeping the fork in step is work for an AI, so the measure of a
change is how little of LiberNT it touches. Changes to LiberNT's files are small patches, mostly under
`#ifdef LIBEROXS` (`patches/libernt/`); liberoxs's own files are apart (`overlay/libernt/`). Where a part of LiberNT
must change and is its own source tree, such as the Intel emulator, a changed copy of the one file is built and the
tree is left alone (`submodules/liberoxs-fex.cmake`).

Nothing is reported or sent upstream, by the owner's decision: they could not explain or defend it, and reports found
by AI tools are widely unwelcome. So the fork must carry every change itself.

### 5. Privileged work is rewritten or emulated by the host

**Why.** The kernel runs at user level, where system registers, the timer, TLB maintenance and interrupt masking
are not allowed.

**What.** The interrupt mask is a word of memory. Most privileged instructions are rewritten as the kernel is
loaded; the rest trap and are emulated. There is no interrupt controller chip to imitate: a few words of shared
memory say what is pending. Interrupts are delivered by a timer thread and a signal.

**Instead of.** Trapping everything: each trap is a Mac signal, far too slow for what a kernel does constantly.
Changing the kernel's sources instead: a much larger difference from upstream.

### 6. Windows keeps 4 KiB pages; kernel memory is mirrored in groups of four

**Why.** The Mac's pages are 16 KiB and Windows' are 4 KiB. Windows programs and drivers assume 4 KiB, so changing
the kernel's page size was turned down. The host instead maps a group of four Windows pages when all four are there
and lie together, and the memory manager is taught to hand memory out in such groups. What cannot be mapped is
emulated one access at a time: correct first, then fast where it matters.

### 7. Programs' memory is never mapped into the Mac process

**Why.** NT's kernel and win32k use a program's pointers directly, and the same address means something else in
every program. A Mac process has one meaning for an address, so two processors could not serve two programs at
once. Instead, instructions that reach program memory are redirected to look the page up in a software TLB.

**Instead of**, all tried or considered for several processors:

- *A: one VM, the processors taking turns in the kernel.* Tried; programs that call the kernel often gained almost
  nothing.
- *B: a Mac process for each processor, sharing Windows' memory.* Not used: it is the likely shape of a mistake
  that stops the whole Mac.
- *C: one process, one VM, a virtual CPU and a Mac thread for each processor*, the kernel on several at once. This
  is what liberoxs does, as linoxs does.

### 8. Safety of the Mac comes before speed

**Why.** macOS has stopped (panicked) twice with liberoxs running. So: no page of Windows' RAM is ever code in the
Mac process (code runs from private copies), and a process that has a VM never replaces itself; a restart is a new
process. The causes are not proven; see [upstream-bugs.md](upstream-bugs.md).

### 9. Devices are small NT drivers that call the host

**Why.** Imitating real hardware means writing the hardware and then using LiberNT's driver for it. A driver that
asks the host directly is smaller and simpler. Where LiberNT already has most of a driver (network, sound, SCSI),
its upper half is reused.

### 10. The disk is a sparse file on the Mac

**Why.** It keeps changes, takes only the room of what is on it, and can be cloned at once (APFS), which makes
updates and profiles safe and cheap.

**Before.** The first disks were RAM disks (`X:`): simple, but held in memory and limited to a few GB. They can be
converted; the drive letter stays, because it is written all over such a disk's registry.

### 11. Networking is a computer behind a router

**Why.** Windows gets its own network stack and address, as on any computer (libslirp as the router). The Mac's
VPN and DNS still apply. Using the Mac's sockets directly would be closer to the Mac and unlike Windows.

### 12. Mac folders are a drive, read and written in place

**Why.** Windows programs work on the real files with no copying. A file system driver of liberoxs's own (drive
`M:`) does it.

### 13. What uses the Mac's frameworks is a separate program

**Why.** The window, sound and GPU drawing need large macOS frameworks that have no place in the process that is
Windows' kernel. `lxview`, `lxsound` and `lxrender` talk to it through shared memory and sockets; a failure or a
hang in one does not take Windows with it. `lxrender` is also sandboxed, one for each program.

**The kernel's process is sandboxed too** (31 December 2026), so that a hole in LiberNT is not a hole in the Mac. It
then cannot start those programs itself; a small helper outside does, and takes only numbers and open descriptors
from it ([architecture.md](architecture.md), "The sandbox"). Starting the window first and the sandbox after was
turned down: sound and renderers start when a program wants them, and the disk is read before the window opens.

### 14. A helper inside Windows does what only Windows can

**Why.** The clipboard, the screen's size, opening a file and listing windows are ordinary Windows calls.
`lxagent` makes them, so the kernel needs no changes for them.

### 15. Drawing goes to the Mac's GPU through Vulkan

**Why.** One path serves Vulkan, OpenGL and Direct3D up to 9, using parts that exist: Mesa (Venus, Zink), Wine's
Direct3D in LiberNT, virglrenderer and Vulkan on Metal. Nothing from Microsoft is involved ([gpu.md](gpu.md)).

### 16. Windows' windows as Mac windows, without changing how Windows draws them

**Why.** With `--app`, each Windows window has a Mac window that shows its pixels. Windows still draws the frames
and decides moving and sizing, so programs behave as they do on Windows. Mac title bars in place of Windows' were
tried (25 to 28 December 2026) and turned down by the owner: programs draw their windows too differently from one
another for it to look right.

### 17. Named environments, none of them by default

**Why.** An environment is a whole Windows disk with a name, made when wanted and removed when done with, as in
linoxs. There was a default one, made by the first start; the owner chose to have the same model in both, so that
there is no special disk that appears by itself or cannot be removed. Sharing layers between disks, as containers
do, was turned down. A Mac
app (Liberoxs Manager) is there because people who use Windows expect to click.

## Licence

liberoxs is GPL-3.0-or-later, as LiberNT is GPL-3.0. Linux-kernel code under GPL-2.0-only cannot be used. Built
images may not be given to others without LiberNT's permission ([NOTICE.md](../NOTICE.md)).

## How it came to be

The written record from before and during the work: [brainstorm.md](brainstorm.md), [size-estimate.md](size-estimate.md),
[foundation.md](foundation.md), [libernt-arm64.md](libernt-arm64.md) and [diary.md](diary.md). They are kept as
they were written and are not brought up to date.
