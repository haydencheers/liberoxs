# Bugs found in other projects

Bugs found in projects liberoxs builds on: LiberNT, ReactOS, Apple's
frameworks and others. As for linoxs, the owner's decision is to record them
here and work around them in this tree, but **not to report them upstream**.
Each entry is written to be understood without knowing the code: what goes
wrong, why it matters, what we do about it, and how to see it.

"Upstream" means the original project, as opposed to our copy of it.
"Confirmed upstream" means the bug was shown in the original project itself,
not only with liberoxs's changes.

Bugs in liberoxs's own code are not listed here; they are fixed, and noted in
[plan.md](plan.md).

---

## 1. An ordinary program can stop the Mac (a kernel panic)

**Project:** macOS (the kernel's page-table monitor, SPTM, and the Hypervisor
framework). **Found:** 22 Dec 2026, while liberoxs ran tests. **Confirmed
upstream:** it happened on stock macOS 26.7.3. The cause below is our best
explanation, not proven.

**What goes wrong.** The Mac stopped with a kernel panic. The panic report
named `kstart`: macOS's page-table monitor refused to map a page into the VM
(`VIOLATION_ILLEGAL_MAPPING_TYPE`), at an address inside the VM's memory.

**Why it matters.** An ordinary, unprivileged program should never be able to
stop the whole Mac, whatever it does.

**The likely cause.** macOS keeps one type for each physical page. liberoxs
then mirrored some kernel memory as executable, so a page of RAM could be
typed as code in the Mac process while the same page was also VM memory.
Mapping a page typed as code into a VM is refused, and the refusal is a panic
rather than an error returned to the program.

**What we do.** liberoxs never makes a view of Windows' RAM executable. Kernel
code that isn't part of the boot images runs from private copies of the code
(`host/kmem.c`, the guard). No panic since.

**How to see it.** Not recommended: it stops the Mac. It needs a page that a
process maps executable and also gives to a Hypervisor.framework VM.

---

## LiberNT: a program that fails to start can crash the kernel later

**Project:** LiberNT (`ntos/ps/psprocess.c`, at the pinned commit). **Found:**
23 Dec 2026, by `kernel32_apitest ProcessAddressSpaceIsolation`. **Confirmed
upstream:** not tried on LiberNT in QEMU. The code involved is LiberNT's own,
unchanged by liberoxs.

**What goes wrong.** When Windows runs out of memory while starting a program,
the kernel can crash a little later, when another program exits.

**Why.** A new process is put on its session's list early. The mark that says
it has an address space (`HasAddressSpace`) is set only after its program has
been mapped. If mapping fails, the process is deleted, but without the mark
the step that takes it off the list is skipped. The list then points to freed
memory, and the next process to exit walks it. The process's page tables are
also never freed.

**What we do.** Patch 0027 sets the mark as soon as the address space exists.

**How to see it.** Run the test above a few times with 2 GB of memory: it
starts programs until memory runs out. Before the fix, 3 of about 35 runs
crashed; a debug build prints `Assertion failed: Process != NULL &&
MI_PROCESS_OF(Process) == Native` first. After it, none in 18 runs.

---

Other faults found while bringing LiberNT up turned out to be in liberoxs's own
changes.

---

## LiberNT: an Intel program that repairs its own memory fault is stopped

**Project:** LiberNT (`dll/ntdll/chpe.c`). **Found:** 23 Dec 2026, by the first
trial of Intel programs. **Confirmed upstream:** yes, the same program fails the
same way on unchanged LiberNT in QEMU.

**What goes wrong.** A program can ask Windows to be told first when it touches
memory it may not, put the matter right, and carry on. A 64-bit Intel program
that does so is ended with "misaligned instruction" (`0xC00000AA`) or "illegal
instruction" (`0xC000001D`).

**Why it matters.** Some programs do this all the time as part of normal work,
such as language runtimes and emulators.

**The cause.** After the program's handler says "carry on", ntdll resumes at the
program's next instruction as if it were Arm code. It is Intel code, which only
the translator (FEX) can run. The kernel has a function meant to catch this
(`KiChpeContinueToEmulation`), but nothing calls it.

**What we do.** ntdll hands such a resume to the translator itself. A program
that resumes in other ways, such as from another thread, may still meet the bug.

**How to see it.** `tests/intel/checks.cpp`, check 5.
