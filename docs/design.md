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
| `socket_activation.c` | Binds `.socket` units, watches them on the event loop and starts the matching service; implements the `LISTEN_FDS` hand-over through `service_manager_set_fd_provider()` (the spawn path dup2s the sockets to fds 3.. in the child) and re-arms the sockets from service events (`service_manager_set_observer`). |
| `enable.c` | Offline `enable`/`disable`/`is-enabled`: manages `<target>.wants/` and `<target>.requires/` symlinks from `[Install]`. `main.c` reads those directories back as implicit `Wants=`/`Requires=` and adds built-in targets on demand. |
| `unit_verbs.c` | Table of known verbs and their status; drives `--verbose` warnings and `--list-verbs`. Keep it in sync with the parser (the `unit-verbs` test checks). |
| `dependency.c` | Dependency graph: name resolution, Requires/Wants closure, After/Before topological order with levels, cycle handling, dependents for stop/restart. Heap based, no unit-count limit. |
| `service_manager.c` | Service table, spawn/reap/restart, start limits, stop and kill escalation, dependency-aware `start_unit/stop_unit/restart_unit`, level-ordered shutdown. Also owns the unit registry: file-loaded units first, then a fixed pool of slots for template instances (`service_manager_instantiate`, idle ones garbage-collected). |
| `timerd.c` | `OnBootSec=` / `OnUnitActiveSec=` timers on the main loop. |
| `control.c` | Control socket server (`SO_PEERCRED`, mode 0600) and client for the CLI verbs. |
| `calendar.c` | `OnCalendar=` parsing / next elapse and systemd-style time spans. |
| `sandbox.c` | Namespaces, mounts and capability bounding set applied in the child before exec. |
| `logging.c` | `journal`/`syslog` capture: per-unit pipes, line splitting, log files, syslog datagrams. |
| `cgroup.c` | cgroup v2 per-service groups, limits and kill; no-op without cgroup v2. |
| `unit_paths.c` | Unit search path for `--user` / `--system` and the per-user config file. |
| `condition.c` | `Condition*=` / `Assert*=` evaluation (`|` triggers, `!` negation). |
| `spawn_env.c` | `Environment=` and `%` specifier expansion, stdio wiring (`StandardInput/Output/Error=`) and the launch context applied in the forked child (`User=`/`Group=`, `WorkingDirectory=`, `EnvironmentFile=`, limits, `*Directory=`). |
| `exec_hooks.c` | Exec* command runner (`ExecStartPre/Post`, `ExecStop`, `ExecStopPost`, `ExecReload`: prefixes, timeouts, `$MAINPID` etc., direct exec vs `/bin/sh -c`) and the in-daemon `systemctl set-environment` handling (manager environment). |
| `event_loop.c` | `sd-event` wrapper and signal handling. |

## Unit lifecycle

1. `main` loads every unit in the unit directory (plus drop-ins) into a table.
2. Services without a `Socket=` link are *roots*. `job_start()` (`job.c`) asks `dependency.c` for a
   plan: the roots plus everything they pull in through `Requires=`/`Wants=`, ordered by
   `After=`/`Before=`. A unit is started only once every unit ordered before it has finished
   starting (is *ready*) or failed; independent units start in parallel. A missing or failed
   `Requires=` fails the dependent, a missing `Wants=` only warns.
3. Sockets and timers are armed afterwards; when they fire, the service goes through the same job path.
4. `coreinitd stop X` is a stop job: X's running dependents (anything `Requires=`/`PartOf=` it)
   stop first and X is signalled only after they have exited; `restart` is stop + start of those.
5. Shutdown (SIGTERM/SIGINT/`--run-for-sec`) is one stop job over all services while the event
   loop keeps running, then the loop exits. A second signal forces the exit.

Each service is a state machine in `service_manager.c` (`ServicePhase`): start = `ExecStartPre=`
sequence → fork → readiness → `ExecStartPost=` → active; stop = `ExecStop=` → SIGTERM → SIGKILL after
`TimeoutStopSec=` → `ExecStopPost=`. Exec* sequences (`exec_seq.c`) are driven by the event loop and
never block it. The state machine reports `STARTED`/`START_FAILED`/`STOPPED` events to the job
engine; control-socket `start|stop|restart|reload` keep the connection open until their job ends.

Readiness by `Type=`: `simple`/`idle` ready right after the fork; `exec` after a successful
`execve` (CLOEXEC pipe); `oneshot` when the process exits 0 (`RemainAfterExit=` keeps it "active
(exited)"). `forking` is ready once the parent exited 0 and the daemon's PID is known (`PIDFile=`, else a process in the service's group); coreinitd sets `PR_SET_CHILD_SUBREAPER` so the daemon's exit arrives as SIGCHLD, with a 500 ms `kill(pid,0)` poll for daemons that are not its children. `notify` is ready on `READY=1` received on the manager's single abstract datagram socket (`notify.c`; sender PID from `SCM_CREDENTIALS`, checked against `NotifyAccess=`). `dbus` is ready once `BusName=` is owned on the bus (system bus as root, user bus otherwise; `dbus_wait_for_name` in `service_manager.c`).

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

## Unit registry and reload (0.32)

`main.c` owns one `Unit` array: slots `[0, 64)` hold units loaded from files and slots `[64, 192)` hold
template instances. Every other module keeps `Unit *` pointers into it, so a unit never moves.
`daemon-reload` (`reload_units`) scans the unit directories into a scratch array and reconciles by file
name: a changed unit is overwritten in place, a new one takes a free slot, a removed one is cleared unless
its service still runs. Sockets and timers are stopped and started through `socket_activation_stop_unit` /
`socket_activation_start_unit` and `timerd_stop_unit` / `timerd_start_unit`, the same calls the control
socket uses for `start`/`stop` of those unit types.
