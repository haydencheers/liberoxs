# Using liberoxs

liberoxs runs an NT kernel in macOS user space: Windows starts as an ordinary program on your Mac
([design.md](design.md)). Build it first ([getting-started.md](getting-started.md)). Run these from the liberoxs
folder.

## Environments

A Windows here is an **environment**: it has a name, and its own disk, programs and accounts. You make it, use it
and remove it. There is no default one.

```sh
tools/liberoxs --env dev --new                     # make it (Windows sets itself up, once)
tools/liberoxs --env test --from dev --new         # a copy (dev must be shut down)
tools/liberoxs --envs                              # the ones there are
tools/liberoxs --env test --remove                 # into the Mac's Trash
```

Several can run at the same time. They are kept in `~/.liberoxs/envs/`, outside the liberoxs folder, with the icons
of programs kept in the Dock and PowerShell beside them (`LIBEROXS_HOME` names another folder).

**Liberoxs Manager** does all this by clicking: `tools/liberoxs --manager`. It is in the menu bar too: which environments
run, their desktop, a Command Prompt, and Shut Down. It stays there when its window is closed, until you quit it; Windows
goes on after that.

## Starting Windows

```sh
tools/liberoxs --env dev                        # cmd.exe in this terminal
tools/liberoxs --env dev cmd /c ver             # one command; exits with its exit code
tools/liberoxs --env dev --core cmd /c ver      # starts faster: no services, no logon, no disk check
tools/liberoxs --env dev --desktop              # the desktop, in a Mac window
tools/liberoxs --env dev --window notepad.exe   # one program, on Windows' screen in a Mac window
tools/liberoxs --env dev --app notepad          # each Windows window is a Mac window
```

Changes stay on the environment's disk. The first `--desktop` opens LiberNT's Setup wizard; cancel it to use the
desktop. In the rest of this page, `dev` stands for your environment's name.

`--core` starts only what command-line programs need. A program that uses a Windows service gets an error.

**Ending.** Choose Shut down in Windows, or close the window (close it again to stop at once). In a terminal,
Ctrl+] stops liberoxs; changes not yet written may be lost. From elsewhere: `tools/liberoxs --env dev --stop` (programs can
ask about unsaved work) or `--stop --now`.

With `--app`, `explorer` opens File Explorer's folder window on its own. Started as `explorer.exe` itself, with no
desktop open, Windows' Explorer would make itself the desktop and bring the taskbar.

## Terminals

Run `tools/liberoxs` again while Windows is up and that terminal joins it, with a console of its own (up to 15
more). With the desktop open it is the desktop's user. There, Ctrl+] only leaves.

When output is not a terminal (`| grep`, `> file`), the program gets ordinary pipes.

A terminal or `--window` runs as Windows' user, in their folder. If that user has a password it runs as SYSTEM
instead; `--login` asks for the password (terminals only), and `--system` always runs as SYSTEM.

## The window

- **Size.** Windows gets the largest usual size that fits your screen. `--screen 1600x900` picks one, `--screen full`
  takes the whole screen. Resizing the window changes Windows' screen. Ctrl+Cmd+F is full screen.
- **Sharpness.** On a Retina screen Windows gets the real pixels and draws at 200%. `LIBEROXS_SHARP=1` gives one
  Windows pixel for each Mac point: coarser, and a quarter as much to draw. `LIBEROXS_SCALE=150` changes how large
  Windows draws.
- **A game.** `--window` with the program's path, `--screen full`.

**`--app`** shows no Windows screen. Each program is a Mac app with its own name and icon; keep the icon in the
Dock to start it with a click. Ctrl+Cmd+F enlarges the window in front to the whole screen (the program draws as
many pixels as before). Quit closes the program's windows as their close buttons would.

## Between Mac and Windows

| | |
|---|---|
| Clipboard | Text, pictures and files both ways while a window is in front. `--no-clipboard` keeps them apart |
| Dropping files | Onto the window: they appear in Windows at `M:\Dropped\…`, where they are on the Mac |
| A Mac folder | `--share ~/folder` is drive `M:`, read and written in place (`LIBEROXS_SHARE_DRIVE` picks the letter) |
| Web links | Open in the Mac's browser while Windows has none of its own |
| Keyboard and clock | Follow the Mac's |
| Sound and microphone | The Mac's current output and input. macOS asks before the first recording. `LIBEROXS_SOUND=none`, `LIBEROXS_MICROPHONE=0` turn them off |

A program in Windows that can reach `M:` can change or delete what is there, unless you say `--read-only`. Share only
what it should reach.

Windows' kernel runs in macOS' sandbox: even a program that breaks into it reaches only its own disk, the shared
folder, what you drop or paste, and the network ([architecture.md](architecture.md), "The sandbox"). That is one more
wall, not a promise: do not run programs you believe to be harmful.

## Rules for an environment

For programs you trust less, take away what they do not need:

```sh
tools/liberoxs --env test --set network=off --set files=read --set clipboard=off    # for every start
tools/liberoxs --env test --no-network --read-only --no-clipboard --desktop         # for this start only
```

| | |
|---|---|
| `network=off` | No network at all. Web links do not open in the Mac's browser either: an address can carry data out |
| `files=read` | A shared folder, and files you drop, paste or open, can be read, not changed. Saving there says "access denied" |
| `clipboard=off` | The Mac's clipboard and Windows' stay apart |

`on` (`write` for `files`) takes a rule back. In Liberoxs Manager they are under Settings and in the windows for a
new environment and a copy. They can also go with `--new`. Changes count from the next start. No option or variable
of a start lifts a rule; an option for a Windows that is running is refused.

The rules are kept by the Mac's side, not by Windows. They do not cover what is inside Windows, or the
microphone (`LIBEROXS_MICROPHONE=0`; macOS asks before its first use).

## Network

Windows reaches the internet through the Mac's connections (VPN and DNS included), as a computer behind a router.
It cannot reach services on the Mac's own loopback address. Nothing reaches into Windows unless you say so:

```sh
tools/liberoxs --env dev --publish 8080:80 --desktop           # for this Mac only
tools/liberoxs --env dev --publish 0.0.0.0:8080:80 --desktop   # for other computers too
tools/liberoxs --env dev --set publish=8080:80                 # for every start
```

## Processors, memory and disk

```sh
tools/liberoxs --env dev --new --set cpus=4 --set memory=4 --set disk=128     # when it is made
tools/liberoxs --env dev --set cpus=4 --set memory=4 --set disk=128           # or later
```

2 processors, 2 GB and 64 GB unless set. Processors (1 to 8) and memory count from the next start. The disk can
only grow, and Windows must be shut down. In Liberoxs Manager they are in the
windows for a new environment and for a copy, and later under Settings.

## Looking after the disk

liberoxs is not guaranteed to be stable or free from memory and data corruption. Keep copies of anything you care
about somewhere it cannot write, including what is in a folder you `--share`. To copy your whole disk, shut Windows
down first, then:

```sh
cp -c ~/.liberoxs/envs/dev/disk.img ~/.liberoxs/envs/dev/disk.img.copy
```

Windows must be shut down for all of these.

| | |
|---|---|
| `tools/liberoxs --env dev --update` | Windows' own files as in the newest build; programs, accounts, files and settings stay. The disk as it was is kept as `disk.img.before-update` |
| `tools/liberoxs --env dev --compact` | Gives the Mac back the room of files deleted in Windows |
| `tools/liberoxs --env dev --convert` | An old `X:` disk (from before 24 December 2026) becomes a 64 GB hard disk, still `X:`. Update it first. The old one is kept as `disk.img.before-convert` |
| `tools/liberoxs --env dev --fresh` | **Erases the disk** (programs, accounts, files) and starts from the built image |

An old `X:` disk is held in memory beside what `memory=` gives Windows, so Task Manager shows more than you set
(2 GB shows as 5). It cannot grow until it is converted.

## PowerShell

Download `PowerShell-<version>-win-arm64.zip` from
[PowerShell's releases](https://github.com/PowerShell/PowerShell/releases) (7.7.1 was tested), check its SHA-256
against the release notes, then:

```sh
mkdir -p ~/.liberoxs/pwsh && unzip -q PowerShell-7.7.1-win-arm64.zip -d ~/.liberoxs/pwsh
tools/liberoxs --env dev --pwsh
```

The first time copies it onto Windows' disk, which takes a few minutes.

## When something goes wrong

- The host's messages are in `liberoxs.log` beside the disk (`~/.liberoxs/envs/NAME/`).
  `LIBEROXS_VERBOSE=1` shows them in the terminal instead.
- "Windows is from an older LiberNT": run `tools/liberoxs --env dev --update`.
- Restarting Windows ends the process and starts another; that is expected.
- What is known not to work: [plan.md](plan.md), "Known limits".

## Settings for one start

| Variable | What it does |
|---|---|
| `LIBEROXS_CPUS=N`, `LIBEROXS_RAM=N` | Processors; memory in MiB |
| `LIBEROXS_SCREEN`, `LIBEROXS_SHARP`, `LIBEROXS_SCALE` | As above |
| `LIBEROXS_TIMEOUT=N` | Stop after N seconds (`0`, the default: never) |
| `LIBEROXS_CLIPBOARD=0` | As `--no-clipboard` |
| `LIBEROXS_SOUND=none` | No sound card. `=FILE.wav`: into a file |
| `LIBEROXS_MICROPHONE=0` | No microphone. `=FILE.wav`: record that file instead |
| `LIBEROXS_NET=none` | As `--no-network` |
| `LIBEROXS_FILES=read` | As `--read-only` |

For tests and debugging:

| Variable | What it does |
|---|---|
| `LIBEROXS_GUI=headless` | Windows' screen with no Mac window |
| `LIBEROXS_SCRIPT="wait 30; click X Y; shot NAME"` | Drives mouse and keyboard; `shot` saves `build/NAME.bmp` |
| `LIBEROXS_SANDBOX=0` | Windows' kernel without macOS' sandbox, to find out whether it is to blame |
| `LIBEROXS_TYPE=text`, `LIBEROXS_TYPE_AFTER=seconds` | Types into the window |

How to run the tests: [tests.md](tests.md).
