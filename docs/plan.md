# coreinitd roadmap

Status of the project lives in `README.md` ("Current Status"); `design.md` describes how it is
built. This file is the plan for what comes next, in the order we intend to do it. Each item is
meant to be one reviewable PR with tests and a version bump.

## Where we are (0.18)

Done: unit loading with continuation lines and bounded reads; `Environment=`/specifiers;
`ExecStartPost=` with in-daemon `systemctl set-environment`; start/stop/restart/status over a control
socket; process-group supervision with SIGKILL escalation; restart policies and start limits;
dependency ordering (`After=`, `Before=`, `Requires=`, `Wants=`, `PartOf=`) with a heap-based graph;
verbose warnings for every unhandled verb.

## The four blockers for daily use

Dependencies between them decide the order:

```
 3 Exec* runner ──► 1 readiness + job engine ──► 4 targets
                              2 socket FD passing (independent; needs the spawn path from 3)
```

### 3. `ExecStartPre=`, `ExecStop=`, `ExecReload=`, `ExecStopPost=` and command prefixes (do first)

Why first: it replaces the single `sh -c` spawn in `service_manager.c` with a reusable command
runner that items 1 and 2 both need (readiness for `Type=oneshot`, FD passing in the child setup).

- New module `exec_command.c`: parse a command line into `{prefix flags, argv}`. Prefixes: `-`
  (ignore failure), `@` (argv[0] override), `+`/`!` (privileges; parse, warn, treat as plain), `:`
  (no env expansion). Keep `/bin/sh -c` only as an explicit fallback for lines using shell syntax
  until argv parsing covers quoting; this also addresses the CWE-78 row in the risk register.
- Make `ExecStartPre`, `ExecStop`, `ExecStopPost`, `ExecReload` lists (`UnitStringList`, like
  `ExecStartPost` today) and run them as an event-loop driven *sequence*: next command starts when the
  previous exits, each bounded by a timeout (`TimeoutStartSec=`/`TimeoutStopSec=`).
- Semantics: a failing `ExecStartPre` (without `-`) aborts the start and marks the unit failed;
  `ExecStop` runs before the SIGTERM and replaces it when present; `ExecReload` backs a new
  `coreinitd reload X`; a failing `ExecStartPost` fails the unit.
- Tests: ordering/abort of Pre commands, prefix handling, ExecStop-before-kill, reload, timeouts.
- Update `unit_verbs.c` (move the verbs to implemented) and the drift test.

### 1. Readiness (`Type=`) and an asynchronous job engine

Today `service_manager_start_units()` is a synchronous loop. To make `After=` mean "ready", starts
become *jobs*:

- Service states grow `STARTING` (spawned, not ready) → `ACTIVE`. A job completes when its unit
  becomes ready, fails, or hits `TimeoutStartSec=`; dependents wait in the queue. `coreinitd start`
  replies when the job finishes (deferred reply on the control socket) or after a timeout.
- Types, in order of value: `exec` (ready after a successful `execve`, via a CLOEXEC pipe),
  `oneshot` (ready when the process exits 0; needs item 3's sequence), `forking`
  (`PIDFile=`, main PID after the parent exits), `notify` (per-service `NOTIFY_SOCKET` datagram
  socket, `READY=1`, `MAINPID=`, `STATUS=`, `NotifyAccess=`), `dbus` last (needs `BusName=` watching,
  possibly never).
- `dependency.c` already gives the ordered plan; the engine consumes it and only releases a unit when
  every `After=` predecessor in the plan is active or failed/skipped. Failure propagation from
  `Requires=` stays as implemented.
- Runtime `stop` gets the same treatment: stop jobs wait for dependents to exit before signalling the
  unit they depend on (currently only daemon shutdown waits).
- Tests: a fake notify service (`src/helpers/notify_ready.c` exists), forking daemon with PID file,
  oneshot chains, start timeouts.

### 2. Socket FD passing (`LISTEN_FDS`) and `Accept=yes`

Design notes already exist: `socket_fd_passing.md` and `design_accept_yes.md`. Plan:

- `socket_activation.c` keeps listening descriptors per service (several sockets per service allowed)
  and exposes them to the spawn path instead of accepting and closing clients.
- In the child, after `fork` and before `exec`: `dup2` the descriptors to 3.., clear `FD_CLOEXEC`,
  set `LISTEN_PID` (child pid) / `LISTEN_FDS` / `LISTEN_FDNAMES` (`FileDescriptorName=`) in the
  environment, close everything else.
- While the service runs, stop watching the listening socket (otherwise the event loop spins on a
  readable socket the service has not accepted yet); re-arm when it exits.
- `Accept=yes`: `accept()` in the manager, start a per-connection instance (`name@N.service` from a
  template unit) with only the client socket as FD 3. Needs template-unit instantiation, which
  also benefits items 1 and 4.
- Tests: use `src/helpers/listen_fds`; a service that echoes through the passed socket; two sockets
  to one service; `Accept=yes` with concurrent clients.

### 4. Targets and `WantedBy=`

- `UNIT_TARGET` unit type loaded from `.target` files, plus a small built-in set (`default.target`,
  `basic.target`, `sockets.target`, `timers.target`, `graphical-session.target`) so the sample units'
  references resolve instead of being ignored.
- A target has no process: it is *active* when the units it requires/wants are active (needs item 1's
  job engine). `dependency_find()` stops treating `*.target` as "ignore".
- Enablement: `<target>.wants/` and `<target>.requires/` directories in the unit dir are read as
  implicit `Wants=`/`Requires=`; `coreinitd enable|disable X` creates/removes the links from
  `[Install] WantedBy=`/`RequiredBy=`.
- Boot entry point: `coreinitd --target default.target` (default `default.target`) starts only that
  target's closure instead of "every unit in the directory"; `coreinitd start X.target` works at
  runtime.
- Tests: closure of a target, enable/disable round trip, missing target, cycle through a target.

## After those four

Next candidates, roughly by value: `BindsTo=`/`Requisite=`/`Conflicts=`/`OnFailure=`; `Condition*=` /
`Assert*=`; interval-based `StartLimitIntervalSec=`; heap-based unit/service/socket tables (no
compile-time cap, as the dependency graph already works); a logging backend; cgroup-based tracking
instead of process groups; `systemctl`-compatible control shim; sandboxing.

## Working agreements

- Bump `version` in `meson.build` and the README in every PR.
- Every new verb: implement, move it in `unit_verbs.c`, extend the drift test.
- Run the suite normally and with `-Db_sanitize=address,undefined` before pushing.
