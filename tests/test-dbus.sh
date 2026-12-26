#!/bin/bash
# 0.31 Type=dbus: a start completes only once BusName= is owned; exiting first fails the start;
# Type=dbus without BusName= falls back to simple. Uses a private dbus-daemon.
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
HELPER=${BUS_NAME_BIN:-./build/bus_name}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-dbus.XXXXXX")
UNITS="$TMP/units"; SOCK="$TMP/control.sock"; LOG="$TMP/daemon.log"
PID=; BUSPID=
mkdir -p "$UNITS"
cleanup() {
    for p in "${PID:-}" "${BUSPID:-}"; do
        if [ -n "$p" ] && kill -0 "$p" 2>/dev/null; then kill -TERM "$p" 2>/dev/null || true; wait "$p" 2>/dev/null || true; fi
    done
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM
[ -x "$BIN" ] && [ -x "$HELPER" ] && command -v dbus-daemon >/dev/null || { echo "binary, helper or dbus-daemon missing" >&2; exit 77; }
fail() { echo "FAIL: $*" >&2; grep -v "Request: status" "$LOG" | tail -30 >&2 2>/dev/null || true; exit 1; }
ctl() { COREINITD_SOCKET="$SOCK" "$BIN" "$@"; }

dbus-daemon --session --nofork --print-address=3 3>"$TMP/addr" >/dev/null 2>&1 &
BUSPID=$!
for _ in $(seq 1 50); do [ -s "$TMP/addr" ] && break; sleep 0.1; done
ADDR=$(head -1 "$TMP/addr"); [ -n "$ADDR" ] || { echo "no bus address" >&2; exit 77; }
export DBUS_SYSTEM_BUS_ADDRESS="$ADDR" DBUS_SESSION_BUS_ADDRESS="$ADDR"

printf '[Service]\nType=dbus\nBusName=org.coreinitd.Slow\nExecStart=%s org.coreinitd.Slow 1.5\n' "$HELPER" > "$UNITS/slow.service"
printf '[Service]\nType=dbus\nBusName=org.coreinitd.Never\nExecStart=/bin/sh -c "sleep 0.5; exit 0"\n' > "$UNITS/never.service"
printf '[Service]\nType=dbus\nExecStart=/bin/sleep 30\n' > "$UNITS/nobus.service"

"$BIN" --unit-dir "$UNITS" --control-socket "$SOCK" --no-timers --no-sockets --no-services > "$LOG" 2>&1 &
PID=$!
for _ in $(seq 1 50); do [ -S "$SOCK" ] && break; sleep 0.1; done
[ -S "$SOCK" ] || fail "control socket never appeared"

t0=$(date +%s.%N)
ctl start slow.service >/dev/null 2>&1 || fail "slow.service start failed"
t1=$(date +%s.%N)
awk -v a="$t0" -v b="$t1" 'BEGIN{exit !(b-a >= 1.2)}' || fail "start returned before the bus name appeared ($t0 -> $t1)"
ctl status slow.service 2>&1 | grep -q "active (running)" || fail "slow not running"

ctl start never.service >/dev/null 2>&1 && fail "never.service start should have failed"
grep -q "BusName" "$LOG" || fail "no BusName failure message"

ctl start nobus.service >/dev/null 2>&1 || fail "nobus.service (fallback to simple) failed"
grep -qi "BusName" "$LOG" || fail "no warning for missing BusName"
echo "dbus: ok"
