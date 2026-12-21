# 0005: The HVF userspace backend and its boundary

Date: 2026-12-18. Status: accepted for M3 (follows 0002 option (a), which
is still waiting on the owner; everything here is easy to reverse).

## Context

UML runs each process's code in a host "stub" process it drives with
seccomp or ptrace (`arch/um/os-Linux/skas/`). linoxs runs it at EL0 in a
Hypervisor.framework VM instead (DESIGN, topology A). The kernel half of
that backend has to keep UML's own control flow (`userspace()`, the
`map`/`unmap` seam from `um_tlb_sync`), while the host half owns all HVF
state.

## Decision

**Five new downcalls** (contract version 2, 134 downcalls):
`os_vm_init(phys_fd, phys_size)`, `os_vm_as_create()`,
`os_vm_map(id, virt, len, prot, phys)`, `os_vm_unmap(id, virt, len)`,
`os_vm_run(id, regs)`. The kernel side is
`kernel/overlay/arch/um/os-linoxs/backend.c`; the host side is
`host/os-darwin/vm.c` with `s1pt.c` (tables) and `shim.S` (EL1 shim), both
lifted from the M1 spike.

**`mm_id->pid` holds the address-space id** (>= 2). UML uses that field in
two places outside the skas code: `os_kill_ptraced_process()` (from
`destroy_context` and reboot) and `os_alarm_process()` (from the timer and
SMP code). The host reinterprets them: destroy the address space, and kick
the running vCPU (`hv_vcpus_exit`). Nothing else changes in generic UML.

**`os_vm_run` returns the Linux signal UML's ptrace loop would have seen**:
31 (SIGSYS) for a syscall, 11 for an abort, 7/4/5/8 for alignment,
undefined instructions, breakpoints, FP traps, and 0 for "interrupted by a
host signal". `userspace()` then dispatches exactly as os-Linux does
(`handle_syscall`, `segv`, `relay_signal`). Syscall state follows the arm64
port: `HOST_SYSCALL_NR` = x8, `HOST_ORIG_X0` = x0; ELR is already past the
`svc`. Fault info: FAR, ESR, and is_write = WnR and not CM.

**Guest RAM is the physmem file.** The host maps UML's physmem file a
second time (MAP_SHARED) and gives that to `hv_vm_map` at IPA 4 GiB, so a
physmem offset is a guest physical address minus 4 GiB and there is no
copying. `spikes/m3-probes` checked that shm-backed memory works in a VM and
stays coherent with the other mappings. Tables and the shim live in a
separate `hv_vm_allocate` region (2 GiB of address space, used as needed; 64 MiB until 19 Dec 2026) at IPA 256 MiB; the shim is reached
through TTBR1, so it is in every address space and in no user table.

**One way in, two ways out.** Every entry to EL0 starts the vCPU at EL1 on
the shim's `resume_framed` with the frame (x0-x30, SP, PC, PSTATE, TPIDR,
q0-q31, FPSR, FPCR) filled from `uml_pt_regs` and the TLB mailbox filled
from the queue `map`/`unmap` built (per-page `vae1is`; `vmalle1is` past 64
entries; `aside1is` when an address space dies). Exceptions from EL0 come
back with the shim's saved frame. Host signals come back through
`hv_vcpus_exit` from the signal handler (`spikes/m3-probes`: without it the
guest keeps running after the handler); then the live EL0 registers are
read from the vCPU, or, if the exit landed inside the shim at EL1, the
vCPU just continues.

**Interrupt signals run on the kernel's thread.** Hypervisor.framework
starts its own threads (a virtual-clock thread at `hv_vm_create`) that
inherit the creating thread's mask. `os_vm_init` blocks the interrupt
signals around `hv_vm_create`, and the handler forwards any interrupt
signal that lands on another thread to the CPU thread. Before that fix a
process-directed SIGALRM sometimes landed on the framework thread and the
tick was lost (`alarm(1); pause()` hung in 2 of 5 runs).

## Found on the way

- `segv(fi, 0, 1, NULL, NULL)`, the branch of os-Linux's loop for hosts
  without full fault info, crashes the kernel on an unhandled user fault:
  `show_segv_info()` dereferences the NULL regs. linoxs first copied that
  branch; arm64 has full fault info, where os-Linux calls `segv_handler`
  with the real regs, and `backend.c` now does the same. Whether the NULL
  branch is reachable upstream (x86 in ptrace mode) was not checked.

## Consequences

- The kernel never sees HVF; the host never sees `struct mm_struct`. If 0002
  goes to option (b), `os_vm_map`/`unmap` disappear and `os_vm_run` takes a
  table root instead of an id.
- One vCPU, created on the kernel's thread (HVF requires the creating
  thread to run it). M7 (SMP) will need one per CPU thread.
