# coreinitd roadmap

`README.md` ("Current Status") says what works today, `design.md` how it is built, and
`coreinitd --verbose` lists every unit-file verb that is parsed but not honoured (the table lives in
`src/coreinitd/unit_verbs.c`). This file is the plan to a 1.0. Each release is one theme, delivered as
one or a few reviewable PRs, each with tests and a version bump.

**1.0 gate:** every verb in the table is either implemented or deliberately marked unsupported; the
normal and ASan/UBSan suites are clean; coreinitd has run as the author's real `--user` session for a few
weeks with daily services (gpg-agent, a socket service, a timer).

## Done (0.1 - 0.32)

- Unit loading (continuation lines, bounded reads, drop-ins), `Environment=`, `%` specifiers, `systemctl set-environment` handled in-daemon.
- Control socket: start/stop/restart/reload/status/set-environment with deferred replies; graceful shutdown.
- Service state machine: `Type=` simple/exec/oneshot/forking/notify (`idle` = simple), `Restart=`, start limits, kill modes with SIGKILL escalation, `RemainAfterExit=`, `PIDFile=`.
- Job engine: start/stop transactions, `After=/Before=/Requires=/Wants=/PartOf=` ordering on a heap graph, failure propagation.
- Exec runner: `ExecStartPre/Post`, `ExecStop`, `ExecStopPost`, `ExecReload`, `ExecCondition`, prefixes `- @ + ! :`, asynchronous sequences.
- Targets, `WantedBy=/RequiredBy=`, offline `enable/disable/is-enabled`, `--target`.
- Sockets: UNIX and IPv4/IPv6 stream sockets, activation, `LISTEN_FDS` passing, `Accept=yes` with template instances (`name@N.service`), `MaxConnections=`, socket `ExecStartPre/ExecStopPost`.
- Template units: `foo@bar.service` instantiated on demand (also by `start foo@bar` and dependencies).
- Stdio: `StandardInput/Output/Error=` (`null`, `socket`, `file:`, `append:`, `truncate:`).
- Launch context (0.28): `User=`, `Group=`, `SupplementaryGroups=`, `WorkingDirectory=`, `RootDirectory=`, `EnvironmentFile=`, `UMask=`, `Nice=`, `OOMScoreAdjust=`, `LimitNOFILE/CORE/NPROC=`, `Runtime/State/Cache/Logs/ConfigurationDirectory=` with modes and `RuntimeDirectoryPreserve=`.
- Dependencies and failure handling (0.29): `BindsTo=`, `Requisite=`, `Conflicts=`, `OnFailure=`, `StopWhenUnneeded=`, `RefuseManualStart/Stop=`, `JobTimeoutSec=`, `StartLimitAction=`, `Condition*=`/`Assert*=` (see `condition.c`), a sliding `StartLimitIntervalSec=` window, `RestartPreventExitStatus=`, `SendSIGKILL=`, `SuccessExitStatus=` ranges and signal names.
- Timers (0.30): `OnCalendar=` (`calendar.c`), `OnActiveSec=`, `OnStartupSec=`, `OnUnitInactiveSec=`, `Persistent=`, `AccuracySec=`, `RandomizedDelaySec=`, `RemainAfterElapse=`.
- Logging, sandboxing, tracking (0.31): `StandardOutput=journal|syslog` backend (`logging.c`), `StandardInput=tty|data`, namespace/mount/capability sandboxing (`sandbox.c`), cgroup v2 tracking and limits with process-group fallback (`cgroup.c`), `WatchdogSec=`, `Type=dbus`. Left: `StandardInput=fd:name`.
- Reload and user mode (0.32): `daemon-reload` (in-place unit update, new and removed units), runtime `start`/`stop` of `.socket`/`.timer`, `--user`/`--system` unit search paths, `meson install` rules, always-on warnings for ignored hardening keys, unknown `Condition*=` fails closed, no 64-transaction cap in the job engine.
- Sockets (0.30): `ListenDatagram=`, `ListenSequentialPacket=`, `ListenFIFO=`, `ListenNetlink=`, IPv6 and bare ports, several listeners per unit, `SocketMode=`, `SocketUser=/SocketGroup=`, `RemoveOnStop=`, `Symlinks=`, `Backlog=`, `KeepAlive=`, `NoDelay=`, `ReusePort=`, `FreeBind=`, `Transparent=`, `PassCredentials=`, `BindIPv6Only=`, `MaxConnectionsPerSource=`.
- Timers (`OnBootSec=`, `OnUnitActiveSec=`, ...) in the main event loop.

## 0.33 - robustness and CLI

- Heap-based unit, service and socket tables (no compile-time 64-entry caps; instance pool sizing).
- A `systemctl`-style CLI: `reset-failed`, `list-units`, `cat`, `show`, `is-active`, `enable --now`.
- Man pages, packaging notes.

## 0.34 - remaining hardening and unit features

- Seccomp (`SystemCallFilter=`, `SystemCallArchitectures=`, `RestrictAddressFamilies=`, `LockPersonality=`), `AmbientCapabilities=`, more `Protect*=` namespaces.
- `DefaultDependencies=`, `Alias=`, `Also=`, `DefaultInstance=`, sliding `StartLimitIntervalSec=` windows, `StandardInput=fd:NAME`.

## Working agreements

- Bump `version` in `meson.build` and the README in every PR.
- Every new verb: implement it, move it from `TODO` to `IMPL` in `unit_verbs.c`, and pin it in the drift test.
- Run the suite normally and with `-Db_sanitize=address,undefined` before pushing; keep tests deterministic (poll, never fixed sleeps where a state can be awaited).
- Known limits are written down in the README next to the feature, not hidden.
