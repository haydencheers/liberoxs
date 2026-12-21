# 0009: several CPUs

Status: accepted 2026-12-19 (M7). Within topology A and decision 0002 (a).

## What it is

A linoxs machine can have several CPUs. Each Linux CPU is one host thread
with its own vCPU; all vCPUs belong to the one VM. Threads of one program run
Linux code at the same time, on shared memory. Upstream UML's SMP support does
not go that far: it runs one thread of a process in user space at a time.

`ncpus=N` on the kernel command line, `--cpus N` on the CLI. `CONFIG_SMP=y`
always: one kernel image, with one or more CPUs.

## Removing a mapping (TLB shootdown)

The rule every multi-CPU kernel must keep: when `flush_tlb_*` returns, no CPU
can still use the old translation. UML defers: it marks the range, and the
shadow tables are changed on the way back to user space. With one CPU nobody
can tell. With several, another thread could still write to a page that was
freed.

So:

1. `flush_tlb_*` marks the range, then looks whether another CPU is running
   this address space (`um_cpu_mm[cpu].user_mm`, set before a CPU syncs and
   enters user space, cleared after). If none is, it stays lazy as before.
2. If one is, the tables are changed now, and the CPU that did it enters the
   VM itself, at EL1 in the shim, to run `tlbi ...is; dsb ish`. These are
   broadcast: the hardware drops the translation on every core and waits for
   accesses in flight. No other CPU is interrupted, and nobody is waited for.
   The price is one VM entry and exit.
3. A CPU that is *not* running the address space may hold old entries from
   earlier. The host keeps, per address space, the set of CPUs whose TLB is
   known good. A lazy flush removes the others from the set; a CPU that is not
   in the set drops the whole ASID before it enters. This also covers ASID
   reuse, so destroying an address space needs no flush.

Alternative considered: stop the other vCPUs (`hv_vcpus_exit`) and wait, as
KVM's software does for its own tables. Needs a signal or exit per CPU and a
wait for the slowest thread, which macOS may have descheduled.

The table walk in `um_tlb_sync` no longer takes `page_table_lock`, because
`flush_tlb_*` is often called with it held. "Needs sync" bits are cleared with
compare-and-swap, walks rely on page tables being freed by RCU, and
`sync_tlb_lock` orders the syncs.

## The kernel touching user memory

UML copies to and from user memory through its own mapping of RAM: it looks up
the page and copies, with no lock or reference. Another CPU could free the
page in the middle. Each CPU therefore publishes the address space it is
copying from or to (`um_cpu_mm[cpu].access_mm`), and looks the page up after
that; `flush_tlb_*` waits until no other CPU is in such a copy. At most 16
pages are copied per section: announcing takes a barrier, which after a page
of copying is slow. Futex operations on user memory become atomic.

## Interrupts between CPUs, timers

macOS has no `pthread_sigqueue` and no `timer_create`. An IPI is a bit in the
target's pending word plus `pthread_kill(SIGUSR2)` when the word was empty.
Each CPU's timer is a kqueue timer in one host timer thread, which sends
SIGALRM to that CPU's thread. Device interrupts all go to CPU 0.

An interrupt that arrives after the kernel last checked for work and before
the vCPU enters is remembered (`kicked`) and makes the entry return at once.
Before, such an interrupt could wait for the next tick.

## Per-CPU state in the VM

The shim is mapped once per vCPU at a different address (code pages shared,
mailbox and register frame private), so it finds its data PC-relatively as
before and no two vCPUs use one address for different pages.

A vCPU can keep TTBR0 pointing at an address space that has been destroyed,
and the hardware may walk those tables speculatively. Destroying one marks
such vCPUs; they load an empty table before their next entry.

"Which CPU am I" is asked constantly (`current`), and interrupts are turned
off and on many times per system call. Both are words in a small structure
per CPU (`struct linoxs_cpu`) that kernel and host share, so neither needs a
call. Its address is in a pthread key; the kernel reads that directly from the
thread's register (TPIDRRO_EL0), as Go's runtime does. The host checks at start that this
works, and stops if it does not.

## Instruction cache

Arm requires instruction-cache maintenance when a page gets new code. Neither
linoxs nor the UML arm64 port did any. The kernel now does what arch/arm64
does: the first time a page is mapped executable since it was last written by
the kernel, the host runs `sys_icache_invalidate` on it.

## Page tables freed before their mappings

Found by the test, not by thought. A program may give back so much memory that
the kernel frees a whole page table (`CONFIG_PT_RECLAIM`) while the region
stays mapped, and another thread may fault in a new table before the old
entries have left the hardware's tables. The "needs sync" mark on the empty
slot is what says so; it is now passed on to every entry of the new table.
Before the fix, 132 pages of 835,712 were written to by a program that no
longer owned them.

## Memory freed later (RCU)

Page tables are freed once every CPU has passed through a quiet point. The
way to user space now reports one each time. Otherwise a CPU busy with system
calls is seen to be quiet only when a timer tick happens to hit user code,
and freed tables piled up until memory ran out (300 MB in our test).

## Idle CPUs

Waking a sleeping thread takes macOS several microseconds. A CPU with nothing
to do first watches for work for up to 50 us, for as long as that has been
paying off lately (as Linux's haltpoll does for virtual machines).

## Cache position of the register frame

The host writes the register frame through one address and the guest reads it
through another. On the M4 these must agree in address bits 12 and 13, or
every entry is about 100 ns slower (842 against 744 ns per system call). We
take it that the first-level cache is indexed with those bits; the timing is
measured, the reason is inferred.
