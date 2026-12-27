#!/bin/bash
# 0.32: ignored hardening keys always warn (no --verbose needed), and a Condition* coreinitd cannot
# evaluate fails closed instead of silently holding.
set -u
BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-warn.XXXXXX")
UNITS="$TMP/units"; SOCK="$TMP/control.sock"; LOG="$TMP/daemon.log"; PID=
mkdir -p "$UNITS"
cleanup() { [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null && { kill -TERM "$PID"; wait "$PID" 2>/dev/null; }; rm -rf "$TMP"; }
trap cleanup EXIT INT TERM
[ -x "$BIN" ] || { echo "binary missing" >&2; exit 77; }
fail() { echo "FAIL: $*" >&2; tail -20 "$LOG" >&2 2>/dev/null; exit 1; }
ctl() { COREINITD_SOCKET="$SOCK" "$BIN" "$@"; }

printf '[Service]\nExecStart=/bin/sleep 30\nSystemCallFilter=@system-service\nProtectKernelModules=yes\n' > "$UNITS/hard.service"
printf '[Unit]\nConditionSecurity=selinux\n[Service]\nExecStart=/bin/sleep 30\n' > "$UNITS/cond.service"
printf '[Service]\nExecStart=/bin/sleep 30\n' > "$UNITS/plain.service"

"$BIN" --unit-dir "$UNITS" --control-socket "$SOCK" --no-timers --no-sockets --no-services > "$LOG" 2>&1 &
PID=$!
for _ in $(seq 1 50); do [ -S "$SOCK" ] && break; sleep 0.1; done
[ -S "$SOCK" ] || fail "no control socket"

grep -q "hard.service:3: .*SystemCallFilter=.*WITHOUT this restriction" "$LOG" || fail "no always-on warning for SystemCallFilter"
grep -q "ProtectKernelModules=.*WITHOUT" "$LOG" || fail "no warning for ProtectKernelModules"
grep -q "plain.service.*WARNING" "$LOG" && fail "warning for a plain unit"

ctl start cond.service >/dev/null 2>&1
ctl status cond.service 2>&1 | grep -q "active (running)" && fail "unknown condition let the unit start"
grep -q "Security= is not implemented; treating it as false" "$LOG" || fail "no message for the unknown condition"
ctl start plain.service >/dev/null 2>&1 || fail "plain.service start"
echo "warnings: ok"
