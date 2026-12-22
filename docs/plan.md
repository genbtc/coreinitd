# coreinitd roadmap

`README.md` ("Current Status") says what works today, `design.md` how it is built, and
`coreinitd --verbose` lists every unit-file verb that is parsed but not honoured (the table lives in
`src/coreinitd/unit_verbs.c`). This file is the plan to a 1.0. Each release is one theme, delivered as
one or a few reviewable PRs, each with tests and a version bump.

**1.0 gate:** every verb in the table is either implemented or deliberately marked unsupported; the
normal and ASan/UBSan suites are clean; coreinitd has run as the author's real `--user` session for a few
weeks with daily services (gpg-agent, a socket service, a timer).

## Done (0.1 - 0.28)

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
- Timers (`OnBootSec=`, `OnUnitActiveSec=`, ...) in the main event loop.

## 0.29 - dependencies and failure handling

- `BindsTo=`, `Requisite=`, `Conflicts=`, `OnFailure=`, `StopWhenUnneeded=`, `RefuseManualStart=`, `JobTimeoutSec=`, `StartLimitAction=`.
- `Condition*=` and `Assert*=` (path/file/directory/environment/host checks first), with "skipped" results reported by `status`.
- `StartLimitIntervalSec=` as a real sliding window instead of a plain count.
- `RestartPreventExitStatus=`, `SendSIGKILL=`, `SuccessExitStatus=` completeness.

## 0.30 - timers and sockets

- Timers: `OnCalendar=` (calendar expressions), `OnActiveSec=`, `OnStartupSec=`, `OnUnitInactiveSec=`, `Persistent=`, `AccuracySec=`, `RandomizedDelaySec=`, `RemainAfterElapse=`.
- Sockets: `ListenDatagram=`, `ListenSequentialPacket=`, `ListenFIFO=`, `ListenNetlink=`, `SocketUser=/SocketGroup=`, `RemoveOnStop=`, `Symlinks=`, `Backlog=`, `KeepAlive=`, `NoDelay=`, `ReusePort=`, `FreeBind=`, `Transparent=`, `PassCredentials=`, `MaxConnectionsPerSource=`, socket `ExecStartPost=`.

## 0.31 - logging, tracking, sandboxing

- A logging backend (capture of stdout/stderr into per-service logs), finishing `StandardOutput=journal|syslog`, `SyslogIdentifier=`; `StandardInput=tty|data`, `fd:name`.
- cgroup v2 based process tracking where available (reliable `KillMode=`, `MemoryMax=`, `CPUQuota=`), process groups as the fallback.
- Sandboxing: `CapabilityBoundingSet=`, `PrivateTmp=`, `PrivateDevices=`, `PrivateNetwork=`, `ProtectSystem=`, `ProtectHome=`, `ReadWritePaths=`, `ReadOnlyPaths=`.
- `WatchdogSec=` with `WATCHDOG=1`; `Type=dbus`.

## 0.32 - robustness and usability

- Heap-based unit, service and socket tables (no compile-time 64-entry caps; instance pool sizing).
- A `systemctl`-style CLI (`--user` first): `reset-failed`, `list-units`, `cat`, `show`, `daemon-reload`, `is-active`, `enable --now`.
- Man pages, install rules, sample user units, packaging notes.

## Working agreements

- Bump `version` in `meson.build` and the README in every PR.
- Every new verb: implement it, move it from `TODO` to `IMPL` in `unit_verbs.c`, and pin it in the drift test.
- Run the suite normally and with `-Db_sanitize=address,undefined` before pushing; keep tests deterministic (poll, never fixed sleeps where a state can be awaited).
- Known limits are written down in the README next to the feature, not hidden.
