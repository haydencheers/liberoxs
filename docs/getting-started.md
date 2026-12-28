# Setting up and building liberoxs

liberoxs is an NT kernel running in macOS user space ([design.md](design.md)). This page builds it;
[using.md](using.md) is how to use it.

These are the steps used on the development Mac: an M4 Pro with 24 GB and
macOS 26.7.3. Other Apple-silicon Macs should work; Intel Macs will not (the
kernel is built for Arm64 and runs directly on the CPU).

## What you need

| | |
|---|---|
| Mac | Apple silicon, macOS 26 |
| Xcode command-line tools | `xcode-select --install`: the host is built with the Mac's `cc` |
| Homebrew packages | `brew bundle` in the liberoxs folder installs what [Brewfile](../Brewfile) lists, with what each is for. ([Homebrew](https://brew.sh) itself comes first.) |
| RosBE | LiberNT's toolchain (Clang for Windows targets), installed in `~/.local/opt/rosbe`: see step 2 |
| Disk | About 22 GB: LiberNT's sources (about 2 GB), the liberoxs build (12 GB), RosBE (2.3 GB), the Homebrew packages (about 4 GB), the graphics parts (about 1 GB) |

Optional: PowerShell 7 for Windows on Arm64, for `--pwsh` ([using.md](using.md)).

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

## 3. Graphics on the Mac's GPU

Before the image is built, as it takes these in. In the liberoxs folder:

```sh
tools/kosmickrisp.sh    # the Mac's Vulkan driver, from a Mesa not yet released: half a minute
tools/gpu.sh            # Vulkan and OpenGL for Windows programs: some minutes
tools/dxvk.sh           # Direct3D 10 and 11: DXVK, as its makers built it, and built here for Arm: half a minute
```

They download, and check: Mesa's source (57 MB, gitlab.freedesktop.org), DXVK 2.7.1 (10 MB, and 57 MB of source; github.com) and some Python packages
(meson, mako, pyyaml, packaging, from PyPI; they stay in `build/`). All three can be left out: Windows then draws with the
processor. Without the first, `brew install mesa` gives OpenGL 2.1 and Direct3D 9 on the GPU, no Direct3D 10 and 11.
More: [gpu.md](gpu.md).

## 4. Configure LiberNT for liberoxs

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

## 5. Build the kernel and the disk image

```sh
cd output-Clang-arm64-debug-liberoxs-O2
ninja ntoskrnl liberntimg
```

`liberntimg` builds everything that goes on Windows' disk and writes
`LiberNT.img`. A first build takes tens of minutes. After a change to the
kernel alone, `ninja ntoskrnl` is enough; after a change to anything on the
disk, `ninja liberntimg`, then one of:

- `tools/liberoxs --env NAME --update` replaces Windows' own files on an environment's disk and keeps your programs, accounts, files and
  settings. Close Windows first. It works on a copy, starts it, checks every file and only then swaps it in.
- `tools/liberoxs --env NAME --fresh` starts again from the new image. **It erases that disk.**

More about environments and disks: [using.md](using.md), "Looking after the disk".

## 6. Run it

From the liberoxs folder:

```sh
tools/liberoxs --env dev --new         # make an environment called dev
tools/liberoxs --env dev               # cmd.exe in this terminal
tools/liberoxs --env dev --desktop     # the desktop, in a Mac window
```

`--new` copies `LiberNT.img` to `~/.liberoxs/envs/dev/disk.img` (an APFS clone, so it is instant). Each run rebuilds the Mac
side if it is out of date (`tools/run-kstart.sh`) and signs `kstart` for the Hypervisor framework with an ad-hoc
signature. No password or system setting is needed.

Everything else, including PowerShell: [using.md](using.md).
