#!/bin/bash
# 0.31 WatchdogSec=: WATCHDOG_USEC in the environment, WATCHDOG=1 keeps a service alive, a missed
# deadline kills it (SIGABRT) and Restart=on-watchdog restarts it, WATCHDOG=trigger, on-watchdog
# ignores ordinary failures.
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-watchdog.XXXXXX")
UNITS="$TMP/units"; SOCK="$TMP/control.sock"; LOG="$TMP/daemon.log"; OUT="$TMP/out"
PID=
mkdir -p "$UNITS" "$OUT"
cleanup() {
    if [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null; then kill -TERM "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true; fi
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM
[ -x "$BIN" ] && command -v python3 >/dev/null || { echo "binary or python3 missing" >&2; exit 77; }
fail() { echo "FAIL: $*" >&2; grep -v "Request: status" "$LOG" | tail -30 >&2 2>/dev/null || true; exit 1; }
ctl() { COREINITD_SOCKET="$SOCK" "$BIN" "$@"; }
starts() { grep -c "Started .*/$1.service" "$LOG"; }

# a service: writes its env, then pings the watchdog $PINGS times at $INTERVAL seconds, then idles
cat > "$TMP/svc.py" <<'PY'
import os, socket, sys, time
name, pings, interval, trigger = sys.argv[1], int(sys.argv[2]), float(sys.argv[3]), sys.argv[4] == "trigger"
open(os.environ["OUTDIR"] + "/" + name + ".env", "a").write(
    "%s %s\n" % (os.environ.get("WATCHDOG_USEC", ""), "pid-ok" if os.environ.get("WATCHDOG_PID") == str(os.getpid()) else "pid-bad"))
path = os.environ["NOTIFY_SOCKET"]
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
addr = "\0" + path[1:] if path.startswith("@") else path
def send(m): s.sendto(m.encode(), addr)
for _ in range(pings):
    send("WATCHDOG=1"); time.sleep(interval)
if trigger:
    send("WATCHDOG=trigger")
time.sleep(60)
PY
unit() { printf '[Service]\nEnvironment=OUTDIR=%s\nExecStart=/usr/bin/env python3 %s %s %s\n%b\n' "$OUT" "$TMP/svc.py" "$1" "$2 $3 $4" "$5" > "$UNITS/$1.service"; }
unit alive 12 0.25 no "WatchdogSec=1s"
unit missed 0 0 no "WatchdogSec=1s\nRestart=on-watchdog\nRestartSec=0"
unit once 0 0 no "WatchdogSec=1s"
unit trig 1 0.1 trigger "WatchdogSec=30s\nRestart=on-watchdog\nRestartSec=0"
printf '[Service]\nExecStart=/bin/sh -c "exit 3"\nWatchdogSec=1s\nRestart=on-watchdog\nRestartSec=0\n' > "$UNITS/plainfail.service"

"$BIN" --unit-dir "$UNITS" --control-socket "$SOCK" --no-timers --no-sockets --no-services > "$LOG" 2>&1 &
PID=$!
for _ in $(seq 1 50); do [ -S "$SOCK" ] && break; sleep 0.1; done
[ -S "$SOCK" ] || fail "control socket never appeared"
grep -q "notif" "$LOG" || true

ctl start alive.service >/dev/null 2>&1 || fail "alive.service did not start"
ctl start missed.service >/dev/null 2>&1 || fail "missed.service did not start"
ctl start once.service >/dev/null 2>&1 || fail "once.service did not start"
ctl start trig.service >/dev/null 2>&1 || fail "trig.service did not start"
ctl start plainfail.service >/dev/null 2>&1

sleep 3.5
grep -q "^1000000 pid-ok" "$OUT/alive.env" || fail "WATCHDOG_USEC/WATCHDOG_PID: $(cat "$OUT/alive.env" 2>/dev/null)"
grep -q "Watchdog timeout.*alive.service" "$LOG" && fail "a service that pings the watchdog was killed"
ctl status alive.service 2>&1 | grep -q "active (running)" || fail "alive.service not running: $(ctl status alive.service 2>&1)"

grep -q "Watchdog timeout.*missed.service" "$LOG" || fail "missed deadline not detected"
[ "$(starts missed)" -ge 2 ] || fail "Restart=on-watchdog did not restart (started $(starts missed)x)"

grep -q "Watchdog timeout.*once.service" "$LOG" || fail "once.service deadline not detected"
[ "$(starts once)" = 1 ] || fail "Restart=no restarted after a watchdog kill ($(starts once)x)"
ctl status once.service 2>&1 | grep -q "failed\|inactive" || fail "once.service state: $(ctl status once.service 2>&1)"

grep -q "Watchdog timeout.*trig.service" "$LOG" || fail "WATCHDOG=trigger did not fire"
[ "$(starts trig)" -ge 2 ] || fail "WATCHDOG=trigger was not restarted"

sleep 0.5
[ "$(starts plainfail)" = 1 ] || fail "Restart=on-watchdog restarted an ordinary failure ($(starts plainfail)x)"
echo "watchdog: ok"
