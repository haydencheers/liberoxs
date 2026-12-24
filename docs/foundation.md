# Which code base liberoxs starts from

Written 21 Dec 2026. Clones: `reactos/` at `93a28d66819` (20 Dec 2026; deleted on 24 Dec 2026, nothing uses it),
`libernt/` at `e2499530` (21 Dec 2026, shallow clone). Counts by grep over
`.c`, `.h`, `.cpp` files [V]; line counts include `.S` files.

## How the fork is kept

The user's rule: pick a commit, fork from there, and stay as close to upstream as
possible. Keeping the fork in step is AI work. So the measure of a good base is
**how few upstream files liberoxs has to touch**, not only how much it has to write.

Same pattern as linoxs (an overlay of new files plus a small patch):

- New code in new directories, which upstream never changes: a `um` (user-mode)
  architecture next to `arm64` in ke, hal and mm; the macOS host program.
- Edits to upstream files kept to small hooks, as a patch series that is
  re-applied on each upstream update, then built and tested.
- Update on a schedule, not continuously; each update is one batch of work.
- Nothing is sent upstream: the user could not explain or defend the changes.
  So the fork can never count on upstream taking a hook; it must carry every one.

## ReactOS against LiberNT

| | ReactOS | LiberNT |
|---|---|---|
| arm64 kernel core (`ke/arm64`) | not in master | 36 files |
| arm64 memory manager | not in master | `mm/arch/arm64` |
| Boots on arm64 | QEMU, out of tree | QEMU desktop, by its README |
| Kernel lines | 313,053 | 476,019 |
| ke / mm lines | 32,331 / 52,078 | 74,904 / 51,047 |
| Licence | GPL-2.0-or-later | GPL-3.0 (some files GPL-2.0-or-later) |
| Pace | releases; arm64 merged piecemeal | commits every day, mostly AI-written |

Kernel places that matter to liberoxs:

| | ReactOS | LiberNT | What it means |
|---|---|---|---|
| `ProbeForRead/Write` | 388 | 659 | uses of user pointers: no edits with the mirror |
| `_SEH2_TRY` | 536 | 746 | same |
| self-map uses (`MiAddressTo*`) | 366 | 44 | LiberNT's memory manager does not depend on the self-map |
| PTE-write macros | 86 | 4 | where the VM's page tables must be kept in step |
| `KeStackAttachProcess` | 39 | 37 | places that switch the mirror both ways |
| `PAGE_SHIFT` | 281 | 737 | 4 KiB pages are wired in more widely: route A (groups of four) |

## What decides it: LiberNT's memory manager has a seam

LiberNT replaced ReactOS's memory manager (ARM3) with a new one ("NVS",
`ntos/mm/`, about 51,000 lines) that is built to be portable:

- **Architecture layer:** `mm/arch/<arch>/` behind `include/miarch.h` (about 48
  `MiArch*` functions). A descriptor gives page size, paging levels, the user and
  system address ranges, and **whether there is a recursive map at all**
  (`HasRecursiveMap`). liberoxs's address layout (user range below macOS's top,
  system space moved, no self-map) becomes a new descriptor, not edits all over.
- **Environment layer:** `mm/env/km/` (110 lines) for the kernel, and a host
  environment (`submodules/host-tests/mmcc/nvs/env/mihost.h`, 299 lines) that
  **already runs this memory manager as an ordinary host program** in tests.
- **PTE writes** go through a few functions, so keeping the VM's tables and the
  prepared mirror in step is a handful of hooks, not about 95.

Also in its favour:
- `x18`: same as ReactOS: `KeGetPcr()` is one definition
  (`sdk/include/ndk/arm64/ketypes.h`), plus one `__readx18dword` in
  `ke/arm64/irql.c`; the assembly that sets x18 (`trapvec.S`, `ctxswitch.S`,
  `trapret.S`) is replaced by liberoxs's own anyway.
- `submodules/host-tests/hostwdk` builds real kernel sources as host programs
  with Windows's 32-bit `long`.

Against it:
- Moves fast; a hook in a file it rewrites must be redone at the next update.
- GPL-3.0: liberoxs on it is GPL-3.0 and cannot take GPL-2.0-only code. No Linux
  kernel code is needed, so nothing is lost today.
- Young and mostly AI-written; how well it holds up is unknown. Its own tests
  (host tests, rostests) are what we would lean on.

## Recommendation

LiberNT at `e2499530`. It has the arm64 port that ReactOS lacks, and its memory
manager already has the two seams liberoxs needs (architecture and environment),
so the fork can be mostly new directories. ReactOS stays the fallback if LiberNT
stalls or turns out unsound; most liberoxs host code would carry over.
