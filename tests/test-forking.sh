#!/bin/bash
# Type=forking: PIDFile= (including a late pidfile), main-PID guess from the process group,
# stop, daemon killed from outside + Restart=, failed parent, missing PIDFile.
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-forking.XXXXXX")
UNITS="$TMP/units"; SOCK="$TMP/control.sock"; LOG="$TMP/daemon.log"; ORDER="$TMP/order"
PID=
mkdir -p "$UNITS"; : > "$ORDER"

cleanup() {
    if [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null; then
        kill -TERM "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true
    fi
    for f in "$TMP"/*.pid; do [ -f "$f" ] && kill -KILL "$(cat "$f")" 2>/dev/null || true; done
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM
[ -x "$BIN" ] || { echo "$BIN is missing" >&2; exit 77; }

fail() { echo "FAIL: $*" >&2; echo "--- daemon log" >&2; grep -v "coreinitd-event" "$LOG" >&2 2>/dev/null || true
         echo "--- order" >&2; cat "$ORDER" >&2 2>/dev/null || true; exit 1; }
ctl() { COREINITD_SOCKET="$SOCK" "$BIN" "$@"; }
run() { rc=0; out=$(ctl "$@" 2>&1) || rc=$?; }
expect_rc() { want=$1; shift; run "$@"; [ "$rc" = "$want" ] || fail "'coreinitd $*' exited $rc, wanted $want (output: $out)"; }
wait_state() {
    i=0
    while [ $i -lt 80 ]; do run status "$1"; case $out in *"$2"*) return 0 ;; esac; sleep 0.1; i=$((i + 1)); done
    fail "$1 never reached '$2' (last status: $out)"
}
alive() { kill -0 "$1" 2>/dev/null; }

# Daemon body: records its pid, logs TERM, runs until killed.
cat > "$TMP/body.sh" <<SH
echo \$\$ > \$1
trap "echo \$2-term >> $ORDER; exit 0" TERM
while :; do sleep 0.1; done
SH
# setsid daemon whose pidfile appears slightly after the parent exited
cat > "$TMP/daemonize.sh" <<SH
( sleep 0.4; setsid /bin/sh $TMP/body.sh $TMP/\$1.pid \$1 >/dev/null 2>&1 </dev/null & ) >/dev/null 2>&1 </dev/null &
exit 0
SH
# daemon that stays in the service's process group (no pidfile)
cat > "$TMP/stay.sh" <<SH
( /bin/sh $TMP/body.sh $TMP/\$1.pid \$1 >/dev/null 2>&1 </dev/null & )
exit 0
SH

cat > "$UNITS/fork-pidfile.service" <<EOF2
[Service]
Type=forking
PIDFile=$TMP/fork-pidfile.pid
ExecStart=/bin/sh $TMP/daemonize.sh fork-pidfile
Restart=on-failure
RestartSec=1
EOF2
cat > "$UNITS/fork-group.service" <<EOF2
[Service]
Type=forking
ExecStart=/bin/sh $TMP/stay.sh fork-group
EOF2
cat > "$UNITS/fork-badparent.service" <<EOF2
[Service]
Type=forking
ExecStart=/bin/sh -c 'exit 3'
EOF2
cat > "$UNITS/fork-nopidfile.service" <<EOF2
[Service]
Type=forking
PIDFile=$TMP/never.pid
TimeoutStartSec=2
ExecStart=/bin/true
EOF2

"$BIN" --unit-dir "$UNITS" --control-socket "$SOCK" --no-timers --no-sockets --no-services > "$LOG" 2>&1 &
PID=$!
i=0; while [ ! -S "$SOCK" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
[ -S "$SOCK" ] || fail "control socket did not appear"

# 1. PIDFile= written after the parent exited: the start waits for it, then reports the daemon's PID
expect_rc 0 start fork-pidfile
[ -s "$TMP/fork-pidfile.pid" ] || fail "start returned before the pidfile existed"
DPID=$(cat "$TMP/fork-pidfile.pid")
alive "$DPID" || fail "daemon $DPID is not running"
run status fork-pidfile.service
case $out in *"active (running), PID $DPID"*) ;; *) fail "status should show PID $DPID: $out" ;; esac

# 2. killed from outside: detected (re-parented to the manager), Restart=on-failure brings it back
kill -KILL "$DPID"
i=0; NEW=
while [ $i -lt 60 ]; do
    NEW=$(cat "$TMP/fork-pidfile.pid" 2>/dev/null || true)
    [ -n "$NEW" ] && [ "$NEW" != "$DPID" ] && alive "$NEW" && break
    sleep 0.1; i=$((i + 1))
done
[ -n "$NEW" ] && [ "$NEW" != "$DPID" ] || fail "daemon was not restarted after being killed"
wait_state fork-pidfile.service "active (running), PID $NEW"

# 3. stop signals the daemon (which is not in the parent's process group)
: > "$ORDER"
expect_rc 0 stop fork-pidfile
i=0; while alive "$NEW" && [ $i -lt 30 ]; do sleep 0.1; i=$((i + 1)); done
alive "$NEW" && fail "daemon $NEW survived stop"
grep -q "fork-pidfile-term" "$ORDER" || fail "daemon did not get SIGTERM"

# 4. no PIDFile=: the daemon is found in the service's process group
expect_rc 0 start fork-group
i=0; while [ ! -s "$TMP/fork-group.pid" ] && [ $i -lt 30 ]; do sleep 0.1; i=$((i + 1)); done
GPID=$(cat "$TMP/fork-group.pid")
run status fork-group.service
case $out in *"active (running), PID $GPID"*) ;; *) fail "fork-group should track PID $GPID: $out" ;; esac
expect_rc 0 stop fork-group
i=0; while alive "$GPID" && [ $i -lt 30 ]; do sleep 0.1; i=$((i + 1)); done
alive "$GPID" && fail "group daemon $GPID survived stop"

# 5. failures
expect_rc 1 start fork-badparent
wait_state fork-badparent.service "failed"
T0=$(date +%s)
expect_rc 1 start fork-nopidfile
[ $(( $(date +%s) - T0 )) -ge 1 ] || fail "missing PIDFile= should wait for TimeoutStartSec"
wait_state fork-nopidfile.service "failed"

echo "Type=forking works"
