# How fast liberoxs is

> Notes from development, kept for the record and **not maintained**. Speed is not being tested while LiberNT is
> still under development; the numbers are from particular days and builds.

All figures were measured on 22 and 23 Dec 2026 on an Apple M4 Pro with 24 GB and
macOS 26.7.3, with debug builds of LiberNT. Up to the morning of 23 Dec that was
LiberNT's default, compiled without optimisation (`-O0`, kernel UBSan on);
liberoxs now uses an optimised one ([below](#the-optimised-build)). They are
single machines and small samples (two to four runs each), so read them as
rough. How each was measured is given with it.

## The optimised build

The same benchmark on liberoxs with LiberNT built both ways, one run each, one
after the other, 23 Dec 2026 (`bench/bench.c` as a console program). Both are debug
builds with their assertions; the new one is `-O2` with kernel UBSan off.
Microseconds.

| Task | `-O0` | `-O2` (now) |
|---|---|---|
| Drawing a line of text | 50 | 11 |
| Filling 800 × 600 pixels | 1,109 | 61 |
| Copying 800 × 600 pixels to the screen | 108 | 69 |
| Listing System32 | 697 | 256 |
| Creating, writing and deleting a small file | 146 | 69 |
| Reading a registry value | 12.9 | 7.5 |
| Starting and ending a program | 14,331 | 8,712 |
| Starting and ending a thread | 370 | 289 |
| Allocating and freeing 64 KB | 14.5 | 10.6 |
| First touch of a page | 2.4 | 1.5 |
| Writing 16 MB to disk | 29,407 | 25,787 |
| A message to another process and back | 41 | 38 |
| A message to another thread and back | 9.1 | 8.2 |
| A system call | 2.1 | 1.9 |
| Creating and closing a window | 4,029 | 4,265 |
| Computing (1M steps) | 1,548 | 1,615 |

What is left in the calls and messages is mostly the crossing into and out of the VM.

**Firefox** 162 for Arm, first start on a new disk, from starting liberoxs to
the finished welcome screen (a screenshot about every 0.4 s, builds in turn, four runs each):
10.4–11.1 s with `-O0`, 7.9–8.3 s with `-O2` (one of the four 4.9 s by this
measure, probably the logo screen taken for the finished one). Its
window appears at 6.2–6.5 s and 4.0–4.1 s. A page that draws on a canvas ran at
about 43 frames a second with either.

Later starts, with Firefox already set up: its window at 3.3 s and a local page
drawn at 3.7–4.1 s (eight runs, a screenshot about every 0.2 s). While a long Wikipedia
article is scrolled a page a second, the processor is idle more than half the time.

## Everyday tasks, against LiberNT in QEMU

`tools/bench.sh qemu` and `tools/bench.sh liberoxs` (`bench/bench.c`), one after the other
on an idle Mac, 24 Dec 2026. Both run a debug build of the same LiberNT source, compiled with
the same optimisation (`-O2`, kernel UBSan off), with 2 GB; QEMU uses the Mac's hypervisor. The first
columns are with two processors, liberoxs' default (`SMP=2`), the last with one. Microseconds,
one run each. "Before" is the morning of the same day, after the work on windows and files, before the work on
threads and memory (both below).

| Task | before | liberoxs | QEMU | ratio | liberoxs, one | QEMU, one |
|---|---|---|---|---|---|---|
| Computing (1M steps) | 1,502 | 1,506 | 1,457 | 1.0 | 1,498 | 1,448 |
| Copying 16 MB of memory | 631 | 638 | 612 | 1.0 | 639 | 633 |
| Writing 16 MB to disk | 5,447 | 4,250 | 5,512 | 0.8 | 4,227 | 5,683 |
| Listing System32 | 263 | 244 | 279 | 0.9 | 234 | 277 |
| Filling 800 × 600 pixels | 54.4 | 53.4 | 58.6 | 0.9 | 53.1 | 56.5 |
| Copying 800 × 600 pixels to the screen | 64.5 | 62.6 | 66.7 | 0.9 | 60.3 | 63.3 |
| Starting and ending a program | 5,082 | 3,111 | 3,325 | 0.9 | 3,464 | 3,296 |
| Reading 16 MB from the file cache | 704 | 614 | 628 | 1.0 | 615 | 609 |
| Drawing a line of text | 14.3 | 14.0 | 9.3 | 1.5 | 10.6 | 9.3 |
| A message to another thread and back | 6.1 | 4.4 | 2.7 | 1.7 | 4.8 | 0.57 |
| A message to another process and back | 7.8 | 6.1 | 3.5 | 1.8 | 8.4 | 1.9 |
| Creating, writing and deleting a small file | 68.2 | 58.4 | 33.0 | 1.8 | 136 | 32.4 |
| First touch of a page | 2.0 | 0.98 | 0.43 | 2.3 | 0.88 | 0.69 |
| Creating and closing a window | 877 | 673 | 281 | 2.4 | 733 | 241 |
| Reading a registry value | 7.5 | 5.1 | 1.5 | 3.3 | 5.1 | 1.5 |
| Starting and ending a thread | 335 | 101 | 18.9 | 5.4 | 86.3 | 18.3 |
| Allocating and freeing 64 KB | 12.0 | 7.1 | 1.3 | 5.5 | 6.4 | 1.1 |
| A system call | 1.9 | 1.1 | 0.08 | 14.7 | 1.1 | 0.08 |

Older tables here compared unoptimised builds, and then liberoxs with two processors against QEMU with one, though they said one each.

What a program does by itself runs at full speed. The permanent cost is the
crossing between a program and the kernel: macOS takes about 0.7 µs to enter
and leave the VM (of 1.1 for the smallest call), where a normal kernel needs a small fraction of that. So
tasks made of many small calls are slower.

Before this work, on the same benchmark: a line of text took 537 µs, a window
414,142 µs (the first one), a small file 2,684 µs, a thread 2,233 µs, and
reading 16 MB 2.2 s. The last step (buffer checks by the page tables, and stacks
in 16 KiB groups) took the read from 18,176 to 836 µs and a thread from 728 to
256.

### Windows and file writes (24 Dec 2026)

Opening and closing a window (two, in fact: each has a hidden one for the input method) cost
about 315 system calls, 44 switches between programs and well over 100 Mac signals. What went:

- 84 calls that ask who owns an input context and 25 about a window's state: the answers are in memory that
  Windows shares with the program (imm32, user32);
- nine wake-ups of the desktop's thread, which each time waited for the lock that the program held: a
  mouse move for whoever is under the pointer now, sent after each change. Now one for all changes within 10 ms;
- two signals for each of 55 calls from Windows into the program (`KiTrapReturn`): the way back to a
  program that system calls had already is now used here too;
- a trap for every few bytes that win32k copied out of a DLL's memory.

Left: about 200 calls at 1.1 µs or more each, and the desktop drawn again where the window was.

Writing a file made a mirror (a signal and two system calls) for each 16 KiB of the file cache, twice, and took it away
again for the write to the disk. The host now copies such data from RAM to RAM without one. Most of what is
left is the Mac's own write and flush.

### Threads, memory and every system call (24 Dec 2026)

- **Registers.** At each entry and exit the host asked macOS for, or gave it, each of some 70 registers, one
  call for each. The VM's own code now stores them in a shared page and loads them from there. A system call went
  from 1.9 to 1.1 µs, and everything that makes many got faster with it.
- **Pages that go away.** Freeing memory tells the processors to forget each page (TLBI), which cost a
  signal when the host had looked that page up. Now it is a call.
- **One processor** no longer maps programs' memory for the kernel: starting one thread switches between programs
  about ten times, and each switch threw the mirrors away. It looks pages up, as several processors did already.

Left for a thread: 17 system calls, and three pages the kernel touches for the first time, each a real page
fault with two signals.

## Intel programs

The same benchmark built for Arm, x64 and x86, all on liberoxs (M4 Pro, 23 Dec
2026, one run each; some of the Intel figures come from two running at once).
FEX translates the Intel code. Microseconds.

| Task | Arm | x64 | x86 |
|---|---|---|---|
| Computing (1M steps) | 1,620 | 1,757 | 1,902 |
| Copying 16 MB of memory | 642 | 1,074 | 1,814 |
| Reading 16 MB from the file cache | 871 | 851 | 967 |
| Creating, writing and deleting a small file | 154 | 158 | 328 |
| Creating and closing a window | 4,325 | 4,325 | 51,146 |
| Starting and ending a thread | 260 | 2,987 | 3,113 |

A tiny program from start to end, milliseconds (27 starts of each, 23 Dec 2026;
the range of the averages of nine; "Before" is from fewer, rougher runs):

| | Arm | x64 | x86 |
|---|---|---|---|
| Before | 8–20 | 372–457 | 233–296 |
| Now | 14–17 | 47–50 | 109–141 |

What went:

- the loader changed the protection of a page twice for each import of an
  x64 program's libraries (46,000 system calls and 23,000 page faults a start);
- the emulator asked the kernel to flush the instruction cache for each piece
  of code it made (24,000 calls an x86 start). A program can do that itself:
  0.13 µs, against 4 µs for the call;
- asking what is at an address looked at a large reservation 2 MiB at a time:
  19 ms for an empty 600 GiB, now 0.07 ms.

What is left for x86: the emulator's allocator (rpmalloc in FEX) gives back
each 64 KiB as soon as it is empty and asks for it again, about 600 times a start.

### Intel threads and starts again (24 Dec 2026, evening)

The table above is from before "Threads, memory and every system call". Now, on an idle Mac with two processors:

| | Arm | x64 | x86 |
|---|---|---|---|
| Starting and ending a thread, microseconds (3,000) | 93 | 240 | 540 |
| A tiny program from start to end, milliseconds (200) | 2.7 | 11.2 | 39.2 |

An x86 start still makes about 750 allocations and 650 frees: FEX's allocator (rpmalloc) gives memory back the moment
it is empty. A trial that kept a little (`global_page_free_overflow` `{16, 8, 4, 2}`, retain `{8, 4, 2, 1}`): x86
starts 40 to 34 ms, x64 threads 235 to 222 us, x86 threads no change (three runs each). **Left out:** it would be a
patch to a third project's code to keep up with, for 6 ms.

## Start-up

`/usr/bin/time -p tools/liberoxs cmd /c "echo hello" < /dev/null`, from
starting the process to `cmd` exiting:

| | seconds |
|---|---|
| Start of the speed work | 15.0 |
| Memory in whole 16 KiB groups | 9.2 |
| The interrupt mask in memory | 8.1 |
| Keys by interrupt, network | 8.0 |
| Copies, drawing and system registers without faults | 3.2 |
| Buffer checks and stacks without faults | 2.6–2.8 |
| Optimised build, and the host compiled only when it changed (now) | 1.2 |

The last row is `tools/run-kstart.sh` on a disk that had started before. Of the
gain, 1.1 s is the start script no longer compiling the host each time.

PowerShell 7 (`tools/liberoxs --pwsh -Command ...`, already on the disk):
4.1–4.5 s in all (two runs), 26 s at first. The desktop (`--desktop`, first
start of a new disk) is on screen between 6 and 9 s after the start.

### Core mode

`tools/liberoxs --core` starts only what a terminal needs. Whole time from starting `kstart` to its end, two
processors, a disk that had started before, ten runs of each in turn (23 Dec 2026, M4 Pro, otherwise idle):

| | normal | `--core` |
|---|---|---|
| `cmd /c ver` | 1.09 s (1.04–1.13) | 0.69 s (0.68–0.70) |
| PowerShell 7, `-Command 2+3` | 1.92 s (1.90–1.96) | 1.57 s (1.55–1.58) |

When each program starts, in ms from the start of the process:

| | session manager | csrss | terminal helper | `cmd` | end |
|---|---|---|---|---|---|
| normal | 298 | 457 | 935 | 955 | 1087 |
| `--core` | 297 | 459 | 558 | 582 | 688 |

A Windows already started and waiting for its command (a trial,
`LIBEROXS_STANDBY`, see [diary.md](diary.md)) shows the first text after 0.05 s and is done after 0.16 s.

## Typing

`LIBEROXS_GUI=headless LIBEROXS_TYPE="the quick brown fox jumps over the lazy
dog" LIBEROXS_TYPE_AFTER=30 tools/liberoxs --window notepad.exe`. The host
types 43 keys into Notepad, 30 ms apart, and compares the screen after each:

- **first change**: from the key going in to the first change on screen;
- **settled**: to the last change before 100 ms without one (the letter, the
  caret and anything else drawn).

| | first change, median / worst | settled, median / worst |
|---|---|---|
| Before the speed work | 26 / 466 ms | 79 / 507 ms |
| Memory in whole 16 KiB groups | 19 / 32 ms | 30 / 55–78 ms |
| The interrupt mask in memory | 15 / 22 ms | 26 / 51 ms |
| Idle sleep, and keys by interrupt | 8 / 41–46 ms | 17–23 / 82–87 ms |
| Drawing without faults (two runs) | 7–8 / 14–17 ms | 16 / 46–47 ms |
| Optimised build (three runs) | 2–3 / 4–5 ms | 9 / 25–26 ms |
| Later the same day (now, two runs) | 6 / 11–13 ms | 16–17 / 24–25 ms |

Why the last row is slower is not known. It is not the host's changes since then (the
host of the commit before gives the same, and so does leaving out the clock fix), and
the benchmark above did not get slower.

## An idle desktop

`/usr/bin/time -p env LIBEROXS_GUI=headless LIBEROXS_TIMEOUT=40 tools/liberoxs
--desktop`: 40 s with Explorer up and nothing happening (the first few seconds
are start-up).

| | CPU time in the process's own code (user) | in macOS for it (sys) |
|---|---|---|
| Idle loop waiting 100 µs at a time | 15.7 s | 10.1 s |
| Sleeping until the next timer | 6.9 s | 10.2 s |

After the speed work, 60 s (not 40) with the full desktop, first start
included: 11.8 s and 8.0 s.

24 Dec 2026, processor time over 15 s of an idle Windows, from 12 s after the start, as a share of one processor:

| | Terminal | Desktop |
|---|---|---|
| Before | 16.9% | 16.7% |
| Sleeping in one piece, no polling without a reason | 6.6% | 6.9% |
| The window manager's timer rests as well | 2.1% | 2.5% |

What it was: the kernel polls 100 µs for work before it sleeps; the host woke it every 100 µs for the first 2 ms of each sleep, and it
polled again each time; the host's timer thread ran 2,000 times a second; and the window manager's
master timer ran every 10 ms with nothing due, in each of Windows' two sessions, which kept the kernel's clock going. The benchmark above stayed the same,
and so did the accuracy of window timers (`tests/timers.c`, with the old and the new window manager).

## The size of the screen

23 Dec 2026, two processors, single runs. "Sharp" is 3840x2400 pixels at 200%.

| | 1024x768 | 1920x1200 | 1920x1200, sharp |
|---|---|---|---|
| 720p video in Firefox: processor time in 10 s | 6.2 s | 6.7 s | 7.5 s |
| Its dropped frames, of 413 | 0 | 0 | 0 |
| A key to the screen, median of 43 | 4 ms | not measured | 4 ms |
| Notepad idle in a window, 10 s: `kstart` | 1.4 s | 2.0 s | 2.2 s |
| The same: `lxview` | 1.5 s | 0.2 s | 0.6 s |

The 1024x768 window was measured before `lxview` redrew only on changes, the others after.

## Timers

A PowerShell loop of `[Threading.Thread]::Sleep(10)`: each takes about 19 ms
(1,500 in 27.4 s), close to Windows' usual timer granularity.
`Start-Sleep -Milliseconds 500` takes 515–1,070 ms.

## The disk

The virtual disk (`lxdisk`) against the RAM disk it replaced, 23 Dec 2026, two processors, 2 GB of memory for
Windows. One run each unless a range is given:

| | RAM disk | virtual disk |
|---|---|---|
| `cmd /c ver`, start to end | 1.03 s | 0.82 s |
| Write 2 GB | 411 MB/s | 707 MB/s |
| Read it back | did not finish in the time given | 546 MB/s |

Files larger than Windows' memory showed two faults of liberoxs's own, both about memory full of cached files. The same
tests on the virtual disk, before and after:

| | before | after |
|---|---|---|
| Write 6 GB | 260 MB/s | 1,030 MB/s |
| Read it back | 198 MB/s | 1,270 MB/s |
| Read 4 GB | 319 MB/s, or a stop (0x101) | 1,423 MB/s |
| Firefox, memory full: processor time in 15 s, starting about 28 s in | 27–29 s | 12.5 s |

The same 15 s with memory not full: 7 s. Another 20 s later, when Firefox had settled, it was 3.1 s with memory full and
4.1 s without, both after the change. The Firefox numbers after the change are single runs.

## Network

A 64 MB file from a web server on the Mac's own network address, read by
PowerShell's `HttpClient` and thrown away (`CopyTo([IO.Stream]::Null)`): 2.2–2.9
MB/s over six runs. Saved to the RAM disk with `Invoke-WebRequest -OutFile`: 1.2 MB/s.
After the speed work (23 Dec, the
same file from the same place, in memory, bytes counted): 52–59 MB/s, the first
of a run 26–37. (An earlier version of this page said 3.9–4.2 MB/s: that was a
failed test, timed as if it had been a download.) Ping to the router: under 1–2 ms; to example.com:
10–12 ms. A second HTTPS fetch of example.com: about 0.25 s.

Idle (`cmd /c "ping -n 31 127.0.0.1 > nul"`, about 40 s in all): with the
network, 18.4 s asleep in `wfi`, user 6.9 s; with `LIBEROXS_NET=none`, 17.5 s
and 6.2 s. Before the adapter had its interrupt it polled every 4 ms, and slept
only 9.7 s.

## Where the time goes

At the end of each run the host prints counts to its log
(`build/liberoxs.log` in a terminal, otherwise standard error):

- **accesses done one by one**: kernel accesses to memory with no mirror,
  done by the host, and where most of them came from;
- **trapped**: the privileged instructions the host emulated, the most
  frequent first, with where they were;
- **switches**: address-space switches, and how many mirrors they dropped;
- **interrupts**: timer interrupts, those taken, and the time asleep in `wfi`.

What costs most now is described under
[Everyday tasks](#everyday-tasks-against-libernt-in-qemu).

## Settings for comparing

| Variable | What it does |
|---|---|
| `LIBEROXS_WFI_SPIN=1` | The old idle loop: wait 100 µs and return |
| `LIBEROXS_WAKES=12` | From 12 s after the start: how often an idle Windows wakes, and which threads run first then |
| `LIBEROXS_NOPATCH=1` | Leave the kernel's privileged instructions as they are, so each one traps |
| `LIBEROXS_FLUSH_ALWAYS=1` | Empty the VM's TLB and instruction cache at every entry, as before 23 Dec; now only when something changed |
| `LIBEROXS_RAM=N` | Windows' memory in MiB (2048 unless set) |
| `LIBEROXS_USERMIRROR=1` | One processor only: map programs' memory for the kernel, as before 24 Dec, not look it up |
| `LIBEROXS_NODIRECT=1` | Page invalidations and new page-table roots trap with a signal, as before |
| `LIBEROXS_DROP_ALL=1` | Drop every mirror on an address-space switch, as before |
| `LIBEROXS_KEYTIMES=1` | With `LIBEROXS_TYPE`: each key's times |
| `LIBEROXS_CHECK=1` | After every TLB invalidation and register write, check every mirror against the kernel's page tables (slow) |
| `LIBEROXS_SYSCALLS=1` | At the end: the system calls of the busiest programs by number (win32k's from 0x1000), and where each driver was loaded |
| `LIBEROXS_SHOWMISSING=1` | More detail on accesses done one by one |
| `LIBEROXS_TIMES=1` | When start-up reaches each program, in ms. `=N`: also each system call or exception that took N ms or more |
| `LIBEROXS_STANDBY=FILE` | A trial: start, then wait until FILE exists and run the command in it |
