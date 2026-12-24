# Plan

**liberoxs:** LiberNT's NT kernel running as an ordinary macOS process on
Apple Silicon, Windows programs running in a kernel-less Hypervisor.framework
VM, the same hybrid as linoxs.

Rewritten 24 December 2026. The history is in [diary.md](diary.md); how it
works in [architecture.md](architecture.md) and, from before it was built,
`brainstorm.md`, `foundation.md` and `size-estimate.md`.

## Goals

- **Aim for closer macOS integration than linoxs** (owner, 22 Dec 2026).
  What that could mean, roughly from easiest to hardest (estimates):
  1. Terminal: Windows command-line programs run in the Mac terminal. Done (R4).
  2. Files: Mac folders as Windows drives (4.4), so Windows tools work on
     the real files without copying.
  3. Clipboard, environment variables and the current folder shared both
     ways, so `tools/liberoxs dir` in a Mac folder lists that folder (4.8, 7.3).
  4. Networking: the Mac's own connections, VPN and DNS (7.1).
  5. Each Windows program's windows as real Mac windows, each in the Dock,
     like Parallels' Coherence or CrossOver (6.3, 7.4). By far the biggest job.
- **Preserve Windows behaviour as much as possible** (owner, earlier). This
  pulls against integration in places; networking is the clearest case: a
  separate computer behind a router keeps Windows' behaviour, while using the
  Mac's connections directly is integrated but less like real Windows.
- **The rule between the two** (owner, 22 Dec 2026): keep Windows'
  behaviour inside the system and integrate at the edges (files, terminal,
  clipboard, later windows). Networking stays a separate computer behind a
  router for now, revisited later.

## Where things stand

The command line, the desktop, windows as Mac windows (a trial), several
processors, Arm and Intel programs, networking in both directions, sound,
clipboard, files, environments with a manager app, and graphics up to Direct3D 9,
OpenGL 2.1 and Vulkan 1.3 all work. What has been checked and how:
[tests.md](tests.md), [performance.md](performance.md), [gpu.md](gpu.md),
[README](../README.md).

## To do

Sizes are guesses: small is an evening, large is many.

| What | Why it matters | Size | Needs the owner |
|---|---|---|---|
| Keep up with LiberNT every two weeks or so ([updating.md](updating.md)) | fixes and features from upstream; conflicts grow with the gap | small each time | yes: `--update` of the disks |
| Direct3D 10 and 11 through DXVK, for real: the trial worked ([gpu.md](gpu.md)); works with a hand-built Mac driver, else waits for Mesa 27.0 (early 2027) | most games since about 2010 | large | yes: downloads |
| Locks and sharing modes on the Mac-folder drive | two programs can overwrite each other's files | medium | |
| A new Windows runs terminal programs as SYSTEM until its desktop has been opened once | surprising on a new environment | small | |
| LiberNT's tests that fail because of us ([tests.md](tests.md)) | wrong behaviour in real programs, probably | medium, one at a time | |
| Microphone | calls, dictation | medium | macOS permission |
| Commands run in the Mac's current folder, with its variables | terminal integration | medium | |
| Plain text, without escape codes, when output is piped | scripts | small | |
| Script the long-run test's programs (`tests/soak/`) so an update can run it | catches what short tests miss | small | |
| `--update` brings new default settings and removes old files | disks drift from a new one after updates | medium | |
| `--app`: Mac title bars or not; then no longer a trial | looks | medium | their choice |

Made a choice against, or low: speed of system calls, threads and windows
(5x to 15x behind QEMU in places, [performance.md](performance.md)); an instant
terminal from a waiting Windows (costs memory and processor all the time);
OpenGL above 2.1; screens of different sharpness.

## For the owner to try

Never tried by hand or by ear: dragging and pasting files from the Finder,
`--app` with clicks and Cmd-Tab, the pointer, a web link opening in the Mac's
browser, a real sleep and wake, unplugging a screen, changing the Mac's sound
output or keyboard, YouTube and downloads in Firefox, a long game.

## Known limits

- Programs cannot use most addresses from 4 GB to 512 GB; DLLs are moved, and
  one that cannot move does not load.
- Windows cannot reach services on the Mac's own loopback address; there is no DHCP.
- UDP published on `127.0.0.1` gets Windows' datagrams but not its answers.
- Firefox: heavy WebGL is slow (about 10 frames a second); its sandbox blocks the GPU.
- A disk made before 23 December 2026 (`X:`) stays under 4 GB and cannot grow.
- `kill -9` loses the last seconds of disk writes.
- macOS has panicked twice with liberoxs running. Guards are in place; the
  causes are not proven ([upstream-bugs.md](upstream-bugs.md)).
- Built images may not be given to others without LiberNT's permission
  ([NOTICE.md](../NOTICE.md)).

## Decided against

- Layers, as containers have them: environments are whole disks.
- One Mac process for each processor: the likely cause of a Mac panic.
- Reporting or sending anything upstream (the owner's decision, 22 December 2026).
