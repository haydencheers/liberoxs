# 0002: Shadow stage-1 page tables (accepted)

Date: 2026-12-18. Status: **accepted**, option (a), by the owner on
2026-12-19. M3 was built on (a) (decision 0005); nothing outside
`backend.c` and `host/os-darwin/vm.c` depends on the choice.

## Context

The design brief assumed the hosted kernel maintains each process's arm64
stage-1 page tables directly. In UML it does not: PTEs use a software bit
layout (`arch/um/include/asm/pgtable.h`: `_PAGE_PRESENT 0x001`,
`_PAGE_NEEDSYNC 0x002`, `_PAGE_RW 0x020`, `_PAGE_USER 0x040`, ...). Changes
reach the host lazily through `um_tlb_sync()` in `arch/um/kernel/tlb.c`, which
walks dirty ranges and calls `map()`/`unmap()` on the mm's `mm_id`.

## Options

- **(a) Shadow tables.** The HVF backend keeps one arm64 stage-1 tree per
  `mm_id`, inside guest RAM, and updates it from `map()`/`unmap()`. Generic
  UML mm is untouched. Cost: a second copy of the mappings, and correctness
  depends on UML's sync being complete (it already has to be, for the stub
  processes).
- **(b) Hardware-format PTEs.** Change UML's `pgtable.h` so its PTEs *are*
  arm64 descriptors, and point TTBR0_EL1 at them. No duplication, and
  accessed/dirty tracking could use hardware bits. Cost: a deep change to the
  port that UML maintainers would not take; physical addresses in PTEs must
  become guest IPAs.

## Proposal

(a) for M3. It needs no kernel mm changes, so trap bugs, kernel bugs and mm
bugs stay apart, and it matches how UML already works. Revisit (b) in M7 if
profiling shows the sync is a real cost.
