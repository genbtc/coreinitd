# coreinitd

`coreinitd` is a small systemd-like service manager written in C, with a few shell utilities and helper binaries. It does not need to be PID 1 or init: it loads `.service`, `.socket` and `.timer` unit files, supervises services, and does socket and timer activation, so it can also run as an ordinary per-user manager.

It uses `sd-event` from `libsystemd`/`libelogind` for the daemon event loop, but it does not depend on the systemd service manager and does not shell out to `systemctl`. The few `systemctl` calls found in real unit files (`set-environment` and friends) are handled inside the daemon, see [Manager environment](#manager-environment).

Version 0.31. Maintainer: genBTC.

## Current Status

### Finished / working now

- Meson builds the main `coreinitd` daemon and helper binaries.
- `.service`, `.socket`, and `.timer` unit files can be loaded from a configured unit directory, with an optional drop-in directory.
- Runtime configuration is read from `etc/coreinitd.conf` by default, with `COREINITD_CONFIG=/path/to/file` available as an override.
- The unit directory and runtime limits (`unit_dir`/`UNIT_DIR`, `max_units`, `max_services`, `max_sockets`) are configurable in a simple INI/TOML-style `key = value` format.
- Non-socket-activated services are started directly by the service manager.
- Basic service supervision: child exits are tracked, and `Restart=always|on-failure|on-success`, `RestartSec=`, `SuccessExitStatus=`, `RestartForceExitStatus=` and `StartLimitBurst=` are honored.
- Socket activation is centralized in `src/coreinitd/socket_activation.c` and handles UNIX stream sockets plus IPv4 `host:port` stream sockets.
- Timers are registered on the daemon event loop and can trigger matching services.
- `Environment=` is applied to started services (quoted values and several assignments per line work).
- `%t`, `%h`, `%n`, `%p`, `%u`, `%U` and `%%` specifiers are expanded in `ExecStart=`, `Environment=` values, `ExecStartPost=` and `ListenStream=`. Missing parent directories of a UNIX socket are created with `DirectoryMode=`.
- Exec runner (`src/coreinitd/exec_hooks.c`): `ExecStartPre=` (in order, before `ExecStart=`; a failure without `-` aborts the start and fails the unit), `ExecStartPost=` (right after the fork; a failure without `-` kills the service and fails the unit), `ExecStop=` (run with `$MAINPID` before the stop signal), `ExecStopPost=` (run after the main process exited, with `$SERVICE_RESULT`, `$EXIT_CODE`, `$EXIT_STATUS`) and `ExecReload=` (`coreinitd reload UNIT`, with `$MAINPID`). All take several lines, the `-` prefix, specifiers and `Environment=`; `TimeoutStartSec=` (default 90s; 10s for `ExecStartPost=` unless set), `TimeoutStopSec=` and `TimeoutSec=` bound them, and a command that times out is killed with its process group. `-ExecStart=` treats any exit status as success. `ExecStartPost=` also runs for sockets, once they are listening.
- Commands made of plain words and quotes are executed directly (like systemd) rather than through `/bin/sh -c`, so the PID coreinitd tracks, signals and passes as `$MAINPID` is the service itself; anything using shell syntax (`$VAR`, `;`, pipes, redirects, globs, `VAR=x cmd`) still goes through the shell. Services also start with a clean signal mask (the manager's blocked `SIGTERM`/`SIGCHLD` used to leak into them).
- A control socket lets `coreinitd start|stop|restart|status|set-environment|unset-environment|show-environment` talk to the running daemon (see [Running](#running)). Each service runs in its own process group, so `stop`, `restart` and daemon shutdown signal the whole group (`KillMode=process` limits it to the main PID), with SIGKILL after `TimeoutStopSec=` (default 5s).
- Socket activation with descriptor passing (`LISTEN_FDS` protocol, `Accept=no`): the listening sockets of a `.socket` unit are handed to its service as fds 3.. (ordered by socket unit name; several sockets may share one service via `Service=`) with `LISTEN_PID` (the child's pid), `LISTEN_FDS` and `LISTEN_FDNAMES` (`FileDescriptorName=`, default the unit name without `.socket`). The service accepts connections itself. While it runs the manager stops watching those sockets; when it exits (or fails, after a 1s delay) it listens again and the next client starts the service. Sockets are also passed when the service is started by hand or at boot.
- A service that a `.socket` unit activates (via `Service=`, or `foo.socket` next to `foo.service`) is no longer started at boot in the legacy "start everything" mode; it waits for its socket (unless `--no-sockets`).
- `Accept=yes`: each connection is accepted by the manager and handed to a fresh instance `name@N.service` of the template `name@.service` (for `name.socket`) as fd 3 (`LISTEN_FDS=1`, `LISTEN_FDNAMES=connection`; the socket is blocking, inetd-style). TCP peers also get `REMOTE_ADDR`/`REMOTE_PORT`. Instances are normal units: they go through the job engine (the template's `Requires=`/`Wants=` are pulled in and `After=`/`Before=` honoured), appear in `coreinitd status`, and are stopped in dependency order at shutdown. `%i`/`%I` (instance), `%p` (prefix) and `%n` work in templates. At most `MaxConnections=` (default 64) instances run per socket; further connections are closed. `Restart=` is ignored for these instances (the connection is gone after the first run). Finished instances free their slot (the registry holds 128 instances at once). Working netcat, socat and netcat-proxy examples are in `examples/accept-yes/`.
- Launch context (applied in the child before `exec`, for `ExecStart=` and every other `Exec*=` command): `User=`/`Group=`/`SupplementaryGroups=` (names or numeric ids; need root unless they name the current identity; `HOME`/`USER`/`LOGNAME`/`SHELL` are set for `User=`), `WorkingDirectory=[-]PATH` (also `~`), `RootDirectory=` (chroot, root only), `EnvironmentFile=[-]PATH` (`KEY=VALUE` lines, `#`/`;` comments, quoted values; overrides `Environment=`; no globs), `UMask=`, `Nice=`, `OOMScoreAdjust=`, `LimitNOFILE=`/`LimitCORE=`/`LimitNPROC=` (`N`, `infinity` or `SOFT:HARD`). `RuntimeDirectory=`, `StateDirectory=`, `CacheDirectory=`, `LogsDirectory=`, `ConfigurationDirectory=` create the directories (mode `*DirectoryMode=`, default 0755, owned by `User=`) under `/run`, `/var/lib`, `/var/cache`, `/var/log`, `/etc`, or under `$XDG_RUNTIME_DIR`, `$XDG_STATE_HOME` (default `~/.local/state`), `$XDG_CACHE_HOME`, `$XDG_STATE_HOME/log`, `$XDG_CONFIG_HOME` when not root, and export `$RUNTIME_DIRECTORY` etc.; `COREINITD_DIR_PREFIX` relocates the system locations under a prefix (tests, containers). `RuntimeDirectory=` is removed when the service stops unless `RuntimeDirectoryPreserve=yes` (`restart` keeps it across `Restart=`). A failing setup step (unknown user, missing required `EnvironmentFile=`, invalid directory name) fails the start with a log line. Command prefixes: `-` ignore failure, `+`/`!` skip the `User=`/`Group=` switch, `@` second word is `argv[0]`, `:` no shell and no `$` substitution.
- Logging (0.31): `StandardOutput=`/`StandardError=` `journal` and `syslog` capture lines through a per-unit pipe. "journal" is coreinitd's own log file `<state>/coreinitd/<SyslogIdentifier>.log` (`ISO8601 ident: message`), not systemd-journald; `syslog` sends RFC3164 datagrams to `/dev/log` (or `$COREINITD_SYSLOG_SOCKET`); a `+console` suffix also copies to coreinitd's stderr. `<N>` prefixes, `SyslogLevel=`, `SyslogFacility=`, `SyslogLevelPrefix=`, `LogLevelMax=`. `StandardInput=tty` (with `TTYPath=`) and `data` (`StandardInputText=`, `StandardInputData=`); `StandardInput=fd:NAME` is not implemented.
- Sandboxing (0.31, needs root, uses mount/network namespaces): `PrivateTmp=`, `PrivateDevices=`, `PrivateNetwork=`, `ProtectSystem=yes|full|strict`, `ProtectHome=yes|read-only|tmpfs`, `ReadWritePaths=`, `ReadOnlyPaths=`, `InaccessiblePaths=`, `ProtectKernelTunables=`, `ProtectControlGroups=`, `CapabilityBoundingSet=` (allow-list, `~` deny-list, empty = none), `NoNewPrivileges=`. A `+` exec prefix skips them. Unprivileged managers get an error when a unit asks for them.
- Tracking (0.31): when a cgroup v2 hierarchy is mounted (or `COREINITD_CGROUP_ROOT` is set) each service gets `coreinitd.slice/<unit>`; stop/`KillMode=control-group` also signals everything in it, and `MemoryMax=`, `MemoryHigh=`, `TasksMax=`, `CPUWeight=`, `CPUQuota=` are written to it. Without cgroup v2 process groups are used and limits are ignored. The cgroup code is tested against a fake root only.
- Watchdog and D-Bus (0.31): `WatchdogSec=` with `WATCHDOG=1`/`trigger` (a miss sends SIGABRT, then SIGKILL; `Restart=on-watchdog|on-abnormal|on-abort`). `Type=dbus` with `BusName=` is ready once the name is owned (system bus as root, user bus otherwise).
- Timers (0.30): a `.timer` has any number of triggers; the earliest wins. `OnCalendar=` takes `[DOW] [YYYY-]MM-DD HH:MM[:SS] [UTC]` with `*`, lists, `a..b` ranges, `/step`, `~N` (N-th day from the end of the month) and the shortcuts `minutely hourly daily weekly monthly quarterly semiannually yearly annually`. `OnActiveSec=` counts from the timer start, `OnBootSec=`/`OnStartupSec=` from coreinitd's start (it need not be the init system), `OnUnitActiveSec=`/`OnUnitInactiveSec=` from the service's last activation/deactivation (or the timer start if it never ran). `Persistent=yes` catches up one missed `OnCalendar=` elapse using a stamp file under the state directory (`/var/lib/coreinitd/timers`, or `$XDG_STATE_HOME`). `AccuracySec=` defaults to 100ms (systemd: 1min), `RandomizedDelaySec=`/`FixedRandomDelay=` spread elapses; `WakeSystem=` is ignored. Time spans accept `1h 30min`, `2.5s`, `100ms`.
- Sockets (0.30): a `.socket` can have several `ListenStream=`, `ListenDatagram=` (UNIX or UDP), `ListenSequentialPacket=`, `ListenFIFO=` and `ListenNetlink=` (`route 0`, `kobject-uevent 1`, ...); all are passed to the service as `LISTEN_FDS` in file order. Stream addresses may be a UNIX path, `HOST:PORT`, `[IPV6]:PORT` or a bare port (dual stack). Options: `SocketMode=`, `SocketUser=`/`SocketGroup=`, `Symlinks=`, `RemoveOnStop=` (FIFOs and symlinks; UNIX sockets are always removed), `Backlog=`, `KeepAlive=`, `NoDelay=`, `ReusePort=`, `FreeBind=`, `Transparent=`, `PassCredentials=`, `BindIPv6Only=`, `MaxConnectionsPerSource=` (Accept=yes, per peer IP or uid). `Accept=yes` only applies to stream and sequential packet sockets.
- Dependencies and failure handling (0.29): `BindsTo=` (like `Requires=`, plus the unit is stopped when the bound unit stops or fails), `Requisite=` (the start fails unless the unit is already active; it is not pulled in), `Conflicts=` (starting stops conflicting units, whichever side declares it; two conflicting units in one transaction fail it), `OnFailure=` (started when the unit ends up failed), `StopWhenUnneeded=` (stopped when nothing running needs it any more; it is only reconsidered after a dependent stops), `RefuseManualStart=`/`RefuseManualStop=` (refuse control-socket requests; dependencies and boot are unaffected), `JobTimeoutSec=` (a start job that is still pending then fails; the unit is not killed). `Condition*=` skips a start (shown by `status` as "skipped"), `Assert*=` fails it without restarting; both support `|` (any-of trigger) and `!` (negation). Implemented checks: `PathExists`, `PathExistsGlob`, `PathIsDirectory`, `PathIsSymbolicLink`, `PathIsMountPoint`, `PathIsReadWrite`, `DirectoryNotEmpty`, `FileNotEmpty`, `FileIsExecutable`, `User`, `Group`, `Host`, `Environment`, `KernelCommandLine`, `Architecture`, `CPUs`, `Memory`, `ACPower`; unknown checks are logged and treated as true. `StartLimitIntervalSec=` (default 10s, `0` disables) with `StartLimitBurst=` is a sliding window; `StartLimitAction=exit`/`exit-force` stops coreinitd (reboot/poweroff are ignored since it is not PID 1). `RestartPreventExitStatus=`, `SuccessExitStatus=` accept codes, ranges (`2-5`) and signal names; `SendSIGKILL=no` never escalates to SIGKILL.
- `ExecCondition=`: runs before `ExecStartPre=`; exit status 0 continues, 1-254 skips the start (the job succeeds, the unit stays inactive, logged as "Skipping"), 255 or a signal fails it. (Not honoured by the blocking runner used without an event loop.)
- `StandardInput=` / `StandardOutput=` / `StandardError=`: `StandardInput=null` (default; children no longer inherit coreinitd's stdin), `socket` (the `Accept=yes` connection becomes stdin, and unless set otherwise stdout and stderr too, so inetd-style programs such as `cat`, `nc host port`, `socat - ...` or `sshd -i` work unmodified) and `file:PATH`. Output: `inherit` (default, coreinitd's own streams), `null`, `socket`, `file:`/`truncate:PATH` or `append:PATH` (specifiers like `%n` are expanded; paths must be absolute); an unset `StandardError` follows `StandardOutput`. `StandardInput=socket` on a unit without a connection is refused at start. `journal`, `syslog`, `kmsg`, `tty*`, `data` and `fd:` are not implemented yet (output falls back to inherit, input to null, with a warning). Applies to `ExecStart=` and all other `Exec*=` commands of a service.
- Template units: `coreinitd start foo@bar` (or `Requires=foo@bar.service`, a `.wants/` entry, ...) creates the instance `foo@bar.service` from `foo@.service` on demand, with `%i`=`bar`. Idle instances are forgotten again (failed ones stay visible until the slot is needed); starting the template itself is refused.
- Targets and `[Install]`: `.target` units (no process; active once the units they `Requires=`/`Wants=` were handled) plus built-ins created on demand (`default`, `basic`, `sysinit`, `multi-user`, `sockets`, `timers`, `graphical-session`). `<unit>.wants/` and `<unit>.requires/` directories in the unit directory are implicit `Wants=`/`Requires=`. `coreinitd enable|disable|is-enabled UNIT...` (offline, uses `--unit-dir`) creates/removes those links from `[Install] WantedBy=`/`RequiredBy=`. `coreinitd --target NAME` boots only that target's closure; without it a `default.target` *file* in the unit directory is booted, otherwise every service is started as before. `coreinitd start|stop|restart|status X.target` work at runtime (stopping a target stops the units that `Requires=` it, not the ones it merely wants).
- Dependency ordering (`src/coreinitd/dependency.c`): `After=`/`Before=` order service startup (and, reversed, daemon shutdown: units stop level by level, each level only after the previous one exited). `Requires=`/`Wants=` pull other services in when a unit starts (at boot and on `coreinitd start`), so a socket-activated or otherwise deferred dependency gets started too; a `Requires=` on a missing unit, or on one that failed to start, stops the dependent from starting, while a missing `Wants=` is only a warning. `coreinitd stop X` also stops every service that `Requires=` or is `PartOf=` X, and `restart X` restarts those that are running. Names may be space separated, bare names mean `.service`, and a `*.target` that no unit defines is ignored. Cycles are reported and broken in file order. The graph is heap based, so it has no unit-count limit of its own (the unit/service/socket tables are still capped by `max_units`/`max_services`/`max_sockets`).
- Unit files accept systemd-style line continuation (a trailing `\` joins the next line). `ExecStart=` may be up to 1023 bytes and other values up to 511; anything longer, including lines over 4095 bytes, is reported on stderr (always, not only with `--verbose`) instead of being silently cut.
- `--verbose` warns about every unit-file verb that is unknown, parsed but not acted on, or not implemented yet, with `file:line`. `--list-verbs` prints the full table, which doubles as the TODO list for unit-file compatibility (`src/coreinitd/unit_verbs.c`).

### Manager environment

`systemctl [--user|--system] set-environment|unset-environment|import-environment` found in an `ExecStartPost=` line is handled inside the daemon instead of being executed. The variables are set in `coreinitd`'s own environment, so every process it starts afterwards (later services, socket-activated services, `ExecStartPost=` helpers) inherits them. This is what lets units such as `systemd-user/gpg-agent-ssh.socket`, which exports `SSH_AUTH_SOCK`, work when `coreinitd` runs as a per-user manager.

From a shell the same thing is `coreinitd set-environment VAR=VALUE` (and `unset-environment`, `show-environment`), which goes through the control socket.

A process cannot change the environment of its parent, so the variables do not reach whatever started `coreinitd` (a login shell, a display manager).

### Unfinished / planned work

- The manager environment is not pushed outward: `systemctl` itself cannot reach `coreinitd` (use `coreinitd set-environment`), and nothing writes an environment file or updates the D-Bus activation environment.
- `start`/`stop`/`restart` work on services only; sockets and timers are set up when the daemon starts. `reload` runs `ExecReload=`; there is no reload of unit files yet. `stop` signals a process group, not a cgroup, so a service that double-forks out of its group escapes it.
- `Type=simple`, `exec`, `oneshot` (with `RemainAfterExit=`), `idle` and `forking` are honoured (`forking`: the main PID comes from `PIDFile=`, retried until `TimeoutStartSec=`, or, without it, from a process still in the service's process group; coreinitd is a child subreaper so double-forked daemons are reaped, and daemons that are not its children are polled); `Type=notify` is ready on `READY=1` over `$NOTIFY_SOCKET` (an abstract datagram socket; the sender is identified by `SO_PASSCRED`; `NotifyAccess=main` default, `all` accepts the service's process group (and, while exactly one such service is still starting, a message from a helper that has already exited), `none` ignores; `STATUS=` shows in `status`, `MAINPID=` is honoured); `Type=dbus` is treated as `simple` with a warning. Exec* commands and start/stop are asynchronous (they never block the manager); `coreinitd start|stop|restart|reload` answer when the job finishes. The `@`, `+`, `!` and `:` prefixes are accepted but ignored (no argv[0] override, no privilege handling, no `$VAR` substitution syntax); `$VAR`/`${VAR}` is expanded by the shell, not by coreinitd. Socket units' `ExecStartPre=` (before the socket is created; failure means no listener) and `ExecStopPost=` run synchronously at startup/shutdown only; `ExecStartPost=` of sockets is parsed but not run.
- Dependency handling covers `After=`, `Before=`, `Requires=`, `Wants=` and `PartOf=` only. `After=` waits until the earlier unit is *ready* as its `Type=` defines it (`simple` is ready right after the fork, so "After=db" still does not wait for the database to accept connections unless it is `Type=exec/oneshot`, or `notify`/`forking` once those exist). A runtime `stop` waits for dependents to exit before signalling the unit they depend on. `BindsTo=`, `Requisite=`, `Conflicts=`, `OnFailure=` are not implemented.
- Service supervision still needs more OpenRC/systemd parity: richer `start-stop-daemon`-style matching, pidfiles, user/group changes, readiness protocols, and interval-based start-limit windows.
- Sandboxing/cgroups/seccomp helpers are present only as early scaffolding.
- D-Bus/systemd-compatible unit management and a logging backend are not implemented.
- The remaining items in the "Argument roadmap" of `--help` (`--user`/`--system`, `cat`, `verify`, `timer ...`, `socket ...`) are planned, not implemented (see `docs/cli-arguments-plan.md`). With no `--user` flag, per-user mode simply means running the daemon as your own user.

## Build and Test

Dependencies: `gcc`, `meson`, `ninja`, `pkg-config`, and `libsystemd-dev` or `libelogind` (`meson.build` prefers elogind and falls back to systemd).

```sh
meson setup build
meson compile -C build
meson test -C build
```

All 38 tests pass with this layout. They cover the C parser, config, the unit-verb table, specifier/environment, the Exec runner and control-request logic, plus shell tests for UNIX and IPv4 socket activation, timer recurrence, service supervision, the CLI drop-in directory, `Environment=`, `set-environment` reaching a socket-activated service, and `start`/`stop`/`restart`/`status` against a live daemon (including process-group cleanup and SIGKILL escalation), dependency ordering, the Exec* runner, and the job engine (`Type=` readiness, deferred replies, async stop order, graceful shutdown), `Type=forking`, `Type=notify`, and socket `ExecStartPre=`/`ExecStopPost=`. The socket tests start the built daemon, connect to the example UNIX socket at `/tmp/coreinitd-example.sock` and a temporary IPv4 unit on `127.0.0.1:9999`, and then terminate it.

**The build directory must be called `build` at the repository root.** `test-unit-parsing` and `test-config-parsing` write fixtures to `build/...` relative to the source root, so in any other build directory those two fail with `fopen ... No such file or directory` (the rest still pass).

## Running

Run the daemon from the repository root:

```sh
./build/coreinitd                       # uses ./etc/coreinitd.conf
./build/coreinitd -v -u systemd-user    # warn about unit-file verbs that are not handled yet
./build/coreinitd -u systemd-user --list-units
./build/coreinitd -u systemd-user --show-unit dunst.service
./build/coreinitd --list-verbs          # which unit-file verbs are implemented / parsed-only / missing
```

While it runs, control it from another terminal:

```sh
./build/coreinitd status                    # table of all units and their state
./build/coreinitd status dunst              # one unit ("dunst" means "dunst.service")
./build/coreinitd start|stop|restart dunst
./build/coreinitd set-environment SSH_AUTH_SOCK=/run/user/1000/gnupg/S.gpg-agent.ssh
```

Commands exit with systemctl-style codes: `status` returns 0 if the unit is active, 3 if it is not, and 4 if the unit does not exist; any command returns 3 when no daemon is running.

The control socket is `$COREINITD_SOCKET` if set, else `$XDG_RUNTIME_DIR/coreinitd/control.sock`, else `/run/coreinitd/control.sock` for root (or `/tmp/coreinitd-UID/control.sock`). It is created with mode `0600`, only the same user (or root) can connect, and a second daemon never takes over a live daemon's socket. Use `--control-socket PATH` for a separate instance and `--no-control` to disable it.

Main options (`--help` has the full list):

| Option | Effect |
| --- | --- |
| `-c, --config PATH` | Read config from PATH (default `./etc/coreinitd.conf` or `COREINITD_CONFIG`) |
| `-u, --unit-dir DIR` | Override the configured unit directory |
| `--drop-in DIR` | Load extra unit snippets from DIR after the main unit directory |
| `-v, --verbose` | Warn (with `file:line`) about unit-file verbs that are unknown, parsed-only or unimplemented |
| `--list-verbs` | Print the unit-file verb table and exit |
| `--check`, `--list-units`, `--show-unit UNIT` | Parse and report, then exit |
| `--no-services`, `--no-sockets`, `--no-timers`, `--no-control` | Do not start services, listen on sockets, schedule timers, or open the control socket |
| `--control-socket PATH` | Control socket to listen on / connect to |
| `--run-for-sec SEC`, `--timer-fires N` | Leave the event loop after SEC seconds / N timer callbacks (test and smoke mode) |

## Configuration

`coreinitd` reads `./etc/coreinitd.conf` unless `COREINITD_CONFIG` points somewhere else. The config format is intentionally flat and accepts both INI-style uppercase keys and TOML-style lowercase keys:

```ini
# ./etc/coreinitd.conf
UNIT_DIR="./etc/units"
MAX_UNITS=64
MAX_SERVICES=64
MAX_SOCKETS=64
```

Equivalent lowercase/TOML-style keys are also accepted:

```toml
unit_dir = "./etc/units"
max_units = 64
max_services = 64
max_sockets = 64
```

Service, socket and unit tables are still static arrays, so these limits are clamped to the compile-time capacities (currently 64 each, in `src/coreinitd/config.h`).

## Project Structure

- `src/coreinitd/`: Core daemon source: `main.c`, `event_loop.c`, `unit_loader.c`, `config.c`, `service_manager.c`, `socket_activation.c`, `timerd.c`, `spawn_env.c` (`Environment=` and specifier expansion), `exec_hooks.c` (Exec* command runner and the manager environment), `dependency.c` (dependency graph, start plan and ordering), `unit_verbs.c` (table of known unit-file verbs and their status, behind `--verbose`), `control.c` (control socket and the `start|stop|status|...` client).
- `src/helpers/`: Small C helper programs: `parse_sec-to-int.c` (linked into the daemon), and the standalone `get_unit_info`, `listen_fds`, `notify_ready`, `sandbox_launch` and `example-daemon`.
- `scripts/`: Shell scripts for bootstrapping and service management experiments.
- `etc/coreinitd.conf`: Runtime daemon configuration.
- `etc/units/`: Example unit files (`.service`, `.socket`, `.timer`).
- `systemd-user/`: Sample real-world systemd user units (gpg-agent, dunst, syncthing, ...) for testing compatibility.
- `docs/`: `design.md` (architecture), `plan.md` (roadmap: Exec* runner, readiness, FD passing, targets), feature design notes and captured output logs.
- `tests/`: C parser/logic tests and shell smoke tests.

## Notes for Contributors

- `docs/design.md` is older than the code: it still describes `main` as PID 1 and `timerd` as a stub. Treat this README and the source as authoritative. `docs/plan.md` also lags on restart supervision.
- `meson.build` hard-codes install directories (`/sbin` for the daemon, `/usr/bin` for `example-daemon`). Do not run `meson install` on a real system without changing them first.
- The version lives only in `meson.build` and is passed to the code as `PROJECT_VERSION`, so bump it there. `.gitignore` does not list `build/`.
- The project compiles with `warning_level=2` and `c_std=gnu11`. Keep modules single-purpose, as `docs/design.md` describes.

## License

TBD, most likely GPL.

## Contact

Project maintainer: genBTC
