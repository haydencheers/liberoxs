# Spike: the mirror of a program's memory

21 Dec 2026. Tests problem 1 of `docs/brainstorm.md` before anything else:
can the macOS process show a Windows program's memory at the program's own
addresses, so that NT kernel code may use user pointers directly? Route A of
problem 2: 4 KiB pages handled in groups of four, so each host mapping is one
16 KiB piece. No ReactOS, no VM: "guest RAM" is a shared memory file mapped
once, as Hypervisor.framework would see it.

```sh
clang -O2 -o mirror mirror.c && ./mirror
clang -O2 -o low-4g low-4g.c && ./low-4g
```

Output of the run below: `results.txt`. M4 Pro, macOS 26.7.3, load about 2.

## Results

| Question | Answer |
|---|---|
| Does macOS leave the Windows user range free? | Mostly. Of ReactOS's 8 TiB, macOS uses 415 GiB, all below 448 GiB, in three ranges: 4 to 12 GiB (the program and dyld's shared region), a 24 GiB block near 32 GiB, and 63 to 448 GiB (malloc). 7.59 TiB could be reserved for the mirror. Nothing of macOS's lies between 448 GiB and 128 TiB |
| The highest address a process gets | 128 TiB (0x7FFFFC000000). So NT's system space can move to between 8 and 128 TiB |
| Below 4 GiB? | **No.** A program linked with a 16 KiB page zero is killed at start (status 137). Page zero can be removed at run time, but macOS then refuses any mapping below 4 GiB (`invalid address`, `ENOMEM`) |
| Does the mirror show the right memory? | Yes: 20,000 groups at random places, mapped on first touch by a fault handler; 0 wrong values reading through the mirror and writing back into guest RAM |
| Cost of the first touch of a group | 3.7 to 4.2 us (signal, lookup, `mmap`) |
| Cost after that | ordinary memory: 8 to 11 ns per access in the test's loop |
| Cost of a process switch (drop the mirror) | 0.6 to 0.7 us **per group mirrored**, one `mmap` each: 57 us for 100 groups, 6.7 ms for 10,000. One `mmap` over the whole span is slower (0.85 to 1.1 us per group) |
| After a switch, the old addresses fault again | yes, all 100 |
| A host system call given a user pointer not yet mirrored | `EFAULT`, no fault: the kernel side must touch user buffers before it hands them to macOS |

## What it means

- **The mirror works**, and once mapped costs nothing. Problem 1 has an
  answer.
- **The limits below are the mirror's, not the programs'.** Programs run in
  the VM with their own page tables, so they can use any address, including
  below 4 GiB and 0x140000000. The limits only matter for the macOS-side view
  the NT kernel uses to dereference user pointers.
  - Below 4 GiB: the mirror cannot be there, but a kernel access there still
    *faults* (page zero), so the handler could do that one load or store
    itself (decode it, access the guest memory, step past it). Slow but
    correct. 32-bit programs are still far off for other reasons (WOW64, x86-32
    through FEX), not ruled out by this.
  - Inside macOS's three ranges (4-12 GiB, the block near 32 GiB, 63-448 GiB):
    a kernel access there does *not* fault: it silently reads macOS's own
    memory. Simplest rule: ReactOS gives programs nothing there, and moves EXEs
    based at 0x140000000 (all that have relocations). Without that rule, every
    kernel use of a user pointer would have to be checked or rewritten.
- **Switching processes is the cost to watch.** Dropping the mirror costs
  about 0.7 us for every group that the kernel touched. Ways to cut it, not yet
  tried:
  - drop the mirror only when the kernel touches the memory of a process other
    than the one mirrored, not at every switch (kernel threads, idle and
    threads of the same process need none);
  - prepare each process's mirror once and switch it with one call, if macOS
    can map a whole prepared range at once (`mach_make_memory_entry_64` of the
    range, then `mach_vm_map` over it [I]);
  - mirror in larger pieces where the program's memory allows.
- First touches at 3.7 us each would add up for a system call that touches
  many new groups; most touch one or two.

Not tested here: the VM side (linoxs shows guest RAM shared with the VM
works), several threads touching at once, and the fault handler on the stack
of NT kernel code.

## Part 2: lazy switch (`lazy.c`, `lazy-results.txt`)

Run 21 Dec 2026, Apple M4 Pro, macOS 26.7.3, load about 2; best of 5; two runs agree
within about 10%. Build: `cc -O2 -o lazy lazy.c`.

**The idea.** A context switch only changes `current`. The mirror keeps belonging
to its owner and is dropped at the next kernel entry that may touch user memory
(a system call) for a different process. Timer interrupts, kernel threads and
idle never touch user memory, so they never drop it.

**The test.** Four pretend processes use the *same* addresses with *different*
memory, as Windows processes do, so a stale mirror would give wrong data
silently. Simulated scheduler and system calls (each reads 2-3 user groups).
Checked: every value read through the mirror, and a process passing an address
only another process has must get an access violation (sigsetjmp stands in for
NT's `__try`).

| Workload | Eager | Lazy | Lazy faster by |
|---|---|---|---|
| One busy process, timer ticks run a kernel thread (20,000 syscalls) | 195 ms, 20,000 drops | 10 ms, 0 drops | 20x |
| Interactive: one app, 3 background processes wake 1 in 100 | 220 ms, 20,400 drops | 64 ms, 400 drops | 3.5x |
| Two busy processes time-sliced, 50 syscalls a slice | 118 ms, 2,399 drops | 71 ms, 399 drops | 1.7x |
| Ping-pong: a different process at every syscall | 170 ms | 171 ms | 1.0x |
| Three processes in turn, one reading 1,000 groups now and then | 326 ms | 329 ms | 1.0x |

Correct in all: 0 wrong values; 104,000 of 104,000 bad pointers faulted.

**What it means.**
- Lazy costs one comparison at kernel entry and removes almost all drops when
  one process does most of the work, which is the common desktop case.
- It does nothing when a different process makes every system call
  (client/server pairs, pipelines). There each switch costs about 8.5 us:
  about 2 us dropping the two groups and about 6 us faulting them back in.
  **Re-faulting, not dropping, is the larger cost.** That is what the other
  idea (prepare each process's mirror once and switch it with one call) would
  have to fix; not tried yet.
- Where a lazy check has to go in ReactOS: at system call entry and before any
  kernel code that touches user memory outside a system call (APC delivery,
  user-mode callbacks, `KeStackAttachProcess` / `MmCopyVirtualMemory`, which
  read another process's memory and must switch the mirror both ways) [I].

## Part 3: putting a mirror back in one go (`prep.c`, `prep-results.txt`)

Run 21 Dec 2026, Apple M4 Pro, macOS 26.7.3, load 2.3-3.4 (other work running);
best of 5 runs of 2,000 switches; three runs agree within about 10%. Build:
`cc -O2 -o prep prep.c`.

**The test.** The worst case from part 2: two processes alternate at every
system call, and each call the kernel reads the process's whole "kernel
working set" (the groups the kernel touched before). Five ways of switching:

- `refault`: drop group by group, fault back in (part 2's way)
- `replay`: drop group by group, map the set back with one mmap each, no signals
- `remap`: each process keeps a prepared copy of its mirror at a staging
  address above the user range (16 TiB); switching is one mmap over the old
  span plus one `mach_vm_remap` of the copy (pages shared, not copied)
- `remap1`: as remap, but drop group by group
- `remap0`: as remap, with no drop, because the remap overwrites the old mirror

Microseconds per switch, including the reads:

| Groups in the set | refault | replay | remap | remap1 | remap0 | no switch |
|---|---|---|---|---|---|---|
| 1 | 6.0 | 3.8 | 3.8 | 4.0 | 3.5 | 0.00 |
| 2 | 7.9 | 5.5 | 4.9 | 5.2 | 4.6 | 0.00 |
| 16 | 50 | 31 | 21 | 24 | 20 | 0.04 |
| 256 | 772 | 472 | 294 | 341 | 293 | 0.77 |
| 1,024 | 3,196 | 2,009 | 1,255 | 1,500 | 1,257 | 3.1 |

Where remap's time goes, for 256 groups: dropping the old span 145 us, the
remap call 54 us, then 89 us of page faults inside macOS on the kernel's first
reads (no signals; `madvise(WILLNEED)` does not avoid them).
Correct in all: 0 wrong values; the other process's address faulted every time.

**What it means.**
- The prepared mirror is **about 2.5x cheaper than refaulting**, and replay
  (no prepared copy) gets 1.5x with nothing to keep in step. Remap without a
  separate drop is simplest and as fast as any.
- It is **still about 1.2 us per group plus about 2.5 us per switch.** That
  is macOS's own VM work: removing the old mappings, making new ones, and the
  first-touch faults. No user-level call does less, so this is about the
  floor for any design where one macOS address space shows one process at a time.
- In practice the kernel working set of a system call is a few groups, so
  a switch costs 4-8 us when processes alternate at every call, and nothing
  when they don't (part 2). Compared with linoxs's 0.8 us system call, ping-pong
  workloads (pipes, client/server on one machine) would be several times
  slower than on Windows; single-program workloads would not notice.
- The prepared copy must be kept in step whenever NT changes a page table entry
  of a group in it (unmap, page out, protection change): the same ~95 PTE-write
  places that already have to update the VM's shadow tables.

**Not tried: avoiding the remap altogether** [I]. Give each Windows process its
own macOS process that maps the NT kernel's memory as shared memory at the same
address, plus that one Windows process's mirror, which then never changes.
A context switch hands the CPU from one macOS process to another and remaps
nothing. That is how User-mode Linux's old "skas" modes worked. It
is a much bigger change (kernel state shared between macOS processes, host
resources per process), so it only makes sense if the 4-8 us ping-pong cost
proves to matter.
