# Spike: the VM runs on LiberNT's own page tables

21 Dec 2026, Apple M4 Pro, macOS 26.7.3, LiberNT `e2499530`. Build and run (after `tools/upstream.sh apply`):
`spikes/nvs-vm/build.sh && build/nvs-vm/nvs-vm` (uses Apple clang only; no
LiberNT toolchain needed; `UMFRAMES=0` builds stock frame choice). Output: `results.txt`.

## The question

`docs/libernt-arm64.md` found that LiberNT's memory manager (NVS) keeps real
arm64 page tables. If so, a Hypervisor.framework VM can run Windows programs
directly on those tables: no second copy of the tables as linoxs needs
(linoxs decision 0002, shadow tables). Does it work?

## What it does

- NVS runs as in LiberNT's own host tests (its simulated machine, built from
  the real `ntos/mm` sources), with one change made at build time, not in
  LiberNT: its "physical memory" is one `mmap`'d block, and that block is also
  the VM's RAM at guest-physical address 0.
- NVS makes two processes with the same addresses and different data: code
  (made read-execute), 512 KiB of data written by the host through NVS, a
  stack, and one committed page nobody has touched.
- The VM's TTBR0 is the process's NVS root table. A 4 KiB EL1 "shim" turns
  every exception into an `hvc` to the host, then flushes the TLB and returns.
- The host handles the program's system calls and hands its page faults to
  NVS's own handler (`MiFault`).

## Results

| Check | Result |
|---|---|
| Program in the VM sums the data NVS holds | right |
| Its write to an untouched page faults; NVS makes the page (demand zero) | 1 fault, handled; the value reads back right through NVS |
| Process B, same addresses, own data | right; switching is just a new TTBR0 |
| Back to A | right |
| System call round trip (EL0 → shim → host → back), TLB flushed on every return | 0.92 to 1.1 us |
| The same, flushing only after NVS changed tables (the host skips the shim's flush) | **0.73 us** in three runs (linoxs: 0.73 to 0.83 us) |
| 16 KiB groups of four contiguous, aligned frames (for the mirror), stock NVS | 0 of 32: NVS hands out frames counting **down** (25, 24, 23, 22 ...) |
| The same with liberoxs's frame choice (below) | **32 of 32**; 260 of 260 pages placed next to their group |
| Host code reads A's memory at A's own addresses (the mirror, 16 KiB groups remapped from guest RAM on first touch) | right; 32 groups mapped |
| Host writes through the mirror; the program in the VM sees it | right |
| Mirror switched to B (drop, refault): B's data at the same addresses | right |

## What it means

- **No shadow page tables.** NVS's tables work in the VM unchanged: format,
  attributes (`AttrIndx` 4 = normal memory, set in MAIR), access flag, user and
  execute bits. The process root's upper half (system entries and NVS's
  self-map at index 493) is never walked, because TTBR0 is limited to 47 bits
  (`T0SZ` = 17, root indexes 0 to 255). This removes a large piece of linoxs's
  design from liberoxs.
- **Faults go straight to NVS** with the fault address and kind from ESR/FAR.
- **The mirror's 16 KiB groups need a small change, now made**: stock NVS
  gives contiguous frames in descending order, so a group's four frames are
  reversed. liberoxs's first patch (`patches/libernt/0001-*.patch`, 3 files,
  36 lines) adds a hook in the demand-zero fault path and a "try this frame
  first" allocation; the policy is liberoxs's own file
  (`overlay/libernt/ntos/mm/arch/um/umframes.c`): a page goes next to a page
  of its group already in place, and a group's first page takes an aligned
  block of four free frames. With it every group is mirrorable. LiberNT's own
  memory-manager tests pass with the hook (3.1 million checks, 0 failures)
  and with the policy on (0 failures, after the policy steps aside for memory
  outside the direct map, which liberoxs does not have).
- The TLB flush costs about 0.2 to 0.3 us per return, so the real shim flushes
  only when NVS asks (`MiArchTlbInvalidate*`); with that, system calls cost
  what they cost in linoxs. Process switches should use ASIDs (not tried).

- **The whole chain works on real NVS memory**: one block of guest RAM is the
  VM's memory, NVS's direct map, and (through 16 KiB remaps at the program's
  addresses) the kernel side's view of the program. The program's addresses
  are above 1 TiB, as liberoxs's layout needs (below 4 GiB cannot be mapped).

Not tested: memory pressure (when the preferred frame is taken, the page
goes anywhere and that group needs the slow path), pages that are not demand
zero (copy-on-write, paged back in, file-backed), several CPUs, NVS's TLB
calls, large pages, process switches with ASIDs.
