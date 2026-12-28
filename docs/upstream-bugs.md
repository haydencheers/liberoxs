# Bugs found in other projects

Bugs found in projects liberoxs builds on: LiberNT, ReactOS, Apple's
frameworks and others. As for linoxs, the owner's decision is to record them
here and work around them in this tree, but **not to report them upstream**.
Each entry is written to be understood without knowing the code: what goes
wrong, why it matters, what we do about it, and how to see it.

"Upstream" means the original project, as opposed to our copy of it.
"Confirmed upstream" means the bug was shown in the original project itself,
not only with liberoxs's changes.

Bugs in liberoxs's own code are not listed here; they are fixed, and noted in
[diary.md](diary.md).

---

## 1. An ordinary program can stop the Mac (a kernel panic)

**Project:** macOS (the kernel's page-table monitor, SPTM, and the Hypervisor
framework). **Found:** 22 Dec 2026, while liberoxs ran tests. **Confirmed
upstream:** it happened on stock macOS 26.7.3. The cause below is our best
explanation, not proven.

**What goes wrong.** The Mac stopped with a kernel panic. The panic report
named `kstart`: macOS's page-table monitor refused to map a page into the VM
(`VIOLATION_ILLEGAL_MAPPING_TYPE`), at an address inside the VM's memory.

**Why it matters.** An ordinary, unprivileged program should never be able to
stop the whole Mac, whatever it does.

**The likely cause.** macOS keeps one type for each physical page. liberoxs
then mirrored some kernel memory as executable, so a page of RAM could be
typed as code in the Mac process while the same page was also VM memory.
Mapping a page typed as code into a VM is refused, and the refusal is a panic
rather than an error returned to the program.

**What we do.** liberoxs never makes a view of Windows' RAM executable. Kernel
code that isn't part of the boot images runs from private copies of the code
(`host/kmem.c`, the guard). No panic since.

**How to see it.** Not recommended: it stops the Mac. It needs a page that a
process maps executable and also gives to a Hypervisor.framework VM.

---

## 2. A program with a virtual machine that restarts itself can stop the Mac

**Project:** macOS (its kernel; version 26, build 25G342, Darwin 25.6.0). **Found:** 23 Dec
2026, 21:32, while liberoxs ran tests. **Confirmed upstream:** seen once. The
cause below fits the panic report but is not proven, and will not be tried
again to find out.

**What goes wrong.** The Mac stopped with "Kernel data abort": macOS's own
kernel used a bad pointer (address 8). It is another fault than entry 1.

**The likely cause.** A program can replace itself with a fresh copy (`execv`).
liberoxs had just got code that did this when Windows asks to restart, while the
process still had its virtual machine and processors. The panic came in the
kernel's `daemon.deferred-deallocation` thread, which cleans up after ended
threads. The report shows one of four `kstart` processes with a single thread
and 80 KB of memory left, though it had run for some seconds: what a program
looks like in the middle of replacing itself. That one ran `shutdown /r`.

**What we do.** `kstart` never replaces itself once it has a virtual machine. It ends
the ordinary way, as in all runs before, and the script `tools/liberoxs` starts a new
process. (The `execv` in `reserve_images` runs before there is a virtual machine.)

**How to see it.** Not recommended: it stops the Mac.

---

## LiberNT: a program that fails to start can crash the kernel later

**Project:** LiberNT (`ntos/ps/psprocess.c`, at the pinned commit). **Found:**
23 Dec 2026, by `kernel32_apitest ProcessAddressSpaceIsolation`. **Confirmed
upstream:** not tried on LiberNT in QEMU. The code involved is LiberNT's own,
unchanged by liberoxs.

**What goes wrong.** When Windows runs out of memory while starting a program,
the kernel can crash a little later, when another program exits.

**Why.** A new process is put on its session's list early. The mark that says
it has an address space (`HasAddressSpace`) is set only after its program has
been mapped. If mapping fails, the process is deleted, but without the mark
the step that takes it off the list is skipped. The list then points to freed
memory, and the next process to exit walks it. The process's page tables are
also never freed.

**What we do.** Patch 0027 sets the mark as soon as the address space exists.

**How to see it.** Run the test above a few times with 2 GB of memory: it
starts programs until memory runs out. Before the fix, 3 of about 35 runs
crashed; a debug build prints `Assertion failed: Process != NULL &&
MI_PROCESS_OF(Process) == Native` first. After it, none in 18 runs.

---

Other faults found while bringing LiberNT up turned out to be in liberoxs's own
changes.

---

## LiberNT: an Intel program that repairs its own memory fault is stopped

**Project:** LiberNT (`dll/ntdll/chpe.c`). **Found:** 23 Dec 2026, by the first
trial of Intel programs. **Confirmed upstream:** yes, the same program fails the
same way on unchanged LiberNT in QEMU.

**What goes wrong.** A program can ask Windows to be told first when it touches
memory it may not, put the matter right, and carry on. A 64-bit Intel program
that does so is ended with "misaligned instruction" (`0xC00000AA`) or "illegal
instruction" (`0xC000001D`).

**Why it matters.** Some programs do this all the time as part of normal work,
such as language runtimes and emulators.

**The cause.** After the program's handler says "carry on", ntdll resumes at the
program's next instruction as if it were Arm code. It is Intel code, which only
the translator (FEX) can run. The kernel has a function meant to catch this
(`KiChpeContinueToEmulation`), but nothing calls it.

**What we do.** The kernel now calls that function on every resume (patch 0034).
Our first fix, in ntdll, covered one way of resuming and is gone.

**How to see it.** `tests/intel/checks.cpp`, check 5.

---

## LiberNT: pausing a thread of an Intel program can hang the program

**Project:** LiberNT (`ntos/ke/thrdctrl.c`, `ntos/ps/psthreadctx.c`). **Found:**
23 Dec 2026, with the Go compiler. **Confirmed upstream:** yes, a small test
program that pauses threads hangs the same way on unchanged LiberNT in QEMU.

**What goes wrong.** An Intel program that pauses one of its own threads can
stop for ever.

**Why it matters.** Programs written in Go pause their threads many times a
second as part of normal work. About one in five starts of the Go tools hung.

**The cause.** Intel code runs inside the translator (FEX), which has locks of
its own. The kernel stopped a thread wherever it was, also while it held one.
The next thread to need that lock then waited for the paused one, for ever. The
translator has a "doorbell" the kernel can ring to ask a thread to stop at a
safe place, but the kernel did not use it for this.

**What we do.** Patch 0034 rings the doorbell, and the thread stops when it next
comes out of the translator. Reading or changing its registers waits for that,
about two seconds at most.

**How to see it.** Run Go for Windows (x64): `go version`, some tens of times.

---

## LiberNT: an Intel program can hang as it ends

**Project:** LiberNT (`dll/ntdll/rtl/exit.c`). **Found:** 23 Dec 2026, with the
Go tools. **Confirmed upstream:** not tried on LiberNT in QEMU. The code
involved is LiberNT's own.

**What goes wrong.** Now and then an Intel program does its work and never ends.

**The cause.** A program that ends first stops its other threads. If one of them
held the translator's lock, the lock stays taken, and the last thread waits for
it while it unloads the program's libraries.

**What we do.** The last thread takes the lock before it stops the others, and
no longer tells the translator about memory after that (patch 0035).

**How to see it.** Rare: a few in several hundred runs of `go version`.

---

## LiberNT: daylight saving is never applied

**Project:** LiberNT (`sdk/lib/rtl/timezone.c`, `ntos/ex/exinit.c`). **Found:**
23 Dec 2026, when Windows was an hour out in Sydney. **Confirmed upstream:** not
tried on LiberNT in QEMU. The code involved is LiberNT's own.

**What goes wrong.** In a place with daylight saving, Windows behaves as if it
were always winter. Its idea of world time (UTC) is an hour out in summer.

**The cause.** Two things. Windows keeps the start and end dates of daylight saving
in the registry as raw bytes. To read raw bytes, a program first has to say how much
room it has. This code does not, so the dates are silently left empty. And even
with the dates, the kernel decides between summer and winter before it has read the
clock, while it still thinks the year is 1601.

**What we do.** Patch 0040 says how much room there is, and decides again once the
clock has been read.

**How to see it.** Choose Sydney (in December) or New York (in July) as the time
zone, restart, and look at what `GetTimeZoneInformation` returns: always 0 ("no
daylight saving here") where it should be 2.

## LiberNT: a slow processor is given up, then joins anyway

**Project:** LiberNT (`ntos/ke/arm64/stubs.c`, `KeStartAllProcessors`). **Found:**
23 Dec 2026, starting many copies of Windows at once. **Confirmed upstream:** not tried
on LiberNT in QEMU. The code involved is LiberNT's own.

**What goes wrong.** On a very busy computer, Windows can start with fewer processors than
it was given, and may then crash or hang.

**The cause.** Windows starts its processors one by one, and waits for each to say it has
begun. The wait is a count to ten million, not a time. If a processor takes longer, Windows carries
on without it, but the processor does begin later, using memory Windows
no longer keeps for it. The link to the crashes is likely, not proven: the runs that crashed
or hung mostly had processors missing, and since the change there have been none.

**What we do.** Patch 0044 waits as long as it takes.

**How to see it.** Give Windows 4 processors in each of 8 copies on a 12-core Mac.

## LiberNT: NUMBER_OF_PROCESSORS is from the last start

**Project:** LiberNT (`base/system/smss/sminit.c`, `SmpCreateDynamicEnvironmentVariables`). **Found:**
23 Dec 2026, starting one disk with 2 processors and then with 1. **Confirmed upstream:**
not tried on LiberNT in QEMU. The code involved is LiberNT's own.

**What goes wrong.** Programs started without a user logged on are told the wrong number of
processors in the variable `NUMBER_OF_PROCESSORS`, or none on a new disk. A logged-on user's
programs get the right one, and so does any program that asks Windows itself.

**The cause.** Windows' first program reads these settings for its own use, and only then
writes the new number down. What it starts inherits what it read.

**What we do.** `lxcon`, which starts the terminal's program, sets the variable itself.

**How to see it.** Start one disk with 2 processors, then with 1, and look at
`echo %NUMBER_OF_PROCESSORS%` in the terminal.

## LiberNT: a system call made by the kernel can change another thread

**Project:** LiberNT (`sdk/include/asm/syscalls.inc`, the `Zw...` stubs; `ntos/ke/arm64/ctxswitch.S`,
`KiThreadStartup`). **Found:** 23 Dec 2026, in long runs with several processors. **Confirmed
upstream:** not tried on LiberNT in QEMU. Liberoxs makes it more likely (below), but the code allows it
on any machine with more than one processor.

**What goes wrong.** Rarely, Windows crashes (bug check 0x4A), or a program or the whole system
stands still. It needs several processors and a lot of work: we saw it within minutes to half an hour.

**The cause.** The kernel notes in the current thread's record that the kernel itself is calling. To
find that record it first asks "which processor am I on?", then "which thread runs there?". If
the thread is moved to another processor between the two questions, the answer is another
thread, and the note goes into the wrong record. That thread is then treated as the kernel when it is
a program, or goes back to its program with interrupts partly held off.
In liberoxs the gap is wider: macOS clears the register that holds the first answer
(x18) whenever it interrupts.

`KiArm64UserServiceConvertToGui` in `trapvec.S` asks in the same way. Liberoxs does not use it.

**What we do.** Patch 0045 asks both in one short piece of code, which the host starts again if
it was interrupted in the middle (`LX_THREAD` in `lxdaif.h`). The host also reports a program
that is entered or left with interrupts held off (`check_irql` in `host/ktrap.c`).

**How to see it.** Four copies of Windows with 4 processors each, each starting Intel programs in three
loops: before the change 2 or 3 of about 12 copies stopped within a minute.

## LiberNT: the mark of a kernel's own system call is written in the wrong form

**Project:** LiberNT (`sdk/include/asm/syscalls.inc` against `ntos/ke/arm64/trapc.c`). **Found:** 23 Dec
2026, reading the code for the entry above. **Confirmed upstream:** by reading only.

**What goes wrong.** Nothing was seen from this alone. The stubs leave a mark that says which
mode to go back to. The code that reads it looks for the mark in another place and with
another value, so it never finds it. The mode is also written over the byte that holds the interrupt level to
return to.

**What we do.** Patch 0045 writes it in the form that is read.

## LiberNT: a 32-bit Intel program's thread can sleep for ever

**Project:** LiberNT (`sdk/lib/rtl/srw.c` and `waitaddr.c`). **Found:** 23 Dec 2026, in long runs;
it happens with 2 processors and more. **Confirmed upstream:** not tried on LiberNT in QEMU. The code
involved is LiberNT's own.

**What goes wrong.** A 32-bit Intel program with several threads hangs: one of them waits for a
wake-up that was already used by somebody else.

**The cause.** Such a program has two copies of Windows' basic library (`ntdll`): its own 32-bit
one, and the 64-bit one the Intel emulator uses. Both let a thread sleep until it is
"alerted", and the kernel keeps only one alert per thread. The program's library announces that it is about to
sleep; before it does, the emulator may need to sleep for a lock of its own, and takes the
alert meant for the program.

**What we do.** Patch 0045: in such a program the 64-bit library goes on sleeping if the alert was not for it, and
leaves an alert behind when it is done. At worst the program wakes once for nothing, which
programs have to allow for anyway.

**How to see it.** `tests/soak/jit.c`, built for 32-bit Intel: 2 of 3 runs were stuck before the change, none of
5 after it.

## LiberNT (or our use of it): files past 4 GB on a RAM disk are read wrongly

**Project:** not known yet: LiberNT's RAM disk driver, its NTFS driver, or liberoxs. **Found:** 23 Dec 2026, making
the disk larger. **Confirmed upstream:** no.

**What goes wrong.** With a 12 or 20 GB disk Windows stops at its first program: "Verification of a
KnownDLL failed", for `SysWOW64\wldap32.dll`. In the 12 GB image that file is right, and lies 4.5 GB into the disk.

**The cause.** Not found. It looks like an offset cut to 32 bits. The amount of memory is not it: a 3 GB disk with 12 GB of memory starts.

**What we do.** New disks are no RAM disk any more (`lxdisk`), and 10 GB of files on one, a 5 GB one among them,
read back right after a restart. The fault is still there for a RAM disk, so those stay under 4 GB.

**How to see it.** With the sources of commit `9dfdab5`, set `PREINSTALL_IMAGE_SIZE_MB` to 12288 and build `liberntimg`.

## LiberNT: a page that held a program's code can be reused without the processor being told

**Project:** LiberNT (`ntos/mm/core/pfndb.c`, `MiPfnClaimFrame`). **Found:** 23 Dec 2026, reading the code.
**Confirmed upstream:** by reading only; nothing was seen to go wrong.

**What goes wrong.** Windows notes for each page of memory whether the processor's store of instructions is up to date
for it. When a cached page is reused for something else the note must be wiped. The usual way of
reusing a page does that. A second way, for memory that has to be in one piece or in a certain range, does not. If
such a page then gets new code, the processor could run what was there before.

**What we do.** We wipe the note there too.

## LiberNT: the file system never tells the disk what was deleted

**Project:** LiberNT (its NTFS driver). **Found:** 23 Dec 2026, with the virtual disk. **Confirmed upstream:** no.

**What goes wrong.** Windows tells a disk which parts are free after files are deleted ("trim"). This one
does not, so a disk file on the Mac only grows. It is a missing feature, not damage.

**What we do.** `tools/liberoxs --compact` fills the free space with one file, trims that file's place and deletes it.

## LiberNT: windows shift when a monitor is added to the left or above

**Project:** LiberNT (`win32k`, `co_WinPosSetWindowPos`). **Found:** 24 Dec 2026, with several screens. **Confirmed upstream:** by
reading only; we saw it with our own way of adding monitors.

**What goes wrong.** The desktop is itself a window. When it grows to the left or upwards for another monitor, its corner moves, and every window on it is
moved by as much, as if they were inside a window that was dragged. They should stay where they are.

**What we do.** Moving the desktop moves only the desktop (patch 0054).

## LiberNT: at 200% the text cursor is larger than its own graphics driver takes

**Project:** LiberNT (`sdk/lib/drivers/softgpu`, `softgpu.h`). **Found:** 24 Dec 2026, by Hayden: no cursor over Notepad's text. **Confirmed upstream:** by reading only.

**What goes wrong.** The driver takes pointers up to 64 x 64. At 200% the text cursor is 66 x 66, so Windows draws it into the screen itself. There
that is only slower; with a Mac window for each program it was not to be seen at all.

**What we do.** The driver takes up to 128 x 128 (patch 0055).

## LiberNT: a device's signal can be dropped when the processor is busy

**Project:** LiberNT (`ntos/hal/armcommon/halarm64.c`, `HalBeginSystemInterrupt`). **Found:** 24 Dec 2026, by a graphics test that waited forever in two of three runs.
**Confirmed upstream:** by reading only; it needs an interrupt controller that is not Arm's usual one, such as ours.

**What goes wrong.** A signal that comes while more important work runs is put off. For some devices LiberNT does not note it, trusting the device to keep
signalling. Ours signals once, so it was lost.

**What we do.** Such a signal is always noted and delivered later (patch 0056).

## LiberNT: OpenGL on Vulkan never shows its picture

**Project:** LiberNT (its build of Mesa's `wgl`, `dll/opengl/mesa_gallium`). **Found:** 24 Dec 2026. **Confirmed upstream:** by reading its build files.

**What goes wrong.** The part that connects OpenGL to windows is built without being told that Zink is there, so with Zink it draws, but
nothing gets to the window.

**What we do.** Our own build of the same source has the setting (`gpu/venus/venus.cmake`).

## LiberNT: a library that newer Intel programs need is not on the Arm image

**Project:** LiberNT (`vcruntime140_1.dll`). **Found:** 24 Dec 2026, by 0 A.D. **Confirmed upstream:** by reading its build files.

**What goes wrong.** It is built for Intel Windows only, but Intel programs on Arm Windows need it too. They end with "VCRUNTIME140_1.dll was not found".

**What we do.** The Intel one is put on the image (patch 0056).

## Mesa: with Zink on Windows, a window format that keeps a copy of the picture ends the program

**Project:** Mesa (26.2.2, `gallium/frontends/wgl`, with Zink). **Found:** 24 Dec 2026, by Direct3D 9. **Confirmed upstream:** no; seen only with our GPU path.

**What goes wrong.** With `PFD_SWAP_COPY`, the picture is copied back from the one just shown. Zink's copy does not get that picture first: the program crashes, or with that mended waits for ever.

**What we do.** With Zink such a format is not offered (`gpu/venus/venus.cmake`).

## Mesa: a window of no height is reported with a size Vulkan cannot use

**Project:** Mesa (26.2.2, `vulkan/wsi/wsi_common_win32.cpp`). **Found:** 24 Dec 2026, by Wine's hidden window. **Confirmed upstream:** by reading only.

**What goes wrong.** It reports the window as 116 x 0 while saying the smallest picture is 1 x 1. Zink makes a 116 x 0 picture, which Metal ends the process for.

**What we do.** The size is at least 1 x 1 (`gpu/venus/venus.cmake`), and our renderer gives such a picture one row.

## LiberNT: Direct3D 11 windows stay black with the software driver

**Project:** LiberNT (`d3d11`, `dxgi`, or our screen's driver: not known which). **Found:** 24 Dec 2026, by a test program. **Confirmed upstream:** no.

**What goes wrong.** An Arm program draws correctly, then `Present` returns `0xd00000a3` and the window stays black. Intel programs cannot make a device at all:
their setting names the software driver `softgpud3d.dll`, which is built for Arm only.

**Since `5420fca27a` (28 Dec 2026).** `Present` reports success and Intel programs get a device; windows stayed black here because the frames go to a compositor, which
does not run on liberoxs. So this part is ours, not a fault of LiberNT.

**What we do.** Patch 0064 draws the frames into the window (`gpu.md`).

## LiberNT: aborting a service exception on a frame with no service header (24 Dec 2026)

`KiAbortServiceException` (`ntos/include/internal/arm64/ke.h`) decides by the exception frame's address whether to
detach a service context, and that is also the address used when nothing was attached. Then it writes through a null
pointer. Seen with `NtRaiseException` given a record it refuses, on liberoxs; plain LiberNT in QEMU passed the test.
Worked around in patch 0058. Not reported.

## LiberNT: commit granted for pictures that cannot be written out (24 Dec 2026)

A win32k section view larger than memory is granted by growing the page file, and drawing on it then stops Windows
with an unresolved kernel page fault. Seen on liberoxs; that plain LiberNT with a large disk does the same is our
guess, not tried. Worked around in patch 0059. Not reported.

## LiberNT: two commits that broke tests which passed here (25 Dec 2026)

Found by the first update, from the pin of 21 December to `630b088994`. Taken out again by two patches, of which 0060 is left
(each a plain revert, so a later update can drop it and see). Seen on liberoxs only; plain LiberNT was not tried, so
either may be ours meeting theirs. Not reported.

- `630b088994`, software devices created under the root are configured from the driver database: after it
  `user32` `DisplayTopology` and `RemoteDisplayContent` fail and `RemoteDisplayModeRemoval` hangs.
- `237b9e998f`, floating-point status on the CRT maths shortcuts: after it `ucrtbase` `C99Math` (handler called
  twice) and `erf_special` fail. It may depend on the optimisation level, which is ours (`OPTIMIZE=5`).
  No longer needed: on `5420fca27a` both pass without our revert, which is dropped (28 Dec 2026).

## LiberNT: Media Foundation's clock is negative half of the time (28 Dec 2026)

`MFGetSystemTime` (`dll/win32/mfplat/main.c`) multiplies the performance counter by ten million before dividing: too much for 64 bits after 10.7 hours at the Mac's
24 MHz, and again every 21 hours. Video that keeps time by it could stall or jump. Seen as `evr FilterPresenterClock` failing with the Mac up for three days.
**What we do.** Patch 0066 does the sum in two parts. Not reported.

## Mesa's KosmicKrisp: the last corner's colour after a geometry shader (28 Dec 2026)

With "the last corner decides" (OpenGL's rule for one-coloured shapes) the driver still takes the first corner of the triangles a geometry shader makes. OpenGL's squares
go that way with our driver, and had the wrong colour. **What we do.** `gpu/venus/venus.cmake` has Zink put the last corner first for squares. A program's own geometry
shaders with `flat` outputs that differ by corner are still wrong; Direct3D is not concerned, its first corner decides. Not reported.

## LiberNT: .NET does not start for 64-bit Intel programs: code memory the emulator does not know (28 Dec 2026)

The emulator (FEX) must see every write to memory that holds code. The kernel reports the first write to such a page as an exception (`STATUS_IN_PAGE_ERROR` with
`STATUS_EXECUTABLE_MEMORY_WRITE`), and the emulator lets it pass if it knows the page. LiberNT tells it of what programs allocate, but its heap in `ntdll` allocates by a
bare system call and tells nothing. So the first write to a heap made with `HEAP_CREATE_ENABLE_EXECUTE` ended the program; .NET makes one as it starts.
**What we do.** Patch 0068: when the emulator lets such a write pass, `ntdll` tells it of the region and asks once more. `tests/intel/checks.cpp`, "code in a heap". Not reported.

## Mesa: a window that changed size is not reported on Windows (28 Dec 2026)

`wsi_common_win32.cpp` never answers "suboptimal" or "out of date" when a window has another size than its pictures; drivers for Windows do. DXVK 2.7.1 counts on it: on
`ResizeBuffers` its `D3D11SwapChain::ChangeProperties` hands on the old size, not the new one. A game that went full screen kept the size it had started with, in a corner.
**What we do.** `gpu/venus/include/lxwinsize.h`, put into our copy of Mesa's file by `gpu/venus/venus.cmake`, answers "suboptimal". `tests/gpu/d3d11gpu.c` makes its window
grow. Not reported to either.

## LiberNT: Visual Studio 2010 to 2013 runtimes lack functions for 64-bit Intel programs on Arm (28 Dec 2026)

`msvcr100`, `110`, `120` and `120_app`: `__crtCapturePreviousContext` (from 110 on), `_isnanf`, `_nextafterf` and `_scalbf` are marked `-arch=x86_64` in the `.spec` files. The
library such programs load on Arm is Arm64EC, which that does not mean here, though the code is there. "Entry Point Not Found" at the start.
**What we do.** Patch 0067 adds `arm64ec` to them. `msvcr80` and `msvcr90` lack the last three as well, and all lack a private `setjmp`; left alone. Not reported.

## LiberNT: the software Direct3D 11 driver draws a tessellated ground wrongly (28 Dec 2026)

`tests/gpu/demo11.cpp` with `LIBEROXS_D3D=libernt`: a flat tiled floor made of patches (hull and domain shaders, `fractional_even`) is folded up into a wedge, and
"spirv_compiler_emit_store_dst_scalar Invalid swizzle" is printed; the rest of the picture is right. By DXVK all of it is. Which part is at fault was not looked for. Not reported.

## LiberNT: a compute shader of a 32-bit Intel program stops, drawn by the processor (28 Dec 2026)

`tests/gpu/d3d11gpu.c` as a 32-bit program with LiberNT's software Direct3D 11 (`LIBEROXS_D3D=libernt`): everything before is right, then the compute shader's result is
waited for without end. 64-bit Intel and Arm pass. Seen on liberoxs only; it may be LiberNT's, FEX's or ours. With the GPU (DXVK) it passes. Not reported.

## LiberNT: six tests that went back between `630b088994` and `5420fca27a` (28 Dec 2026)

Seen on liberoxs, where the version before passed them; plain LiberNT was not tried. Accepted by the owner for now, not worked around, not reported. The commits are from
reading, not from trying each.

- `explorer` `FilesRows`: an icon about a pixel off.
- `kernel32` `LoadStringByReference`: an unknown language is accepted (`394094097`).
- `ntfs` `ArchiveAttribute`: write-through writes (`0e8782feb`, `efcbb12c7`).
- `pdh` `CounterSamples`, `ProcessorFrequency`: the processor's performance counter reads 0 (`82e7cea31`).
- `virtdisk` `DiskImageWmi`: mounting a disk image through WMI answers "not implemented".

## Mesa: red and blue swapped in a window with a red-first swapchain (25 Dec 2026)

`wsi_common_win32.cpp` offers `VK_FORMAT_R8G8B8A8_UNORM` for windows, but its software path copies the picture into a
blue-first bitmap unchanged. Seen with DXVK, which picked that format. Worked around in `gpu/venus/venus.cmake` by not
offering it. Not reported.

## cmd writes redirected output in the OEM code page, whatever the console's is (25 Dec 2026)

`chcp 65001` and then `echo` of a letter beyond ASCII into a pipe still gives the OEM byte (é as `82`). Windows' cmd
uses the console's code page. Matters for `liberoxs` output in a pipe: cmd's own messages and `echo` with such letters.
Programs that go by the console's code page write UTF-8. Not worked around: what comes out of a pipe is the program's
bytes. Not reported.

## LiberNT: the connecting end of a TCP connection is listed as closed (25 Dec 2026)

`GetExtendedTcpTable` with owner process: after a `connect` over loopback the listener and the accepted end are
right, and the connecting socket is a row in state 1 (closed) with no addresses or ports. `iphlpapi`
`GetExtendedTcpTable` fails on it; `advapi32` `ServiceNetwork` (a service not finding its own listening socket) may be
the same code, not looked into. We change none of LiberNT's network code; plain LiberNT was not tried. Not worked
around. Not reported.

## FEX: a program that makes much code dies now and then (25 Dec 2026)

**Project:** FEX, as LiberNT carries it (`SharedCodeBufferManager`). **Found:** 25 Dec 2026, by the long run.
**Confirmed upstream:** not tried; by the code it is a race between FEX's own threads.

**What goes wrong.** A 32-bit Intel program with several threads making code (`tests/soak/jit.c`) ends with an
access violation, about 1 run in 13 on four processors.

**The cause.** A code buffer's memory is made usable piece by piece, with one mark of how far, for whichever
buffer is newest. A thread that takes room while another starts a new buffer can compare with the old buffer's
mark, take the room for usable, and write where nothing is committed. Seen: three threads writing the first few
hundred bytes of a new buffer.

**What we do.** `submodules/liberoxs-fex.cmake` builds a changed copy of the file: each buffer is committed whole
before any thread can see it. 300 of 300 runs ended right after that (with the commit just after the buffer was
shown: 148 of 150). The same code also changes the newest buffer's ends and place without a lock, which we
have not changed; nothing has been seen to come of it. Not reported.

## DXVK: waiting for the screen takes ten times as long, with a processor busy (28 Dec 2026)

**Project:** DXVK 2.7.1 (`util_sleep.cpp`, used by `IDXGIOutput::WaitForVBlank`). **Found:** 28 Dec 2026, Firefox at 5 frames a second.
**Confirmed upstream:** not tried; seen in its code.

**What goes wrong.** 60 waits for the screen's next picture took 7 to 13 s in place of 1 s, and all of it was processor time.

**The cause.** The end of each wait is a loop that asks for the time and takes away what has passed since the last turn, in whole steps of 100 ns.
On this Mac a turn is shorter than that, so it takes away nothing. The same loop is in DXVK's limit of frames a second, which is off unless one sets it.

**What we do.** `dxgi/lxdxvk.c` puts LiberNT's own wait in its place (60 waits: 1.00 s, no processor time). `tests/gpu/d3d11gpu.c` measures it. Not reported.

## LiberNT: a drawing surface a program keeps does not hear of other programs' windows (28 Dec 2026)

**Project:** LiberNT (`win32k/user/ntuser/windc.c`, `DceResetActiveDCEs`). **Found:** 28 Dec 2026, Notepad in front of VS Code could not be seen.
**Confirmed upstream:** a "TODO" in its code says it is not done.

**What goes wrong.** A program may take the drawing surface of its window (a DC, by `GetDC`) once and draw on it for ever. Windows keeps up to date which part of it can be
seen. LiberNT does so when windows of the same program move or open, and leaves out surfaces of other programs. So such a program draws over a window that another
program has put in front. With a compositor running it does not show, as each window then has a picture of its own.

**What we do.** Mesa's code for windows keeps such a surface. Ours takes a new one for each picture (`gpu/venus/include/lxwinsize.h`). `tests/gpu/d3d11gpu.c` puts another
program's window in front and looks. LiberNT's kernel is as it was, so other programs that keep one and draw on it all the time may still do this. Not reported.

## LiberNT: "Program Files (x86)" is left out of the table of permissions (28 Dec 2026)

**Project:** LiberNT (`image/data/filesecurity.txt`). **Found:** 28 Dec 2026, Microsoft Edge's pages stayed grey.
**Confirmed upstream:** not tried; seen in its table.

**What goes wrong.** The table says who may read and change `Windows`, `Program Files` and so on, but not `Program Files (x86)`, which got the rights of any other folder. So
every user who had signed in could change the programs there, which in Windows only administrators may, and locked-down processes could not read them. Edge's pages are such processes: each ended
at once with "library not found" (0xC0000135).

**What we do.** Patch 0071 gives it the rights of `Program Files`. `--update` does the same on a disk that has been made already, for the folder and for what in it has the folder's rights
(`tools/update/update.c`). Not reported.

## LiberNT or FEX: Microsoft Edge's installer crashes (28 Dec 2026)

**Project:** not known: the crash is in FEX's `wow64fex.dll`, the cause may be elsewhere. **Found:** 28 Dec 2026, Edge 159.0.4402.78 for Arm (.msi). **Not solved.**

**What goes wrong.** `MicrosoftEdgeUpdate.exe /svc`, a 32-bit Intel service, ends with an access violation as it starts the real installer. All six times it was tried, at the same place.

**What is known.** It is in a new thread, as FEX translates that thread's first code (`ContextImpl::CompileCode`). FEX's object for the thread is whole but for its first 8 bytes, which
have become the two numbers 0 and 32.

**A guess, not checked.** That is the form of a 32-bit program's "input or output finished: no error, 32 bytes". A request that finished late may have been written to memory that has a new
use. The next step would be to log such writes in `IopCompleteRequest` (`ntos/io/iomgr/iocomplete.c`).

**What we do.** Nothing; other installers have worked. Not reported.
