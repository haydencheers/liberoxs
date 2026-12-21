# A shared queue for system calls

Plan P.6, an experiment in stages. The idea is FlexSC's (Soares and Stumm,
OSDI 2010): a program leaves its request in memory shared with the kernel, and
a kernel thread on another CPU answers it, so that the program need not leave
the VM.

## (a) What passing a request costs

M4 Pro, macOS 26.7.3, 19 Dec 2026. `tools/queue-bench.py`: median of 10 rounds
of 1 to 3 million each (background: 0.5 million), all kinds in turn, nothing
else running. The prototype `spikes/hvf-trap`, without Linux.

| | ns | lowest to highest |
|---|---:|---:|
| Request and answer, program in the VM, Mac thread on another core | 73 | 72 to 75 |
| The same between two threads of the Mac | 73 | 72 to 75 |
| The same from the VM, the answering thread at background priority | 287 | 280 to 296 |
| Leaving the VM and coming back, nothing else | 628 | 625 to 630 |
| A system call that leaves the VM, all registers saved | 674 | 672 to 676 |

The request is six arguments and a number in one 128-byte line, the answer is
in another; both sides wait in a loop.

So the way there and back is about 9 times shorter, and the VM adds nothing to
it. **Stage (b) is worth doing.** What this does not show:
- the answering core is busy all the time, also when nothing is asked. A
  thread that sleeps instead must be woken, which takes macOS microseconds;
- the kernel's own work for the call is not included, nor is making the
  kernel's thread act for the program (its files, memory and credentials);
- a program that waits for the answer uses two cores for the work of one;
- macOS decides which core a thread gets. At background priority, where it
  normally uses the efficiency cores, the gain falls to about 2.3 times.

## (b) What servers would gain

`tools/syscalls/servers.sh` in the image of the performance tests, 4 CPUs, the
same Mac and day: Linux's own tracing for 0.2 s under load, three times; the
table has the range. "Crossing" is the part of the server's CPU time that
leaving the VM and coming back takes, at 0.63 us for each call. Tracing itself
slows the calls a little, so the true part is somewhat higher.

| | calls/s | crossing | at most faster | calls that wait | another thread ready |
|---|---:|---:|---:|---:|---:|
| nginx, small page | 1.1 million | 33% | 1.4 times | 3% | 1 to 4% |
| nginx, new connection each time | 0.5 million | 33 to 35% | 1.4 to 1.5 | 10% | 11 to 13% |
| Redis, GET | 0.4 million | 38 to 39% | 1.5 | 22% | 0% |
| Redis, GET, 16 at a time | 0.3 million | 26 to 28% | 1.3 | 27% | 0% |
| Apache, small page | 1.2 million | 25 to 26% | 1.3 | 11% | 86% |
| PostgreSQL, SELECT | 0.7 million | 19 to 21% | 1.2 | 17% | 35 to 41% |
| PostgreSQL, updates | 0.8 million | 20 to 21% | 1.2 | 18% | 27 to 32% |

"At most faster" takes all calls through the queue at 73 ns, with nothing lost
to acting for the program or to its waiting; a calculation, not a measurement.

The calls are short (most 0.2 to 1 us in the kernel) and of many kinds: for
nginx the six most common are four fifths of them.

## Recommendation: stop here

(Reopened by the owner on 20 Dec 2026 as a spike, plan P.8, to weigh the measured
speed against the extra CPU time.)

- The gain is at most 1.2 to 1.5 times for a server's thread, and it keeps a
  second core busy. nginx, Apache and PostgreSQL use several processes: the
  same core gives them more as another worker.
- Only programs with one thread, such as Redis, would gain while cores are
  idle, and 1.5 times is the limit for it.
- It needs a changed C library; programs that make their calls themselves
  (Go's, static ones) would not use it.
- Running other threads while a call is pending, stage (d), has little to work
  with: another thread is seldom ready, except in Apache.
