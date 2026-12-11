# coreinitd design

coreinitd is a small, systemd-compatible-ish service manager written in C. It does **not** need to
be PID 1 and is not an init: it is meant to run as a per-user or per-system manager that loads
systemd-style unit files and supervises services, sockets and timers. It links `libsystemd` or
`libelogind` only for the `sd-event` loop; it does not use the systemd manager, D-Bus or journald.

## Goals

- Run real-world unit files (see `systemd-user/`) with predictable, documented behaviour.
- Be inspectable: plain C modules, text logs on stderr, every unit-file verb classified as
  implemented / parsed-only / TODO (`coreinitd --list-verbs`, `--verbose`).
- Fail closed: a bad unit must never take the manager down (see `c-safety-risk-register.md`).

Non-goals: reimplementing all of systemd, D-Bus management, a binary journal, being PID 1.

## Process model

One single-threaded process driven by an `sd-event` loop. Services are `fork()`ed children, each in
its own process group (`setpgid`) so `stop`/`restart`/shutdown can signal the whole group; SIGKILL
follows after `TimeoutStopSec=`. `SIGCHLD` is reaped on the event loop.

## Modules (`src/coreinitd/`)

| Module | Responsibility |
| --- | --- |
| `main.c` | CLI parsing, config + unit loading, start-up plan, event-loop run, ordered teardown. Also the client side of `start/stop/restart/status/*-environment`. |
| `config.c` | `etc/coreinitd.conf` (`unit_dir`, `max_units`, `max_services`, `max_sockets`), clamped to compiled capacities. |
| `unit_loader.c` | Bounded unit-file reader (continuations, 4095-byte lines, NUL/overlong rejection) and the per-section verb parsers filling `Unit`. |
| `unit_verbs.c` | Table of known verbs and their status; drives `--verbose` warnings and `--list-verbs`. Keep it in sync with the parser (the `unit-verbs` test checks). |
| `dependency.c` | Dependency graph: name resolution, Requires/Wants closure, After/Before topological order with levels, cycle handling, dependents for stop/restart. Heap based, no unit-count limit. |
| `service_manager.c` | Service table, spawn/reap/restart, start limits, stop and kill escalation, dependency-aware `start_unit/stop_unit/restart_unit`, level-ordered shutdown. |
| `socket_activation.c` | UNIX and IPv4 stream listeners; starts the bound service on a connection. |
| `timerd.c` | `OnBootSec=` / `OnUnitActiveSec=` timers on the main loop. |
| `control.c` | Control socket server (`SO_PEERCRED`, mode 0600) and client for the CLI verbs. |
| `spawn_env.c` | `Environment=` and `%` specifier expansion. |
| `exec_hooks.c` | Exec* command runner (`ExecStartPre/Post`, `ExecStop`, `ExecStopPost`, `ExecReload`: prefixes, timeouts, `$MAINPID` etc., direct exec vs `/bin/sh -c`) and the in-daemon `systemctl set-environment` handling (manager environment). |
| `event_loop.c` | `sd-event` wrapper and signal handling. |

## Unit lifecycle

1. `main` loads every unit in the unit directory (plus drop-ins) into a table.
2. Services without a `Socket=` link are *roots*. `service_manager_start_units()` asks
   `dependency.c` for a plan: the roots plus everything they pull in through `Requires=`/`Wants=`,
   ordered by `After=`/`Before=`. Units are spawned in that order; a missing or failed `Requires=`
   fails the dependent, a missing `Wants=` only warns.
3. Sockets and timers are armed afterwards; when they fire, the service goes through the same
   dependency-aware start path.
4. `coreinitd stop X` stops X's dependents (anything `Requires=`/`PartOf=` it) first; `restart`
   restarts those that are running.
5. Shutdown stops services in reverse dependency order, level by level, waiting for each level.

Ordering is **spawn order only**: `Type=simple` has no readiness signal, so `After=` does not wait
for a service to be ready. Closing that gap is the first item in `plan.md`.

## Manager environment

`systemctl [--user] set-environment|unset-environment|import-environment` inside an
`ExecStartPost=` is executed inside the daemon (it changes coreinitd's own environment, which later
children inherit). `coreinitd set-environment` does the same through the control socket.

## Limits and safety rules

- Unit values are fixed-size fields (`ExecStart=` 1023 bytes, others 511); longer input is
  truncated *with a warning*, never silently.
- The unit, service and socket tables are statically sized (compile-time 64, lowered by config).
  The dependency graph is not limited by them.
- Treat unit files, config and child state as untrusted; NULL-check public entry points; check
  allocation results and fail closed. See `c-safety-risk-register.md`.
- CI-style check: build with `-Db_sanitize=address,undefined` and run `meson test`.

## Directory layout

| Path | Purpose |
| --- | --- |
| `etc/coreinitd.conf`, `etc/units/` | Default config and example units. |
| `systemd-user/` | Real user units used for compatibility testing. |
| `src/helpers/` | Small helper programs (`listen_fds`, `notify_ready`, `example-daemon`, ...). |
| `tests/` | C unit tests and shell end-to-end tests (`meson test`). |
| `docs/` | This file, `plan.md` (roadmap), and design notes for individual features. |
