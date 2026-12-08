# coreinitd

`coreinitd` is a small init/service-manager experiment written in C with a few shell utilities and helper binaries. It uses `sd-event` from `libsystemd`/`libelogind` for the daemon event loop, but it does not shell out to `systemctl` or depend on the systemd service manager binary.

## Current Status

### Finished / working now

- Meson builds the main `coreinitd` daemon and helper binaries.
- `meson test` knows about the C parser tests and the UNIX/IPv4 socket activation smoke tests.
- `.service`, `.socket`, and `.timer` unit files can be loaded from a configured unit directory.
- Runtime configuration is read from `etc/coreinitd.conf` by default, with `COREINITD_CONFIG=/path/to/file` available as an override.
- The unit directory and runtime limits (`unit_dir`/`UNIT_DIR`, `max_units`, `max_services`, `max_sockets`) are configurable in a simple INI/TOML-style `key = value` format.
- Non-socket-activated services are started directly by the service manager.
- Basic service supervision is available: child exits are tracked, `Restart=always|on-failure|on-success`, `RestartSec=`, `SuccessExitStatus=`, `RestartForceExitStatus=`, and `StartLimitBurst=` are honored for simple daemon supervision.
- Socket activation is centralized in `src/coreinitd/socket_activation.c` and currently handles UNIX stream sockets plus IPv4 `host:port` stream sockets.
- Timers are registered on the daemon event loop and can trigger matching services.
- `Environment=` is applied to started services, and `%t`, `%h`, `%n`, `%p`, `%u`, `%U`, `%%` specifiers are expanded in `ExecStart=`, `Environment=` values, `ExecStartPost=` and `ListenStream=`. Missing parent directories of a UNIX socket are created with `DirectoryMode=`.
- `ExecStartPost=` runs for services and sockets (leading `-` ignores failure). `systemctl [--user] set-environment|unset-environment|import-environment` is handled inside the daemon: the variables are set in the manager's own environment, so every process it starts afterwards inherits them. This is how `coreinitd` can run as a per-user manager (not PID 1) and still support units such as `gpg-agent-ssh.socket`.

### Unfinished / planned work

- The manager environment cannot reach the process that started `coreinitd` (a login shell or display manager), and external `systemctl --user set-environment` calls have no control socket to talk to yet.
- Other `ExecStartPre=`/`ExecStop=`/`ExecReload=` handling and `Type=notify|dbus` readiness are not implemented; a failing `ExecStartPost=` is logged but does not fail the unit.
- Socket activation still accepts and closes client sockets; full `LISTEN_FDS`/`LISTEN_PID` descriptor passing into activated services is not implemented yet.
- `Accept=yes` per-connection services are parsed but not implemented.
- Dependency ordering (`After=`, `Requires=`, `PartOf=`) is parsed but not enforced.
- Service supervision still needs more OpenRC/systemd parity, including richer `start-stop-daemon`-style matching, pidfiles, user/group changes, readiness protocols, and interval-based start-limit windows.
- Sandboxing/cgroups/seccomp helpers are present only as early scaffolding.
- D-Bus/systemd-compatible unit management is not implemented.

## Project Structure

- `src/coreinitd/`: Core daemon source code.
- `src/helpers/`: Small C helper programs.
- `scripts/`: Shell scripts for bootstrapping and service management experiments.
- `etc/coreinitd.conf`: Runtime daemon configuration.
- `etc/units/`: Example unit files (`.service`, `.socket`, `.timer`).
- `docs/`: Design notes and project plans.
- `tests/`: Parser tests and socket activation smoke tests.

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

## Build and Test

```sh
meson setup build
meson compile -C build
meson test -C build
```

The socket activation smoke tests start the built daemon, connect to the example UNIX socket at `/tmp/coreinitd-example.sock` and a temporary IPv4 unit on `127.0.0.1:9999`, and then terminate the daemon.

## License

TBD, most likely GPL.

## Contact

Project maintainer: genBTC
