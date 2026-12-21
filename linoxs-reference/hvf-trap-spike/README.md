# M1: HVF trap prototype

A standalone macOS program that runs static aarch64 Linux ELF programs at EL0
in a kernel-less Hypervisor.framework VM. No Linux kernel is involved:
syscalls are stubs and page faults are served from a trivial VMA list. This
milestone exists to prove the trap path and measure its cost before any
kernel work (DESIGN.md, M1). It is a spike: disposable, but `src/s1pt.[ch]`
and `src/shim.S` are written to be lifted into `host/` and `shim/` in M3.

```
spikes/hvf-trap/
  build.sh        build + ad-hoc sign (com.apple.security.hypervisor) + guests
  test.sh         exit tests: every guest program under every shim mode
  bench.sh        5 x 1M-call trap benchmark -> results/m1/<timestamp>/
  src/main.c      VM, vCPU, loader, stub syscalls, fault handling, run loop
  src/s1pt.[ch]   stage-1 table builder/editor (reusable, see decision 0002)
  src/shim.S      the EL1 shim (guest code, copied into guest RAM)
  src/shim_abi.h  shim layout and register-frame offsets, shared with C
tests/guest/      test programs (asm and freestanding C), build.sh, lld-check.sh
tools/minild/     a small static ELF linker (there is no ld.lld on this Mac)
```

## Run it

```sh
spikes/hvf-trap/test.sh                      # all exit tests
build/hvf-trap/hvf-trap --stats build/guest/hello
spikes/hvf-trap/bench.sh                     # ~1 minute
```

`hvf-trap [--stats] [--bench] [--trace] [--shim plain|framed|framed-fp]
[--regs gpr|all] [--ram MiB] prog [args...]`; `--floor N` and `--native N`
run the reference loops. See the comment at the top of `src/main.c`.

## How it works

- **One VM, one vCPU** (topology A). One guest RAM region (256 MiB default)
  from `hv_vm_allocate`, mapped once with `hv_vm_map` at IPA 0x40000000 with
  the default 16 KiB IPA granule. A 4 KiB page allocator hands out guest
  physical pages for tables, the shim and user memory.
- **Stage-1 tables** are built by the host in guest RAM (`s1pt`). 4 KiB
  granule, 48-bit VA, 4 levels, 4 KiB leaves only. TTBR0_EL1 holds the user
  address space (ASID 1, nG pages); TTBR1_EL1 holds only the shim, so the shim
  is in every address space without appearing in any user table. MMU, MAIR,
  TCR, SCTLR, CPACR (FP/SIMD not trapped), VBAR, SP_EL1 are all set from the
  host with `hv_vcpu_set_sys_reg`.
- **The shim** (`src/shim.S`, mapped EL1-only: code AP=EL1 RO + UXN, data
  EL1 RW + XN) has two vector tables; the host picks one with VBAR_EL1:
  - *plain*: EL0 sync is `hvc #2; eret`. EL0's registers stay live in the
    vCPU and the host reads/writes them with `hv_vcpu_get/set_reg`.
  - *framed*: EL0 sync stores x0-x30, SP_EL0, ELR/SPSR/ESR/FAR_EL1,
    TPIDR_EL0 (and q0-q31, FPCR, FPSR if asked) into a frame in guest RAM,
    `hvc #2`, then restores everything from the frame and `eret`s. The host
    reads and edits the frame as ordinary memory.
  Other vectors use `hvc #0x10 + vector index`. Every exception from EL0 goes
  to the host; the shim decides nothing.
- **TLB invalidation**: the host cannot issue guest TLBIs. It writes requests
  (`vmalle1is`, `vae1is`, `aside1is`) into a mailbox page in the shim. With
  plain vectors it then resumes the vCPU at `shim_tlbi` instead of the `eret`;
  framed vectors check the mailbox themselves after the `hvc`. Mapping a page
  over an invalid entry needs no TLBI (demand faults); unmapping one does.
- **Loader**: static `ET_EXEC` aarch64 ELF, PT_LOAD segments mapped with
  their R/W/X permissions (PXN on all user pages), initial stack per the Linux
  ABI (argc, argv, envp, auxv with AT_PAGESZ and AT_RANDOM). Static-PIE and
  dynamic binaries are refused with a message.
- **Stub syscalls**: `write` (fd 1/2 to host stdout/stderr), `exit`,
  `exit_group`, `getppid` (returns 1), and for the paging tests anonymous
  `mmap`, `munmap`, `madvise(MADV_DONTNEED)`. Everything else returns
  `-ENOSYS` (Linux's 38, not macOS's 78).
- **Demand paging**: data/instruction aborts from EL0 with a translation fault
  inside a VMA get a zeroed page mapped and the instruction retried. The stack
  is an 8 MiB VMA with only the top 16 KiB mapped at start. Faults outside a
  VMA or permission faults end the program with SIGSEGV (status 139).

### Why a 4 KiB stage-1 granule

- The CPU supports it: ID_AA64MMFR0_EL1 = 0x10000f100022 on the M4 Pro, i.e.
  TGran4 and TGran16 supported, **TGran64 not supported**, 16-bit ASIDs,
  PARange 40 bits.
- Linux userspace mostly assumes 4 KiB pages (M5's goal), and AT_PAGESZ,
  mmap granularity and ELF segment alignment follow the stage-1 page size.
- Shadow tables built from UML's map/unmap calls (decision 0002) can express
  both 4 KiB and 16 KiB UML pages with 4 KiB leaves (a 16 KiB page is four
  entries); 16 KiB stage-1 tables cannot express 4 KiB pages.
- Stage 1 is independent of the host's 16 KiB pages: stage 2 is one
  `hv_vm_map` of the whole region.
- Cost: four levels for 48-bit VA (16 KiB granule needs three for 47 bits)
  and more TLB entries per MiB. Not measured in M1.

## Exit tests (`test.sh`)

All pass in all three shim modes (plain, framed, framed-fp), 18 Dec 2026:

| Program | Checks | Expect |
|---|---|---|
| `hello` (asm) | `write` + `exit_group` | prints the line, status 0 |
| `sysret` | unknown syscalls → -ENOSYS (38); getppid → 1; write returns count; argv arrives | 0 |
| `regs` (asm) | x1-x30, q0-q31, sp, TPIDR_EL0 and NZCV survive 1000 syscalls | 0 |
| `demand` | 32 MiB anonymous mmap, 8192 demand faults, data read back; stack grows ~260 KiB by faults | 0 |
| `tlb` | `MADV_DONTNEED` then read must see 0: 1000 single-page rounds plus one 512-page drop (whole-ASID TLBI path) | 0 |
| `segv` | write after `munmap` | SIGSEGV, 139 |
| `kprobe` | EL0 read of the shim's VA | SIGSEGV (permission fault), 139 |
| `bench` | 10,000 getppid | 0 |

Negative controls (to show the tests can fail): with `--skip-tlbi` the `tlb`
test fails all 1512 reads that follow a drop (stale TLB entries are real and the shim's
TLBI is what fixes them); a throwaway host build that clobbers x7 and q3 on
every getppid makes `regs` fail in every mode.

## Benchmark

Method: `bench.sh`. The guest runs `getppid` (x8 = 173, `svc #0`) 1,000,000
times in a loop (same loop body as `bench/m0/workloads/00-syscall.sh`). The
host takes `mach_absolute_time()` immediately after each `hv_vcpu_run`
returns; the **round trip** is the time between consecutive getppid exits, so
it covers the host handler, VM entry, `eret` to EL0, the guest loop, `svc`,
the shim's `hvc` and VM exit. Five runs per mode, thread at
QOS_CLASS_USER_INTERACTIVE (no pinning exists on macOS). `mach_absolute_time`
ticks at 24 MHz (41.67 ns), so per-call medians are quantised to 41.67 ns; the
**batch-mean median** (median of 20 batch means of 50,000 calls, M0's metric)
is not, and is the headline number. Hardware: Apple M4 Pro, 12 cores, 24 GB;
macOS 26.7.3 (25G342); Apple clang 21.0.0; AC power.

Results, `results/m1/20261218-173327` (median over 5 runs of each run's
batch-mean median; per-call median in brackets):

| Mode | Round trip | Inside hv_vcpu_run |
|---|---|---|
| floor: EL1 `hvc` loop, no register access | 697 ns [708] | — |
| plain shim, host reads only x8 + ESR_EL1, writes x0 | **739 ns** [750] | 713 ns |
| framed shim, full GPR frame saved/restored in-guest | 736 ns [750] | 726 ns |
| framed shim with FP/SIMD (q0-q31) | 747 ns [750] | 736 ns |
| plain shim, host copies GPR frame via `hv_vcpu_get/set_reg` | 1185 ns [1167] | 827 ns |
| same plus q0-q31 via `hv_vcpu_get/set_simd_fp_reg` | 1457 ns [1458] | 827 ns |
| native macOS `getppid()` on the host (reference) | 78 ns [83] | — |
| native Linux `getppid` in an Apple `container` VM (M0) | 71.8–74.4 ns, 3 runs | — |

Distributions are in the logs: plain-mode p99 is ~920 ns, p99.9 ~1.4 µs, max
tens of µs (host preemption).

Run-to-run spread: the other two saved sets give plain 740 ns
(`20261218-173239`, before the QoS change, load average ~7) and 775 ns
(`20261218-173540`), with native macOS getppid drifting 78 → 82 ns in step, so
machine state moves all numbers by ~5-10% together. An earlier exploratory run
in the same session (logs not kept) gave 664 ns plain and 625 ns floor.

What the numbers say:

1. **The cost is the VM exit itself.** The bare HVF exit+entry floor is
   ~700 ns; the whole EL0 → EL1 → host → EL0 round trip adds only ~40 ns on
   top. A trap costs **~10x a native Linux syscall** (739 vs ~73 ns), i.e.
   **~665 ns extra per syscall**.
2. **Don't move registers with the HVF accessors.** Copying the full GPR
   frame with `hv_vcpu_get/set_reg` adds ~450 ns per trap, and FP/SIMD
   another ~270 ns; writing many registers also makes the next
   `hv_vcpu_run` ~110 ns slower (827 vs 713 ns inside the run). Saving the
   frame in the shim into guest RAM costs almost nothing (736-747 ns). M3's
   backend should use the framed shim and treat the frame as its `pt_regs`.
3. Page faults are traps too: the `demand` test's 8192 faults (zeroing a
   4 KiB page each) took 15.8 ms of wall time for the whole program, ~1.9 µs
   per fault. That is a whole-program figure, not a fault-path benchmark.

## Limits (deliberate, M1 only)

Single vCPU; no interrupts or timer (no preemption); no signals delivered to
the program (fatal faults end it); `write` copies only from already-mapped
pages (EFAULT otherwise); no file-backed or fixed mmap; no brk; no
static-PIE; no libc-linked binaries tried yet (they would need more
syscalls: `set_tid_address`, `brk`, `writev`...).

The loader is not tied to minild's output: `tests/guest/lld-check.sh` links
the same objects with Debian 13's LLD 19.1.7 inside Apple `container` (lld
uses a different layout: separate R and R+X segments at 0x200000) and all
eight programs give the expected results (18 Dec 2026).
