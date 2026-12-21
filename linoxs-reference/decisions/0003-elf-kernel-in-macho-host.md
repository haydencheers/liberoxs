# 0003: Load the ELF kernel into a Mach-O host (risk 2)

Date: 2026-12-18. Status: accepted (spike 2.1 passed).

## Context

Linux builds as ELF with GNU linker scripts; macOS runs Mach-O. DESIGN.md
risk 2 offered (a) a Mach-O host that loads the ELF kernel and passes it a
table of host calls, or (b) linking the kernel itself as Mach-O.

## Evidence

**(b) is blocked at the compiler.** `spikes/kernel-format/probe-macho`
compiles constructs the kernel uses everywhere for `arm64-apple-macos`. Apple
clang rejects ELF section names in `__attribute__((section(".initcall6.init")))`
and `.init.text` ("mach-o section specifier requires a segment and section
separated by a comma"), and the assembler rejects `.pushsection` with ELF
flags and `.type`. Beyond that, `vmlinux.lds` relies on `SORT`, `KEEP` and
section start/end symbols that ld64 does not provide. (b) would mean a
kernel-wide port to a new object format.

**(a) works.** `spikes/kernel-format/run.sh` builds a freestanding static-pie
ELF the way the kernel will be built (clang 19 + ld.lld in Debian 13,
`-ffixed-x18`, no libc), checks it contains no x18 use, and runs it from a
Mach-O loader signed like the real host (ad-hoc, hypervisor entitlement, no
hardened runtime). All 8 checks pass on macOS 26.7.3, M4 Pro:

- R+X after writing: anonymous memory written then `mprotect`ed to R+X runs.
  No `MAP_JIT` or JIT entitlement is needed for a non-hardened process.
- relocations: `R_AARCH64_RELATIVE` applied by the loader; stored data and
  function pointers work.
- 1000 kernel-thread switches with the guest's own `setjmp`/`longjmp` on
  guest-allocated stacks.
- a host `SIGALRM` interrupts guest code and runs a guest handler on the
  host's signal stack.
- the guest `longjmp`s out of that handler; signals keep arriving once the
  guest unblocks them (UML switches threads from handlers).
- a fault on a `PROT_NONE` page reaches the guest with the right address.
- a guest handler rewrites the PC to a fixup and returns; the host writes the
  PC back into the Darwin signal context (UML's exception-table fixups).
- guest code runs on a second host thread.

## Decision

(a). The kernel stays an ordinary ELF built by Kbuild in Linux (Debian 13,
clang >= 17, lld). The macOS host program (`host/`) loads it, relocates it,
and passes it a table of host calls.

## Rules for the boundary

Calls cross between Apple's arm64 ABI and Linux AAPCS64. They agree on
nearly everything, so the boundary is plain C function pointers, with these
rules:

1. No variadic functions across it (Apple passes variadic arguments on the
   stack). `os_info`/`os_warn` format in the kernel and pass a string.
2. No `char`/`short` parameters or returns (Apple requires the caller to
   extend them; Linux does not).
3. At most 8 integer/pointer arguments (stack-argument packing differs).
4. The whole kernel is built with `-ffixed-x18` and without
   `CONFIG_SHADOW_CALL_STACK` (macOS may clobber x18).
5. Signal contexts cross as a neutral struct, not a `ucontext_t`; the host
   copies any change the kernel makes (at least the PC) back.
6. No host TLS (`__thread`) on the kernel side.

## Consequences

- The kernel is linked static-pie with no libc; every host function UML
  needs comes through the table. `os.h` (about 160 functions) is the natural
  table, and the host side becomes a Darwin port of `arch/um/os-Linux`.
- The host must also call *into* the kernel (signal and IRQ handlers, the
  idle loop): an inventory of those upcalls is the first part of task 2.2.
- The loader must handle whatever relocations a real kernel link produces
  (`DT_RELR` if lld packs them, GOT entries); the spike only needed
  `R_AARCH64_RELATIVE`.
- Kernel-side `memcpy`/`memset` and friends come from the kernel itself, not
  libc; the bionic symbol clash the port hit (`bionic-syms.redef`) cannot
  happen because nothing is linked against libc.
