# Writing a GPTPS add-on

Everything you need to build, prove and ship one. Start from
[`templates/plugin/`](../templates/plugin) — it is a complete, buildable plug-in.

## 1. Which tier do you want?

One question decides it:

> **Does the host have to call *into* your module?**

| | **compiled-in module** | **binary plug-in** |
|---|---|---|
| answer | **yes** | **no** |
| ships as | source, or `libgptps_x.a` + a header | your own `.so` / `.dll` / `.dylib` |
| links core symbols | yes, directly | **no — only the passed table** |
| added to a host by | recompiling it | naming a path in config |
| may | expose a C API, own threads, own an entire engine, use its own dependencies, ship platform code | register tasks / constraints / observers / a scheduler; define resources, globals and per-task settings; be configured entirely from TOML |
| cannot | be added without a rebuild | be called by the host, own the engine lifecycle, repoint the allocator or log sink, load other plug-ins |

**A module is not the lesser thing.** Most of the bundled add-ons are modules *by
necessity*, because their whole point is an API the host calls — `gptps_dq_submit()`,
`gptps_orch_after()`, `gptps_tui_run()`. `gpu_quota` ships in **both** tiers, and the
diff between `addons/gptps_gpu_quota.c` and `addons/gptps_gpu_quota_plugin.c` is the
shortest honest description of the difference.

Choose **plug-in** when you want an operator to add or change policy without
recompiling the host, when you ship on a different release cadence, or when you are a
third party who cannot patch someone's build.

## 2. The whole plug-in

See [`templates/plugin/myplugin.c`](../templates/plugin/myplugin.c). It is ~90 lines,
half of them comment, and every ceremonial-looking line is load-bearing.

## 3. The contract

- **Exactly one exported symbol**, `gptps_addon_init`, produced by `GPTPS_ADDON_INIT`
  or `GPTPS_ADDON_INIT_NS`. That is the entire ABI surface of a plug-in.
- Load order, precisely: `dlopen` maps you (so any static initializers run), then the
  core calls **`gptps_addon_init`**, then it validates **magic**,
  **`abi_version_major`**, **`struct_size`** and a non-NULL **`name`** on the descriptor
  you returned — and only then calls `setup()`. So your init entry point *does* run
  before validation; keep it to returning the descriptor and stashing `api`, which is
  all `GPTPS_ADDON_INIT` does. A rejected plug-in never reaches `setup()`.
- `setup(e, api, err_out)` runs once, at load. Register what you need and return
  `GPTPS_OK`. Returning anything else **fails the load**.
- **`err_out` is a real channel, and you hand over ownership.** Set `*err_out` to a
  `malloc`'d, NUL-terminated string explaining *why* you refused; the core logs it and
  **frees it**. It is the only way a plug-in can explain itself to an operator who did
  not write it — "add-on 'x' setup failed: needs ABI 2.1 for is_cancelled" beats a bare
  `GPTPS_E_ABI`. Leave it NULL if you have nothing to say.
- **If `setup()` fails, the core unwinds** what you already registered — observers,
  constraints, tasks, the scheduler — but **deliberately does not `dlclose` you**. A
  partial setup can leave pointers the unwind cannot reach (a settings entry's
  read/write pair, a per-task schema), and unmapping would turn each into a wild jump.
  Your code stays mapped. Know that when you decide what to allocate in `setup()`.
- `teardown(e)` runs at `gptps_shutdown`, **after every worker thread is joined**, so
  no task of yours can still be running. It runs whether or not you were disabled.
- **Your code is mapped for the engine's lifetime.** There is no `gptps_unload_addon`
  and there will not be one — for the same reason the unwind refuses to `dlclose`.
  Offer a `disable` hook instead (see §7).

## 4. The host table — guard before you call

The table only ever grows. `api->struct_size` tells you how much of it *this host*
actually has, and reading past that is undefined behaviour.

```c
if (api->struct_size <= offsetof(gptps_api_routines, is_cancelled) || !api->is_cancelled)
    return GPTPS_E_ABI;      /* refuse cleanly; do not half-install */
```

Check the **last** routine you intend to use. Refusing to load beats registering a
task you would not be able to cancel.

**Never call a core function directly.** In a static or amalgamated host the core's
symbols live in the host executable behind its own `gptps_`/`gptps__` namespacing —
which exists precisely so an add-on cannot capture them. Going through the table is
what lets one `.so` work against a static, shared or amalgamated host alike.

**Events grow the same way.** An observer you register gets a `gptps_event` whose
`struct_size` says how much of it this host filled in. `flags` (ABI 2.3) is appended,
and an older 2.x core — which the loader accepts, since it compares MAJOR only — hands
you a shorter struct, so guard it:

```c
uint32_t fl = (ev->struct_size >= offsetof(gptps_event, flags) + sizeof ev->flags)
            ? ev->flags : 0u;
```

`measures` and `n_measures` (ABI 2.5, [MEASUREMENTS.md](MEASUREMENTS.md)) are guarded
the same way. `gptps_event_measure()` does it for you; a plug-in links no core symbol,
so it calls it through the host table, `api->event_measure` (ABI 2.8 - check
`api->struct_size` first), or, on an older core, reads the array itself:

```c
size_t i, n = (ev->struct_size >= offsetof(gptps_event, n_measures) + sizeof ev->n_measures)
            ? ev->n_measures : 0u;
for (i = 0; i < n; ++i)
    if (strcmp(ev->measures[i].name, GPTPS_M_MEM_PEAK) == 0) { /* ... */ }
```

Every field appended since is guarded the same way, against `offsetof` of the field
plus its size: `stderr_tail` / `stderr_tail_len` on the event and the dead letter
(2.7), the dead letter's `options` (2.6) and `measures` / `n_measures` (2.8), and
`deadline_ms` / `now_ms` on the seam inputs (2.6), and the dead letter's
`not_before_in_ms` (2.12), and the 2.12 `tag` on the event (with its `deadline_ms`),
the dead letter and both seam inputs. Each such block is guaranteed to
start past the end of the struct as it was before - never in its tail padding, where
an older host's `struct_size` would already cover it - and `tests/test_abi.c` holds
every one of those layouts to that on every ABI CI builds, along with the rule that
each `GPTPS_TASK_*`, `GPTPS_SUBMIT_*`, `GPTPS_EV_FLAG_*` and `GPTPS_SCHED_*` flag is
its own bit.

A plug-in that submits or forwards work reaches the 2.12 start time
(`GPTPS_SUBMIT_NOT_BEFORE`) through the `submit_ex` it already has: pass the `base` of a
`gptps_submit_ext`. `gptps_submit_options` itself no longer grows - the dead letter
embeds it by value - so a plug-in that copies a caller's options into a
`gptps_submit_options` of its own keeps only what that struct holds; to forward a start,
copy into a `gptps_submit_ext` and compare `struct_size` against
`offsetof(gptps_submit_ext, not_before_in_ms) + sizeof(uint64_t)`. The 2.12 tag
(`GPTPS_SUBMIT_TAG`) is forwarded the same way, guarded by
`offsetof(gptps_submit_ext, tag) + sizeof(uint64_t)`; clear the flag when the caller's
struct is too short, as the engine itself ignores it then.

A task body in a plug-in reads its item's handle and tag through the host-table slots
`ctx_handle` and `ctx_tag` (2.12). They sit past `settings_hold`, so check
`api->struct_size >= offsetof(gptps_api_routines, ctx_tag) + sizeof api->ctx_tag` in
`setup` and decline with `GPTPS_E_ABI` (or do without) on an older host;
`tests/addon_tag.c` is a minimal example, and `tools/gptps_conformance`'s 2.10 rung hands
a plug-in a table ending just before them.

The 2.12 control plane follows them: `set_task_dispatch_paused`, `cancel_task_items` and
`item_state` - hold a type's queued work, sweep a type, and ask where an item is and why
it waits. Check `api->struct_size >= offsetof(gptps_api_routines, item_state) + sizeof
api->item_state` before using any of the three; an older host's table ends before them.

After them come the 2.12 ways for an attempt to end without being spent: `snooze` and
`ctx_snoozes` (a body runs again later on the same handle), `complete_later` and
`complete` (a body returns `GPTPS_PENDING` and some other thread ends the attempt), and
`cancel_ex` (`GPTPS_CANCEL_REQUEUE`: preempt an item and queue it again). Check
`api->struct_size >= offsetof(gptps_api_routines, cancel_ex) + sizeof api->cancel_ex`
before using any of the five. All are for in-process bodies: in a `GPTPS_EXEC_OOP` child,
`snooze` and `complete_later` return `GPTPS_E_INVAL`. An observer meets the new
`GPTPS_EV_SNOOZED`, which ends a run and not the handle, so it must not count it as
terminal. A plug-in that ends attempts with `complete` must stop doing so before the
host's `gptps_shutdown` returns: the engine is freed then, as it is for every routine.

Then comes `progress` (2.12): a body reports how far it has got, as a
`GPTPS_EV_PROGRESS`, at most one per 100 ms an attempt (a call inside the window returns
`GPTPS_E_BUSY`). Check `api->struct_size >= offsetof(gptps_api_routines, progress) +
sizeof api->progress`. In-process bodies only, as for `snooze`.

After it, `task_lookup` (2.12): `task_exists` and `task_flags` in one call, one engine
lock where the two take it twice - what a router that must refuse unknown, disabled and
service types at its own submit wants. Check `api->struct_size >=
offsetof(gptps_api_routines, task_lookup) + sizeof api->task_lookup`, and fall back to
the two older routines on an older host.

A plug-in that measures something of its own names it under its namespace
(`mytool.queue_depth`) and gives every value its method; MEASUREMENTS.md has the rules.
Observers - yours included - must ignore an event kind they do not know: a later engine
may add one, as 2.5 added `GPTPS_EV_SAMPLE` and 2.12 `GPTPS_EV_SNOOZED` and
`GPTPS_EV_PROGRESS`.

Routines by the version that introduced them: v1.0 `register_task`, `emit_event`,
`log`, `result_set`, `payload` · v1.1 `register_constraint`, `register_observer` ·
v1.4 `register_setting` · v1.8 `unregister_task`, `task_exists`, `define_global`,
`define_task_setting` · v1.9 `cancel`, `unregister_constraint`,
`unregister_observer` · v1.10 `define_resource`, `set_task_resource_cost`,
`resource_usage` · v1.12 `set_scheduler` · **2.1** `is_cancelled`, `deadline_ms`,
`now_ms`, `result_set_nocopy`, `task_setting_int`, `task_setting_str`, `submit`,
`submit_ex`, `settings_get`, `settings_set`, `settings_watch`, `set_task_priority`,
`strerror`, `version`, `set_scheduler_ex` · **2.8** `task_flags` (is a type a
`GPTPS_TASK_SERVICE`, whose handle has a terminal event per run?), `event_measure` ·
**2.10** `settings_provisional`, `settings_hold` · **2.12** `ctx_handle`, `ctx_tag`,
`set_task_dispatch_paused`, `cancel_task_items`, `item_state`, `snooze`, `ctx_snoozes`,
`complete_later`, `complete`, `cancel_ex`, `progress`, `task_lookup`.

Deliberately absent, with reasons in the header: engine lifecycle
(`open`/`shutdown`/`step`/`next_wake_ms`), the process-wide `set_allocator`/`set_log_sink`,
`load_addon`, the single-slot `set_event_cb`, and the destructive
`dead_letter_drain`.

**Configured from TOML.** A plug-in learns its configuration through `settings_watch`.
A watcher registered through the host table hears a config file's values, where a
host's watcher hears only live sets. Register it first in `setup()`, so it is
listening before anything it watches exists. The settings it defines in `setup()`
take the file's values when `setup()` returns, so the watcher hears every one of
them; it also hears a reload, a live `settings_set`, and the value of a per-task
setting when a task registers. If `setup()` fails, its watchers hear nothing more,
and the settings it registered with `register_setting` or `define_global` are
removed, since their accessors and targets are its own. A per-task setting it defined
stays: the engine owns its cells, so none of the plug-in's code runs for it. A value
the file gives that the setting refuses fails the open, like any other mistake in
the file. `addons/gptps_gpu_quota_plugin.c` is configured this way,
and `tests/test_plugin_tier.c` holds it to that with nothing but a file.

## 5. Namespaces

Declare `ns` (via `GPTPS_ADDON_INIT_NS`) and you get a guarantee and a rule:

- **Guarantee** — the loader *claims* your token. A second add-on declaring it is
  refused `GPTPS_E_DUP`. Nothing can shadow you.
- **Rule** — every task name, setting key, per-task leaf and resource name you
  register during `setup()` must begin `"<ns>."`, or the registration is refused and
  the reason logged.

Enforced inside `setup()` only, pinned to that thread. It is **attribution, not a
sandbox** — a loaded add-on is code you already trust ([SECURITY.md](SECURITY.md)).

Worth knowing: a duplicate **resource** name is not an error at all, it silently
re-budgets. Two add-ons both defining `"gpu"` would each believe they owned it. A
claimed namespace makes that impossible rather than undetectable.

## 6. Threading, per seam

| Seam | Runs on | Engine lock | May re-enter the engine? |
|---|---|---|---|
| task `run` (INPROC) | a worker thread | **released** | yes |
| constraint | the dispatcher | **HELD** | **no — and must not block** |
| scheduler score | the dispatcher | **HELD** | **no — and must not block** |
| observer | worker / dispatcher / submitter | **released** | **yes** — this is how `orch` builds DAGs |

"Yes" has three exceptions, the calls that would wait on or tear down the thread you
are on: `shutdown` and `step` return `GPTPS_E_BUSY` from a task or an observer, on
whichever thread it runs, and so does `unregister_task` from a task, from an observer
on a worker or the dispatcher, or from the event that `gptps_complete`, `gptps_cancel` or
`gptps_cancel_ex` emits as it ends a pending attempt, whenever the removal would have to
wait for work of that type (from any other callback on the submitting thread a THREADED
engine waits; a MANUAL one never waits, and
refuses a busy DRAIN). Hand those to a thread of your own.

An in-process task is **cooperative**: if you loop, you must poll
`api->is_cancelled(ctx)`. Without it your task cannot honour a timeout,
`gptps_cancel`, `GPTPS_REMOVE_CANCEL` or `shutdown_grace_ms` — and the engine's
guarantee that `gptps_shutdown` always returns becomes your bug.

Your `malloc` is **not** the engine's allocator seam. `gptps_set_allocator` is
process-wide and the host's; allocate normally and free what you allocate.

## 7. Ownership and disable

The **scheduler seam is single-slot** — an ordering key is a total order, and a total
order has one definition. An add-on must therefore take it *politely*:

```c
st = api->set_scheduler_ex(e, my_score, ud, MYNS, 0);   /* flags 0 = only if free */
if (st != GPTPS_OK) return st;                          /* E_BUSY -> fail setup()  */
```

Failing `setup()` on `GPTPS_E_BUSY` gets the operator a diagnosable "seam already
owned" instead of a policy that silently vanished. If you want to *influence* order
without *owning* it, use the **constraint** seam: `GPTPS_DEFER` with `retry_after_ms`
reorders in time, composes by construction, and is many-per-engine.

A `disable` hook lets an operator turn you off without unloading: hand back the seam,
unregister your tasks and hooks. Nothing is unmapped, so nothing can dangle. Note you
*cannot* unregister settings — there is no such call, which is the same absence that
makes unload impossible. Say plainly what "disabled" means for your module.

## 8. Building

```sh
# POSIX
cc -std=c99 -fPIC -shared -fvisibility=hidden myplugin.c -o myplugin.so \
   $(pkg-config --cflags gptps)          # NOTE: cflags only - never --libs
```

You link **no** core symbols; that is the point. In CMake, take the include path from
the imported target and deliberately do not link it — see the template.

macOS: `-bundle` (or `-dynamiclib`), extension `.dylib` or `.so`, either loads.
Windows: build a `.dll`; `GPTPS_ADDON_EXPORT` already carries `__declspec(dllexport)`.

## 9. Proving it

```sh
gptps_conformance build/myplugin.so
```

Installs to `bin/` from any build (`GPTPS_BUILD_CONFORMANCE`, on by default) — build
it from source; the GitHub release publishes amalgamation **sources** only, no
binaries. The interesting check is the
**degradation ladder**: it synthesises the host table as each released core actually
had it and runs your `setup()` against every rung, so a routine you called without a
`struct_size` guard is reported by name, with the guard to add — instead of
segfaulting in a user's process a year from now. Then run it under ASan.

## 10. Shipping

Version against `GPTPS_ABI_VERSION_MAJOR`. Within one MAJOR your `.so` keeps working:
the table only grows, `GPTPS_ADDON_MIN_SIZE` never moves, and ABI 2.0 is by design the
last breaking change. A MAJOR bump would require a rebuild — the loader refuses a
mismatch rather than risking it.

Install to `$(pkg-config --variable=plugindir gptps)`.

## 11. Security — read this before you ship

Your plug-in is **code in the host's address space**, with no sandbox: no seccomp, no
namespace, no capability drop. The config file naming it is therefore a capability —
whoever can write it can execute code in that process.

**There is no plug-in search path, and that is deliberate.** GPTPS makes a host name
the exact file rather than scanning a directory, because scanning would widen that
trust boundary quietly. Do not build one on top. See [SECURITY.md](SECURITY.md).
