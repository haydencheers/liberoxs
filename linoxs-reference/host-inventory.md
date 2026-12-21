# UML host-function inventory (M0)

Source: zalexdev/linux-um-arm64 at `32e5e10b81d8882bdaf77b71e4106a941840c750`
(Linux 7.2-rc4 base). macOS facts checked against the MacOSX27 SDK headers in
Xcode on this machine (macOS 26.7.3) unless marked [I].

Method: every function declared in `arch/um/include/shared/os.h` (the kernel ↔
host interface) was mapped to the file that implements it. Then the Linux-only
host APIs each file uses were grepped. A grep finds names, not behaviour: each
"macOS equivalent" below is a plan to test, not a guarantee.

## The big picture

UML's host layer is about 7,000 lines in `arch/um/os-Linux` (plus 70 in
`arch/arm64/um/os-Linux`). It splits into four parts that need very different
treatment:

| Part | Files | Lines | Fate on macOS |
|---|---|---|---|
| **Userspace execution (skas)** | `skas/process.c`, `skas/mem.c`, `start_up.c` (seccomp/ptrace probes), `registers.c`, `arm64/os-Linux/*` | ~2,800 | **Replaced** by the HVF backend. Not ported. |
| **Interrupts, signals, timers** | `signal.c`, `irq.c`, `sigio.c`, `time.c`, `smp.c` | ~1,260 | **Redesigned.** UML models IRQs as host signals using Linux-only APIs. |
| **Memory** | `mem.c`, parts of `process.c` | ~460 | **Ported with changes.** tmpfs + `O_TMPFILE` + `MADV_REMOVE` have no direct match. |
| **Files, sockets, tty, misc** | `file.c`, `helper.c`, `tty.c`, `umid.c`, `util.c`, `execvp.c`, `main.c`, `elf_aux.c`, `user_syms.c` | ~2,400 | **Ported.** Mostly POSIX; a short list of Linux-only calls. |

The skas seam is the good news. Everything the kernel needs from "userspace
execution" goes through a short list of functions, which is exactly where the
HVF backend plugs in:

| Function | Today (seccomp/ptrace stub process) | HVF backend |
|---|---|---|
| `start_userspace(mm_id)` | fork a stub process per mm (memfd + execveat), install seccomp filter | allocate an address-space id and an empty shadow stage-1 root |
| `userspace(regs)` | resume the stub, wait on a futex or `waitpid` for the next syscall/fault | load regs into the vCPU, set TTBR0_EL1, `hv_vcpu_run`, decode ESR/FAR into `regs` |
| `map(mm_id, virt, len, prot, fd, off)` / `unmap(...)` | queued as stub syscalls (`mmap`/`munmap` in the child) | edit the shadow stage-1 tables, queue TLBI for the shim |
| `syscall_stub_flush/alloc/free_slots/dump_error` | batch of stub syscalls | flush the TLBI queue (or become no-ops) |
| `new_thread`, `switch_threads`, `start_idle_thread`, `initial_thread_cb_skas` | `setjmp`/`longjmp` on host stacks | **kept**: they are about kernel threads, not guest code |
| `halt_skas`, `reboot_skas`, `is_skas_winch` | | kept, small changes |

`arch/um/kernel/tlb.c` (`um_tlb_sync`, `update_pte_range`, the
`_PAGE_NEEDSYNC` bit) is what calls `map`/`unmap`. UML PTEs are a software
format, so the backend translates them into arm64 descriptors. See
`docs/decisions/0002-shadow-stage1-tables.md`.

The kernel-thread `setjmp`/`longjmp` (`arch/arm64/um/setjmp_aarch64.S`) saves
x19–x30, sp and d8–d15 only. It does not touch x18, so it is safe on macOS. [V]

## Function-by-function

Effort: **S** small or none, **M** needs a design choice, **L** redesign.

### Interrupts, signals and timers (L)

UML uses host signals as interrupts: SIGALRM is the timer IRQ, SIGIO is the I/O
IRQ, SIGWINCH is the console, and "disable interrupts" means masking signals.
Three Linux-only pieces carry this, and macOS has none of them:

| UML function(s) | Linux mechanism | macOS: what exists | Plan |
|---|---|---|---|
| `os_timer_create`, `os_timer_set_interval`, `os_timer_one_shot`, `os_timer_disable` (`time.c`) | `timer_create(CLOCK_MONOTONIC)` with `SIGEV_THREAD_ID`: a POSIX timer that signals one thread | No `timer_create` in the SDK. kqueue `EVFILT_TIMER` with `NOTE_NSECONDS`, or a dispatch timer source [V] | Built (M2): with one CPU, `setitimer(ITIMER_REAL)` is enough: SIGALRM is process-directed and only the CPU thread leaves it unblocked. A timer thread (kqueue timer → `pthread_kill` or `hv_vcpus_exit`) is still the plan once guest code runs (M3) or for SMP. M |
| `os_idle_sleep`, `os_idle_prepare` | `signalfd`, only because the SMP IPI is a real-time signal carrying data, which `sigsuspend` cannot flag (comment in `time.c`) [V] | No `signalfd`. kqueue `EVFILT_SIGNAL` exists but only fires for signals sent to the *process*, not to a thread (`man kqueue`) [V], so it cannot see a `pthread_kill` | With `CONFIG_SMP=n` the reason for `signalfd` disappears. Idle = `kevent()` on one kqueue holding the timer, the I/O fds and an `EVFILT_USER` event that other threads trigger to wake the CPU. M |
| `os_set_fd_async`, `os_clear_fd_async`, `add_sigio_fd`, `ignore_sigio_fd`, `maybe_sigio_broken`, `sigio_broken`, `os_check_bugs` (`file.c`, `sigio.c`) | `O_ASYNC` + `F_SETSIG` + `F_SETOWN`: SIGIO when an fd is ready | `O_ASYNC`/`F_SETOWN` exist for some fd types; **no `F_SETSIG`** [V] | Built (M2): the fds live in a kqueue (the "epoll set"); a second kqueue watches that kqueue with `EV_CLEAR`, and one irq thread waiting on it sends SIGIO to the CPU thread each time an event is queued. UML's SIGIO path is unchanged from there; its sigio helper thread is not needed. M |
| `os_setup_epoll`, `os_add/mod/del_epoll_fd`, `os_waiting_for_events_epoll`, `os_epoll_triggered`, `os_epoll_get_data_pointer`, `os_event_mask`, `os_close_epoll_fd`, `os_set_ioignore` (`irq.c`) | epoll, always edge-triggered (`EPOLLET` in `irq.c` and `sigio.c`) [V] | kqueue `EVFILT_READ`/`EVFILT_WRITE` with `EV_CLEAR` | Straight port. `EPOLLRDHUP`/`EPOLLPRI` map to `EV_EOF` and nothing respectively. S |
| `set_handler`, `change_sig`, `block_signals`, `unblock_signals`, `um_get_signals`, `um_set_signals`, `*_hard`, `*_trace`, `set_sigstack`, `timer_set_signal_handler`, `send_sigio_to_self`, `mark_sigio_pending`, `deliver_alarm`, `register_pm_wake_signal` (`signal.c`) | `sigaction`, `sigprocmask`, `sigaltstack`, `SIGRTMIN` | All POSIX parts exist; no real-time signals worth relying on [I] | Keep the "IRQs are signals on the CPU thread" model for M2, since all of UML's `local_irq_*` logic assumes it. Remove any `SIGRTMIN` use. M |
| `os_nsecs`, `os_persistent_clock_emulation` | `clock_gettime` | `clock_gettime`, `mach_absolute_time`, `clock_gettime_nsec_np` | Use `CLOCK_UPTIME_RAW` for monotonic: macOS `CLOCK_MONOTONIC` "will continue to increment while the system is asleep", `CLOCK_UPTIME_RAW` does not (`man clock_gettime`) [V], matching Linux `CLOCK_MONOTONIC`. S |
| `os_init_smp`, `os_start_cpu_thread`, `os_send_ipi`, ... (`smp.c`) | `pthread_create`, `pthread_sigqueue` | `pthread_kill` (no value payload) | Not needed until M7: build with `CONFIG_SMP=n`. |

### Memory (M)

| UML function(s) | Linux mechanism | macOS | Plan |
|---|---|---|---|
| `create_mem_file` (`mem.c`) | file on tmpfs (`statfs`, `TMPFS_MAGIC`), `O_TMPFILE`, `fallocate` | No tmpfs, no `O_TMPFILE`. `shm_open` + `shm_unlink` + `ftruncate`; or `hv_vm_allocate` (anonymous, macOS 12.1+) [V] | The fd exists so stub *processes* can map RAM. Topology A has no stubs, so anonymous memory may be enough. The kernel also aliases RAM for vmalloc, which needs either an fd or `mach_vm_remap`. Decide in M2. M |
| `os_map_memory`, `os_protect_memory`, `os_unmap_memory` (`process.c`) | `mmap(MAP_FIXED)`, `mprotect`, `munmap` | Same, at 16K granularity | Same calls. This is where risk 3 (16K host pages) bites. S for 16K, L for 4K |
| `os_drop_memory`, `can_drop_memory` | `madvise(MADV_REMOVE)` (punch hole in shared memory) | No `MADV_REMOVE`. `MADV_FREE_REUSABLE` for anonymous memory; nothing for shm [I] | Return "cannot drop" at first; UML handles that case. S |
| `os_mmap_rw_shared`, `os_mremap_rw_shared` (`file.c`) | `mremap(MREMAP_MAYMOVE)` | No `mremap`. `mach_vm_remap`, or map new + copy | Used by vector/vfio drivers only. S |
| `stack_protections` (`util.c`) | `mprotect` | Same | S |
| `MADV_DONTFORK`, `MADV_DONTDUMP` (`mem.c`) | madvise flags | Not present [I] | Drop: there is no host fork of kernel memory under HVF. S |

### Processes, threads and helpers (S–M)

| UML function(s) | Linux mechanism | macOS | Plan |
|---|---|---|---|
| `os_futex_wait`, `os_futex_wake` (`process.c`) | `futex` syscall | `os_sync_wait_on_address` / `os_sync_wake_by_address_any`, macOS 14.4+ [V] | Direct swap. S |
| `run_helper`, `run_helper_thread`, `helper_wait` (`helper.c`) | `clone()` + `execvp` | `posix_spawn`; `pthread_create` | Helpers are rare (e.g. network setup scripts). S |
| `os_run_helper_thread`, `os_kill_helper_thread`, `os_fix_helper_thread_signals` | `pthread_*` | Same | S |
| `os_reap_child`, `os_kill_process`, `os_kill_ptraced_process`, `os_alarm_process`, `os_getpid`, `init_new_thread_signals` | `waitpid`, `kill`, `ptrace` | `waitpid`, `kill` | ptrace variants become unused. S |
| `os_set_pdeathsig` | `prctl(PR_SET_PDEATHSIG)` | None. kqueue `EVFILT_PROC` `NOTE_EXIT` in the child [I] | Only stubs and helpers need it. S |
| `execvp_noalloc` (`execvp.c`) | | POSIX | S |
| re-exec in `main.c` | `personality(ADDR_NO_RANDOMIZE)` then `execve` self | No `personality`. Private `posix_spawn` flag to disable ASLR [I] | Find out whether the kernel still needs fixed addresses once it is loaded our way (risk 2). M |
| `os_early_checks`, `get_host_cpu_features`, `check_host_supports_tls` (`start_up.c`) | probes seccomp, ptrace, `/proc/cpuinfo` | `sysctl hw.optional.*` | Rewrite: the checks are mostly about the stub path. S |

### Files, sockets, terminals (S)

Almost all of `file.c` is POSIX: `open`, `read`, `pread`, `pwrite`, `fsync`,
`fstat`, `stat`, `access`, `lseek`, `dup`, `pipe`, `socketpair`, `accept`,
`connect`, `shutdown`, `sendmsg`/`recvmsg` with `SCM_RIGHTS`, `poll`, `flock`
style locking. The exceptions:

| UML function(s) | Linux-only part | macOS | Plan |
|---|---|---|---|
| `os_falloc_punch`, `os_falloc_zeroes` | `fallocate(FALLOC_FL_PUNCH_HOLE / ZERO_RANGE)` | `fcntl(F_PUNCHHOLE)` (APFS) [V] | Punch for both: holes read as zero. ubd discard depends on this. S |
| `os_eventfd` | `eventfd` | None. Pipe pair, or kqueue `EVFILT_USER` [V] | S |
| `os_get_ifname` | `SIOCGIFNAME` on a tap fd | n/a | Only for Linux tap networking. Drop. |
| `os_stat_file`, `os_stat_fd` | `struct stat` layout | Different field names (`st_mtimespec`) | S |
| `os_major`, `os_minor`, `os_makedev` | glibc macros | `major()`/`minor()` exist, different widths | S |
| `os_set_exec_close`, `os_set_fd_block`, `os_lock_file`, `os_pipe` (with `O_CLOEXEC`) | | `pipe` + `fcntl` (no `pipe2` [I]) | S |
| `get_pty` (`tty.c`), `raw` (`util.c`) | `posix_openpt`, `grantpt`, `cfmakeraw` | All exist | S |
| `umid_file_name`, `set_umid`, `get_umid` (`umid.c`) | `~/.uml` directory, pid files | Same | Move to `~/Library/Application Support/linoxs` later. S |
| `setup_machinename`, `setup_hostinfo`, `os_getrandom`, `os_nr_cpus_online`, `os_dump_core`, `os_info`, `os_warn`, `um_early_printk`, `os_flush_stdout` (`util.c`) | `uname`, `getrandom`, `sysconf` | `uname`, `getentropy`/`arc4random_buf`, `sysctl hw.ncpu` | S |
| `elf_aux.c` | reads the host's AT_SYSINFO_EHDR (vDSO) from auxv | No auxv on macOS | Drop; only used to map the host vDSO into the guest (x86). S |

### Drivers and filesystems with host-side code

These are outside `os-Linux` but run host calls directly.

| File | Linux-only use | Plan |
|---|---|---|
| `drivers/ubd_user.c` (block device) | none beyond `socketpair` and threads | Port as is. Needed for M2. |
| `drivers/chan_user.c` (console) | `TIOCSCTTY` | Port. Needed for M2. |
| `drivers/cow_user.c` | none | Port. |
| `drivers/rtc_user.c` | `timerfd_create`, `timerfd_settime` | kqueue timer. Not needed for M2. |
| `drivers/vector_user.c` (network) | `AF_PACKET`, `TUNSETIFF`, `recvmmsg`/`sendmmsg`, `PACKET_*` | Only the "fd" transport (a socket to a userspace NAT) is relevant. The port's README uses passt that way; passt does not run on macOS, so we need another userspace NAT. M4. |
| `drivers/port_user.c`, `xterm`, `mconsole_user.c`, `harddog_user.c`, `vfio_user.c` | various | Not needed. Leave out of the macOS config. |
| `fs/hostfs/hostfs_user.c` (Mac directories) | `statx`, `mknod` | `fstatat`; `mknod` needs root on macOS, so device nodes cannot appear in hostfs. M4. |

## What this means for M2

Ordered by what blocks a boot to "VFS: mounted root":

1. **Kernel binary format** (risk 2). Nothing below matters until a Mach-O
   process can run the kernel's code.
2. **IRQ model**: timer and I/O delivery without `timer_create`, `F_SETSIG`,
   `signalfd`. Biggest single redesign in the host layer.
3. **Physical memory**: `create_mem_file` replacement and kernel-side aliasing
   at 16K.
4. **Console and ubd**: small.
5. Everything in "Files, sockets, terminals": mechanical.

Not needed for M2: skas (replaced in M3), SMP, networking, hostfs, rtc.

## Open items

Resolved 18 Dec 2026, folded into the tables above:

- `signalfd` in idle sleep exists only for the SMP IPI signal.
- UML's epoll use is edge-triggered throughout.
- macOS `CLOCK_MONOTONIC` counts sleep; use `CLOCK_UPTIME_RAW`.
- `EVFILT_SIGNAL` is process-directed only, so thread wake-ups go through
  `EVFILT_USER`.

None open.
