# M0 report: is linoxs worth building?

18 December 2026. Covers plan tasks 0.9–0.13. Raw data is in `results/m0/`.
Workload definitions and the full pass/fail table are in `docs/workloads.md`.

## Answer

**Yes, continue.** The exit test is met: a cgroup v2 memory limit (workload
07) works on a real kernel and on the UML kernel linoxs would ship, and fails
on Carrick. The owner counted it as worthwhile on 18 Dec 2026.

The main risk has moved from fidelity to speed. A syscall trap through
Hypervisor.framework costs **739 ns**, against **79.5 ns** for a native Linux
syscall: 9.3 times as much. The estimates below put the added cost at roughly
+8% for a compiler-bound build, +44% to +73% for postgres, and +83% for a
loopback HTTP server. These are lower bounds: they count only the trap, not
UML's own syscall handling or page faults.

## Setup

- Mac: Apple M4 Pro, 12 cores, 24 GB, macOS 26.7.3 (25G342).
- Real-kernel reference: Apple container 1.8.0, 4 vCPUs and 4 GB per run.
- Carrick: commit `1e600813` (HEAD on 18 Dec 2026), built with its own
  `scripts/build-signed.sh`.
- UML kernel: zalexdev/linux-um-arm64 `32e5e10b`, plus
  `tools/uml-build/linoxs.config`, 16K pages, seccomp userspace mode, booted
  inside Apple container (`tools/uml-build`).
- Trap cost: M1 prototype, branch `claude/m1-hvf-trap-3caf58` commit
  `8a43b37` (not yet merged), `results/m1/20261218-173327` on that branch.

**Load caveat.** The machine was not idle. The M1 benchmarks and these M0
baselines ran within minutes of each other, with load averages of 3–6 on 12
cores. Treat every timing here as a first measurement. Rerun on an idle
machine before quoting any figure externally.

## Fidelity

| # | Workload | Real kernel | UML | Carrick |
|---|---|---|---|---|
| 1 | strace / gdb | PASS | PASS | FAIL* |
| 2 | fork with threads, Redis BGSAVE | PASS | PASS | FAIL* |
| 3 | dockerd + hello-world | PASS | PASS | FAIL* |
| 4 | iptables filters traffic | PASS | PASS | FAIL (no output) |
| 5 | bpftrace tracepoint | PASS | FAIL | FAIL |
| 6 | bwrap namespaces + seccomp | PASS | PASS | FAIL (cannot create veth) |
| 7 | cgroup v2 memory limit | PASS | PASS | FAIL ("memory controller not available") |

\* Carrick failed these first on a general bug: a container can exec only 98
processes, after which every `execve` returns ENOMEM. They do not show
whether Carrick supports the feature itself. Carrick also could not run
`apt-get update` (`mremap` growth fails) or the Go toolchain, and `apt-get
install` livelocked. All three were worked around with a prebuilt image so
the probes could reach their feature. A week-old Carrick build would not run
at all on this Mac.

**UML gap.** Workload 5 fails on UML because `arch/um` does not provide
`HAVE_PERF_EVENTS`, so `PERF_EVENTS` and `BPF_EVENTS` cannot be enabled. eBPF
tracing is therefore not a linoxs advantage unless the port gains perf event
support.

## Speed

### Syscall cost (5 runs × 1M `getppid`, median of batch means)

| Path | ns per syscall | vs native |
|---|---|---|
| Native Linux (Apple container VM) | 79.5 | 1× |
| linoxs trap floor (M1: HVF exit, shim, return) | 739 | 9.3× |
| Carrick (whole syscall path) | 7,104 | 89× |

About 95% of the M1 trap is Hypervisor.framework's own exit and entry (697
ns bare), which userspace cannot shorten. A linoxs syscall will cost the
trap plus UML's own handling. M1 found that reading registers through
`hv_vcpu_get_reg` would add about 450 ns more per trap; the shim should save
the frame to guest RAM instead (now in DESIGN.md §4–5).

### Estimated slowdown from the trap alone

Method: syscalls per unit of work counted under `strace -f -c` on the real
kernel. Each syscall adds 659.5 ns (739 − 79.5). That added time is compared
with the measured wall time per unit of work (5-run medians). The estimate
assumes the added time is not hidden by parallelism, which is pessimistic
for multi-core workloads. It leaves out UML kernel overhead and page-fault
traps, so on that side it is optimistic.

| Workload | Syscalls per unit | Wall time per unit (median) | Added by traps | Estimate |
|---|---|---|---|---|
| 08 Go HTTP, loopback | 6.5 per request | 5.19 µs | 4.30 µs | +83% |
| 09 `go build -a` cobra | 293,704 per build | 2.357 s | 0.194 s | +8% |
| 10 postgres pgbench, server only | 41.6 per transaction | 62.5 µs | 27.4 µs | +44% |
| 10 postgres, server + pgbench client | 69.0 per transaction | 62.5 µs | 45.5 µs | +73% |

Reference throughput on the real kernel: 197,163 requests/s (08), 16,002 tps
(10).

### What is not yet measured

- **UML's own syscall overhead.** The port's README reports 2.0 µs per
  syscall in seccomp mode on a phone; linoxs replaces that path, but the
  kernel-side work remains. Measure in M3.
- **Page-fault rates and cost.** Not counted here; M1 has demand paging but
  no per-fault cost yet.
- **Single vCPU.** Until M7, linoxs runs on one vCPU, so multi-threaded
  workloads lose parallelism as well.

## Recommendations

1. **Continue to M2.** Fidelity is the reason to build this, and it held up.
2. **Make speed a first-class goal.** Plan for trap avoidance early: answer
   trivial calls in the shim, use a vDSO for time, batch where possible.
   Track the four estimates above as a benchmark in CI from M3.
3. **Do not count eBPF tracing** as a selling point unless perf events are
   ported to UML.
4. **Rerun the timings on an idle machine** before quoting them.
5. **Consider reporting the Carrick bugs upstream** (the 98-exec limit, `mremap`
   growth, the Go linker mapping failure). Only with the owner's agreement:
   it is public.

## Open questions for the owner (from DESIGN.md)

- Minimum macOS version (this machine: 26.7.3).
- Usable tool or research project?
- Decision 0002 (shadow page tables): M1 built the page-table module to fit
  it; still needs a yes.
- Merge the M1 branch into `main`?
