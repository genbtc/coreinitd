project('coreinitd', 'c',
  version : '0.32',
  default_options : ['warning_level=2', 'c_std=gnu11'])

# Single source of truth for the version printed by `coreinitd --version`.
add_project_arguments('-DPROJECT_VERSION="@0@"'.format(meson.project_version()), language: 'c')

# Prefer elogind first if present, else fallback to systemd
libelogind = dependency('libelogind', required: false)
libsystemd = dependency('libsystemd', required: false)
# Dependency Requirement libelogind/libsystemd
if libelogind.found()
  libsd = libelogind
  message('Using libelogind. Found')
elif libsystemd.found()
  libsd = libsystemd
  message('Using libsystemd. Found')
else
  error('dependency error: Neither libelogind nor libsystemd could be found. Required!')
endif

coreinitd_src = files(
  'src/coreinitd/main.c',
  'src/coreinitd/event_loop.c',
  'src/coreinitd/unit_loader.c',
  'src/coreinitd/unit_verbs.c',
  'src/coreinitd/config.c',
  'src/coreinitd/socket_activation.c',
  'src/coreinitd/service_manager.c',
  'src/coreinitd/dependency.c',
  'src/coreinitd/spawn_env.c',
  'src/coreinitd/condition.c',
  'src/coreinitd/sandbox.c',
  'src/coreinitd/cgroup.c',
  'src/coreinitd/calendar.c',
  'src/coreinitd/logging.c',
  'src/coreinitd/exec_hooks.c',
  'src/coreinitd/exec_seq.c',
  'src/coreinitd/job.c',
  'src/coreinitd/notify.c',
  'src/coreinitd/enable.c',
  'src/coreinitd/unit_paths.c',
  'src/coreinitd/control.c',
  'src/coreinitd/timerd.c',
  'src/helpers/parse_sec-to-int.c'
)

# Helper binaries (each has its own main())
executable('get_unit_info', 'src/helpers/get_unit_info.c')
executable('listen_fds',    'src/helpers/listen_fds.c', dependencies: libsd)
bus_name_helper = executable('bus_name', 'src/helpers/bus_name.c', dependencies: libsd)
notify_ready = executable('notify_ready',  'src/helpers/notify_ready.c', dependencies: libsd)
executable('sandbox_launch','src/helpers/sandbox_launch.c')
executable('example-daemon','src/helpers/example-daemon.c', 
  install: true,
  install_dir: get_option('libexecdir') / 'coreinitd')

#Main coreinitd
coreinitd = executable('coreinitd', coreinitd_src,
  dependencies: libsd,
  install: true,
  install_dir: get_option('bindir'),
  override_options: ['b_lto=true'])


# Sample configuration and units (documentation, not enabled by default)
install_data('etc/coreinitd.conf', install_dir: get_option('datadir') / 'doc' / 'coreinitd' / 'examples')
install_subdir('etc/units', install_dir: get_option('datadir') / 'doc' / 'coreinitd' / 'examples')
install_subdir('systemd-user', install_dir: get_option('datadir') / 'doc' / 'coreinitd' / 'examples')

# Unit and smoke tests available through `meson test`.
parse_sec_test = executable('test-parse-sec',
  'tests/test-parse-sec.c',
  'src/helpers/parse_sec-to-int.c')

test('parse-sec', parse_sec_test)

calendar_test = executable('test-calendar',
  'tests/test-calendar.c',
  'src/coreinitd/calendar.c',
  include_directories: include_directories('src/coreinitd'))

test('calendar', calendar_test)

unit_parsing_test = executable('test-unit-parsing',
  'tests/test-unit-parsing.c',
  'src/coreinitd/unit_loader.c',
  'src/coreinitd/unit_verbs.c',
  include_directories: include_directories('src/coreinitd'))

test('unit-parsing', unit_parsing_test,
  workdir: meson.project_source_root())

config_parsing_test = executable('test-config-parsing',
  'tests/test-config-parsing.c',
  'src/coreinitd/config.c',
  include_directories: include_directories('src/coreinitd'))

test('config-parsing', config_parsing_test,
  workdir: meson.project_source_root())

service_manager_safety_test = executable('test-service-manager-safety',
  'tests/test-service-manager-safety.c',
  'src/coreinitd/service_manager.c',
  'src/coreinitd/dependency.c',
  'src/coreinitd/spawn_env.c',
  'src/coreinitd/condition.c',
  'src/coreinitd/sandbox.c',
  'src/coreinitd/cgroup.c',
  'src/coreinitd/calendar.c',
  'src/coreinitd/logging.c',
  'src/coreinitd/exec_hooks.c',
  'src/coreinitd/exec_seq.c',
  'src/coreinitd/job.c',
  'src/coreinitd/config.c',
  'src/helpers/parse_sec-to-int.c',
  dependencies: libsd,
  include_directories: include_directories('src/coreinitd'))

test('service-manager-safety', service_manager_safety_test)

spawn_env_test = executable('test-spawn-env',
  'tests/test-spawn-env.c',
  'src/coreinitd/spawn_env.c',
  'src/coreinitd/condition.c',
  'src/coreinitd/sandbox.c',
  'src/coreinitd/cgroup.c',
  'src/coreinitd/calendar.c',
  'src/coreinitd/logging.c',
  include_directories: include_directories('src/coreinitd'),
  dependencies: libsd)

test('spawn-env', spawn_env_test)

test('unix-socket-activation',
  find_program('tests/test-unix-socket-activation.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 20,
  depends: coreinitd)

test('ipv4-socket-activation',
  find_program('tests/test-ipv4-socket-activation.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 20,
  depends: coreinitd)

test('timer-recurrence',
  find_program('tests/test-timer-recurrence.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 10,
  depends: coreinitd)

test('service-supervision',
  find_program('tests/test-service-supervision.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 10,
  depends: coreinitd)

test('cli-drop-in',
  find_program('tests/test-cli-drop-in.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 10,
  depends: coreinitd)

test('service-environment',
  find_program('tests/test-service-environment.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 10,
  depends: coreinitd)

exec_hooks_test = executable('test-exec-hooks',
  'tests/test-exec-hooks.c',
  'src/coreinitd/exec_hooks.c',
  'src/coreinitd/spawn_env.c',
  'src/coreinitd/condition.c',
  'src/coreinitd/sandbox.c',
  'src/coreinitd/cgroup.c',
  'src/coreinitd/calendar.c',
  'src/coreinitd/logging.c',
  dependencies: libsd,
  include_directories: include_directories('src/coreinitd'))

test('exec-hooks', exec_hooks_test)

test('set-environment',
  find_program('tests/test-set-environment.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 15,
  depends: coreinitd)

unit_verbs_test = executable('test-unit-verbs',
  'tests/test-unit-verbs.c',
  'src/coreinitd/unit_verbs.c',
  include_directories: include_directories('src/coreinitd'))

test('unit-verbs', unit_verbs_test)

control_test = executable('test-control',
  'tests/test-control.c',
  'src/coreinitd/control.c',
  'src/coreinitd/service_manager.c',
  'src/coreinitd/dependency.c',
  'src/coreinitd/spawn_env.c',
  'src/coreinitd/condition.c',
  'src/coreinitd/sandbox.c',
  'src/coreinitd/cgroup.c',
  'src/coreinitd/calendar.c',
  'src/coreinitd/logging.c',
  'src/coreinitd/exec_hooks.c',
  'src/coreinitd/exec_seq.c',
  'src/coreinitd/job.c',
  'src/coreinitd/config.c',
  'src/helpers/parse_sec-to-int.c',
  dependencies: libsd,
  include_directories: include_directories('src/coreinitd'))

test('control', control_test)

test('control-commands',
  find_program('tests/test-control-commands.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 90,
  depends: coreinitd)

test('job-engine',
  find_program('tests/test-job-engine.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 90,
  depends: coreinitd)

test('forking',
  find_program('tests/test-forking.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 90,
  depends: coreinitd)

test('accept-yes',
  find_program('tests/test-accept-yes.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 90,
  depends: coreinitd)

test('listen-fds',
  find_program('tests/test-listen-fds.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 90,
  depends: coreinitd)

test('targets',
  find_program('tests/test-targets.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 90,
  depends: coreinitd)

test('socket-exec',
  find_program('tests/test-socket-exec.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 90,
  depends: coreinitd)

test('notify',
  find_program('tests/test-notify.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path(), 'COREINITD_NOTIFY_HELPER': notify_ready.full_path()},
  workdir: meson.project_source_root(),
  timeout: 90,
  depends: [coreinitd, notify_ready])

dependency_test = executable('test-dependency',
  'tests/test-dependency.c',
  'src/coreinitd/dependency.c',
  include_directories: include_directories('src/coreinitd'))

test('dependency', dependency_test)

test('dependency-ordering',
  find_program('tests/test-dependency-ordering.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 60,
  depends: coreinitd)

unit_limits_test = executable('test-unit-limits',
  'tests/test-unit-limits.c',
  'src/coreinitd/unit_loader.c',
  'src/coreinitd/unit_verbs.c',
  include_directories: include_directories('src/coreinitd'))

test('unit-limits', unit_limits_test)

test('exec-runner',
  find_program('tests/test-exec-runner.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 90,
  depends: coreinitd)

test('stdio',
  find_program('tests/test-stdio.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 60,
  depends: coreinitd)

test('launch-env',
  find_program('tests/test-launch-env.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 60,
  depends: coreinitd)

test('dependencies-failure',
  find_program('tests/test-dependencies-failure.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 90,
  depends: coreinitd)

test('timers',
  find_program('tests/test-timers.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 60,
  depends: coreinitd)

test('sockets',
  find_program('tests/test-sockets.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 90,
  depends: coreinitd)

test('sandbox',
  find_program('tests/test-sandbox.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 90,
  depends: coreinitd)

test('logging',
  find_program('tests/test-logging.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 60,
  depends: coreinitd)

test('watchdog',
  find_program('tests/test-watchdog.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 60,
  depends: coreinitd)
test('dbus',
  find_program('tests/test-dbus.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 60,
  depends: coreinitd)
test('cgroup',
  find_program('tests/test-cgroup.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 60,
  depends: coreinitd)
test('warnings',
  find_program('tests/test-warnings.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 60,
  depends: coreinitd)
test('reload',
  find_program('tests/test-reload.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 60,
  depends: coreinitd)
test('user-mode',
  find_program('tests/test-user-mode.sh'),
  env: {'COREINITD_BIN': coreinitd.full_path()},
  workdir: meson.project_source_root(),
  timeout: 60,
  depends: coreinitd)
