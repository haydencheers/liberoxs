# How fast liberoxs is

All figures were measured on 22 and 23 Dec 2026 on an Apple M4 Pro with 24 GB and
macOS 26.7.3, with the debug build of LiberNT that liberoxs uses. They are
single machines and small samples (two to four runs each), so read them as
rough. How each was measured is given with it.

## Everyday tasks, against LiberNT in QEMU

`tools/bench.sh qemu`, then `tools/bench.sh liberoxs` (`bench/bench.c`), one
after the other on an idle Mac, 23 Dec 2026. Both run debug builds of the same
LiberNT with one processor and 2 GB; QEMU uses the Mac's hypervisor. Times are
in microseconds, one run each; an earlier pair of runs gave about the same.

| Task | liberoxs | QEMU | ratio |
|---|---|---|---|
| Computing (1M steps) | 1,575 | 1,494 | 1.1 |
| Copying 16 MB of memory | 642 | 614 | 1.0 |
| Drawing a line of text | 51 | 48 | 1.1 |
| Filling 800 × 600 pixels | 1,055 | 1,033 | 1.0 |
| Copying 800 × 600 pixels to the screen | 68 | 64 | 1.1 |
| Listing System32 | 669 | 680 | 1.0 |
| Starting and ending a program | 15,187 | 10,334 | 1.5 |
| Creating, writing and deleting a small file | 166 | 95 | 1.7 |
| Reading a registry value | 17 | 6 | 2.9 |
| Writing 16 MB to disk | 27,353 | 9,564 | 2.9 |
| First touch of a page | 3.2 | 1.1 | 3.0 |
| Creating and closing a window | 4,032 | 1,153 | 3.5 |
| Allocating and freeing 64 KB | 16 | 3.3 | 4.8 |
| A message to another process and back | 43 | 6.1 | 7.1 |
| A message to another thread and back | 14 | 1.3 | 11 |
| Starting and ending a thread | 728 | 38 | 19 |
| A system call | 3.2 | 0.15 | 22 |
| Reading 16 MB from the file cache | 18,176 | 688 | 26 |

What a program does by itself runs at full speed. The permanent cost is the
crossing between a program and the kernel: macOS takes about 1.6 µs to enter
and leave the VM, where a normal kernel needs a small fraction of that. So
tasks made of many small calls are slower. File reads are not at their floor:
18 ms for 16 MB is work still to do.

Before this work, on the same benchmark: a line of text took 537 µs, a window
414,142 µs (the first one), a small file 2,684 µs, a thread 2,233 µs, and
reading 16 MB 2.2 s.

## Start-up

`/usr/bin/time -p tools/liberoxs cmd /c "echo hello" < /dev/null`, from
starting the process to `cmd` exiting:

| | seconds |
|---|---|
| Start of the speed work | 15.0 |
| Memory in whole 16 KiB groups | 9.2 |
| The interrupt mask in memory | 8.1 |
| Keys by interrupt, network | 8.0 |
| Copies, drawing and system registers without faults (now) | 3.2 |

PowerShell 7 (`tools/liberoxs --pwsh -Command ...`, already on the disk):
about 8 s in all (one run), 26 s before. The desktop (`--desktop`, first
start of a new disk) is on screen between 6 and 9 s after the start.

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
| Drawing without faults (now, one run) | 7 / 16 ms | 16 / 35 ms |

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

## Timers

A PowerShell loop of `[Threading.Thread]::Sleep(10)`: each takes about 19 ms
(1,500 in 27.4 s), close to Windows' usual timer granularity.
`Start-Sleep -Milliseconds 500` takes 515–1,070 ms.

## Network

A 64 MB file from a web server on the Mac's own network address, read by
PowerShell's `HttpClient` and thrown away (`CopyTo([IO.Stream]::Null)`): 2.2–2.9
MB/s over six runs. Saved to `X:` with `Invoke-WebRequest -OutFile`: 1.2 MB/s.
After the speed work (23 Dec, three
downloads from the Mac itself, in memory): 3.9–4.2 MB/s. Windows is busy the
whole time. Ping to the router: under 1–2 ms; to example.com:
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
| `LIBEROXS_WFI_NOSPIN=1` | Sleep at once in `wfi`, without the first 2 ms of waiting |
| `LIBEROXS_NOPATCH=1` | Leave the kernel's privileged instructions as they are, so each one traps |
| `LIBEROXS_RAM=N` | Windows' memory in MiB (2048 unless set) |
| `LIBEROXS_DROP_ALL=1` | Drop every mirror on an address-space switch, as before |
| `LIBEROXS_KEYTIMES=1` | With `LIBEROXS_TYPE`: each key's times |
| `LIBEROXS_CHECK=1` | After every TLB invalidation and register write, check every mirror against the kernel's page tables (slow) |
| `LIBEROXS_SHOWMISSING=1` | More detail on accesses done one by one |
