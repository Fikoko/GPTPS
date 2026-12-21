# Security posture

GPTPS runs **inside your process**. That single fact sets the whole trust model, so
this document says plainly what is and is not a boundary. It is short on purpose:
an honest small list beats an impressive long one.

## Reporting a vulnerability

Open a [GitHub issue](https://github.com/Fikoko/GPTPS/issues) for anything that is
already public or low-impact. For something exploitable, use GitHub's **private
vulnerability reporting** on the repository's Security tab so a fix can land before
the details do.

## The trust boundary

**Task bodies are trusted.** A `GPTPS_EXEC_INPROC` task is a C function pointer
called on a worker thread in your address space. It can read every byte your process
holds, corrupt the engine, and crash the host. This is not a weakness in the design —
it is what "in-process" means, and it is why INPROC is fast. Do not run code you
distrust this way.

**Config files and add-on paths are code.** `gptps_open(path)`, and `gptps_open_ex` with
`cfg->config_path`, parse TOML, and a top-level `addons = ["libfoo.so"]` array causes
each entry to be `dlopen`ed. A writable config file is therefore equivalent to
arbitrary code execution in your process. Treat the config path with exactly the care
you would treat a shared library search path: if an attacker can write it, they own
the process.

**The engine does not sandbox.** There is no seccomp filter, no namespace, no
capability drop, and no privilege separation anywhere in the core.

## What the out-of-process executors actually buy you

`GPTPS_EXEC_OOP` and `GPTPS_EXEC_PROGRAM` give you **resource isolation and a
guaranteed kill**. That is genuinely valuable and most task systems do not offer it:

- an OS-enforced memory cap (cgroup v2 `memory.max` + `memory.swap.max=0` on Linux,
  `RLIMIT_AS` elsewhere), with an OOM-kill surfaced as `GPTPS_E_NOMEM`;
- a hard `SIGKILL` on the deadline **or** on `gptps_cancel`, bounded even when the
  task declared no timeout;
- a crash that takes down only the child, reported as `GPTPS_E_TASK`, leaving the
  host and every other in-flight item untouched.

They do **not** give you privilege isolation, and this is the part that matters:

- `GPTPS_EXEC_OOP` **forks**. The child inherits a full copy of the host address
  space — every secret, key, and token the parent held — plus its file descriptors
  and its entire environment.
- `GPTPS_EXEC_PROGRAM` forks and execs, so the child does not inherit memory, but it
  **does** inherit the environment and any descriptor not marked close-on-exec. A
  bare `argv[0]` is resolved through the inherited `PATH`.
- Neither drops privileges. A child of a root process is a root process.

**`child_setup` is the seam where you fix that.** It runs in the child after `fork`
and before the work (or the `exec`), so it is where `setuid`/`setgid`, `setrlimit`,
closing inherited descriptors, and installing a seccomp filter belong. It must be
async-signal-safe: no `setenv`, `unsetenv`, `malloc` or stdio, which can deadlock a
child forked from a threaded host. For a program's working directory and environment,
including removing inherited variables, use `gptps_task_def.work_dir` and `env`
(ABI 2.7) instead: the engine prepares them before the `fork`, and they work on Windows
too, where `child_setup` does not run. If you are running code you actually
distrust, `child_setup` is not optional — and you should still put the whole process
inside a container or VM, because a seccomp filter you wrote is not a security
boundary a determined attacker respects.

## When the host dies: jobs left running

If the host process crashes or is killed, what happens to the jobs it started?

- **Windows:** every job is put in a job object created with
  `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`, so the jobs die with the host. Nothing to do -
  as long as the job object can be made and the program put in it. A host that is itself
  in a job that allows no nested one (Windows 7, Server 2008 R2) or that a job object is
  refused to cannot: its jobs may then outlive it, as on Linux by default. GPTPS says so
  with a WARN that names the step and the Windows error, and a task with
  `GPTPS_TASK_DIE_WITH_HOST` gets its own WARN that the flag is not in force.
- **Linux, macOS:** by default they keep running. A restarted host can then start a
  second copy next to the first - two MRP runs against one database. GPTPS does not
  change that default, because a host may *want* a job to outlive it.

**Since ABI 2.8 it is one flag:** set `GPTPS_TASK_DIE_WITH_HOST` in the task's
`flags`. SIGKILL, not SIGTERM: nothing may be left to linger.

- A **`PROGRAM`** job dies whole, on every POSIX system (macOS included): GPTPS keeps a
  small watcher process beside the job, outside it - one more child process of the
  host, which a host with a `SIGCHLD` handler or process accounting will see. It holds
  a pipe whose write end the host holds; the job's leader tells it the job's process
  group before anything runs, so the host never writes to it (a watcher that is gone
  cannot raise `SIGPIPE` in the host), and a host that dies at any moment after the
  job's fork still takes the job. When the host ends, however it ends, the pipe closes
  and the watcher SIGKILLs the job's process group - a launcher's workers too - and, in cgroup mode,
  everything in the job's cgroup (`cgroup.kill`, Linux 5.14+). A parent-death signal
  alone would not do: the kernel clears it in the job's own children, so it reaches
  only the process it was set in. A process that leaves the job's process group
  (`setsid`) is no longer the job, unless cgroup mode holds it. The program itself
  also gets `PR_SET_PDEATHSIG` (Linux) / `PROC_PDEATHSIG_CTL` (FreeBSD). A watcher that
  is already gone when the job starts fails the attempt (`start.error`) before the
  program runs; one lost while the job runs (an administrator's or the OOM killer's
  SIGKILL) is seen when the job ends and logged once per task type as a WARN.
- An **`OOP`** job, the host's own forked copy, gets `PR_SET_PDEATHSIG` on Linux and
  `PROC_PDEATHSIG_CTL` on FreeBSD, with the `getppid()` check below. Elsewhere (macOS,
  other POSIX) it runs anyway and the type's first attempt logs a WARN - use a
  supervisor there.

`tests/test_program_stop.c` crashes a host on purpose and checks its job died, a
launcher's worker included.

What the flag does for one process, by hand - for a host that needs it in its own
`child_setup`:

```c
#include <stdint.h>
#include <sys/prctl.h>
#include <signal.h>
#include <unistd.h>

static void die_with_host(void *ud)        /* runs in the child, before exec */
{
    pid_t host = (pid_t)(intptr_t)ud;
    prctl(PR_SET_PDEATHSIG, SIGKILL);       /* or SIGTERM, to let it clean up */
    if (getppid() != host) _exit(1);        /* the host died before prctl: too late */
}

/* at registration */
def.child_setup = die_with_host;
def.user_data   = (void *)(intptr_t)getpid();
```

Two things to know:

- The `getppid()` check is not optional. If the host dies between `fork` and the
  `prctl`, no signal is ever sent, and the job is already an orphan.
- `PR_SET_PDEATHSIG` fires when the **thread** that forked the job ends, not the
  whole process. That is safe with GPTPS: the worker thread that starts a job waits
  for it, so it outlives it. It would not be safe from a thread of your own that
  exits while its child runs.

`prctl` and `getppid` are system calls, so this is async-signal-safe. Under systemd
the service's `KillMode=control-group` (the default) also kills every job when the
service stops, crash or not. On **macOS** there is no `PR_SET_PDEATHSIG`: a `PROGRAM`
job has the flag's watcher; otherwise run the host under `launchd` with
`AbandonProcessGroup` left false, or have each program watch its parent.

## Fork safety

An engine created **before** a `fork()` must not be used in the child: its mutex may
be held by a thread that did not survive, so the child would deadlock. GPTPS detects
this and returns `GPTPS_E_SHUTDOWN` from every entry point rather than hanging — and
the check runs *before* the lock is taken, because taking it is itself the hang.
`gptps_shutdown` is included, which matters most: it would otherwise go on to join
dispatcher and worker `pthread_t`s that do not exist in the child.
[`tests/test_fork.c`](../tests/test_fork.c) forks a live threaded engine and asserts
the refusal across mutating, read-only, settings and teardown entry points.

A child that opens its **own** engine after forking is fully supported. The POSIX rule
stands regardless: a forked child of a threaded process should `exec()` or `_exit()`.
(`addons/gptps_xport` in engine mode is exactly this case: each forked worker opens a
fresh engine of its own after the fork and never touches the parent's. Its handler mode
runs the handler directly and opens no engine. With respawn on, a replacement worker is
forked not from the parent, which by then has threads, but from a single-threaded
spawner the parent forked before any.)

## Signal dispositions

GPTPS never changes a process-wide signal disposition — the host owns those. The
POSIX program executor suppresses `SIGPIPE` per-fd (`F_SETNOSIGPIPE`) or by masking
it on its own thread, never with `signal(SIGPIPE, SIG_IGN)`.

The converse is a requirement on the host: **do not set `SIGCHLD` to `SIG_IGN`, and
do not run a wait-any reaper**, if you use `GPTPS_EXEC_PROGRAM`. Either auto-reaps
the executor's children, so its `waitpid()` returns `ECHILD` and the exit status is
unrecoverable. GPTPS reports `GPTPS_E_TASK` rather than assume success — assuming
success would silently convert every failing program into a passing one. On such a
host every `GPTPS_EXEC_PROGRAM` task therefore fails immediately.
`GPTPS_EXEC_OOP` is unaffected; it carries its status over its own result pipe.

## Denial of service

The engine is bounded by construction, and the bounds are the defence:

| Bound | Setting | Default |
|---|---|---|
| Queued (un-admitted) items | `limits.max_intake_depth` | unbounded — **set this** if submitters are untrusted |
| Concurrently running items | `limits.max_concurrent_tasks` | one per online logical CPU |
| Memory admitted at once | `limits.max_memory_bytes` | ~0.75 × detected RAM |
| Retained dead letters | `limits.max_dead_letters` (`gptps_config.max_dead_letters` at open) | 1024, oldest evicted |
| Shutdown drain | `limits.shutdown_grace_ms` (`gptps_config.shutdown_grace_ms` at open) | 30s, then in-flight work is cancelled and waiting work is ended by policy |
| Bytes buffered from a child | *(compile-time)* | 16 MiB per result |

The one default that is deliberately permissive is `max_intake_depth`: unbounded
intake is right for a host that submits its own work and wrong for one that accepts
work from elsewhere. If a submitter can outrun your workers, set it and handle
`GPTPS_E_FULL`. A submit with a start time (`GPTPS_SUBMIT_NOT_BEFORE`) waits in the
delayed queue rather than intake, so it is checked against the bound with what is
parked there counted too: setting the bound also bounds work parked for later.

Two ABI 2.12 shapes sit outside `max_concurrent_tasks`, by design. An attempt whose body
returned `GPTPS_PENDING` gives its slot back while it waits for `gptps_complete`, since
freeing the worker thread is the point. So the number of pending attempts is bounded by
the memory and named-resource budgets they keep reserved, not by the slots. A type that
pends and declares neither can have as many attempts pending as are submitted. Give it
a named resource (`gptps_define_resource`) sized to what the downstream can take. A
snoozed item holds nothing but its own item while it waits, as a retry in backoff does,
and the engine does not cap how often it snoozes. The body bounds that itself with
`gptps_ctx_snoozes`.

## Non-guarantees

Stated so nobody infers them:

- **No authentication, no encryption, and nothing GPTPS ships opens a socket.** The
  core has no network code at all. `addons/gptps_xport` uses a `socketpair` to its own
  forked children (with respawn on, also one to its spawner, which passes each
  replacement's link back over it), and its framing is **not** authenticated; do not put
  it on a socket you do not control.
- `addons/gptps_remote` defines a cross-host **wire format** — and only that. It is a
  codec: it encodes and decodes bytes and opens nothing. It is deliberately **not**
  published as a release artifact, because shipping it is what would create a
  version-1 peer in the world and make the format permanent.
  If you build a transport on it, understand what you are taking on: the `task` field
  of a request is a **dispatch key chosen by the peer**, so on a listening socket that
  is remote code *selection* by anyone who can connect. Run it inside a trusted
  boundary — loopback, WireGuard, a TLS terminator, an SSH tunnel — never on an open
  port. GPTPS will not grow authentication or encryption of its own; that is a
  different product with a different failure model.
- Payloads and results are opaque bytes. Nothing is validated, sanitized, or
  size-checked beyond the caps above.
- The dead-letter list holds original payloads in memory. If those are sensitive,
  drain it.
- Settings persistence (`gptps_settings_save`) writes a temporary file with the
  process umask and renames it over the config file. On POSIX the config file keeps
  its permission bits across a save, so one you restricted stays restricted; the
  temporary file has the umask's for the moment before the rename, so run with a
  umask that grants no group or world write (`022` or `077`) where others share the
  directory. A save to a NEW path copies the config file the engine loaded, but not
  its permissions: the new file takes the umask's, so set them yourself if the
  original was restricted. On Windows the saved file takes the folder's inherited
  ACL.
