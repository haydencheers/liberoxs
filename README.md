# liberoxs

Renamed from reactoxs on 21 Dec 2026, when the base moved from ReactOS to
LiberNT (`docs/foundation.md`).

Planned (21 Dec 2026), to start after linoxs. The same hybrid as linoxs
(`~/linoxs`), for Windows: LiberNT's NT kernel (a ReactOS fork) runs as an ordinary macOS process, and Windows programs
run at EL0 in a kernel-less Hypervisor.framework VM. Their system calls and
faults trap to the kernel in the macOS process.

linoxs plan item L.1 (copied in `linoxs-reference/plan-L1.md`) keeps it for
after linoxs is finished. The work plan is `docs/plan.md`.

- `docs/brainstorm.md`: how it could work, the hard problems, the choices.
- `docs/size-estimate.md`: how big a change to ReactOS it is, measured from
  ReactOS's file tree, with method.
- `linoxs-reference/`: read-only copies of the linoxs design documents and the
  trap prototype (shim, page tables) that liberoxs would build on.

Marks as in linoxs: [V] checked against a source, [I] from memory, still to
check. Estimates are named as estimates.
