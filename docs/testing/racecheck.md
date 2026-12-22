# The preemption race checker (`COAL_RACECHECK`)

A variant of the debug kernel that finds code written as if nothing could run in the middle of it.

## What it is for

Kernel code is switched out wherever interrupts are on: the clock interrupt calls `schedule()` when the time slice is
over (`scheduler_timer_event`), also in the middle of a system call, also with one CPU. The big kernel lock does not
prevent it: the lock belongs to the CPU, and the task that runs next takes it over and executes kernel code of its
own. `threads/preempt_model` shows it from user mode: during ONE `read()` of 16 MiB another thread completes system
calls. So the only things that keep other tasks out are

* interrupts off (`local_irq_save`, any spinlock: `spinlock_acquire_irqsave` turns them off),
* a mutex that every user of the data takes (a holder can be preempted, the others sleep), or
* data that only one task can reach.

Two bugs of this kind lived on `main` for a long time and were found by accident:

* `drivers/wait.c`: a wake-up took a wait queue with a load and a store, interrupts on. A task that queued itself
  between the two was erased from the queue and slept for ever (`threads/poll_wake`, commit "wait: a wake-up takes
  the queue with interrupts off").
* `this_cpu()`: a pointer to the CPU's data was kept across a point where the task could move to another CPU.

A third was found by the checker: `fpu_release()` compared and cleared the FPU owner with interrupts on
(`threads/fpu_reap`).

## How it works

The kernel is compiled with `-fsanitize=thread`, of which only the compiler pass is used: a call before every
memory access. The kernel implements the called functions itself (`kernel/debug/racecheck.c`); there is no runtime
library. Not instrumented: `kernel/debug`, the big kernel lock, IPIs, the NMI dump (they run without the lock), and
`lib/string.c`, whose assembly copies report their ranges by hand.

| Check | Report | Needs timing luck |
|---|---|---|
| **preempt**: for a sample of the accesses a task makes with interrupts on, the address is remembered and the task is preempted right there, as a clock event could, in favour of any other runnable task. If another task touches the same bytes before the first runs again, and one of the two writes, that is a race: both code addresses, both backtraces. **interrupt**: the same, the other side is an interrupt handler. **changed**: the value differed afterwards although no checked access was seen (assembly, a device) | `RACE: preempt ...` | the other task must be runnable and reach the same data within its slice |
| **irq-data**: kernel data (`.data`, `.bss`) that an interrupt handler touches and a task touches with interrupts on, one of them writing | `RACE: irq-data ...` | no: both only have to run once |
| **percpu**: the running CPU's `struct percpu`, or its element of a registered per-CPU array (`racecheck_percpu_array`), accessed through a pointer with interrupts on. `percpu_read()`/`percpu_write()` are one instruction and not reported | `RACE: percpu ...` | no |
| **state**: a task marked not running with interrupts on (a switch there would block it before it is on a wait queue) | `RACE: state ...` | no |
| **nolock**: code that runs without the big kernel lock (`syscall_fast.h`) and the lock's holder run at the same time, whatever their interrupt flags. One in 48 accesses of such code is held still for some microseconds; an access by another CPU to the same bytes meanwhile, one of the two writing, is a race. Atomic operations are not checked, and what both sides do under one spinlock or mutex cannot meet | `RACE: nolock ...` | the other CPU must come by in that moment: run with `--smp 4` on a test that uses the call |
| **shared** (an inventory, not a verdict): the same bytes of the heap or of kernel data used by one task with interrupts on and no mutex held, and by another context, one of them writing, on memory that had already changed hands twice | `RACE-INV: shared ...` | no |

Sampling. Only the runs of an access site during which something else could run count (a task queued on this CPU,
or another CPU): a preemption with nobody to switch to changes nothing. A site is sampled at its first such runs,
then more and more rarely (once in up to `2 << coal.racemax` runs, default 10). Bytes that another context used last
are tried at once, a few times per site. One watch is active at a time, so the tasks that run meanwhile get a whole
slice. The random choices come from `coal.raceseed` (default: `coal.seed`): at one CPU under `-icount`, with the root
disk in guest RAM (what `racecheck.py run` does unless `--disk virtio`), a seed gives the same preemptions and the same
reports every run. On virtio-blk the host decides when a disk request completes, and two runs of one seed differ from
the first disk read on.

The inventory answers "which shared memory is used without interrupts off": it is what to read when a structure's
locking is in doubt. A line is not a bug by itself: the two uses may be ordered by something the checker does not
know (a reference count, a state machine, a flag that acts as a lock). The first kind of report is a bug or a
deliberate unprotected access; the latter are marked in the source with `RACE_BENIGN(expr)` and a comment that says
why.

What it costs: kernel code runs many times slower, and under `-icount` that is guest time. Time slices are eight
times longer in this kernel so that a slice still covers about the same work. Tests that measure time or a share of
the CPU cannot pass on it and say nothing about races.

## Running it

    python3 tools/sanitizers/racecheck.py run build/race                         # guest and threads suites, seed 1
    python3 tools/sanitizers/racecheck.py run build/race --seeds 1,2,3 --select 'threads/*'
    python3 tools/sanitizers/racecheck.py run build/race --smp 4 --select 'thr_torture_musl'
    python3 tools/sanitizers/racecheck.py parse build/race serial.log ...       # group the reports of saved logs

`run` configures and builds `build/race` (`-DCOAL_PROFILE=test -DCOAL_RACECHECK=ON`), boots one guest per test and
seed, keeps the serial logs and the kernel that produced them in the output directory, and prints the distinct reports
with function, file and line of both sides and the data symbol. It fails on a report that is not listed in
`tools/sanitizers/racecheck_known.txt` (a key and the reason per line), and on a guest that gave no result. The
inventory lines are counted, printed with `--inventory`, and never fail a run. Guest time budgets are multiplied
(`--budget-scale`, 12). The tests' own verdicts are printed and ignored: one that measures time fails on this kernel.

Kernel command line: `coal.race=warn|panic|off` (default warn: report and go on), `coal.raceseed=N`,
`coal.racemax=N`. The counters are printed at power-off (`RACE-STAT:`).

`debug/racecheck` in the test kit runs a fixed selection at seed 1 (`tools/sanitizers/kit.py race`, twelve guests, a few
minutes after the build). Besides the reports it judges the verdicts of the tests in `RACE_VERDICT` (`--verdict`): those
check a race's effect (a lost wake-up, a signal left pending, a half-installed action, a freed super block) and do not
measure time; only `cpu_clock` is left out. On the tree with the fixes that came with the checker taken out it fails with reports about
the FPU owner (percpu and preempt in `fpu_release`), the idle-task comparisons (percpu in `yield` and
`scheduler_charge_current`), the process CPU clock (preempt, interrupt and changed in `clock_read` and `sc_getrusage`
against `rlimit_charge`), the mount table (preempt: `vfs_mount`/`vfs_umount` against `vfs_sync`, and a kernel panic in
`vfs_sync` on the freed super block) and the futex set-up (preempt in `spinlock_init_at` on `g_hash`). It is the
regression test for those that have no test of their own on the release kernel. The signal-action race is not reported
at seed 1; its test is `threads/sig_install` on the release kernel.

## Reading a report

    RACE: preempt [A=... B=... X=...] tid 3 write 8 at drv_wake_queue+0x4e, preempted; tid 4 read 8 at enqueue+0x2c (kernel data)

Task 3 was about to write 8 bytes (`A`, here the store of NULL into a queue head) with interrupts on; the checker
preempted it there; task 4 then read the same bytes (`B`) before task 3 ran again. The backtrace that follows is task
3's, "the other access" is task 4's. `X` is the address; the host tool turns it into a data symbol when it has one.
Ask: what does A assume about the bytes that B (or A's own earlier read) makes untrue? If nothing (one word, read
once, any recent value will do), wrap the access in `RACE_BENIGN()` and say why in a comment; otherwise make the
sequence one step: interrupts off around it, or the lock the other side takes.

## The static list

    python3 tools/sanitizers/irqstate.py build/testkit/kernel.bin

lists every data symbol of the release kernel with the functions that write it, read it or take its address, and
whether interrupts can be on there (a data-flow over the object code: `cli`, `sti`, `popf`, the spinlock calls, and
what each function's callers enter it with). It over-reports (a function reached only through a pointer counts as
entered with interrupts on) and does not see accesses through a pointer: those symbols are marked `+addr`, and the
dynamic checks above cover the code that tests run.

## What it does not show

* Code no test runs: drivers for hardware QEMU does not show, error paths, the network stack beyond what the
  selected guests do.
* A race whose other side never becomes runnable in the test, for the timing-dependent checks.
* Accesses in assembly, except the string copies; user memory.
* Whether two accesses under two different mutexes exclude each other: a task that holds any mutex counts as protected.
