# How big a change to ReactOS?

> Redone on LiberNT, 21 Dec 2026: `libernt-arm64.md` (15,000 to 38,000 lines
> on the LiberNT side). This file is the ReactOS estimate, kept for comparison.

21 Dec 2026. A first estimate from the file list, then counts in the source
(below, "Counted in the source").

## Method

ReactOS's main branch as GitHub's API lists it on 21 Dec 2026: 32,411 files
with their sizes (`git/trees/master?recursive=1`; nothing downloaded besides
the list). Lines are estimated as bytes of `.c .h .cpp .s .S .asm .inc` files
divided by 30, so all line figures here are **estimates**. The comparison
figures for User-mode Linux and linoxs are exact counts (`wc -l`) of the trees
on this Mac.

## ReactOS by part

| Part | Files | Lines (est.) |
|---|---:|---:|
| ntoskrnl, all | 463 | 317,000 |
| of it: `mm` (memory manager; ARM3 39,000) | 47 | 53,000 |
| `io` | 46 | 47,000 |
| `ke` (processor-dependent core) | 80 | 32,000 |
| `se`, `ex`, `config`, `ps`, `ob`, `cc` | | 101,000 |
| hal | 126 | 29,000 |
| boot/freeldr | 228 | 69,000 |
| win32ss (win32k and friends) | 699 | 361,000 |
| drivers | 2,330 | 1,548,000 |
| dll, base, sdk | | 6,289,000 |

About 8.6 million lines in all; much of `sdk` and `dll` is imported from Wine
and others.

### What one processor costs ReactOS today

| | amd64 | i386 | arm64 (in main branch) |
|---|---:|---:|---:|
| `ke` | 6,500 | 9,400 | none yet |
| `mm` | 1,000 | 2,900 | none |
| internal headers | 1,000 | 2,200 | 700 |
| `rtl` | 2,600 | 1,300 | none |
| HAL | (in halx86, 27,800 for all PCs) | | halarm 1,600 (32-bit ARM) |

So the processor-dependent part of ReactOS's kernel is small: about 11,000 to
15,000 lines per processor, plus the HAL.

### For comparison

| | Lines (exact) |
|---|---:|
| Linux `arch/um` (User-mode Linux, common part) | 36,858 |
| Linux `arch/arm64/um` | 4,329 |
| linoxs: own kernel files plus its patch to Linux | 3,630 + 3,207 |
| linoxs: macOS host layer (`host/os-darwin`) | 8,094 |

linoxs had User-mode Linux to start from, which took 20 years to build.
liberoxs has to write its own equivalent first.

## Estimate of the change

Ranges, with what they compare with. None of this is measured.

| Work | New or changed lines | Compares with |
|---|---:|---|
| `ke/um`: entry from the host, context switch on host stacks, IRQL, DPCs, APCs, user callbacks, exceptions from host signals | 6,000 to 10,000 | ReactOS `ke/amd64` 6,500; UML arm64 4,300 |
| `halum`: timer, events, IRQL | 2,000 to 4,000 | halarm 1,600 |
| `mm`: the mirror of user memory, and route A (groups of four) or B (16 KiB pages) | 5,000 to 15,000 | ARM3 is 39,000; this is the uncertain part |
| Boot from the macOS program (reusing `winldr`'s C) | 2,000 to 5,000 | linoxs's loader for an ELF kernel |
| ABI fixes: x18, `long`, varargs, PE kernel in a Mach-O process | 1,000 to 3,000, spread thinly | |
| Drivers: disk, network, display and input to start | 5,000 to 15,000 | UML's drivers |
| **ReactOS side, total** | **about 20,000 to 50,000** | |
| macOS host program (VM and shim from linoxs, host services, display window) | 10,000 to 15,000 | linoxs `host/os-darwin` and the spike |

In proportion: under 1% of ReactOS's 8.6 million lines, but concentrated in
the most delicate part, the core of ntoskrnl (`ke`, `mm`, HAL), where perhaps a
tenth to a fifth of the code is touched. win32k, the DLLs, the services and
almost all drivers would in principle run unchanged.

Against linoxs: roughly the size of User-mode Linux itself, so several times
the kernel work linoxs needed, and with no existing port to start from.

## What the estimate depends on

- **ReactOS's arm64 port.** Not counted above: liberoxs needs `ke/arm64`,
  ntdll and the runtime on arm64 to exist. They are being written upstream now;
  without them add a whole processor port (about 15,000 lines and much
  debugging).
- **Route A or B for pages** (`brainstorm.md`, problem 2): could double or
  halve the `mm` line.
- **How much NT code uses user pointers directly** (problem 1): if the mirror
  works, nothing; if not, a great deal.

## Counted in the source

ReactOS at `93a28d66819` (20 Dec 2026), cloned to `reactos/`. `grep -E` over
`.c .h .s .S .asm .inc .cpp`; numbers are lines that match, so one line may
hold two uses and a comment counts too. "Rest" is ntoskrnl without `mm` and
`ke`. Script: in the session's notes; the patterns are in the table.

| What | mm | ke | hal | rest | win32ss | drivers |
|---|---:|---:|---:|---:|---:|---:|
| `PAGE_SIZE` | 286 | 19 | 45 | 162 | 23 | 339 |
| `PAGE_SHIFT` | 220 | 5 | 17 | 56 | 1 | 77 |
| 4 KiB as a number (`0x1000`, `4096`, `0xFFF`, `>> 12`, `<< 12`) | 11 | 6 | 11 | 30 | 30 | 206 |
| Self-map (`MiAddressToPte` and the like) | 375 | 0 | 0 | 68 | 0 | 0 |
| Writing page table entries (`MI_WRITE_VALID_PTE` and the like) | 92 | | | 3 | | |
| One page mapped at another address (hyperspace, system PTEs, `MmMapLockedPages`) | 50 | 0 | 0 | 23 | 0 | 23 |
| User pointers checked, then used (`ProbeForRead/Write`) | 40 | 16 | 0 | 332 | 333 | 32 |
| `_SEH2_TRY` blocks | 50 | 20 | 0 | 466 | 347 | 704 |
| `KeUserModeCallback` | 0 | 5 | 0 | 0 | 21 | 0 |
| Kernel address range by name (`MmSystemRangeStart`, `MmUserProbeAddress`, ...) | 130 | | | 47 | 5 | |
| Kernel addresses as numbers (`0xFFFF...`): in the amd64 / arm64 headers | | | | 22 / 14 | | |

What it says:

- **Page size goes through names almost everywhere in the core.** About 60
  places write 4 KiB as a number in `mm`, `ke`, HAL and the rest of ntoskrnl.
  So route B (16 KiB pages) is a smaller change in the kernel than feared; its
  risk moves to the programs and PE images (problem 2 in `brainstorm.md`).
- **The self-map is used everywhere in `mm` (443 places), but only through
  macros**, and page table entries are written through 95 macro calls. Those
  are the places where liberoxs can keep its own VM page tables in step
  (`brainstorm.md`, problem 5). Route A's grouping is needed at about 96 places
  that map a page at another address.
- **Direct use of user pointers is everywhere**: about 750 `ProbeFor` lines
  and 1,500 `_SEH2_TRY` blocks in ntoskrnl, win32ss and drivers. Changing them
  to copies is out of the question, so the mirror of problem 1 is required.
- **x18 is confirmed** [V]: `KeGetPcr()` is `__getReg(18)`, the current thread
  is read at x18+0x988 (`sdk/include/xdk/arm64/ke.h`). Three inline functions;
  `ke/arm64`'s assembly will add more once it exists.
- **arm64 kernel addresses are in the top half** (`0xFFFF8000...`, same layout
  as amd64, `ntoskrnl/include/internal/arm64/mm.h`), which a macOS process
  cannot have. But the range is named almost everywhere (182 uses by name, 14
  as numbers in the arm64 header), so moving system space down is mostly a
  header change.
- **arm64 is moving fast upstream:** 161 commits by the arm64 developers this
  year. `ke/arm64` and `mm/arm64` are not in the main branch yet.

### Estimate, corrected by the counts

| Work | Before | After |
|---|---:|---:|
| `mm` | 5,000 to 15,000 | 4,000 to 12,000: hooks at the 95 page-table writes, a shadow of NT's tables for the VM, the mirror, and route A's ~96 places or route B's ~60 numbers |
| Moving system space into a macOS process | (not counted) | 500 to 1,500, mostly headers |
| x18 | in "ABI fixes" | a few hundred lines |

The total stays **about 20,000 to 50,000 lines on ReactOS's side**; the
range is now more about how much driver work is wanted than about `mm`.

## Next step to firm this up

Done above (the clone was 1.2 GB). Left to find out:
- (Answered: macOS clears x18 and overwrites TPIDR_EL0; the KPCR goes in a
  thread-storage slot instead. `brainstorm.md`, problem 3.)
- Which ranges of a macOS process's address space are free for the Windows
  user range and system space (the program, dyld's shared region, the heap).
- How PE images with 4 KiB sections fare under route B: how many of the
  images in ReactOS itself and in common programs have 4 KiB `SectionAlignment`.
