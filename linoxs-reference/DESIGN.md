# Linux kernel in macOS userspace: design brief

Status: M0 exit test met (18 Dec 2026, see below); M0 report and M1 in progress. Brief written 18 December 2026; first verification
pass the same day (see "Verification log" at the end). Project name: **linoxs**.

## Summary

Run a real Linux kernel as an ordinary macOS process on Apple Silicon. Linux
programs execute directly on the CPU inside a kernel-less VM made with
Hypervisor.framework. Their syscalls and page faults trap out to the Linux
kernel running in macOS userspace.

```
 Linux programs        EL0, inside an HVF VM, native speed
 ------------------    trap: syscall / page fault
 shim                  EL1, inside the VM, tiny, no policy
 ------------------    hvc -> VM exit
 Linux kernel (UML)    ordinary macOS process
 macOS host layer      threads, files, sockets, timers
 ------------------
 XNU                   unmodified
```

This is not a conventional VM, where the Linux kernel is inside the guest. It
is not syscall translation either, where there is no Linux kernel at all.

## Goals

- Run a single Linux binary as if it were a Mac command:
  `linoxs run ./server --port 8080`
- Run a container image transparently, with no daemon or VM to manage:
  `linoxs run --image alpine:3 sh`

"Transparent" is taken to mean:

- stdin/stdout, TTY, signals and exit codes pass through
- selected host directories are visible inside
- listening ports are reachable on the Mac's localhost
- no root, no kext, no reduced-security boot mode

## Non-goals for the first version

- Kernel extensions, or anything needing changed boot security
- Intel Macs, or x86-64 Linux binaries
- GPU access, GUI apps, nested virtualisation
- `docker build`, Compose, or a Docker-compatible API
- Beating a conventional VM on syscall-heavy workloads

## Confidence labels

- **[S]** stated by a source listed at the end (read as a page summary or
  search extract, not a code review)
- **[I]** engineering inference; test before relying on it
- **[V]** checked against source code or Apple's SDK headers; the
  verification log says where

## Prior art: evaluate before writing code

| Project | What it offers | Relevance |
|---|---|---|
| Carrick | Syscall translation on HVF, no Linux kernel, written in Rust. Runs OCI images, has private PID namespaces and a Docker-compatible CLI. Its own LTP baseline is 587/896 (65.5%) MATCH on a curated 896-test differential subset; 75% is a stated target, not a result. Apache-2.0 OR MIT. [V] | Closest competitor, and a reference for the trap path |
| zalexdev/linux-um-arm64 | User-mode Linux (UML) for arm64, Linux 7.2-rc4 base, 38 commits on top. Boots Alpine and Debian 12 with 4K and 16K pages; runs dockerd with overlay2 on cgroup v2. [V: README and Kconfig at pinned commit] | Kernel starting point |
| uKontainer / LKL | Linux Kernel Library used under a containerd port to run Linux applications on macOS. [S] | Earlier proof that Linux kernel code can run in macOS userspace |
| Apple container | One lightweight conventional VM per container. [S] | Performance and usability baseline |
| gVisor (KVM platform) | Userspace kernel with guest execution under hardware virtualisation. [I] | Design reference for address-space switching |

### Why build this if Carrick exists?

Carrick already covers much of both goals. The case for this project is
fidelity: real namespaces, cgroups, overlayfs, netfilter, /proc, ptrace, BPF and
memory-management semantics, rather than reimplementations. If M0 finds no
workload that needs this, contributing to Carrick is the better use of time.

Carrick's own docs give concrete gaps to test against (see
`docs/workloads.md`): `ptrace(2)` is mostly `ENOSYS`; BPF programs are
validated but never executed; `setns` is deferred and `unshare` is "accepted in
a degraded form"; `fork()` in a multithreaded process without exec is refused
with `EAGAIN` by a deliberate safety guard. [V: carrick HEAD, 18 Dec 2026]

## Architecture

### 1. Kernel: UML, not LKL

Start from the arm64 UML port. UML already has user processes, guest page
tables and a separate host-OS layer (`arch/um/os-Linux`). LKL is designed as a
library and would need a process and memory-protection model added. [I]

The work is to add a macOS host layer beside `os-Linux`, and replace UML's
ptrace/seccomp process handling (`arch/um/os-Linux/skas/`) with an HVF backend.

The host interface is one header, `arch/um/include/shared/os.h` (about 160
functions). The skas seam the HVF backend replaces is small and named:
`start_userspace`, `userspace`, `map`, `unmap`, `syscall_stub_*`. See
`docs/host-inventory.md`. [V]

### 2. Guest memory: one shared physical memory region

- Allocate one region as Linux "physical" RAM. Map it in the kernel process,
  and into the VM with `hv_vm_map`. UML already models RAM as one host file
  (`create_mem_file`) mapped into the kernel. [V]
- Each Linux process needs its own stage-1 page tables, stored in that region.
- Copy-on-write, fork, mmap and shared memory then stay ordinary Linux memory
  management. No macOS fork is needed. [I]

**Correction (M0):** the brief said the stage-1 tables are "maintained by the
hosted kernel". UML's page tables are not in hardware format: they use a
software bit layout (`_PAGE_PRESENT 0x001`, `_PAGE_NEEDSYNC 0x002`, `_PAGE_RW
0x020`…, `arch/um/include/asm/pgtable.h`) and are pushed to the host lazily by
`um_tlb_sync()` (`arch/um/kernel/tlb.c`) as `map`/`unmap` calls. [V] So the
HVF backend must either

- (a) keep **shadow** arm64 stage-1 tables per mm, built from those
  `map`/`unmap` calls: no change to generic UML mm, and it reuses the existing
  seam; or
- (b) change UML's PTE format to arm64 hardware descriptors, so the guest walks
  the kernel's own tables: no duplication, but a deep change to the port.

Proposed: (a) for M3, revisit (b) only if profiling says so. See
`docs/decisions/0002-shadow-stage1-tables.md`.

### 3. VM topology: start with A

Hypervisor.framework allows one VM per macOS process: `hv_vm_create` "Creates
a VM instance for the current process". [V: `hv_vm.h`]

| | A: one VM, many address spaces | B: one VM per Linux process |
|---|---|---|
| Switch process | Change TTBR0_EL1 | Switch macOS process |
| fork | New page tables | New macOS process and VM, mapping the same RAM |
| Trap to kernel | Same process | Cross-process IPC on every trap |
| Visible in Activity Monitor | One process | One per Linux process |
| Isolation between programs | Guest page tables | Guest page tables plus separate VMs |

Recommendation: A. It avoids IPC on every syscall and makes fork simple. The
per-process "micro VM jail" idea (B) stays possible as hardening, so keep the
backend interface topology-neutral. Note that B adds little isolation if every
VM maps all guest RAM; it would need per-process mappings to be worthwhile.

### 4. EL1 shim

A syscall from EL0 lands at EL1 in the guest, not in the host. The shim is a
small, position-fixed assembly blob that provides:

- the exception vector table (VBAR_EL1)
- forwarding of syscalls, page faults and other exceptions through `hvc`
- return to EL0 with the registers the kernel supplies
- TLB invalidation on request, since the kernel is outside the VM and cannot
  issue guest TLBI itself. [V: M1 — with invalidation skipped, stale
  translations are used every time (`spikes/hvf-trap`, `tlb` test)]

It must be mapped EL1-only in every address space. Use a non-zero `hvc`
immediate: Carrick uses `hvc #2` for its syscall/exception forward path (and
`#3`, `#4` for other exits). [V: `carrick-hal/src/trap.rs`,
`carrick-vmm-hvf/src/hvf_aarch64_engine.rs`] **Correction (M1):** the brief
said `hvc #0` is consumed as SMCCC. On HVF it is not: `hvc #0` exits to the
host like any other immediate (EC 0x16, imm 0), even with x0 = PSCI_VERSION.
[V] SMCCC is only a convention the VMM may implement, so a non-zero
immediate is kept to stay clear of any PSCI emulation we add later.

M1 built this shim (`spikes/hvf-trap/src/shim.S`). Findings [V]:

- Put the shim in TTBR1 (high VA, EL1-only pages). Then it is in every
  address space without appearing in any user table.
- **The shim should save the register frame itself.** Reading and writing
  EL0 registers from the host with `hv_vcpu_get/set_reg` costs ~450 ns per
  trap for x0-x30 plus EL0 system registers, and ~720 ns with FP/SIMD. Having
  the shim `stp`/`ldp` the same frame into guest RAM, where the host reads it
  as memory, costs ~0-10 ns. The frame is the natural home for `pt_regs`.
- TLB requests go through a mailbox page that the shim drains before `eret`.

### 5. Trap flow

1. Program executes `svc #0`; the CPU enters the shim at EL1.
2. Shim saves the EL0 register frame (with ESR_EL1, FAR_EL1) into guest RAM
   and executes `hvc`; `hv_vcpu_run` returns in the kernel process.
3. Backend uses that frame as `pt_regs` (no per-register HVF calls, see §4),
   then classifies the trap using ESR_EL1 and FAR_EL1.
4. The Linux kernel handles the syscall, fault or signal.
5. The kernel may schedule another task: save and restore registers,
   including FP/SIMD and TPIDR_EL0, and switch TTBR0_EL1.
6. Apply pending TLB work, then resume the vCPU.

Preemption: a host timer thread calls `hv_vcpus_exit` to force a running vCPU
out. If the vCPU is not running at that moment, its next `hv_vcpu_run`
returns immediately. [V: `hv_vcpu.h`]

### 6. Host services

| Linux need | First implementation | Later |
|---|---|---|
| Root filesystem | ext4 image file via UML's ubd block device | Cached, layered images |
| Mac directories | UML hostfs, ported | Better ownership and file-watch mapping |
| Networking | Userspace NAT, outbound only | Port publishing on localhost |
| Console | Host TTY passthrough | Window resize, detach |
| Time | Host monotonic clock | vDSO-style fast path |

Keep Linux root filesystems inside an ext4 image. macOS volumes are usually
case-insensitive and handle ownership differently.

### 7. Container images

1. Pull the manifest, config and arm64 layers from the registry.
2. Verify digests.
3. Apply layers, including whiteouts, into an ext4 image.
4. Boot the kernel with a small init.
5. Apply the image config: environment, user, working directory, entrypoint.
6. Start with chroot/pivot_root, then add mount, PID, network and user
   namespaces, and cgroups. Try stock runc before writing a custom runtime.

Use one kernel instance per `linoxs run` at first. Sharing a kernel between
containers is a later optimisation, and weakens the isolation between them.

## Main risks

| # | Risk | Why it matters | First response |
|---|---|---|---|
| 1 | Syscall cost | Every syscall is a VM exit plus a round trip through userspace. Measured in M1: ~740 ns per trap vs ~72-80 ns for a native Linux syscall, ~9-10x; ~95% of it is the bare HVF exit+entry (~700 ns), which we cannot shorten from userspace | The clock is answered in the vDSO (10 ns). No other call is answered without an exit. Avoid per-register HVF calls (§4) |
| 2 | Kernel binary format | Linux builds as ELF with GNU linker scripts; macOS runs Mach-O | **Resolved (decision 0003):** a Mach-O host loads the ELF kernel and passes a host-call table. Linking the kernel as Mach-O is blocked by ELF section syntax and linker scripts. [V: `spikes/kernel-format`] |
| 3 | Page size | macOS host pages are 16K; Linux images mostly assume 4K. The port's own Kconfig: "a UML guest's PAGE_SIZE cannot be smaller than its host's — the guest's pages are host mmap()s" [V] | Boot with 16K guest pages (the port supports them), then solve 4K. Guest stage-1 tables can use 4K regardless; kernel-side mappings are the hard part |
| 4 | Reserved register x18 | macOS reserves it | Build the hosted kernel with `-ffixed-x18` and `CONFIG_SHADOW_CALL_STACK=n` (SCS uses x18). Guest programs are unaffected, as their registers belong to the vCPU [I] |
| 5 | UML host assumptions | Relies on Linux signals, mmap, futex, epoll, signalfd, timer_create, memfd and seccomp behaviour | Inventory done in `docs/host-inventory.md` [V] |
| 6 | Multithreading | The tree has UML SMP and the arm64 port selects it, but "the userspace code of normal threads still runs within their respective single-threaded stubs" (`arch/um/Kconfig`, `config SMP`) [V] | **Resolved (decision 0009):** threads of one program run at the same time, one vCPU per Linux CPU. The limit was in the seccomp stub design, which the HVF backend replaces |
| 7 | Unmerged arm64 port | May change or stall | Pinned at `32e5e10b81d8882bdaf77b71e4106a941840c750` (17 Oct 2026). Keep our patches separate |

macOS 26 added a 4KB IPA granule option for VM physical mappings
(`hv_vm_config_set_ipa_granule`, `HV_IPA_GRANULE_4KB`, `API_AVAILABLE(macos(26.0))`).
[V: `hv_vm_config.h`] It may help with fine-grained mappings but does not fix
risk 3 on the kernel side.

## Milestones

Each has an exit test. Do not start the next until it passes.

### M0: Validate the premise (research only)

- Run Carrick and Apple container against 5 to 10 target workloads. Record
  failures and timings.
- Build and boot the arm64 UML port on an arm64 Linux machine or VM.
- List every host function UML calls, with its macOS equivalent.

Exit: at least one worthwhile workload that Carrick fails because it has no
real kernel. Otherwise stop and reconsider.

**Met, 18 Dec 2026.** A cgroup v2 memory limit (workload 07) is enforced by
Apple container's kernel and by the UML kernel, and fails on Carrick
`1e600813` ("memory controller not available"). The owner counted it as
worthwhile. Results in `docs/workloads.md`.

### M1: HVF trap prototype (no Linux kernel)

- Standalone signed macOS program: one VM, one vCPU, shim, page tables, a
  static arm64 ELF.
- Stub handlers for write and exit. Handle a page fault by mapping a page and
  resuming.

Exit: hello world prints; a demand-paged program works; median trap round trip
is measured over at least 1 million calls and compared with a native Linux VM
syscall.

Decision point: estimate the slowdown on the M0 workloads from their syscall
rates before continuing.

**Exit test passed, 18 Dec 2026** (`spikes/hvf-trap/README.md`). Hello world
prints; a demand-paged program (32 MiB anonymous mmap, 8,192 faults, plus
stack growth) works; TLB invalidation, register preservation and EL1-only
shim mappings are tested, with negative controls. Trap round trip for
`getppid`, 5 runs x 1M calls, median of batch means: **739 ns** (per-call
median 750 ns at 41.67 ns timer resolution), M4 Pro, macOS 26.7.3, Apple
clang 21.0.0; the bare HVF exit+entry floor is 697 ns. Native Linux in Apple
`container`: 79.5 ns (5-run median, `results/m0/20261218-173730-container`,
run in the same minutes as the M1 runs) and 71.8-74.4 ns (three earlier
single runs). So **~660 ns extra per syscall, ~9-10x**. Other runs of the
same benchmark ranged 664-775 ns as machine state changed (native macOS
`getppid` moved 75-82 ns in step). The decision-point estimate still needs
the M0 workloads' syscall and page-fault rates (plan task 0.13).

### M2: Kernel boots on macOS (no user programs)

Resolve risk 2 with a small spike. Port memory, threads, timers, console and
block I/O.

Exit: kernel boots to mounting an ext4 root and panics only because init
cannot run.

**Met 18 Dec 2026.** `tools/m2/boot-test.sh` boots the
UML kernel (decision 0003 image, decision 0004 boundary) as a macOS process:
"VFS: Mounted root (ext4 filesystem) readonly on device 98:0", then
`init_new_context: start_userspace failed: -38` and "Kernel panic - not
syncing: No working init found". About 0.4 s from start to the panic (5
runs, 0.39-0.41 s, wall clock from the script; M4 Pro, 24 GB, macOS 26.7.3).
Risk 2 resolved as decision 0003 predicted.

### M3: First user process

Join M1 and M2: HVF backend for UML, single vCPU, 16K guest pages if needed.

Exit: static BusyBox shell runs; fork, exec, pipes, signals and COW tests pass.

**Met 18 Dec 2026.** `tools/m3/exit-test.sh` boots linoxs on an ext4 root
with Debian's static BusyBox (1.37.0) and seven static test programs
(`tools/m3/tests/`): fork/exec (including 100 fork+exec+wait in a row),
4 MiB through a pipe, signals (handlers, kill between processes,
alarm+pause, SIGSEGV with si_addr, default actions), copy-on-write of an
8 MiB heap, preemption of a spinning process, and BusyBox shell pipelines,
subshells and background jobs. 22 checks pass, init powers off, linoxs
exits 0 in about 2 s from start. 5 of 5 runs passed after the last fix (12
of 12 before the timing program was added). Backend design: decision 0005.

Measured inside the guest (`tools/m3/tests/07-timing.c`, CLOCK_MONOTONIC,
best of 5 batches; 5 runs; M4 Pro, 24 GB, macOS 26.7.3, 16 KiB guest
pages): getppid round trip 761-775 ns (M1's bare trap was 739 ns);
first-touch write fault 5.15-5.25 us; fork+_exit+wait 98-100 us;
fork+exec(/bin/true)+wait 231-234 us.

### M4: Goal 1, single binaries

`linoxs run ./binary`, with stdio, signals, exit codes, host directory access
and outbound networking. Dynamic binaries work given a matching Linux root
filesystem.

Exit: a static Go HTTP server and a dynamically linked program both run.

**Status 19 Dec 2026: exit met.** `tools/m4/exit-test.sh`: 10 of 10
checks pass, 3 runs out of 3 (exit codes and argv, stdout and stderr apart, 1 MB on stdin,
SIGPIPE, host SIGINT, a read-write volume, a dynamically linked program
with a Debian 13 root, the static Go HTTP server's self-test, 200/200
requests over loopback, ping through eth0 to a test peer, `wget` of
example.com through the NAT, and a guest httpd reached through `-p`).
The NAT is `linoxs-net`, libslirp 4.9.8 from Homebrew (decision 0006). A
`linoxs run` of a static program takes about 0.43 s from start to exit
(wall clock, M4 Pro, macOS 26.7.3).

### M5: 4K pages and compatibility

Exit: Alpine and Debian userspaces run; selected LTP syscall, mm and IPC
suites are tracked in CI.

### M6: Goal 2, container images

`linoxs run --image ...` with pull, cache, config, namespaces and port
publishing.

Exit: alpine, nginx, postgres and node images run unmodified.

**Met 19 Dec 2026** (decision 0007). `linoxs run --image` pulls,
caches and unpacks an image and applies its config
(`tools/m6/exit-test.sh`). The unmodified alpine:3, nginx:latest,
postgres:17 and node:22 images run; nginx and postgres as servers behind
published ports (plan 6.4). Start to exit of `true` in an image
already in the store, 10 runs each: debian:13 median 0.31 s, postgres:17
0.41 s (wall clock, M4 Pro, macOS 26.7.3). Stock runc and
dockerd run inside a guest (`tools/m6/docker-test.sh`), and 34 of 34 other
popular images pass a short test (`docs/m5-16k-compat.md`).

### M7: Multiple vCPUs, then performance

Cross-vCPU TLB shootdown, parallel threads, trivial-syscall fast paths.

Several CPUs: done 19 Dec 2026 (decision 0009, `docs/plan.md` M7). Fast
paths: the clock only; other calls simple enough for one are under 3% of what
real programs make, so none is planned (plan 7.6).

## Repository layout

```
docs/DESIGN.md          this file
docs/decisions/         one short record per decision
docs/host-inventory.md  UML host calls and macOS equivalents (M0)
docs/workloads.md       M0 candidate workloads and results
docs/dev-setup.md       machine setup
tools/hvf-check/        confirms HVF + ad-hoc signing on this machine
spikes/hvf-trap/        M1, disposable; s1pt (stage-1 tables) and the shim are meant to move to host/ and shim/
tools/minild/           tiny static ELF linker for tests/guest (no ld.lld on macOS)
shim/                   EL1 assembly (later)
host/                   macOS host layer and HVF backend (later)
kernel/                 pinned kernel source reference and patch series (later)
cli/                    run command and image handling (later)
tests/guest/            small static Linux test programs (M1)
bench/                  trap latency and workload benchmarks (later)
```

Languages: C and assembly for `shim/` and `host/`, since they meet kernel code
directly; Rust or Go for `cli/`.

Licensing: the Linux kernel is GPL-2.0. Assume the host layer linked into it
must be compatible; keep the CLI a separate program. Get proper advice before
distributing.

Owner direction (19 Dec 2026): keep every GPL-licensed component as
GPL, and keep its notices (SPDX lines, copyright headers, COPYING and
licence texts) intact, including in code we lift from the kernel or
other GPL projects. Notices of non-GPL components we use (libslirp's
BSD-3-Clause, glib's LGPL-2.1+) are kept too.

## Working rules

- Work milestone by milestone. Do not scaffold later milestones.
- Check every [S] and [I] claim we depend on against source code or Apple's
  headers, mark it [V], and record it in the log below. Correct this file when
  one is wrong.
- HVF work needs a real Apple Silicon Mac and a binary signed with
  `com.apple.security.hypervisor`. Ad-hoc signing is enough [V:
  `tools/hvf-check`].
- Keep M1 independent of the Linux kernel, so trap bugs and kernel bugs are
  never debugged together.
- Report benchmark numbers with hardware, macOS version and method. Never
  present an estimate as a measurement.
- Ask the owner before changing the goals, the choice of UML, or topology A.

## Open questions for the owner

1. Which real workloads should decide whether this is worthwhile over
   Carrick? A proposed list is in `docs/workloads.md`.
2. Minimum macOS version: **answered (owner, 19 Dec 2026): macOS 26**, the
   version on the development Mac (26.7.3). Older versions are not tested
   or supported.
3. Usable tool or research project: **answered (owner, 19 Dec 2026): a
   research project for now.** Stop conditions are applied as research
   questions (measure and write up), not as product gates; packaging,
   distribution and support for other Macs are not goals yet.
4. Page tables: **answered (owner, 19 Dec 2026): shadow tables, option
   (a)** (decision 0002).

## Verification log

| Claim | Result | Where checked |
|---|---|---|
| One VM per macOS process | Confirmed | `Hypervisor.framework/Headers/hv_vm.h`, SDK MacOSX27 |
| `hv_vcpus_exit` forces vCPU exit | Confirmed; also pre-arms the next run | `hv_vcpu.h` |
| macOS 26 4KB granule | Confirmed: `hv_vm_config_set_ipa_granule`, macOS 26.0 | `hv_vm_config.h` |
| Carrick uses `hvc #2` | Confirmed | carrick HEAD, `crates/carrick-hal/src/trap.rs` and others |
| Carrick reports 75% LTP | **Wrong**: 587/896 (65.5%) on a curated subset; 75% is a target | carrick `docs/ltp-baseline/path-to-75.md` |
| UML arm64 boots Alpine/Debian, 4K and 16K | Confirmed as the port's own claim | port README at pinned commit |
| UML SMP does not parallelise threads of one process | Confirmed | `arch/um/Kconfig` `config SMP` help |
| UML guest page size ≥ host page size | Confirmed | `arch/arm64/um/Kconfig` comment on `HAVE_PAGE_SIZE_16KB` |
| Kernel maintains hardware stage-1 tables | **Wrong for UML as is**: software PTE format, synced via `um_tlb_sync` | `arch/um/include/asm/pgtable.h`, `arch/um/kernel/tlb.c` |
| Mach-O process can run ELF code it wrote to anonymous memory (R+X via `mprotect`, no `MAP_JIT`) | **Confirmed**, ad-hoc signed, no hardened runtime | `spikes/kernel-format/run.sh`, 18 Dec 2026 |
| Signals into ELF code, `longjmp` out of a handler, PC fixup written back to the Darwin context | **Confirmed** | same |
| Ad-hoc signing is enough for HVF | **Confirmed**: ad-hoc signed with `com.apple.security.hypervisor` runs; the same binary without it gets `HV_DENIED` (0xfae94007) from `hv_vm_create` | `tools/hvf-check/run.sh`, 18 Dec 2026, M4 Pro, macOS 26.7.3, Apple clang 21.0.0 |
| Non-zero `hvc` immediate reaches the host | **Confirmed** for `hvc #2` at EL1, MMU off: exit reason EXCEPTION, ESR 0x5a000002 (EC 0x16, imm 2). `hvc #0` not tested | same run |
| 4KB IPA granule usable | **Confirmed** at VM creation: default is 16KB; asking for 4KB is accepted and a VM runs with it | same run |
| HVF limits on this machine | 64 vCPUs max; IPA 36 bits by default, 40 max | same run |
| Ad-hoc signing and `hv_vm_allocate` + one `hv_vm_map` of the whole RAM region | Confirmed: works with the default 16 KiB IPA granule, 256 MiB region | `spikes/hvf-trap`, 18 Dec 2026, M4 Pro, macOS 26.7.3, Apple clang 21.0.0 (same for the rows below) |
| HVF advances PC past `hvc` | **Confirmed**: after an `hvc` exit the vCPU's PC is the next instruction (vector + 4), so resuming without touching PC runs the following `eret` | `--stats` output, "PC after hvc" |
| `hvc #0` is consumed as SMCCC | **Wrong for HVF**: `hvc #0` exits to the host (ESR 0x5a000000), also with x0 = 0x84000000 (PSCI_VERSION) | `tools/hvf-check/hvf_check.c` variant |
| 4 KiB stage-1 granule usable on the M4 Pro | **Confirmed**: ID_AA64MMFR0_EL1 = 0x10000f100022 (TGran4 and TGran16 supported, **TGran64 not**, 16-bit ASIDs, PARange 40 bits); host-built 4 KiB, 48-bit tables run EL0 code | `hv_vcpu_get_sys_reg(HV_SYS_REG_ID_AA64MMFR0_EL1)` |
| Host can set MMU and EL1 state with `hv_vcpu_set_sys_reg` and start the vCPU at EL1 | Confirmed: SCTLR/TCR/MAIR/TTBR0/TTBR1/VBAR/SP_EL1/CPACR/ELR/SPSR set from the host, CPSR = EL1h, PC = shim `eret` | `src/main.c` `vcpu_setup_el1` |
| Kernel outside the VM needs the guest to run TLBI | **Confirmed**: skipping it makes every read after `MADV_DONTNEED` hit the stale page (1512/1512) | `tests/guest/tlb.c`, `--skip-tlbi` |
| Cost of HVF register accessors | **Measured**: copying x0-x30 + 5 EL0 system registers out and back per trap adds ~450 ns; with q0-q31 ~720 ns; writes also slow the next `hv_vcpu_run` by ~110 ns. The same frame saved by the shim in guest RAM costs ~0-10 ns | `spikes/hvf-trap/bench.sh`, `results/m1/20261218-173327` |
| Trap round trip vs native syscall | **Measured**: 739 ns (floor 697 ns) vs 79.5 ns native Linux in `container` (5 runs) / 71.8-74.4 ns (3 earlier runs) | same; `results/m0/` |
| `hv_vcpu_get_simd_fp_reg`, `HV_REG_FPCR/FPSR`, `HV_SYS_REG_TPIDR_EL0`, `HV_SYS_REG_SP_EL0` exist | Confirmed | `hv_vcpu.h`, `hv_vcpu_types.h`, SDK MacOSX27 |
| `hv_vm_allocate` | Confirmed: macOS 12.1+, size a multiple of PAGE_SIZE, free with `hv_vm_deallocate` | `hv_vm_allocate.h` |
| Guest RAM can be a MAP_SHARED POSIX shm mapping, coherent with the host's other mappings of it | **Confirmed** | `spikes/m3-probes`, 18 Dec 2026, M4 Pro, macOS 26.7.3 |
| A host signal during `hv_vcpu_run` stops the guest | **Wrong**: the handler runs on that thread but the guest keeps running (run ended by the 2 s watchdog); calling `hv_vcpus_exit` in the handler returns CANCELED after 20.7 ms | same |
| Hypervisor.framework threads can receive process-directed signals | **Confirmed** (by its effect): the virtual-clock thread inherits the creating thread's mask; SIGALRM landing there lost timer ticks until forwarded | `tools/m3/exit-test.sh`, decision 0005 |

## Sources

- Carrick: https://github.com/carrick-sh/carrick and https://carrick-website.pages.dev/blog/introducing-carrick
- UML arm64 port: https://github.com/zalexdev/linux-um-arm64 (pinned `32e5e10b81d8882bdaf77b71e4106a941840c750`)
- UML arm64 RFC thread: https://ratatoskr.run/lkml/2026/08/17417475/t
- UML SMP series: https://lwn.net/Articles/1043532/
- UML documentation: https://docs.kernel.org/7.1/_sources/virt/uml/user_mode_linux_howto_v2.rst.txt
- Hypervisor.framework: https://developer.apple.com/documentation/hypervisor
- HVF granule update: https://developer.apple.com/forums/tags/hypervisor
- uKontainer talk: https://av.tib.eu/media/52439
- uKontainer paper: https://dl.acm.org/doi/pdf/10.1145/3453933.3454011
- Apple container: https://en.wikipedia.org/wiki/Apple_container
- xnulinux, the reverse project: https://github.com/AFK-surf/xnulinux
