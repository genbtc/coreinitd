# coreinitd

`coreinitd` is a small systemd-like service manager written in C, with a few shell utilities and helper binaries. It does not need to be PID 1 or init: it loads `.service`, `.socket` and `.timer` unit files, supervises services, and does socket and timer activation, so it can also run as an ordinary per-user manager.

It uses `sd-event` from `libsystemd`/`libelogind` for the daemon event loop, but it does not depend on the systemd service manager and does not shell out to `systemctl`. The few `systemctl` calls found in real unit files (`set-environment` and friends) are handled inside the daemon, see [Manager environment](#manager-environment).

Version 0.14. Maintainer: genBTC.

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
- `ExecStartPost=` runs for services (after the process is forked) and for sockets (once they are listening). A leading `-` ignores failure, and each command is limited to 10 seconds.

### Manager environment

`systemctl [--user|--system] set-environment|unset-environment|import-environment` found in an `ExecStartPost=` line is handled inside the daemon instead of being executed. The variables are set in `coreinitd`'s own environment, so every process it starts afterwards (later services, socket-activated services, `ExecStartPost=` helpers) inherits them. This is what lets units such as `systemd-user/gpg-agent-ssh.socket`, which exports `SSH_AUTH_SOCK`, work when `coreinitd` runs as a per-user manager.

A process cannot change the environment of its parent, so the variables do not reach whatever started `coreinitd` (a login shell, a display manager).

### Unfinished / planned work

- No way yet to push the manager environment outward: external `systemctl --user set-environment` calls have no control socket to talk to, and nothing writes an environment file or updates the D-Bus activation environment.
- `ExecStartPre=`, `ExecStop=`, `ExecReload=` are parsed but not run; `Type=notify|dbus` readiness is not implemented; command prefixes (`-`, `@`, `+`) are only honored for `ExecStartPost=`, not `ExecStart=`; a failing `ExecStartPost=` is logged but does not fail the unit.
- Socket activation still accepts and closes client sockets; full `LISTEN_FDS`/`LISTEN_PID` descriptor passing into activated services is not implemented yet.
- `Accept=yes` per-connection services are parsed but not implemented.
- Dependency ordering (`After=`, `Requires=`, `PartOf=`) is parsed but not enforced, so units start in file order.
- Service supervision still needs more OpenRC/systemd parity: richer `start-stop-daemon`-style matching, pidfiles, user/group changes, readiness protocols, and interval-based start-limit windows.
- Sandboxing/cgroups/seccomp helpers are present only as early scaffolding.
- D-Bus/systemd-compatible unit management and a logging backend are not implemented.
- The command-line `--user`/`--system`, `start|stop|status` verbs and other items in the "Argument roadmap" of `--help` are planned, not implemented (see `docs/cli-arguments-plan.md`).

## Build and Test

Dependencies: `gcc`, `meson`, `ninja`, `pkg-config`, and `libsystemd-dev` or `libelogind` (`meson.build` prefers elogind and falls back to systemd).

```sh
meson setup build
meson compile -C build
meson test -C build
```

All 13 tests pass with this layout. They cover the C parser, config, specifier/environment and `ExecStartPost=` logic, plus shell smoke tests for UNIX and IPv4 socket activation, timer recurrence, service supervision, the CLI drop-in directory, `Environment=`, and `set-environment` reaching a socket-activated service. The socket tests start the built daemon, connect to the example UNIX socket at `/tmp/coreinitd-example.sock` and a temporary IPv4 unit on `127.0.0.1:9999`, and then terminate it.

**The build directory must be called `build` at the repository root.** `test-unit-parsing` and `test-config-parsing` write fixtures to `build/...` relative to the source root, so in any other build directory those two fail with `fopen ... No such file or directory` (the rest still pass).

## Running

Run the daemon from the repository root:

```sh
./build/coreinitd                       # uses ./etc/coreinitd.conf
./build/coreinitd -u systemd-user --list-units
./build/coreinitd -u systemd-user --show-unit dunst.service
```

Main options (`--help` has the full list):

| Option | Effect |
| --- | --- |
| `-c, --config PATH` | Read config from PATH (default `./etc/coreinitd.conf` or `COREINITD_CONFIG`) |
| `-u, --unit-dir DIR` | Override the configured unit directory |
| `--drop-in DIR` | Load extra unit snippets from DIR after the main unit directory |
| `--check`, `--list-units`, `--show-unit UNIT` | Parse and report, then exit |
| `--no-services`, `--no-sockets`, `--no-timers` | Do not start services, listen on sockets, or schedule timers |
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

- `src/coreinitd/`: Core daemon source: `main.c`, `event_loop.c`, `unit_loader.c`, `config.c`, `service_manager.c`, `socket_activation.c`, `timerd.c`, `spawn_env.c` (`Environment=` and specifier expansion), `exec_hooks.c` (`ExecStartPost=` and the manager environment).
- `src/helpers/`: Small C helper programs: `parse_sec-to-int.c` (linked into the daemon), and the standalone `get_unit_info`, `listen_fds`, `notify_ready`, `sandbox_launch` and `example-daemon`.
- `scripts/`: Shell scripts for bootstrapping and service management experiments.
- `etc/coreinitd.conf`: Runtime daemon configuration.
- `etc/units/`: Example unit files (`.service`, `.socket`, `.timer`).
- `systemd-user/`: Sample real-world systemd user units (gpg-agent, dunst, syncthing, ...) for testing compatibility.
- `docs/`: Design notes, plans and captured output logs.
- `tests/`: C parser/logic tests and shell smoke tests.

## Notes for Contributors

- `docs/design.md` is older than the code: it still describes `main` as PID 1 and `timerd` as a stub. Treat this README and the source as authoritative. `docs/plan.md` also lags on restart supervision.
- `meson.build` hard-codes install directories (`/sbin` for the daemon, `/usr/bin` for `example-daemon`). Do not run `meson install` on a real system without changing them first.
- `.gitignore` does not list `build/`.
- The project compiles with `warning_level=2` and `c_std=gnu11`. Keep modules single-purpose, as `docs/design.md` describes.

## License

TBD, most likely GPL.

## Contact

Project maintainer: genBTC
