#!/bin/bash
# Type=notify: READY=1/STATUS= over $NOTIFY_SOCKET, NotifyAccess=, exit before READY, start timeout.
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
NOTIFY=${COREINITD_NOTIFY_HELPER:-./build/notify_ready}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-notify.XXXXXX")
UNITS="$TMP/units"; SOCK="$TMP/control.sock"; LOG="$TMP/daemon.log"
PID=
mkdir -p "$UNITS"

cleanup() {
    if [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null; then
        kill -TERM "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM
[ -x "$BIN" ] && [ -x "$NOTIFY" ] || { echo "$BIN or $NOTIFY is missing" >&2; exit 77; }

fail() { echo "FAIL: $*" >&2; echo "--- daemon log" >&2; grep -v "coreinitd-event" "$LOG" >&2 2>/dev/null || true; exit 1; }
ctl() { COREINITD_SOCKET="$SOCK" "$BIN" "$@"; }
run() { rc=0; out=$(ctl "$@" 2>&1) || rc=$?; }
expect_rc() { want=$1; shift; run "$@"; [ "$rc" = "$want" ] || fail "'coreinitd $*' exited $rc, wanted $want (output: $out)"; }
now_ms() { echo $(( $(date +%s%N) / 1000000 )); }

cat > "$TMP/ready.sh" <<SH
echo "\$NOTIFY_SOCKET" > $TMP/socket-name
sleep 0.8
touch $TMP/ready-flag
$NOTIFY READY=1 STATUS=hello-from-service
sleep 30
SH
cat > "$UNITS/ready.service" <<EOF2
[Service]
Type=notify
NotifyAccess=all
ExecStart=/bin/sh $TMP/ready.sh
EOF2

cat > "$TMP/app.sh" <<SH
if [ -f $TMP/ready-flag ]; then echo ordered > $TMP/result; else echo too-early > $TMP/result; fi
sleep 30
SH
cat > "$UNITS/app.service" <<EOF2
[Unit]
Requires=ready.service
After=ready.service
[Service]
ExecStart=/bin/sh $TMP/app.sh
EOF2

cat > "$UNITS/early-exit.service" <<EOF2
[Service]
Type=notify
ExecStart=/bin/sh -c 'exit 0'
EOF2
cat > "$UNITS/silent.service" <<EOF2
[Service]
Type=notify
TimeoutStartSec=1
ExecStart=/bin/sleep 30
EOF2
# default NotifyAccess=main: a message from a child process is not accepted
cat > "$UNITS/child-sender.service" <<EOF2
[Service]
Type=notify
TimeoutStartSec=1
ExecStart=/bin/sh -c '$NOTIFY READY=1; sleep 30'
EOF2

"$BIN" --unit-dir "$UNITS" --control-socket "$SOCK" --no-timers --no-sockets --no-services > "$LOG" 2>&1 &
PID=$!
i=0; while [ ! -S "$SOCK" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
[ -S "$SOCK" ] || fail "control socket did not appear"

# 1. start waits for READY=1; dependents wait for it too
T0=$(now_ms)
expect_rc 0 start app
T1=$(now_ms)
[ $((T1 - T0)) -ge 700 ] || fail "start app returned after $((T1 - T0))ms: it should wait for ready.service's READY=1"
i=0; while [ ! -s "$TMP/result" ] && [ $i -lt 30 ]; do sleep 0.1; i=$((i + 1)); done
[ "$(cat "$TMP/result" 2>/dev/null)" = ordered ] || fail "app started before READY=1: $(cat "$TMP/result" 2>/dev/null)"
case $(cat "$TMP/socket-name") in @coreinitd-notify-*) ;; *) fail "NOTIFY_SOCKET not set for the service: $(cat "$TMP/socket-name")" ;; esac
run status ready.service
case $out in *"active (running)"*"status: hello-from-service"*) ;; *) fail "status should carry STATUS=: $out" ;; esac

# 2. failures: exit before READY=1, never ready, notification from a process that is not allowed
expect_rc 1 start early-exit
T0=$(now_ms)
expect_rc 1 start silent
[ $(( $(now_ms) - T0 )) -ge 900 ] || fail "silent.service failed before TimeoutStartSec"
expect_rc 1 start child-sender
run status child-sender.service
case $out in *"Active: failed"*|*"failed"*) ;; *) fail "child-sender should be failed: $out" ;; esac

# 3. stop still works
expect_rc 0 stop ready
echo "Type=notify works"
