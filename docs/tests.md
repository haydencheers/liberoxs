# LiberNT's tests on liberoxs

Run 24 Dec 2026: every test of every `*_apitest.exe` (235 programs, 4,105 tests), then each failure again on plain LiberNT
(the same source and tests, built without `LIBEROXS`) in QEMU on the same Mac.

| | Tests |
|---|---|
| Passed on liberoxs, first run | 3,851 |
| Did not pass, first run | 254 |
| Fixed since, all four of which had stopped Windows (below) | 4 |
| Pass on plain LiberNT, so **ours** | 66 |
| The rest: fail on plain LiberNT too, wholly or partly | 184 |

Read it with care: the two runs do not differ only in liberoxs. In QEMU the tests ran during setup, with no GPU; here they
ran from a folder shared as `M:`. Some of the list below is hardware that liberoxs does not have (ACPI and PCI devices, USB,
firmware, the registers a kernel in a Mac process cannot read).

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
| `comctl32` | StatusBarHeight |
| `crypt32` | SystemStoreLowIntegrity |
| `ddraw` | PrimaryBltLatency (stops Windows or hangs) |
| `explorer` | StartSearchCommand |
| `fltlib` | FilterCreate |
| `httpapi` | chunked |
| `iphlpapi` | GetExtendedTcpTable |
| `kernel32` | ConsoleCharInput, ConsoleVirtualTerminal, DeviceIoControl, FindFiles, ProcessorFeatures, SystemFirmwareAcpi, SystemImageCatalog, dosdev |
| `libernt` | setupfont |
| `lnttheme` | lntscrim, lntsettings |
| `ntdll` | BootLog, ImageRelocation, NtAllocateVirtualMemoryReset, NtQuerySystemEnvironmentValue, NtQuerySystemInformation, NtSystemInformation, SystemTimeAtBoot |
| `opengl32` | wgl_front_facing, wgl_quiet_init, wgl_render (stops Windows or hangs), wgl_streaming (stops Windows or hangs) |
| `psapi` | QueryWorkingSetEx |
| `sandbox` | AppContainer |
| `setupapi` | AcpiDeviceCapabilities, DisableableParents, HostBridgeStart, PciDeviceIds, ProcessorDeviceIds |
| `shell32` | FolderOpenNewWindow, FolderViewDuplicateItems, SHChangeNotify, SHChangeNotifyBroker, SHChangeNotifyLocalized, SHChangeNotifyShortPath, SHChangeNotifyWatch |
| `shlwapi` | PathFindOnPath |
| `systemsettings` | EaseOfAccessLink, SettingsControls |
| `tcpip` | fragment_order, fragment_reassembly |
| `usbclass` | Devices |
| `usbhub` | HcdClientIoctls |
| `user32` | AttachThreadInput, CloseWindow, ImeWindowZOrder, IsTopLevelWindow, RegisterHotKey, SetWindowPosOwnerTree, ShellHookShowActive, WindowPosInsertAfter, WndProc, desktop |
| `virtdisk` | ShellMount, UdfBridge, VirtDiskHost |
| `win32u` | NtGdiDeleteObjectApp |
| `winrt` | DateTimeFormatting |

## How to run it again

The runners are in `build/apt/` (not in the repository): `run.py` on liberoxs, `q/qemu.py` on plain LiberNT. They need
a build with `ENABLE_ROSTESTS=TRUE`; turn it off again afterwards.
