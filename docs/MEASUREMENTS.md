# Measurements: what a job actually used

Admission works on declarations. A task's `default_cost.mem_bytes` says how much memory
its jobs need at their peak, a named resource says how many GPU slots or CPU seats, and
GPTPS starts a job only when what it declares fits what is left. GPTPS never measures
anything to decide that, and it never will: admission is predictable because it counts
numbers the host chose.

A declaration is only as good as the measurement behind it, though, and until 1.7 the
host had to make that measurement itself. GPTPS starts every job that runs as a separate
process, and it collects that process when it exits - so the operating system hands
GPTPS, and only GPTPS, what the job actually used. Measurements are how GPTPS passes that
on: each attempt of such a job reports its peak memory, its CPU time and its I/O next to
its declaration, so a host can see "declared 24 GB, peaked at 19.3 GB" and tune the
declaration from evidence instead of a sizing worksheet.

This page is the design record. The rules below bind every measurement GPTPS reports
now and every one added later, by the core, an add-on or a plug-in.

## The rules

1. **Report, never act.** No measurement changes admission, a declaration, a retry or a
   timeout. Acting on a number is policy: the host's, or an add-on's. A core that
   adjusted declarations on its own would stop being predictable, and predictable
   admission is the point.
2. **Measured, or absent.** A value is either what the platform reported or it is not
   there. GPTPS never estimates, extrapolates or fills a gap, and `0` is a real value,
   never "unknown". An attempt that could not be measured carries no measurements.
3. **Every value says how it was measured.** Each one carries its method - for example
   `cgroup.job.resident`, `rusage.largest_process.resident` or
   `jobobject.tree.committed` - because the same name can mean different things on
   different platforms. Consumers that aggregate keep values with different methods
   apart.
4. **Fixed units.** A name has one unit everywhere: bytes, milliseconds, a count, or a
   flag. The executors convert from what each platform reports (Linux's `ru_maxrss` is
   in KiB, macOS's in bytes, Windows' CPU times in 100 ns).
5. **Nothing allocated to report.** Measurements are built on the stack of the thread
   that runs the job and handed to observers for the duration of the callback. They
   exist only for jobs that start a process, which bounded mode does not run, and for
   in-process attempts when the host asked for their CPU time (`measure.inproc_cpu`),
   so bounded and embedded builds pay nothing unless they ask.
6. **An open vocabulary.** Measurements are named like settings keys: dotted, lower
   case. The core owns the unprefixed families (`mem.`, `cpu.`, `io.`); an add-on or
   plug-in names its own under its namespace (`gpu_quota.mem_peak`). Anything that does
   not know a name passes it through untouched and otherwise ignores it.
7. **What costs is opt-in.** Measuring at exit costs a system call GPTPS makes anyway, so
   it is always on. Sampling a running job costs a read every interval, so it is off
   until the host sets `measure.sample_ms`. Timing an in-process body costs two system
   calls an attempt that GPTPS would not otherwise make, so it is off until the host
   sets `measure.inproc_cpu`.

## The shape

```c
typedef struct {
    const char *name;     /* "mem.peak", "cpu.user_ms", ... or "<addon>.<name>" */
    uint64_t    value;
    uint16_t    unit;     /* gptps_measure_unit: GPTPS_UNIT_BYTES, _MS, _COUNT, _FLAG, _CODE */
    uint16_t    kind;     /* gptps_measure_kind: how values combine - see below */
    uint32_t    flags;    /* 0 today; ignore bits you do not know */
    const char *method;   /* how it was measured, e.g. "cgroup.job.resident" */
} gptps_measure;
```

`gptps_measure` is frozen: it is the element of an array, so it can never grow. New
information arrives as new names, new units, new kinds or new flag bits, never as new
fields. Its kind says how values of a name combine:

| Kind | Means | Combines by |
|---|---|---|
| `GPTPS_MEASURE_PEAK` | the highest value during the attempt | maximum |
| `GPTPS_MEASURE_TOTAL` | accumulated over the attempt | sum |
| `GPTPS_MEASURE_FLAG` | 1 if it happened at least once | or |
| `GPTPS_MEASURE_CURRENT` | the value at one moment (a sample) | the latest |

**Where they appear.** ABI 2.5 appends two fields to `gptps_event`:

```c
const gptps_measure *measures;    /* NULL when nothing was measured */
size_t               n_measures;
```

- On `GPTPS_EV_FINISHED` and `GPTPS_EV_FAILED` of an attempt that ran as a separate
  process (`GPTPS_EXEC_PROGRAM`, `GPTPS_EXEC_OOP`): what that attempt used.
- On `GPTPS_EV_SAMPLE`, a kind only emitted when sampling is on: values of a running
  attempt at that moment.
- On `GPTPS_EV_PROGRESS` (ABI 2.12): what a running in-process body REPORTED through
  `gptps_progress` - `progress.done` and, when known, `progress.total`, with the method
  `task.reported`. They are the body's word, not a measurement GPTPS took, which is
  what that method says; they ride the same array so an observer reads them the same
  way (see [Progress](#progress)).
- On `FINISHED` and `FAILED` of an in-process attempt, only when the host set
  `measure.inproc_cpu` (ABI 2.12): `cpu.user_ms` and `cpu.sys_ms` of the thread that
  ran the body, across the body alone (see [In-process CPU time](#in-process-cpu-time)).
- Nowhere else. In-process tasks share the host's memory, so their memory and I/O are
  never measured (rule 2): no number GPTPS could read would be the task's own. `DEAD_LETTERED`, `DROPPED` and `RETRIED` report on the item, not
  an attempt, and carry none; the measurements of an item's last attempt are on its
  last `FAILED`.

An event carries at most one value per name. The array and its strings are valid only
during the callback, like `result`: copy what you keep. Read the two fields only when
`ev->struct_size` covers them, or use the lookup, which checks for you:

```c
const gptps_measure *m = gptps_event_measure(ev, GPTPS_M_MEM_PEAK);
if (m) printf("%s: peak %llu bytes (%s)\n", ev->task_name,
              (unsigned long long)m->value, m->method);
```

## The vocabulary

| Name | Unit | Kind | What it is |
|---|---|---|---|
| `mem.peak` | bytes | peak | the attempt's highest memory use |
| `mem.current` | bytes | current | memory in use at the moment of a sample |
| `mem.cap_hit` | flag | flag | 1 if the attempt reached its memory cap, page cache included (Linux cgroup mode only) |
| `cpu.user_ms` | ms | total | CPU time spent in the job's own code |
| `cpu.sys_ms` | ms | total | CPU time the kernel spent on the job's behalf |
| `io.read_bytes` | bytes | total | bytes the job read |
| `io.write_bytes` | bytes | total | bytes the job wrote |
| `cpu.throttled_ms` | ms | total | time the job was held back by its CPU cap (`cpu_max_millicpus`, ABI 2.6). Present only where a cgroup held that cap - `cgroup.job`, from `cpu.stat`'s `throttled_usec` - so its presence is also the proof the cap was in force; 0 means it never bit |
| `exit.code` | code | current | how a `GPTPS_EXEC_PROGRAM` job exited (ABI 2.7): 0-255 on POSIX (`posix.wait`), the full 32-bit exit code on Windows (`win.exitcode`), where a crash shows as an NTSTATUS such as `0xC0000005`. Reported on FINISHED and FAILED, only when the program ended on its own |
| `exit.signal` | code | current | POSIX: the signal that ended a `GPTPS_EXEC_PROGRAM` job (`posix.wait`) - 9 when the OOM killer or anything else outside GPTPS killed it. Never with `exit.code` |
| `start.error` | code | current | a `GPTPS_EXEC_PROGRAM` job that never started (ABI 2.8): the OS error - errno on POSIX, by step (`posix.chdir` for work_dir, `posix.exec` for the program, `posix.setup`), the Win32 error on Windows (`win.createprocess`). Never with `exit.code` or `exit.signal`: a POSIX exit status of 127 alone cannot tell "not found" from a program that returned 127 |
| `progress.done` | count | current | on `GPTPS_EV_PROGRESS` only (ABI 2.12): how far a body says it has got, in its own unit; method `task.reported` |
| `progress.total` | count | current | on `GPTPS_EV_PROGRESS` only (ABI 2.12): what `progress.done` counts toward; absent when the body passed 0, unknown |

A dead letter (ABI 2.8) carries the measurements of the item's last failed attempt,
these among them, so a report can say why an item ended up there without having kept its
events.

Neither `exit.*` is reported when GPTPS ended the job itself - timeout, cancel, output
over the cap - because the attempt's status already says why. Both are reports, never
policy: any non-zero exit is still `GPTPS_E_TASK`. A `code` unit (`GPTPS_UNIT_CODE`) is
an identifier: compare it, never add or average it.

CPU time divided by run time (`STARTED` to `FINISHED`) is the average number of cores
the attempt kept busy - the check on a declared CPU-seat resource.

### Methods: how each value is measured, by platform

The method names a source, a scope and, for memory, what is counted. The executor picks
the best method the platform offers for each name, and an attempt reports a name only if
some method could measure it.

| Method | Platform | Scope | Measures |
|---|---|---|---|
| `cgroup.job.resident` | Linux, cgroup mode | every process in the job's own cgroup | `mem.peak` (`memory.peak`), `mem.current` (`memory.current`): resident memory charged to the job, page cache included |
| `cgroup.job` | Linux, cgroup mode | the job's cgroup | `cpu.*` (`cpu.stat`), `mem.cap_hit` (`memory.events`: `max` or `oom_kill` above 0) |
| `rusage.largest_process.resident` | Linux, macOS | a program's process and the children it waited for | `mem.peak` (`ru_maxrss`): the resident peak of the largest single process, not their sum. On Linux, only where it is the program's own (see below) |
| `rusage.host_fork.resident` | Linux, macOS, BSD | an OOP job's process - a fork of the host - and the children it waited for | `mem.peak` (`ru_maxrss`): as above, host pages included (see below) |
| `rusage.process` | Linux, macOS, BSD | the job's process and the children it waited for | `cpu.*` (`ru_utime`, `ru_stime`) |
| `rusage.process.block` | Linux | the job's process and the children it waited for | `io.*` (`ru_inblock`, `ru_oublock`, in 512-byte units): block-device I/O, a write counted when it is made |
| `cgroup.job.block` | Linux, cgroup mode with the io controller | the job's cgroup | `io.*` (`io.stat`): bytes that reached block devices by the time the job ended - writes still in the page cache are not in it. Reported only where `rusage.process.block` is not |
| `procfs.process.resident` | Linux, outside a cgroup | a program's main process, once it has exec'd | `mem.current` (`/proc/<pid>/statm`) |
| `procfs.host_fork.resident` | Linux, outside a cgroup | an OOP job's process | `mem.current` (`/proc/<pid>/statm`), host pages included |
| `libproc.process.resident` | macOS | a program's main process, once it has exec'd | `mem.current` (`proc_pidinfo`) |
| `libproc.host_fork.resident` | macOS | an OOP job's process | `mem.current` (`proc_pidinfo`), host pages it touched included |
| `jobobject.tree.committed` | Windows | every process in the job object, which holds the program and everything it starts | `mem.peak` (`PeakJobMemoryUsed`), `mem.current` (summed over the job's processes): **committed** memory, not resident |
| `jobobject.tree` | Windows | the job object | `cpu.*` (basic accounting) |
| `jobobject.tree.all` | Windows | the job object | `io.*` (I/O accounting): every read and write, files, pipes and network alike |
| `process.committed` | Windows, without a job object | the program's own process | `mem.peak` (`PeakPagefileUsage`), `mem.current` (`PrivateUsage`): committed |
| `process` | Windows, without a job object | the program's own process | `cpu.*` (`GetProcessTimes`) |
| `process.all` | Windows, without a job object | the program's own process | `io.*` (`GetProcessIoCounters`) |
| `rusage.thread` | Linux, FreeBSD | the thread that ran an in-process body, across the body | `cpu.*` (`getrusage(RUSAGE_THREAD)`), with `measure.inproc_cpu` |
| `mach.thread` | macOS | as above | `cpu.*` (`thread_info(THREAD_BASIC_INFO)`), with `measure.inproc_cpu` |
| `win.thread_times` | Windows | as above | `cpu.*` (`GetThreadTimes`, which advances by clock ticks), with `measure.inproc_cpu` |

Where the cgroup files are missing - an older kernel without `memory.peak`, a parent
without the io controller delegated - the executor falls back to the next method in the
table for that name, and the method says so. The cgroup's files are read only once the
job's process has said it is in its cgroup: a process that could not join one falls
back to `RLIMIT_AS` and leaves the cgroup empty, and reading that would report zeros
the job never had. Before a process exec's its program, it is a copy of the host, and
nothing about it is reported as the program's.

On Windows both the job object and the program's process handle are read, and two facts
that need no guessing decide which is reported: a job contains its program, so a job
figure of 0 where the program's own is above 0 is not a measurement; and every process
commits memory, so a committed peak of 0 is not one either. A figure that fails either
check is replaced by the process's, or left out. Only that contradiction counts: job and
process accounting are kept apart and can differ by a tick as the program exits, and
switching method over that would flip one task's values between methods. (Wine, which
does not implement job accounting, answers the job queries with zeros; this is how that
answer stays out of the numbers.)

Notes that matter when reading the numbers:

- **Resident and committed are different numbers.** Linux and macOS report memory
  actually in RAM; Windows reports memory the processes reserved (commit charge), which
  is usually larger. Do not compare them across platforms.
- **The cap and the peak can cover different scopes.** Without a cgroup the cap is
  `RLIMIT_AS` on the job's process (address space, not resident memory), and on Windows
  it is per process; the peak above is per largest process or per tree.
- **`mem.cap_hit` comes from cgroups only.** A cgroup records reaching its cap in
  `memory.events`. `RLIMIT_AS` records nothing, and Windows announces a job's memory
  limit on a completion port whose delivery it documents as not guaranteed - a missed
  message would read as "not hit", so it is not reported (rule 2). Reaching the cap
  includes page cache filling up to it, which the kernel then reclaims: a job that
  reads or writes a lot of file data can hit its cap without running short. A job the
  cap killed also fails with `GPTPS_E_NOMEM`.
- **A program's peak on Linux, outside a cgroup.** GPTPS starts a program by forking
  a copy of the host and exec'ing the program in it. Linux starts that copy's resident
  high-water mark at the host's own resident size and carries it across exec into
  `ru_maxrss`, so `ru_maxrss` is the program's peak only where it is above that mark.
  Just before exec the process reads the most the mark can be - the larger of its
  `VmHWM` and its exact resident size (`smaps_rollup`) - and `mem.peak` is reported
  only above it, plus 64 pages for what exec itself touches. A program that peaked
  lower than its host's resident size has no `mem.peak` this way; cgroup mode measures
  every program exactly. macOS starts the program's count afresh at exec, and CI checks
  that it does; on the BSDs that is not checked, so a program's `mem.peak` is not
  reported there.
- **An OOP job is a fork of the host.** Its process holds the host's pages, shared
  copy-on-write, so its resident size includes them: on Linux every page the fork
  copied, from the start, and on macOS the ones the job touched. Its methods say
  `host_fork` so that no one reads that as the job's own memory. In cgroup mode only
  the pages charged to the job's cgroup count, which is the job's own.
- **GPU memory is not measured yet.** On a Jetson the GPU shares DRAM, and whether the
  driver charges a job's GPU allocations to its cgroup is not known (see
  `examples/edge_ai/README.md`). A GPU measurement will be its own name, from the add-on
  that can read it, once it can be read reliably.

## Sampling

Set `measure.sample_ms` (config file `[measure] sample_ms`, or `gptps_settings_set`) to
receive `GPTPS_EV_SAMPLE` events from running process jobs at that interval. `0`, the
default, turns sampling off. A value below 10 samples every 10 ms; the executors also
wake every 200 ms anyway, so intervals up to that cost one extra read per interval per
running job. A change applies to attempts that start after it.

A sample carries `mem.current` (kind `current`) with the method the platform offers: the
job's cgroup, its main process (`/proc` on Linux, `proc_pidinfo` on macOS), or on
Windows the job object's processes summed, else the program's own. A program's process
is sampled only once it has exec'd, and a cgroup only once the job's process is in it.
A process that has exited but not been collected yet has nothing to sample, and is not
sampled; a cgroup still holds the page cache the job left charged to it, and is.
Samples are emitted by the thread running the job, between that attempt's `STARTED` and
its `FINISHED` or `FAILED`, so they arrive in order with them; an observer that blocks
delays the job's executor, as with every other event. Observers that do not know
`GPTPS_EV_SAMPLE` must ignore it: an engine never emits it unless the host turned
sampling on.

## In-process CPU time

Set `measure.inproc_cpu` (config file `[measure] inproc_cpu = true`, or
`gptps_settings_set`) to have each in-process attempt's `FINISHED` or `FAILED` carry
`cpu.user_ms` and `cpu.sys_ms`: the CPU time of the thread that ran the body, read
through the HAL's `gptps_hal_thread_cpu` just before `run()` and just after it, so the
engine's own work for the attempt is not charged to the body. Off by default (rule 7).
The values are milliseconds, truncated, so a body shorter than a millisecond reads 0 -
a real value, not "unknown".

What it is and is not:

- **The body's thread, not the body's work.** A body that hands work to other threads
  is charged only for its own; one that blocks is charged nothing for the wait. That is
  what the method names say: `thread`, never `process`.
- **Measured, or absent.** A platform must be able to tell this thread's time apart and
  split it into user and system time. Where it cannot - a POSIX system without
  `RUSAGE_THREAD` or Mach, whose `CLOCK_THREAD_CPUTIME_ID` gives only a total, or a
  freestanding port whose HAL returns `NULL` - the attempt carries no CPU time, and a
  total never poses as user time.
- **Granularity is the platform's.** Windows advances thread times by clock ticks (about
  15.6 ms), so short bodies read 0 there and long ones read in steps of a tick.
- **A dead letter keeps them**, as a process job's: the last failed attempt's values
  are copied onto it - except in bounded mode, which allocates nothing after open, so
  its dead letters carry none (the `FAILED` event still does). An attempt that went
  pending (`gptps_complete_later`) and failed measured nothing, so when it is the last
  its dead letter carries none either, not an earlier attempt's.
- **OOP and PROGRAM jobs are unaffected**: their `cpu.*` come from the process, always,
  as the table above says.

## Progress

A running in-process body calls `gptps_progress(ctx, done, total)` (ABI 2.12) to say how
far it has got; each call that gets through emits a `GPTPS_EV_PROGRESS` on the body's
thread, between its run's `STARTED` and that run's end, carrying `progress.done` and
(unless `total` is 0) `progress.total`. The engine reads neither. A watchdog that tells
a slow item from a stuck one keys on the event's time; a progress bar divides.

It is thinned at the source: one event per attempt per `GPTPS_PROGRESS_MIN_MS` (100 ms;
a build-time `#define`). A call inside that window emits nothing and returns
`GPTPS_E_BUSY`, so a body can report from its inner loop without making the event path,
every observer's lock and the dashboard's journals its throughput limit; the first call
of every attempt gets through, and what a refused call said is superseded by the next
report or by the attempt's end. The check reads the clock and the body's own context:
no lock.

In-process bodies only. A `GPTPS_EXEC_OOP` child's one channel back to the engine is its
result, written once as it exits, so there is nothing a report could ride on: there
`gptps_progress` returns `GPTPS_E_INVAL`. A `GPTPS_EXEC_PROGRAM` job has no ctx. Either
reports progress somewhere the host reads - a file, a socket - if it must. `gptps_stats`,
the TUI and `gptps_durable_queue` ignore the kind; `gptps_balance` forwards it with the
router's handle, as it does every event of balanced work.

## Aggregation: gptps_stats

`gptps_stats` folds measurements into rows per task type and for the engine as a whole,
keyed by name **and method** (rule 3). Each row keeps the number of attempts that
reported it, sum, minimum, maximum, the last value and when it arrived:

```c
gptps_stats_measure m;
m.struct_size = sizeof m;
if (gptps_stats_measure_get(s, "mrp", "mem.peak", "cgroup.job.resident", &m) == GPTPS_OK)
    printf("mrp: %llu attempts, peak %llu, mean %llu\n", (unsigned long long)m.count,
           (unsigned long long)m.max, (unsigned long long)(m.sum / m.count));
```

Memory is fixed by the vocabulary, not by the number of jobs: no individual value is
kept. A task type holds at most `GPTPS_STATS_MEASURE_ROWS` rows; a value that would need
another - or whose name or method is too long to key, or that comes with a different
unit or kind than its row - is counted in the counters' `measures_dropped`, never
dropped silently. `gptps_stats_measure_count` and `gptps_stats_measure_at` enumerate
the rows. `gptps_stats_measure_merge` folds rows from several engines - counts and sums
add, minimum and maximum take the extreme, the last value is the later one - so shards
of a `gptps_pool` merge in any order.

Measurements that arrive other than as an engine's events - a `gptps_xport` reply's -
fold in with `gptps_stats_measure_fold`, and a process that keeps no engine of its own
gets a stats object for them from `gptps_stats_open()`.

The dashboard (`gptps_tui`) shows each task type's highest measured peak in its tasks
table, as "peak MB".

Comparing nights, spotting a peak that creeps up 5% a night, alerting: all of that needs
history, and history belongs to the host, which keeps its own ledger.

## Across shards and processes

- **`gptps_pool`:** each shard is an engine with its own events; install `gptps_stats`
  on each shard and merge.
- **`gptps_balance`:** forwards each shard's events with their measurements.
- **`gptps_xport`:** a worker process runs its own engine, so its measurements are taken
  there. The reply carries the measurements of the item's last attempt back to the
  parent - the FINISHED attempt's, or the last FAILED one's before a dead letter -
  unknown names included: `gptps_xport_submit_ex` (free with
  `gptps_xport_result_free`) and `gptps_xport_submit_async_ex`. At most
  `GPTPS_XPORT_MAX_MEASURES` travel with one reply, and `measures_cut` says when an item
  reported more, or the worker could not have the memory to send them.
- **`gptps_remote`:** the version 1 wire format's reply has no extension slot, by
  design (see `gptps_remote.h`). Measurements will travel in version 2's tagged payload,
  which arrives with the first network transport - not before, as that header asks.

## Adding a measurement

1. Pick the name. A core measurement extends a family (`mem.`, `cpu.`, `io.`) or starts
   one; an add-on's goes under its own namespace and needs no change to the core.
2. Fix its unit and kind; they never change afterwards.
3. Name the method for every platform that produces it: source, scope and, for memory,
   what is counted. A platform that cannot measure it reports nothing.
4. Add its row to the vocabulary table and its methods to the method table here.
5. Test it where it is produced: a job of known size or known work, checked for the
   value's range and its method, on each platform in CI that produces it.

No step touches `gptps_measure`, `gptps_event`, the stats add-on or the transports: they
carry any name.

## Dashboard lock stripes (1.12): measured, not shipped

Every event the dashboard (`gptps_tui`) observes at `minimal` and up takes its one lock.
The 1.11 design left a remedy open: install-time lock stripes, a handle's events going to
stripe `mix(handle) & (S-1)`, with counters, rows and handle-table slices per stripe.
1.12 measured it first, against a gate written down before any run:

> Ship `cfg.stripes` only if, end to end (a THREADED engine, N workers running no-op
> in-process items, the dashboard observing), 8 emitting threads at 4 or 8 stripes give
> **at least 1.5x** the items a second of 1 stripe at `normal` or `full`: the median of 5
> interleaved runs, and every run at least 1.3x. The calls of threads straight into the
> observer, with no engine, are reported as the ceiling but do not gate: no host does that.

**What was measured.** `tools/bench_tui_stripes.c` (`cmake --build . --target
gptps_bench_tui_stripes`) models the stripes by their upper bound: S complete,
independent dashboards behind a router observer, so nothing at all is shared between
stripes - not even the journals and the name index, which the real design shares. A real
implementation could only do worse. Each stripe is a dashboard installed on its own idle
MANUAL engine, fed by the router observer on the measured engine; 1 stripe runs through
the same router, so it is not the shipped configuration. The shipped one - a single
dashboard installed directly on the measured engine - is the "installed" column
(`e2e <kpi> <threads> 0`), and the gap between it and 1 stripe is the router model's own
overhead, not the dashboard's. In the engine
run every item submits its successor, so all three of its events come from the N workers,
and the engine holds N x 8 items queued. Medians of 5 rounds, 1 s each (the direct calls
0.5 s), on a 4-core x86-64 KVM guest, gcc -O2, glibc; 8 threads is twice the cores.

End to end, items finished a second (thousands):

| threads | no dashboard | `minimal` installed; 1 / 4 / 8 stripes | `normal` installed; 1 / 4 / 8 | `full` installed; 1 / 4 / 8 |
|---|---|---|---|---|
| 1 | 40.9 | 36.1; 40.5 / 38.7 / 36.8 | 37.1; 37.6 / 38.4 / 42.8 | 42.8; 40.2 / 41.3 / 40.0 |
| 4 | 62.1 | 58.2; 59.5 / 55.8 / 55.6 | 54.9; 60.4 / 52.5 / 54.6 | 59.8; 57.4 / 57.7 / 54.2 |
| 8 | 87.2 | 84.4; 86.8 / 86.3 / 88.4 | 86.4; 79.9 / 79.3 / 79.1 | 82.6; 80.6 / 77.3 / 78.5 |

These are medians of runs that scatter widely: at 8 threads the 5 rounds of no dashboard
span 75.3 - 105.4, `minimal` installed 74.6 - 92.9, `normal` installed 74.1 - 90.0 and
`full` installed 62.4 - 86.3 (thousands a second), and at 1 thread `full` installed and
`normal` at 8 stripes both come out above no dashboard. Differences of a few percent
between cells, in either direction, are noise.

The gate's ratio at 8 threads, the better of 4 and 8 stripes over 1, per round: `normal`
0.97 - 1.21 (median 1.06), `full` 0.89 - 1.22 (median 1.03).

Threads calling the observer directly, 512 handles in flight each (millions of events a
second; the ceiling):

| threads | `minimal` 1 / 4 / 8 | `normal` 1 / 4 / 8 | `full` 1 / 4 / 8 |
|---|---|---|---|
| 1 | 71.3 / 66.1 / 65.3 | 48.5 / 44.6 / 47.8 | 37.9 / 33.1 / 28.7 |
| 4 | 21.4 / 16.1 / 14.9 | 11.0 / 9.4 / 9.5 | 6.1 / 5.9 / 5.7 |
| 8 | 28.2 / 22.7 / 23.0 | 18.9 / 17.2 / 14.5 | 5.8 / 8.9 / 6.5 |

**The decision: no stripes.** The gate fails by a wide margin, and the reason is in the
first column: with no dashboard at all the engine finishes 87 thousand items a second at
8 threads, and with the shipped single-lock dashboard installed 82.6 thousand at `full`
and 86.4 thousand at `normal` (84.4 at `minimal`; the tiers' order here is noise). Stripes
can win back at most that gap - the dashboard's whole end-to-end cost, its lock's
contention included - and at every tier the gap is within the run-to-run noise (+-15-20%
at 8 threads), so a 1.5x gain is out of reach before any stripe code exists. Nor did the
model win back anything against its own 1-stripe baseline: the 4 and 8 stripe columns sit
within the noise of the 1 stripe one. The engine's own lock,
taken several times per item, is the serialization point long before the dashboard's is:
an item costs the dashboard 3 events, about 0.1 us at `full` on one thread, of the roughly
100 us of thread time an item takes at 8 threads (8 threads / 80 thousand items a second).
Only threads hammering the observer with no engine between them see a win, at `full` and 8
threads (1.55x at 4 stripes); at `minimal` and `normal` stripes lose even there, since S
locks and S copies of the counters put every thread on every stripe's cache lines. The stripe code was therefore never written
into the add-on; the dashboard keeps its single lock, `gptps_tui_config` gains no
`stripes` field, and nothing in its memory, ABI or behaviour changes.

What would reopen it: a host whose events do not each pass through one engine lock - a
dashboard fed by several engines at once, or an engine whose hot path stops serializing.
Run the benchmark there first (`e2e none` against `e2e full <threads> 1` gives the ceiling
in two runs) and apply the same gate; on a bigger machine the numbers will differ, the
argument - stripes cannot beat "no dashboard" - will not.
