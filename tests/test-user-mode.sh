#!/bin/bash
# 0.32 --user: unit search path ($XDG_CONFIG_HOME/coreinitd/user, .../systemd/user; first match wins),
# enable/is-enabled writing next to the unit, daemon-reload picking up a unit that appears later,
# and the sample systemd-user units loading cleanly.
set -u
BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-user.XXXXXX")
export XDG_CONFIG_HOME="$TMP/config" HOME="$TMP/home"
export XDG_RUNTIME_DIR="$TMP/run"
CD="$XDG_CONFIG_HOME/coreinitd/user"; SD="$XDG_CONFIG_HOME/systemd/user"
SOCK="$TMP/control.sock"; LOG="$TMP/daemon.log"; PID=
mkdir -p "$CD" "$SD" "$HOME" "$XDG_RUNTIME_DIR"
cleanup() { [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null && { kill -TERM "$PID"; wait "$PID" 2>/dev/null; }; rm -rf "$TMP"; }
trap cleanup EXIT INT TERM
[ -x "$BIN" ] || { echo "binary missing" >&2; exit 77; }
fail() { echo "FAIL: $*" >&2; tail -20 "$LOG" >&2 2>/dev/null; exit 1; }
ctl() { COREINITD_SOCKET="$SOCK" "$BIN" --user "$@"; }
wait_for() { for _ in $(seq 1 50); do eval "$1" && return 0; sleep 0.1; done; return 1; }

printf '[Unit]\nDescription=from coreinitd dir\n[Service]\nExecStart=/bin/sleep 300\n[Install]\nWantedBy=default.target\n' > "$CD/dup.service"
printf '[Unit]\nDescription=from systemd dir\n[Service]\nExecStart=/bin/sleep 301\n' > "$SD/dup.service"
printf '[Service]\nExecStart=/bin/sleep 302\n[Install]\nWantedBy=default.target\n' > "$SD/only.service"

# the shadowed copy is ignored
out=$("$BIN" --user --list-units 2>/dev/null)
echo "$out" | grep -c "dup.service" | grep -q '^1$' || fail "dup.service listed more than once: $out"
echo "$out" | grep "dup.service" | grep -q "from coreinitd dir" || fail "wrong copy of dup.service won"
echo "$out" | grep -q "only.service" || fail "unit from the systemd user dir not found"

# enable writes next to the unit file
"$BIN" --user enable dup.service >/dev/null 2>&1 || fail "enable dup"
[ -L "$CD/default.target.wants/dup.service" ] || fail "enable did not link in the coreinitd dir"
"$BIN" --user enable only.service >/dev/null 2>&1 || fail "enable only"
[ -L "$SD/default.target.wants/only.service" ] || fail "enable did not link in the systemd dir"
"$BIN" --user is-enabled only.service >/dev/null 2>&1 || fail "is-enabled"

# a daemon over the search path; a unit dropped in later appears after daemon-reload
"$BIN" --user --no-services --control-socket "$SOCK" > "$LOG" 2>&1 &
PID=$!
wait_for '[ -S "$SOCK" ]' || fail "control socket missing"
ctl status only.service 2>&1 | grep -q "only.service" || fail "daemon does not know only.service"
printf '[Service]\nExecStart=/bin/sleep 303\n' > "$CD/late.service"
ctl status late.service 2>&1 | grep -q "not found" || fail "late.service known before reload"
ctl daemon-reload 2>&1 | grep -q "1 added" || fail "reload did not add late.service"
ctl status late.service 2>&1 | grep -q "late.service" || fail "late.service unknown after reload"
kill -TERM "$PID"; wait "$PID" 2>/dev/null; PID=

# the sample user units from the repo parse
"$BIN" --user -u systemd-user --check 2>&1 | grep -q "Check OK" || fail "systemd-user samples do not load"
echo "user-mode: ok"
