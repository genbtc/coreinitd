#!/bin/bash
# 0.31 cgroup v2: limits are written, the service joins its cgroup, and stop kills processes that
# escaped the process group. Runs against a fake cgroup root (COREINITD_CGROUP_ROOT) because a real
# cgroup2 mount is not available everywhere; the files the kernel provides are pre-created.
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-cgroup.XXXXXX")
UNITS="$TMP/units"; SOCK="$TMP/control.sock"; LOG="$TMP/daemon.log"; ROOT="$TMP/cg"
PID=
mkdir -p "$UNITS"
cleanup() {
    [ -s "$TMP/escaped.pid" ] && kill -KILL "$(cat "$TMP/escaped.pid")" 2>/dev/null
    if [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null; then kill -TERM "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true; fi
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM
[ -x "$BIN" ] || { echo "binary missing" >&2; exit 77; }
fail() { echo "FAIL: $*" >&2; grep -v "Request: status" "$LOG" | tail -30 >&2 2>/dev/null || true; exit 1; }
ctl() { COREINITD_SOCKET="$SOCK" "$BIN" "$@"; }

fake_cgroup() {   # name
    local d="$ROOT/coreinitd.slice/$1"
    mkdir -p "$d"
    for f in cgroup.procs memory.max memory.high pids.max cpu.weight cpu.max; do : > "$d/$f"; done
}
mkdir -p "$ROOT"
: > "$ROOT/cgroup.subtree_control"; : > "$ROOT/coreinitd.slice.subtree_control"
fake_cgroup lim.service
fake_cgroup esc.service
mkdir -p "$ROOT/coreinitd.slice"; : > "$ROOT/coreinitd.slice/cgroup.subtree_control"

printf '[Service]\nExecStart=/bin/sleep 300\nMemoryMax=512M\nMemoryHigh=1G\nTasksMax=20\nCPUWeight=50\nCPUQuota=50%%\n' > "$UNITS/lim.service"
printf '[Service]\nExecStart=/bin/sh -c "setsid sleep 300 </dev/null >/dev/null 2>&1 & echo \\$! > %s/escaped.pid; exec sleep 300"\nTimeoutStopSec=3\n' "$TMP" > "$UNITS/esc.service"

COREINITD_CGROUP_ROOT="$ROOT" "$BIN" --unit-dir "$UNITS" --control-socket "$SOCK" --no-timers --no-sockets --no-services > "$LOG" 2>&1 &
PID=$!
for _ in $(seq 1 50); do [ -S "$SOCK" ] && break; sleep 0.1; done
[ -S "$SOCK" ] || fail "control socket never appeared"

ctl start lim.service >/dev/null 2>&1 || fail "lim.service did not start"
D="$ROOT/coreinitd.slice/lim.service"
[ "$(cat "$D/memory.max")" = "536870912" ] || fail "memory.max: $(cat "$D/memory.max")"
[ "$(cat "$D/memory.high")" = "1073741824" ] || fail "memory.high: $(cat "$D/memory.high")"
[ "$(cat "$D/pids.max")" = "20" ] || fail "pids.max: $(cat "$D/pids.max")"
[ "$(cat "$D/cpu.weight")" = "50" ] || fail "cpu.weight: $(cat "$D/cpu.weight")"
[ "$(cat "$D/cpu.max")" = "50000 100000" ] || fail "cpu.max: $(cat "$D/cpu.max")"
SVCPID=$(tr -dc '0-9' < "$D/cgroup.procs")
[ -n "$SVCPID" ] && kill -0 "$SVCPID" 2>/dev/null || fail "service did not join its cgroup (procs='$(cat "$D/cgroup.procs")')"
ctl stop lim.service >/dev/null 2>&1 || fail "stop lim.service"

# stop kills a process that left the process group but is still in the cgroup
ctl start esc.service >/dev/null 2>&1 || fail "esc.service did not start"
for _ in $(seq 1 30); do [ -s "$TMP/escaped.pid" ] && break; sleep 0.1; done
EPID=$(cat "$TMP/escaped.pid"); kill -0 "$EPID" 2>/dev/null || fail "escaped process not running"
printf '\n%s\n' "$EPID" >> "$ROOT/coreinitd.slice/esc.service/cgroup.procs"   # what the kernel would record
ctl stop esc.service >/dev/null 2>&1 || fail "stop esc.service"
for _ in $(seq 1 30); do kill -0 "$EPID" 2>/dev/null || break; sleep 0.1; done
kill -0 "$EPID" 2>/dev/null && fail "process outside the process group survived stop"
echo "cgroup: ok"
