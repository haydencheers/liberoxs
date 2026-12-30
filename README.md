# liberoxs

**An NT kernel running in macOS user space**, with the Windows programs that go with it.

liberoxs loads the kernel of [LiberNT](https://github.com/LiberNT/LiberNT), a fork of ReactOS, into an ordinary,
unprivileged Mac process and runs it there, the way [linoxs](https://github.com/haydencheers/linoxs) runs the Linux
kernel. The kernel is not inside a virtual machine. Windows *programs* run in a small Hypervisor.framework VM with
no operating system in it, so that their system calls reach the kernel. No Windows, no licence, no installation,
no kernel extension.

**Status: research project.** Arm64 and Intel Windows programs. Expect things to
break; no support is promised.

> **Disclaimer: use it at your own risk.** There is no guarantee that liberoxs is stable, or that it is free from
> memory corruption or data corruption. Programs or Windows may crash or hang, and files may be damaged or lost,
> on its disk and in any Mac folder you share with it. Don't keep the only copy of anything you care about where
> liberoxs can write. It comes with no warranty (see the [licence](LICENSE)).

This project was written by an AI (Claude) under the direction of its owner,
who is not a systems programmer. Bugs found in other projects along the way
are written up in [docs/upstream-bugs.md](docs/upstream-bugs.md), but not
reported upstream.

liberoxs is not LiberNT, and it is not affiliated with or endorsed by the
LiberNT project, ReactOS or Microsoft. It uses LiberNT's sources with changes
of its own; see [NOTICE.md](NOTICE.md) for what that means for the name.

![The desktop of the liberoxs build in a Mac window: Explorer showing the
system drive](docs/first-desktop.png)

## What works

- Windows starts and runs a command in under 2 s on Apple silicon (M4 Pro); the
  desktop is up in under 10 s. With `--core`, which leaves out services and the logon, a
  command takes about 0.7 s, starting Windows included.
- Programs compute and draw at about the speed of the same LiberNT in a virtual machine (QEMU). System calls
  and messages between programs are slower, system calls up to about 15 times
  ([docs/performance.md](docs/performance.md)). Nothing has been compared with Microsoft's Windows.
- `cmd.exe` and command-line programs run in your Mac terminal, which is their
  console.
- Windows programs as Mac apps: `--app notepad` shows each window as one of the Mac's, with the program's
  name and icon in the Dock. Keep the icon there to start the program with a click.
- An app, Liberoxs Manager, to do it all without a terminal: open the desktop or a program from a list, and make, copy,
  update and remove environments. It is in the menu bar too.
- Named environments, made when you want one: each is a Windows with its own disk, programs and accounts. Several can run at
  the same time, each with one desktop and up to 15 more terminals.
- Several terminals can use one running Windows: run the same environment again in another. Each has a
  console of its own, and with the desktop open it is the desktop's user. Joining takes a moment, not a start.
- The desktop runs in a Mac window, with the keyboard and mouse: a real logon
  with a user profile, wallpaper and theme. Programs such as Notepad and File
  Explorer run in it, or one by itself (`--window`). A typed key typically shows on screen within 10 ms.
- The window behaves like a Mac app's: resize it or make it fill the screen, and Windows' screen
  takes its exact size. It has a Dock icon and a menu bar, the Mac draws the pointer, and
  closing it (or Cmd+Q) shuts Windows down properly. Restart starts Windows again.
- Copy and paste text, pictures and files both ways
  (`--no-clipboard` keeps the two apart). Drop files on the window to copy them into Windows or
  open them in a program. Web addresses open in the Mac's browser until Windows has one of its own.
- Windows' keyboard layout follows the Mac's, for about 60 layouts.
- A Mac folder appears as a Windows drive (`--share DIR`, drive `M:`), read and
  written in place.
- PowerShell 7 and .NET run (`--pwsh`), typed into in your terminal, line
  editor included. PowerShell is downloaded separately.
- Graphics on the Mac's GPU: Vulkan, OpenGL 3.3 and Direct3D 9 to 11, for Arm and
  Intel programs. The games 0 A.D. and osu! play ([docs/gpu.md](docs/gpu.md)).
- Networking: Windows is a computer behind a router (libslirp), reaching
  the internet through the Mac's own connections, so the Mac's VPN and DNS
  apply. `ping`, DNS, and HTTP and HTTPS from PowerShell work. Downloads run at
  over 50 MB/s from a nearby server. Nothing can connect in to Windows unless
  you publish a port (`--publish 8080:80`, for this Mac only unless you say
  otherwise).
- Firefox for Arm browses the web: a page is on screen about 4 s after starting
  liberoxs (8 s the first time). Tried on a handful of sites. VP9 video
  plays up to 1080p at 60 frames a second without dropped frames; YouTube and
  downloads have not been tried.
- Visual Studio Code for Arm: editing, its terminal, several windows, drawn by the Mac's GPU
- Microsoft Edge for Arm, also on the GPU, but only unpacked by hand: its installer crashes
- Sound: what Windows plays comes out of the Mac's current output, with
  Windows' own volume control.
- Microphone: Windows programs record from the Mac's current input. It is open
  only while a program records, and macOS asks you first. Tried with a test tone
  in place of the microphone; not yet with a real one.
- Windows' kernel runs in macOS' sandbox: a program that breaks out of Windows still cannot read your other files or
  start programs on the Mac ([docs/architecture.md](docs/architecture.md)). One more wall, not a promise.
- An environment can have rules: no network, the Mac's files to read only, a clipboard of its own
  ([docs/using.md](docs/using.md)).
- Windows' clock and time zone are the Mac's, also after the Mac has slept.
- Of the 330 `kernel32_apitest` tests that report a result, 321 pass with no
  failures. What else was run, and what still fails, is in [docs/tests.md](docs/tests.md).

## What doesn't (yet)

- Direct3D 12 on the GPU: the processor draws, slowly. Firefox draws WebGL on the GPU, pages by processor.
- Intel programs run (Python 3.15, Java 21, the Go compiler, the game 0 A.D.),
  but no real 32-bit x86 software has been tried.
- Without a desktop, terminals and `--window` run as Windows' user, but as SYSTEM when that user has a password
  (`--login` asks for it, in terminals only) and before the desktop's first start.
- YouTube, downloads in a browser and long sessions have not been tried.

## Why

- **Quick to start and light.** Seconds to start. Windows' memory is the process's memory, which macOS fills in only
  where it is used.
- **Integrated at the edges.** The terminal, Mac folders and the
  clipboard, while inside, Windows behaves like Windows.
- **Open.** Everything is under the GPL. Nothing in it comes from Microsoft.
- **An experiment.** Can an NT kernel live as an ordinary user-space process?
  It can.

If you need to run real Windows software reliably, use Parallels, UTM with
Windows 11, or CrossOver. liberoxs is a different experiment.

## Using it

```sh
tools/liberoxs --env dev --new                     # make an environment, a Windows of your own
tools/liberoxs --env dev                           # cmd.exe in this terminal
tools/liberoxs --env dev --desktop                 # the Windows desktop in a Mac window
tools/liberoxs --env dev --window notepad.exe      # one program in a Mac window
tools/liberoxs --env dev --share ~/folder          # with a Mac folder as drive M:
tools/liberoxs --envs                              # the environments there are
tools/liberoxs --manager                           # an app for all of this
```

Everything else is in **[Using liberoxs](docs/using.md)**.

## Documentation

| | |
|---|---|
| [Set up and build](docs/getting-started.md) | What you need and how to build it |
| [Using liberoxs](docs/using.md) | Starting Windows, windows, files, network, environments, disks |
| [Design](docs/design.md) | The decisions and why |
| [Architecture](docs/architecture.md) | How each part works |
| [How fast](docs/performance.md) | Measurements, against LiberNT in QEMU |
| [Graphics](docs/gpu.md) | Drawing on the Mac's GPU |
| [Tests](docs/tests.md), [plan](docs/plan.md), [updating LiberNT](docs/updating.md) | The state of the work |

## How it works, in short

- **One Mac process** (`build/kstart`) loads the NT kernel, the HAL and the boot drivers into its own memory and
  runs them on Mac threads, at the ordinary user level.
- **Privileged work** is rewritten at load time or emulated by the host: system registers, the timer, interrupts and
  TLB maintenance.
- **Memory.** Windows' RAM is a block of the process's memory. Kernel addresses are mirrored into the Mac's address
  space; programs' memory is not, and is looked up in a software TLB.
- **Programs** run in one Hypervisor.framework VM with no kernel. System calls and faults return to the NT kernel.
- **Processors.** Each Windows processor is a Mac thread with a virtual CPU (two by default).
- **Devices** are small NT drivers that call the host.
- **Separate Mac programs** show the window, play sound and draw on the GPU.

## The LiberNT fork

- liberoxs pins a LiberNT commit (`UPSTREAM`) and keeps its changes as a patch
  series (`patches/libernt/`, small hooks in LiberNT's files) plus new files
  (`overlay/libernt/`).
- The aim is to stay as close to upstream as possible. `tools/upstream.sh`
  applies the patches and saves them.
- Moving to a newer LiberNT is done by an AI session with `tools/sync.sh`,
  following [docs/updating.md](docs/updating.md).

## Licence

liberoxs is under GPL-3.0-or-later ([LICENSE](LICENSE)). LiberNT is under
GPL-3.0; code it took from ReactOS is under GPL-2.0-or-later. PowerShell is not
included: it is MIT-licensed and downloaded separately. Details, and LiberNT's
trademark terms: [NOTICE.md](NOTICE.md).
