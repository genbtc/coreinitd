#!/bin/bash
# 0.32 daemon-reload and runtime control of .socket/.timer units.
set -u
BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-reload.XXXXXX")
UNITS="$TMP/units"; SOCK="$TMP/control.sock"; LOG="$TMP/daemon.log"; OUT="$TMP/out"; PID=
mkdir -p "$UNITS" "$OUT"
cleanup() { [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null && { kill -TERM "$PID"; wait "$PID" 2>/dev/null; }; rm -rf "$TMP"; }
trap cleanup EXIT INT TERM
[ -x "$BIN" ] || { echo "binary missing" >&2; exit 77; }
fail() { echo "FAIL: $*" >&2; grep -v "Request: status" "$LOG" | tail -30 >&2 2>/dev/null; exit 1; }
ctl() { COREINITD_SOCKET="$SOCK" "$BIN" "$@"; }
reload() { ctl daemon-reload 2>&1; }
status() { ctl status "$1" 2>&1; }
wait_for() { for _ in $(seq 1 50); do eval "$1" && return 0; sleep 0.1; done; return 1; }

svc() { printf '[Unit]\nDescription=%s\n[Service]\nEnvironment=V=%s\nExecStart=/bin/sh -c "echo $V >> %s/%s.log; exec sleep 300"\n' "$2" "$3" "$OUT" "$1" > "$UNITS/$1.service"; }
svc a one one
printf '[Service]\nExecStart=/bin/sleep 300\n' > "$UNITS/s.service"
printf '[Socket]\nListenStream=%s/s.sock\n' "$TMP" > "$UNITS/s.socket"
printf '[Service]\nExecStart=/bin/true\n' > "$UNITS/t.service"
printf '[Timer]\nOnActiveSec=1h\n' > "$UNITS/t.timer"

"$BIN" --unit-dir "$UNITS" --control-socket "$SOCK" > "$LOG" 2>&1 &
PID=$!
wait_for '[ -S "$SOCK" ]' || fail "control socket never appeared"
wait_for '[ -S "$TMP/s.sock" ]' || fail "socket did not listen at start"
wait_for 'status a.service | grep -q "active (running)"' || fail "a.service not running"
APID=$(pgrep -f "sleep 300" | head -1)

# unchanged reload
reload | grep -q "0 changed, 0 added, 0 removed" || fail "unchanged reload: $(reload)"

# runtime socket control
ctl stop s.socket >/dev/null 2>&1 || fail "stop s.socket"
[ -S "$TMP/s.sock" ] && fail "socket path still there after stop"
status s.socket | grep -q "inactive" || fail "s.socket status after stop: $(status s.socket)"
ctl start s.socket >/dev/null 2>&1 || fail "start s.socket"
[ -S "$TMP/s.sock" ] || fail "socket not listening after start"
status s.socket | grep -q "listening" || fail "s.socket status after start"

# runtime timer control
status t.timer | grep -q "active (waiting)" || fail "t.timer not waiting: $(status t.timer)"
ctl stop t.timer >/dev/null 2>&1 || fail "stop t.timer"
status t.timer | grep -q "inactive (dead)" || fail "t.timer after stop: $(status t.timer)"
ctl start t.timer >/dev/null 2>&1 || fail "start t.timer"
status t.timer | grep -q "active (waiting)" || fail "t.timer after start"

# changed service: running instance untouched, next start uses the new definition
svc a two two
out=$(reload); echo "$out" | grep -q "1 changed" || fail "changed service not detected: $out"
echo "$out" | grep -q "next restart: a.service" || fail "no note about the running service: $out"
kill -0 "$APID" 2>/dev/null || fail "running service was disturbed by reload"
status a.service | grep -q "Description\|two" || true
ctl restart a.service >/dev/null 2>&1 || fail "restart a"
wait_for 'grep -q two "$OUT/a.log"' || fail "restart did not use the new definition: $(cat "$OUT/a.log")"

# new units
svc n "new one" n1
printf '[Socket]\nListenStream=%s/new.sock\n' "$TMP" > "$UNITS/new.socket"
printf '[Service]\nExecStart=/bin/true\n' > "$UNITS/new.service"
out=$(reload); echo "$out" | grep -q "3 added" || fail "added units: $out"
[ -S "$TMP/new.sock" ] || fail "a new socket unit does not listen after reload"
ctl start n.service >/dev/null 2>&1 || fail "start of a newly loaded service"
wait_for 'grep -q n1 "$OUT/n.log"' || fail "new service did not run"

# changed socket: old path closed, new path open
printf '[Socket]\nListenStream=%s/moved.sock\n' "$TMP" > "$UNITS/new.socket"
reload | grep -q "1 changed" || fail "changed socket"
[ -S "$TMP/moved.sock" ] || fail "changed socket not listening on the new path"
[ -S "$TMP/new.sock" ] && fail "old socket path left behind"

# removed units: idle ones go, a running service stays until it stops
rm "$UNITS/new.socket" "$UNITS/new.service" "$UNITS/t.timer"
out=$(reload); echo "$out" | grep -q "3 removed" || fail "removed units: $out"
[ -S "$TMP/moved.sock" ] && fail "removed socket still listening"
status t.timer | grep -q "not found" || fail "removed timer still known"
rm "$UNITS/n.service"
out=$(reload); echo "$out" | grep -q "1 kept" || fail "running service without a file should be kept: $out"
status n.service | grep -q "active (running)" || fail "kept service is not running"
ctl stop n.service >/dev/null 2>&1 || fail "stop n"
reload | grep -q "1 removed" || fail "stopped service without a file not removed"
status n.service | grep -q "not found" || fail "n.service still known"

# bad directory contents do not break a reload
printf '[Service\nbroken\n' > "$UNITS/broken.service"
reload | grep -q "Reloaded" || fail "reload with a broken unit file"
status a.service | grep -q "active (running)" || fail "a.service lost after reload"
echo "reload: ok"
