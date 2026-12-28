# Notices

liberoxs is under GPL-3.0-or-later ([LICENSE](LICENSE)), except where a file
says otherwise. These parts come from other projects, or are used by it:

| Part | From | Licence |
|---|---|---|
| `host/`, `tools/`, `overlay/libernt/` (new files liberoxs adds to LiberNT) | liberoxs | GPL-3.0-or-later, as each file says |
| `patches/libernt/` (changes to LiberNT's files), and the kernel, drivers and disk image built from LiberNT with them | [LiberNT](https://github.com/LiberNT/LiberNT) at the commit in `UPSTREAM` | GPL-3.0, as LiberNT's `COPYING` says; parts LiberNT took from ReactOS are GPL-2.0-or-later, and some libraries LGPL, as their files say |
| `gpu/renderer/virglrenderer/` | [virglrenderer](https://gitlab.freedesktop.org/virgl/virglrenderer), the parts that serve Venus | MIT, as its files say |
| the rest of `gpu/renderer/` | liberoxs, with [linoxs](https://github.com/haydencheers/linoxs)'s own GPU code, used with its owner's permission | GPL-3.0-or-later |
| `linoxs-reference/` | Read-only copies of linoxs documents and its trap prototype ([linoxs](https://github.com/haydencheers/linoxs), commit in `linoxs-reference/COPIED-FROM.txt`), for reference; not built into liberoxs | GPL-2.0-only, as linoxs |

Not in this repository: the LiberNT sources (`libernt/`, cloned by
`tools/upstream.sh`) and everything under `build/`.

Used, not included:
- **PowerShell 7**, for `--pwsh`: MIT, downloaded separately from Microsoft's
  [PowerShell releases](https://github.com/PowerShell/PowerShell/releases).
  liberoxs only copies the unpacked files onto Windows' disk.
- **ICU 72.1**: the full `icu.dll` that LiberNT's build downloads (its
  `icu-payload` release) goes into the liberoxs disk image in place of
  LiberNT's small stand-in. Unicode licence, as ICU.
- **Mesa** (MIT, mostly): the Mac's Vulkan driver, KosmicKrisp, built by
  `tools/kosmickrisp.sh` from Mesa's source with a change of ours
  (`gpu/kosmickrisp/`).
- **DXVK 2.7.1** (zlib licence), downloaded by `tools/dxvk.sh` and put on the
  disk image: Direct3D 10 and 11. As its makers built it for Intel programs;
  built from its source with a change of ours (`gpu/dxvk/`) for Arm ones.
- **libslirp** (BSD-3-Clause) and **GLib**, which it needs (LGPL-2.1-or-later),
  from Homebrew, linked by the host as shared libraries: the router behind
  Windows' network adapter.
- **Apple's frameworks** (Hypervisor, Cocoa, QuartzCore), linked by the host.

Anyone who distributes built programs or disk images, rather than this source,
should check what that takes for each part, in particular the GPL's source
requirements and the name, below.

## The LiberNT name

LiberNT's [trademark policy](https://github.com/LiberNT/LiberNT/blob/main/TRADEMARK.md)
(read 22 Dec 2026) says, in short:

- Saying what a project is about ("runs the LiberNT kernel", "based on the
  LiberNT sources") is ordinary referential use and needs no permission. That
  is how liberoxs uses the name.
- Building the sources for yourself is fine, and such a build may carry the
  name.
- **Distributing modified code under the name needs LiberNT's written
  permission.** A kernel or disk image built with liberoxs's patches still
  calls itself LiberNT and shows LiberNT's logo. So liberoxs publishes source
  and patches only, never built images, and you should not distribute the
  images you build either without asking LiberNT first.
- The logo is not under the GPL. `docs/first-desktop.png` and the other
  screenshots in `docs/` show it, as it appears in a build you make yourself,
  to show what liberoxs does.
- The name is written **LiberNT**.

liberoxs is not affiliated with or endorsed by LiberNT, ReactOS or Microsoft.
Windows is a registered trademark of Microsoft Corporation.
