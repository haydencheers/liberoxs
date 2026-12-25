# Setting up and building liberoxs

These are the steps used on the development Mac: an M4 Pro with 24 GB and
macOS 26.7.3. Other Apple-silicon Macs should work; Intel Macs will not (the
kernel is built for Arm64 and runs directly on the CPU).

## What you need

| | |
|---|---|
| Mac | Apple silicon, macOS 26 |
| Xcode command-line tools | `xcode-select --install`: the host is built with the Mac's `cc` |
| Homebrew packages | `brew install cmake ninja bison flex python libslirp` (LiberNT's build needs newer bison and flex than macOS has; libslirp is the network's router). For graphics on the Mac's GPU also `brew install mesa`, and `tools/gpu.sh arm64 arm64ec x86` before the image is built (`gpu.md`) |
| RosBE | LiberNT's toolchain (Clang for Windows targets), installed in `~/.local/opt/rosbe`: see step 2 |
| Disk | About 17 GB: LiberNT's sources (about 2 GB), the liberoxs build (12 GB), RosBE (2.3 GB) |

Optional: PowerShell 7 for Windows on Arm64, for `--pwsh` (step 6).

## 1. liberoxs and LiberNT's sources

```sh
git clone https://github.com/haydencheers/liberoxs.git
cd liberoxs
tools/upstream.sh fetch    # clones LiberNT into libernt/, at the commit in UPSTREAM
tools/upstream.sh apply    # a branch "liberoxs": the patches, and overlay/ copied in
```

`tools/upstream.sh status` shows the pin and how much of LiberNT liberoxs
changes.

## 2. LiberNT's toolchain

LiberNT's own installer puts RosBE in `~/.local/opt/rosbe`
([LiberNT's README](https://github.com/LiberNT/LiberNT#building-libernt-yourself)):

```sh
curl -fsSL https://raw.githubusercontent.com/LiberNT/libernt-build-toolchain/main/rosbe-unix-bootstrap.sh | sh
```

Read the script before you run it: it downloads and unpacks the toolchain.

LiberNT's build also needs Python with three packages. liberoxs keeps them in
its own environment, `build/pyenv`:

```sh
python3 -m venv build/pyenv
build/pyenv/bin/pip install mako pyyaml packaging
```

`tools/libernt-env.sh` puts RosBE, Homebrew's bison and flex, and that Python
first on the `PATH`. Source it in every shell you build LiberNT in.

## 3. Configure LiberNT for liberoxs

```sh
. tools/libernt-env.sh
cd libernt
./configure.sh -a arm64 -DLIBEROXS=1 -DOPTIMIZE=5 -DENABLE_KERNEL_UBSAN=OFF
```

`-DLIBEROXS=1` builds LiberNT's kernel for liberoxs. `-DOPTIMIZE=5` compiles with
`-O2`; LiberNT's own default is no optimisation, which is up to 18 times slower at
drawing. The two together build in their own folder,
`libernt/output-Clang-arm64-debug-liberoxs-O2`. `LIBEROXS` also makes the disk image
64 GiB instead of 1.5 GiB (a sparse file: about 1 GB on the Mac), and puts the full ICU in it. The first run fetches
the sources LiberNT's build needs (`feeds.conf`); add `--no-feeds-update` on
later runs to skip that.

## 4. Build the kernel and the disk image

```sh
cd output-Clang-arm64-debug-liberoxs-O2
ninja ntoskrnl liberntimg
```

`liberntimg` builds everything that goes on Windows' disk and writes
`LiberNT.img`. A first build takes tens of minutes. After a change to the
kernel alone, `ninja ntoskrnl` is enough; after a change to anything on the
disk, `ninja liberntimg`, then one of:

- `tools/liberoxs --update` replaces Windows' own files on your disk and keeps your
  programs, accounts, files and settings. Close Windows first. It takes well under a
  minute. It works on a copy, starts it, checks every file and only then swaps it in;
  if anything goes wrong your disk is as it was. The disk from before stays as
  `build/disk.img.before-update` until the next update that changes something; delete
  it when all is well. A new or changed default setting
  in a build reaches your disk too, unless you have changed it yourself, and files a build no longer has are removed.
  A disk from before 25 December 2026 has no note of what it was made from, so its first update only takes one.
- `tools/liberoxs --env NAME …` uses another Windows, kept apart from the first: its own disk in
  `build/envs/NAME`, made when first used. Everything here works with it, `--update` too. `--env NEW --from OTHER`
  makes one as a copy (`default` is the one without `--env`; the copied one must be closed), `--envs` lists them,
  and `--env NAME --remove` puts one into the Mac's Trash.
- `tools/liberoxs --fresh` starts from the new image. **It erases Windows' disk**: the
  programs you installed, the accounts and the files on it.

A disk made before 24 December 2026 is a RAM disk with the letter `X:`, 3 or 4 GB in size, held in Windows' memory
beside what `--set memory` gives it (so 2 GB shows as 5 GB), and `--update` leaves it so. `tools/liberoxs --convert`
makes it a hard disk of 64 GB (`--env NAME --convert` for an environment). The letter stays `X:`, and programs,
accounts and files stay. Update it first if it has not been. The disk as it was is kept as `disk.img.before-convert`.

Windows' disk grows on the Mac as you fill it, and does not shrink by itself when you delete files in Windows.
`tools/liberoxs --compact` gives that room back. Close Windows first. It needs a `C:` disk.

## 5. Run it

From the liberoxs folder:

```sh
tools/liberoxs                     # cmd.exe in this terminal
tools/liberoxs cmd /c ver          # one command
tools/liberoxs --core cmd /c ver   # the same, starting faster: no services, no logon
tools/liberoxs --desktop           # the desktop, in a Mac window
```

`--core` starts only what command-line programs need. Programs that use a Windows
service get an error, and the disk is not checked for errors, so start without it now and then.

When the output is not a terminal (`| grep`, `> file`), the program gets ordinary pipes: its bytes and nothing else, errors
on the Mac's standard error, the input's end when the Mac's ends. cmd's own letters beyond ASCII come in the old Windows
encoding ([upstream-bugs.md](upstream-bugs.md)). liberoxs' own messages go to its log.

A terminal, or a program with `--window`, runs as Windows' user, in their folder. If that user has a password it runs as SYSTEM; in a terminal `--login` asks for the
password and runs as them. `--system` always runs as SYSTEM.

The first `--desktop` lets Windows set itself up, then opens LiberNT's own
Setup wizard; cancel it to use the desktop.

**The size of the screen.** Windows gets the largest usual size with room on your Mac's screen, up to 1920x1200.
`--screen 1600x900` sets another, and `--screen full` takes the whole screen, in full screen. Dragging the window's edge,
or its green button (Ctrl-Cmd-F), gives Windows a screen of the new size.

**Sharpness.** On a Retina screen Windows gets the screen's real pixels (3840x2400 for 1920x1200) and draws everything at
200%, so text is as sharp as the Mac's. A program that knows nothing of scaling may look small or a little blurred. The
scale in Windows' own settings is set again at each start; use `LIBEROXS_SCALE` instead.

The first run copies `LiberNT.img` to `build/disk.img` (an APFS clone, so it's
instant); Windows' changes stay there. Each run rebuilds the Mac side,
`build/kstart` and `build/liberoxs.app` (`tools/run-kstart.sh`), and signs `kstart`
for the Hypervisor framework with an ad-hoc signature. No password or system
setting is needed.

The host's own messages go to `build/liberoxs.log` when you run it in a
terminal.

## 6. PowerShell (optional)

Download `PowerShell-<version>-win-arm64.zip` from
[PowerShell's releases](https://github.com/PowerShell/PowerShell/releases)
(7.7.1 was tested) and check its SHA-256 against the release notes. Then:

```sh
mkdir -p build/pwsh && unzip -q PowerShell-7.7.1-win-arm64.zip -d build/pwsh
tools/liberoxs --pwsh -NoProfile -Command 'Get-Date'
```

The first `--pwsh` copies PowerShell onto Windows' disk (`C:\Program
Files\PowerShell\7`), which takes a few minutes; later runs start it directly
(about 5 s after Windows is up). With no arguments you get PowerShell's
prompt in your terminal.

## Useful settings

| Variable | What it does |
|---|---|
| `LIBEROXS_TIMEOUT=N` | Stop after N seconds (`0`: never, the default with `tools/liberoxs`) |
| `LIBEROXS_SCREEN=1600x900` | As `--screen` |
| `LIBEROXS_SCALE=150` | How large Windows draws, in percent (200 on a Retina screen, else 100). Less gives more room |
| `LIBEROXS_SHARP=1` | One pixel of Windows for each point of the Mac, as before: coarse on a Retina screen, a little less work |
| `LIBEROXS_GUI=headless` | The screen without a Mac window, 1024x768 unless set (with `LIBEROXS_SCRIPT` and `shot NAME`, for tests) |
| `LIBEROXS_SCRIPT="wait 30; click X Y; shot NAME"` | Drive the mouse and keyboard; `shot` saves `build/NAME.bmp` |
| `LIBEROXS_TYPE=text` | Type text into the window (with `LIBEROXS_TYPE_AFTER=seconds`); prints how long each key took to show |
| `LIBEROXS_SHARE_DRIVE=letter` | The drive letter for `--share` (default `M`) |
| `LIBEROXS_RAM=N` | Windows' memory in MiB (2048 unless set; macOS provides only what is used) |
| `LIBEROXS_CPUS=N` | Windows gets N processors (2 unless set; 1, 2 and 4 are tested, 8 is the most). More than one needs Windows files from 23 December 2026 or later; until you run `tools/liberoxs --update`, liberoxs uses one with older ones |
| `LIBEROXS_SOUND=none` | No sound card. `=FILE.wav`: what Windows plays goes into that file and nothing is heard |
| `LIBEROXS_MICROPHONE=0` | No microphone. `=FILE.wav` (48 kHz, 16-bit, stereo): Windows records that, over and over, not the Mac's microphone |
| `LIBEROXS_CLIPBOARD=0` | As `--no-clipboard` |
| `LIBEROXS_VERBOSE=1` | With a window: the host's messages in the terminal, not in `build/liberoxs.log` |
| `LIBEROXS_NET=none` | No network: Windows' adapter does not start |

`LIBEROXS_RAM` and `LIBEROXS_CPUS` are for one start. To keep it, for each profile: Settings in Liberoxs Manager, or

```bash
tools/liberoxs --set cpus=4 --set memory=4 --set disk=128
```

Processors (1 to 8) and memory (GB, up to three quarters of the Mac's) count from the next start. The disk (GB) needs Windows shut down and can only
grow. Disks from before 24 December 2026 are kept in memory and cannot.

More, for comparing and debugging, are listed in [performance.md](performance.md).
