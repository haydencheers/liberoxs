# liberoxs

Windows programs on a Mac, with an NT kernel running as an ordinary macOS
process.

liberoxs runs the kernel of [LiberNT](https://github.com/LiberNT/LiberNT), a
fork of ReactOS, directly on your Mac, the way
[linoxs](https://github.com/haydencheers/linoxs) runs the Linux kernel. Windows
programs run inside a small Hypervisor.framework VM that the kernel controls.
There is no virtual machine with its own firmware, no Windows licence and no
installation: Windows starts in about a second.

**Status: research project.** Arm64 and Intel Windows programs. Expect things to
break; no support is promised.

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
- Programs compute and draw at about the speed of LiberNT in QEMU. System calls
  and messages between programs are slower, system calls up to about 15 times
  ([docs/performance.md](docs/performance.md)).
- `cmd.exe` and command-line programs run in your Mac terminal, which is their
  console.
- Windows programs as Mac apps (a trial): `--app notepad` shows each window as one of the Mac's, with the program's
  name and icon in the Dock. Keep the icon there to start the program with a click.
- An app, Liberoxs Manager, to do it all without a terminal: open the desktop or a program from a list, and make, copy,
  update and remove profiles.
- Separate environments (profiles): `--env NAME` is a Windows with its own disk, programs and accounts. Several can run at
  the same time, each with one desktop and up to 15 more terminals.
- Several terminals can use one running Windows: run `tools/liberoxs` again in another. Each has a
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
- Graphics on the Mac's GPU: Vulkan, OpenGL 2.1 and Direct3D 9, for Arm and Intel
  programs. The game 0 A.D. plays ([docs/gpu.md](docs/gpu.md)).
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
- Sound: what Windows plays comes out of the Mac's current output, with
  Windows' own volume control.
- Microphone: Windows programs record from the Mac's current input. It is open
  only while a program records, and macOS asks you first. Tried with a test tone
  in place of the microphone; not yet with a real one.
- Windows' clock and time zone are the Mac's, also after the Mac has slept.
- Of the 330 `kernel32_apitest` tests that report a result, 321 pass with no
  failures. What else was run, and what still fails, is in [docs/tests.md](docs/tests.md).

## What doesn't (yet)

- Direct3D 10, 11 and 12; OpenGL beyond 2.1.
- Intel programs run (Python 3.15, Java 21, the Go compiler, the game 0 A.D.),
  but no real 32-bit x86 software has been tried.
- Without a desktop, terminals and `--window` run as Windows' user, but as SYSTEM when that user has a password
  (`--login` asks for it, in terminals only) and before the desktop's first start.
- YouTube, downloads in a browser and long sessions have not been tried.

## Why

- **Fast and light.** Seconds to start. Windows' memory is a block of the
  process's memory, which macOS fills in only where it is used.
- **Integrated at the edges.** The terminal, Mac folders and the
  clipboard, while inside, Windows behaves like Windows.
- **Open.** Everything is under the GPL. Nothing in it comes from Microsoft.
- **An experiment.** Can an NT kernel live as an ordinary user-space process?
  It can.

If you need to run real Windows software reliably, use Parallels, UTM with
Windows 11, or CrossOver. liberoxs is a different experiment.

## Using it

```sh
tools/liberoxs                   # cmd.exe in this terminal
tools/liberoxs cmd /c dir C:\\   # one command; exits with its exit code
tools/liberoxs --share ~/folder  # a Mac folder as drive M:
tools/liberoxs --desktop         # the Windows desktop in a Mac window
tools/liberoxs --window notepad.exe   # one program in a Mac window
tools/liberoxs --no-clipboard --desktop  # the Mac's clipboard stays apart
tools/liberoxs --screen full --desktop   # the whole Mac screen; or a size, such as 1600x900
tools/liberoxs --pwsh            # PowerShell 7 (unpacked in build/pwsh)
tools/liberoxs --update          # newer Windows files on your disk; the rest stays
tools/liberoxs --compact         # give the room of deleted files back to the Mac
tools/liberoxs --env work --desktop   # another, separate Windows, made when first used
tools/liberoxs --manager         # the app for all of this: build/Liberoxs Manager.app, which can stay in the Dock
tools/liberoxs --set cpus=4 --set memory=4 --set disk=128   # processors, GB of memory and of disk; kept
tools/liberoxs --envs            # the ones there are
tools/liberoxs --fresh           # start again from the built disk image: erases your disk
```

Close the window or choose Shut down to end the desktop; close it a second time to stop at once.
Ctrl+] stops liberoxs in the terminal it was started from; in one that joined, it only leaves. Windows' disk (`C:`, 64 GB)
keeps its changes in `build/disk.img`, which takes room on the Mac only for what is on it (about 1 GB when new).
A disk made before 23 December 2026 stays as it was: `X:`, 3 or 4 GB. Only a new one (`--fresh`) is `C:`.

**[Set up and build](docs/getting-started.md)** ·
**[How it works](docs/architecture.md)** ·
**[Tested](docs/tests.md)** ·
**[How fast](docs/performance.md)** ·
**[The plan](docs/plan.md)**

## How it works, in short

- **One Mac process** (`build/kstart`) loads the LiberNT kernel, the HAL and the
  boot drivers into its own memory and runs them on a Mac thread.
- **The kernel runs unprivileged.** The host rewrites most of its privileged
  instructions when it loads the kernel (system registers become memory) and
  emulates the rest: the timer and TLB maintenance.
- **Memory.** Windows' physical memory is a block of the process's memory.
  Kernel addresses are mirrored into the Mac's address space in 16 KiB groups
  (the Mac's page size; Windows uses 4 KiB pages). Accesses that can't be
  mirrored are emulated one at a time.
- **User mode.** Windows programs run in a Hypervisor.framework VM on the same
  thread. System calls and page faults return to the kernel.
- **Threading.** Windows has two processors (`--set cpus=N` changes it). Each is one
  Mac thread with its own virtual CPU. Helper threads provide the timer, the
  screen and the window's input.
- **Devices** are small LiberNT drivers that talk to the host: an interrupt
  controller, the keyboard and mouse (by interrupt), the Mac-folder drive, the
  console (`lxcon`), the screen and the disk (an image file).
- **lxview** is a separate small Mac app that shows the Windows screen and
  sends it the keyboard and mouse. **lxagent** is a small program in Windows for
  what needs one there: the clipboard, files, the size of the screen.

Details: [docs/architecture.md](docs/architecture.md).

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
