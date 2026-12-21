# Spike: the VM runs on LiberNT's own page tables

21 Dec 2026, Apple M4 Pro, macOS 26.7.3, LiberNT `e2499530`. Build and run:
`spikes/nvs-vm/build.sh && build/nvs-vm/nvs-vm` (uses Apple clang only; no
LiberNT toolchain needed). Output: `results.txt`.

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
| System call round trip (EL0 → shim → host → back, TLB flushed each time) | 1.1 us (linoxs: 0.73 to 0.83 us, without the flush) |
| 16 KiB groups of four contiguous, aligned frames (for the mirror) | 0 of 32: NVS hands out frames counting **down** (25, 24, 23, 22 ...) |

## What it means

- **No shadow page tables.** NVS's tables work in the VM unchanged: format,
  attributes (`AttrIndx` 4 = normal memory, set in MAIR), access flag, user and
  execute bits. The process root's upper half (system entries and NVS's
  self-map at index 493) is never walked, because TTBR0 is limited to 47 bits
  (`T0SZ` = 17, root indexes 0 to 255). This removes a large piece of linoxs's
  design from liberoxs.
- **Faults go straight to NVS** with the fault address and kind from ESR/FAR.
- **The mirror's 16 KiB groups need a small change**: pages are already
  contiguous, but in descending order, so a group's four frames are reversed.
  An NVS frame-allocation hook that hands user pages out in aligned, ascending
  blocks of four should make every group mirrorable (plan R3.4b).
- The TLB flush on every return is the spike's shortcut; the real shim flushes
  only when NVS changed a valid entry (NVS calls `MiArchTlbInvalidate*`), and
  uses ASIDs for process switches.

Not tested: the macOS-side mirror on NVS memory, several CPUs, NVS's TLB
calls, large pages, process switches with ASIDs.
