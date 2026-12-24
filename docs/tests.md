# LiberNT's tests on liberoxs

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
| Of ours, two hangs in OpenGL and one in DirectDraw, fixed since ([gpu.md](gpu.md)): **ours now** | 38 |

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
| `advapi32` | ServiceNetwork |
| `crypt32` | SystemStoreLowIntegrity |
| `explorer` | StartSearchCommand |
| `fltlib` | FilterCreate |
| `iphlpapi` | GetExtendedTcpTable |
| `kernel32` | ConsoleCharInput, ConsoleVirtualTerminal, DeviceIoControl, FindFiles, ProcessorFeatures, SystemFirmwareAcpi, SystemImageCatalog, dosdev |
| `libernt` | setupfont |
| `ntdll` | BootLog, ImageRelocation, NtAllocateVirtualMemoryReset, NtQuerySystemEnvironmentValue, NtQuerySystemInformation, NtSystemInformation, SystemTimeAtBoot |
| `opengl32` | wgl_front_facing (wants OpenGL 3.2; we give 2.1), wgl_quiet_init (Zink's warning is text where none may be), wgl_render (clipping planes without a shader do nothing) |
| `psapi` | QueryWorkingSetEx |
| `sandbox` | AppContainer |
| `setupapi` | AcpiDeviceCapabilities, DisableableParents, HostBridgeStart, PciDeviceIds, ProcessorDeviceIds |
| `shlwapi` | PathFindOnPath |
| `usbclass` | Devices |
| `usbhub` | HcdClientIoctls |
| `user32` | AttachThreadInput, RegisterHotKey, desktop |
| `win32u` | NtGdiDeleteObjectApp |
| `winrt` | DateTimeFormatting |

## How to run it again

The runners are in `build/apt/` (not in the repository): `run.py` on liberoxs, `shell.py` again with a desktop,
`q/qemu.py` on plain LiberNT. They need
a build with `ENABLE_ROSTESTS=TRUE`; turn it off again afterwards.
