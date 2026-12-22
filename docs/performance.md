# How fast liberoxs is

All figures were measured on 22 Dec 2026 on an Apple M4 Pro with 24 GB and
macOS 26.7.3, with the debug build of LiberNT that liberoxs uses. They are
single machines and small samples (two to four runs each), so read them as
rough. How each was measured is given with it.

## Start-up

`/usr/bin/time -p tools/liberoxs cmd /c "echo hello" < /dev/null`, from
starting the process to `cmd` exiting:

| | seconds |
|---|---|
| Start of the speed work | 15.0 |
| Memory in whole 16 KiB groups | 9.2 |
| The interrupt mask in memory | 8.1 |
| Now | 8.0 |

PowerShell 7 (`tools/liberoxs --pwsh -Command ...`, already on the disk):
about 26 s in all, so about 17 s for PowerShell itself to start.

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
| Idle sleep, and keys by interrupt (now) | 8 / 41–46 ms | 17–23 / 82–87 ms |

The worst cases now are a few keys per run.

## An idle desktop

`/usr/bin/time -p env LIBEROXS_GUI=headless LIBEROXS_TIMEOUT=40 tools/liberoxs
--desktop`: 40 s with Explorer up and nothing happening (the first few seconds
are start-up).

| | CPU time in the process's own code (user) | in macOS for it (sys) |
|---|---|---|
| Idle loop waiting 100 µs at a time | 15.7 s | 10.1 s |
| Sleeping until the next timer (now) | 6.9 s | 10.2 s |

## Timers

A PowerShell loop of `[Threading.Thread]::Sleep(10)`: each takes about 19 ms
(1,500 in 27.4 s), close to Windows' usual timer granularity.
`Start-Sleep -Milliseconds 500` takes 515–1,070 ms.

## Network

A 64 MB file from a web server on the Mac's own network address, read by
PowerShell's `HttpClient` and thrown away (`CopyTo([IO.Stream]::Null)`): 2.2–2.9
MB/s over six runs. Saved to `X:` with `Invoke-WebRequest -OutFile`: 1.2 MB/s.
Windows is busy the whole time, and the cost is the one in the next section:
about 23 million memory accesses done one by one, here in network buffers and
the disk driver's copies. Ping to the router: under 1–2 ms; to example.com:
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

What costs most now: TLB invalidations, which must trap (they tell the host
what changed), and win32k's session memory, which is dropped when Windows
switches to the System process and back.

## Settings for comparing

| Variable | What it does |
|---|---|
| `LIBEROXS_WFI_SPIN=1` | The old idle loop: wait 100 µs and return |
| `LIBEROXS_WFI_NOSPIN=1` | Sleep at once in `wfi`, without the first 2 ms of waiting |
| `LIBEROXS_DROP_ALL=1` | Drop every mirror on an address-space switch, as before |
| `LIBEROXS_KEYTIMES=1` | With `LIBEROXS_TYPE`: each key's times |
| `LIBEROXS_CHECK=1` | After every TLB invalidation and register write, check every mirror against the kernel's page tables (slow) |
| `LIBEROXS_SHOWMISSING=1` | More detail on accesses done one by one |
