# LiberNT's tests on liberoxs

**Now, on LiberNT `5420fca27a` (28 Dec 2026): 4,333 of 4,500 pass**, run once and the failures once more with File
Explorer started. On `630b088994` (25 Dec 2026) it was 3,902 of 4,113. The tables below are the fuller look at the
version before that.

Twelve that did not fail before fail now, accepted for this update:

- `d3d12` blend_rules, composition, shared_shapes and `dcomp` visual_tree_d3d12_composition were skipped before, as
  there was no Direct3D 12 device.
- `ucrtbase` exp_pow_status is stricter now; the version before fails more of it.
- `winrt` ToastHistory is a race in the test: repeated six times on each, the version before failed all six, this one four.
- The other six are steps back in LiberNT ([upstream-bugs.md](upstream-bugs.md)).

`dxgi` `no_compositor` and one check of `render_stop`, both new, fail because of how we show Direct3D windows
([gpu.md](gpu.md)). The tests start with code page 437: a program in a pipe gets UTF-8 from liberoxs, and `msvcrt`
`secure_consoleinput` waits for ever with it.

Run 24 Dec 2026: every test of every `*_apitest.exe` (235 programs, 4,105 tests), then each failure again on plain LiberNT
(the same source and tests, built without `LIBEROXS`) in QEMU on the same Mac.

| | Tests |
|---|---|
| Passed on liberoxs, first run | 3,851 |
| Did not pass, first run | 254 |
| Fixed since: four that stopped Windows (below) | 4 |
| Not passing after that and a second run of the main suites (a few pass one run and not the next) | 253 |
| Of those, **pass when File Explorer is running** first, as in a desktop | 38 |
| Still not passing | 215 |
| Of those, pass on plain LiberNT, so **ours** | 41 |
| Of ours, two hangs in OpenGL and one in DirectDraw, fixed since ([gpu.md](gpu.md)): **ours then** | 38 |
| Since: three fixed, and `dosdev` turned out to be the way of running it (below): **ours now** | 34 |

The first run had no desktop. The shell's file change notices, among others, are served by File Explorer, so those tests
could not pass; that was the way of running them, not a fault.

The comparison with plain LiberNT is rough: in QEMU the tests ran during setup, with no GPU; on liberoxs from a folder
shared as `M:`. Some of the list below is hardware that liberoxs does not have (ACPI and PCI devices, USB, firmware,
the registers a kernel in a Mac process cannot read). The rest has not been looked into.

## What stopped Windows, and is fixed (24 Dec 2026)

- `gdi32` `CreateBitmap`, `CreateBitmapIndirect`: a speed change of ours touched every page of a new bitmap, also one of
  gigabytes.
- `ntdll` `NtRaiseException`: a refused exception made the kernel write through a null pointer.
- `user32` `LayeredWindowAlpha`: a 30,000 x 30,000 see-through window. Windows promised memory for it that it cannot
  give such pictures, then ran out while drawing. Now it refuses, as the test expects.

The page file itself works: a program used 3 GB on a 2 GB Windows and read all of it back.

## Ours to look at

| Program | Tests |
|---|---|
| `explorer` | StartSearchCommand |
| `kernel32` | ConsoleCharInput, ConsoleVirtualTerminal, ProcessorFeatures, SystemFirmwareAcpi |
| `ntdll` | ImageRelocation, NtQuerySystemEnvironmentValue, NtQuerySystemInformation, NtSystemInformation, SystemTimeAtBoot |
| `opengl32` | wgl_front_facing (wants OpenGL 3.2; we give 2.1), wgl_quiet_init (Zink's warning is text where none may be), wgl_render (clipping planes without a shader do nothing) |
| `psapi` | QueryWorkingSetEx |
| `setupapi` | AcpiDeviceCapabilities, DisableableParents, HostBridgeStart, PciDeviceIds, ProcessorDeviceIds |
| `shlwapi` | PathFindOnPath |
| `usbclass` | Devices |
| `usbhub` | HcdClientIoctls |
| `user32` | AttachThreadInput, RegisterHotKey, desktop |
| `win32u` | NtGdiDeleteObjectApp |
| `winrt` | DateTimeFormatting |

## Understood (24 Dec 2026)

- `kernel32` `dosdev` takes the drive letter `M:` for its own use, where the folder shared for the tests is. With the folder
  taken off that letter it passes.
- `ntdll` `ImageRelocation` wants the address `0x180000000`, where a program here can have nothing: from 4 GB to 512 GB is
  the Mac process's, all but `0x140000000`-`0x150000000`. A library linked for such an address, the usual one for 64-bit DLLs,
  is moved; one that cannot move does not load.
- `psapi` `QueryWorkingSetEx` finds a page in memory that was never touched: pages are brought in by fours, as the Mac's are
  16 KB. Meant so.
- `shlwapi` `PathFindOnPath`: the user's search path names a `WindowsApps` folder that does not exist, which changes the error.

Fixed with them: the shared folder can be opened as a drive (`\\.\M:`); what `MEM_RESET` marked is no longer unmarked by
pages brought in ahead; our two graphics libraries are on the list of system images. Found on the way: in a terminal,
`APPDATA` and `LOCALAPPDATA` were SYSTEM's folders while the program ran as Administrator. A program that stored settings
there before will not find them now; they are under `C:\Windows\system32\config\systemprofile\AppData`.

## Looked into again (25 December 2026)

Fixed: `ntdll` `SystemTimeAtBoot` (the boot time less its bias was off by the Mac's time zone), `kernel32`
`ProcessorFeatures` and `ntdll` `NtSystemInformation` (registers and cache sizes that Windows reads and got as zero).

Not faults of ours:

- `user32` `desktop`, `AttachThreadInput`, `RegisterHotKey`, `explorer` `StartSearchCommand`, `kernel32`
  `ConsoleCharInput` and `ConsoleVirtualTerminal` pass when run by a program on the desktop. The test run starts them
  from a terminal, which is a service's session, as over SSH.
- `win32u` `NtGdiDeleteObjectApp`: the test takes a kernel address that is not "negative" for none. Ours are in the low
  half, the Mac process's.
- `winrt` `DateTimeFormatting`: wants a time zone near UTC; its date is already 1 March east of UTC+11.

The last unexplained ones (25 December 2026):

- Fixed: `kernel32` `FindFiles` and `ntdll` `BootLog` pass, and `NtQuerySystemInformation` has its boot entry's name.
  Windows' file system filter manager (`fltmgr`) and network path provider (`mup`) had never started: the host loads
  the drivers that start with Windows from a list of its own, which lacked them.
- Pass as SYSTEM (`--system`), and need its rights: `crypt32` `SystemStoreLowIntegrity`, `sandbox` `AppContainer`.
- `fltlib` `FilterCreate`: 1 failure left of 3. It looks for `FileInfo`, a filter Windows has and LiberNT does not.
- `advapi32` `ServiceNetwork`, `iphlpapi` `GetExtendedTcpTable`: LiberNT's TCP table
  ([upstream-bugs.md](upstream-bugs.md)).
- `libernt` `setupfont`: wants a list on Setup's first page, which now has drop-down boxes; from a terminal it
  reads a screen that is not there. Text on the desktop is smoothed.
- `ntdll` `NtQuerySystemEnvironmentValue`: asks for the firmware's variables; there is no firmware here.
- `ntdll` `NtQuerySystemInformation`, what is left: 16 page faults for 64 new pages. Memory comes four pages at a
  time, as the Mac's pages are 16 KB.

## How to run it again

`tests/check.py quick` (a few minutes) or `full` (an hour more, with LiberNT's tests against
`tests/libernt/baseline.tsv`); the latter needs a build with `ENABLE_ROSTESTS=TRUE`, which an update
([updating.md](updating.md)) makes by itself. `tests/sandbox.py` (a second) checks the sandbox around the kernel,
and `tests/rules.py DISK` (a minute) the rules an environment can have; both are part of `quick` and `full`.
