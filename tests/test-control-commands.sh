#!/bin/sh
# start / stop / restart / status / set-environment against a live daemon over the control socket.
set -eu

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-control.XXXXXX")
UNITS="$TMP/units"
SOCK="$TMP/control.sock"
LOG="$TMP/daemon.log"
LOG2="$TMP/daemon2.log"
ENVOUT="$TMP/envdump.out"
PID=
PID2=
mkdir -p "$UNITS"

cleanup() {
    for p in "$PID2" "$PID"; do
        if [ -n "${p:-}" ] && kill -0 "$p" 2>/dev/null; then
            kill -TERM "$p" 2>/dev/null || true
            wait "$p" 2>/dev/null || true
        fi
    done
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM

if [ ! -x "$BIN" ]; then
    echo "$BIN is missing; build with: meson setup build && meson compile -C build" >&2
    exit 77
fi

fail() {
    echo "FAIL: $*" >&2
    echo "--- daemon log" >&2
    cat "$LOG" >&2 2>/dev/null || true
    exit 1
}

ctl() { COREINITD_SOCKET="$SOCK" "$BIN" "$@"; }

# run ctl, keep its exit code in $rc and its text in $out (status text goes to stdout, errors to stderr)
run() {
    rc=0
    out=$(ctl "$@" 2>&1) || rc=$?
}

expect_rc() {
    want=$1; shift
    run "$@"
    [ "$rc" = "$want" ] || fail "'coreinitd $*' exited $rc, wanted $want (output: $out)"
}

# true once no process is left in process group $1 (services run in their own group; PGID == main PID)
wait_gone() {
    i=0
    while [ $i -lt "$2" ]; do
        kill -s 0 -- "-$1" 2>/dev/null || return 0
        sleep 0.1
        i=$((i + 1))
    done
    return 1
}

unit_pid() { ctl status "$1" 2>/dev/null | sed -n 's/.*PID \([0-9][0-9]*\).*/\1/p' | head -n 1; }

# wait up to ~5s for `status UNIT` to exit with code $2
wait_status() {
    i=0
    while [ $i -lt 50 ]; do
        rc=0
        ctl status "$1" >/dev/null 2>&1 || rc=$?
        [ "$rc" = "$2" ] && return 0
        sleep 0.1
        i=$((i + 1))
    done
    fail "status $1 never reached exit code $2 (last: $rc)"
}

cat > "$UNITS/sleeper.service" <<'EOF'
[Unit]
Description=Long running test service

[Service]
ExecStart=/bin/sleep 300
EOF

# The inner shell ignores SIGTERM while the `sh -c` wrapper dies from it, so `stop` has to
# escalate to SIGKILL for the whole group after TimeoutStopSec=.
cat > "$UNITS/stubborn.service" <<'EOF'
[Unit]
Description=Ignores SIGTERM

[Service]
ExecStart=/bin/sh -c 'trap "" TERM; while :; do sleep 1; done'
TimeoutStopSec=1
EOF

cat > "$UNITS/envdump.service" <<EOF
[Unit]
Description=Writes FOO then exits

[Service]
ExecStart=/bin/sh -c 'echo "FOO=\$FOO" > "$ENVOUT"'
EOF

"$BIN" --unit-dir "$UNITS" --no-timers --control-socket "$SOCK" --run-for-sec 60 >"$LOG" 2>&1 &
PID=$!

i=0
while [ $i -lt 50 ] && [ ! -S "$SOCK" ]; do sleep 0.1; i=$((i + 1)); done
[ -S "$SOCK" ] || fail "control socket was not created"

mode=$(stat -c %a "$SOCK")
[ "$mode" = "600" ] || fail "control socket mode is $mode, wanted 600"

# --- status ---------------------------------------------------------------
expect_rc 0 status sleeper
case $out in *"active (running)"*) ;; *) fail "status sleeper should be running: $out" ;; esac

expect_rc 0 status
case $out in *"sleeper.service"*"envdump.service"*|*"envdump.service"*"sleeper.service"*) ;; *) fail "status table lacks units: $out" ;; esac

# --- stop / start / restart ----------------------------------------------
P1=$(unit_pid sleeper)
[ -n "$P1" ] && kill -0 "$P1" 2>/dev/null || fail "no running PID for sleeper"

expect_rc 0 stop sleeper
wait_gone "$P1" 50 || fail "processes of sleeper (group $P1) survived stop: children were orphaned"
wait_status sleeper 3

expect_rc 0 stop sleeper                       # stopping a stopped service is not an error
case $out in *"not running"*) ;; *) fail "second stop should say not running: $out" ;; esac

expect_rc 0 start sleeper
wait_status sleeper 0
P2=$(unit_pid sleeper)
[ -n "$P2" ] && [ "$P2" != "$P1" ] && kill -0 "$P2" 2>/dev/null || fail "start gave no new process ($P1 -> $P2)"

expect_rc 0 start sleeper                      # already running: no duplicate
case $out in *"already running"*) ;; *) fail "start of a running service should say so: $out" ;; esac
[ "$(unit_pid sleeper)" = "$P2" ] || fail "duplicate start replaced the process"

expect_rc 0 restart sleeper
i=0
P3=
while [ $i -lt 50 ]; do
    P3=$(unit_pid sleeper)
    [ -n "$P3" ] && [ "$P3" != "$P2" ] && kill -0 "$P3" 2>/dev/null && break
    P3=
    sleep 0.1
    i=$((i + 1))
done
[ -n "$P3" ] || fail "restart did not produce a new process (was $P2)"
wait_gone "$P2" 50 || fail "old processes (group $P2) survived restart"

# --- SIGKILL escalation ---------------------------------------------------
expect_rc 0 start stubborn
wait_status stubborn 0
SP=$(unit_pid stubborn)
T0=$(date +%s%N)
expect_rc 0 stop stubborn    # the reply comes when the job is done, i.e. after the SIGKILL escalation
T1=$(date +%s%N)
[ $(( (T1 - T0) / 1000000 )) -ge 900 ] || fail "stubborn stopped in under TimeoutStopSec=1: test is not exercising escalation"
wait_gone "$SP" 50 || fail "stubborn (group $SP) survived TimeoutStopSec=1: no SIGKILL escalation"
wait_status stubborn 3

# --- errors ---------------------------------------------------------------
expect_rc 4 start nosuch
expect_rc 4 status nosuch.service
expect_rc 1 start
expect_rc 1 set-environment 1bad=x

# --- manager environment reaches services started later ---------------------
expect_rc 0 set-environment 'FOO=two words' BAR=1
rm -f "$ENVOUT"   # drop the dump from daemon startup so we wait for the new one
expect_rc 0 start envdump
i=0
while [ $i -lt 30 ] && [ ! -s "$ENVOUT" ]; do sleep 0.1; i=$((i + 1)); done
[ "$(cat "$ENVOUT" 2>/dev/null)" = "FOO=two words" ] || fail "service did not inherit FOO ($(cat "$ENVOUT" 2>/dev/null))"

run show-environment
echo "$out" | grep -qx 'FOO=two words' || fail "show-environment lacks FOO"
echo "$out" | grep -qx 'BAR=1' || fail "show-environment lacks BAR"

expect_rc 0 unset-environment FOO BAR
run show-environment
echo "$out" | grep -q '^FOO=' && fail "FOO still set after unset-environment"

# --- a second daemon must not steal a live daemon's socket -----------------
"$BIN" --unit-dir "$UNITS" --no-timers --no-services --control-socket "$SOCK" --run-for-sec 3 >"$LOG2" 2>&1 &
PID2=$!
sleep 1
grep -q "already served by another coreinitd" "$LOG2" || fail "second daemon did not detect the live socket"
expect_rc 0 status sleeper                     # first daemon still answers
wait "$PID2" 2>/dev/null || true
PID2=
[ -S "$SOCK" ] || fail "second daemon removed the first daemon's socket on exit"
expect_rc 0 status sleeper

# --- shutdown cleans up ---------------------------------------------------
kill -TERM "$PID"
wait "$PID" 2>/dev/null || true
PID=
[ ! -e "$SOCK" ] || fail "control socket was not removed at shutdown"

wait_gone "$P3" 50 || fail "daemon shutdown left sleeper (group $P3) running"

run status
[ "$rc" = "3" ] || fail "status with no daemon exited $rc, wanted 3"
case $out in *"cannot reach the daemon"*) ;; *) fail "no-daemon message missing: $out" ;; esac

echo "start/stop/restart/status/set-environment work over the control socket"
