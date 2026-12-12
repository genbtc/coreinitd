#!/bin/bash
# Job engine and Type= readiness against a live daemon: ordering by readiness (oneshot, exec),
# deferred control replies, failed ExecStartPre= + Restart=, stop waiting for dependents,
# ExecStopPost= at graceful shutdown.
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-jobs.XXXXXX")
UNITS="$TMP/units"
SOCK="$TMP/control.sock"
LOG="$TMP/daemon.log"
ORDER="$TMP/order"
PID=
mkdir -p "$UNITS"
: > "$ORDER"

cleanup() {
    if [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null; then
        kill -TERM "$PID" 2>/dev/null || true
        wait "$PID" 2>/dev/null || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM

[ -x "$BIN" ] || { echo "$BIN is missing" >&2; exit 77; }

fail() { echo "FAIL: $*" >&2; echo "--- daemon log" >&2; grep -v "coreinitd-event" "$LOG" >&2 2>/dev/null || true
         echo "--- order" >&2; cat "$ORDER" >&2 2>/dev/null || true; exit 1; }

ctl() { COREINITD_SOCKET="$SOCK" "$BIN" "$@"; }
run() { rc=0; out=$(ctl "$@" 2>&1) || rc=$?; }
expect_rc() { want=$1; shift; run "$@"; [ "$rc" = "$want" ] || fail "'coreinitd $*' exited $rc, wanted $want (output: $out)"; }
now_ms() { echo $(( $(date +%s%N) / 1000000 )); }
wait_state() {   # wait_state UNIT PATTERN
    i=0
    while [ $i -lt 60 ]; do
        run status "$1"
        case $out in *"$2"*) return 0 ;; esac
        sleep 0.1; i=$((i + 1))
    done
    fail "$1 never reached '$2' (last status: $out)"
}

# --- units -----------------------------------------------------------------
# Type=oneshot with RemainAfterExit: "ready" only once its command has finished.
cat > "$TMP/prepare.sh" <<SH
sleep 1
echo prepared > $TMP/ready
SH
cat > "$UNITS/prepare.service" <<EOF2
[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh $TMP/prepare.sh
EOF2

cat > "$TMP/app.sh" <<SH
if [ -f $TMP/ready ]; then echo ordered > $TMP/result; else echo too-early > $TMP/result; fi
sleep 30
SH
cat > "$UNITS/app.service" <<EOF2
[Unit]
Requires=prepare.service
After=prepare.service
[Service]
ExecStart=/bin/sh $TMP/app.sh
EOF2

# Type=exec: a missing binary fails the start (Type=simple would claim success).
cat > "$UNITS/badexec.service" <<EOF2
[Service]
Type=exec
ExecStart=/nonexistent/coreinitd-test-binary
EOF2

# slow ExecStartPre: the control reply is deferred, the daemon keeps answering meanwhile.
cat > "$UNITS/slowpre.service" <<EOF2
[Service]
ExecStartPre=/bin/sleep 1
ExecStart=/bin/sleep 30
EOF2

cat > "$UNITS/quick.service" <<EOF2
[Service]
ExecStart=/bin/sleep 30
EOF2

# failed ExecStartPre= still triggers Restart=
cat > "$UNITS/flaky.service" <<EOF2
[Service]
ExecStartPre=/bin/sh -c 'test -f $TMP/allow'
ExecStart=/bin/sleep 30
Restart=on-failure
RestartSec=1
EOF2

# stop ordering: the dependent needs a moment to exit; the unit it depends on must wait for that.
cat > "$TMP/slowstop.sh" <<SH
trap "sleep 0.6; echo \$1-exit >> $ORDER; exit 0" TERM
while :; do sleep 0.1; done
SH
cat > "$TMP/plainstop.sh" <<SH
trap "echo \$1-term >> $ORDER; exit 0" TERM
while :; do sleep 0.1; done
SH
cat > "$UNITS/base.service" <<EOF2
[Service]
ExecStart=/bin/sh $TMP/plainstop.sh base
ExecStopPost=/bin/sh -c 'echo base-stoppost >> $ORDER'
EOF2
cat > "$UNITS/top.service" <<EOF2
[Unit]
Requires=base.service
After=base.service
[Service]
ExecStart=/bin/sh $TMP/slowstop.sh top
EOF2

# --- run the daemon with nothing auto-started --------------------------------
"$BIN" --unit-dir "$UNITS" --control-socket "$SOCK" --no-timers --no-sockets --no-services \
    > "$LOG" 2>&1 &
PID=$!
i=0; while [ ! -S "$SOCK" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
[ -S "$SOCK" ] || fail "control socket did not appear"

# 1. readiness ordering: app waits until prepare (oneshot) has finished.
T0=$(now_ms)
expect_rc 0 start app
T1=$(now_ms)
[ $((T1 - T0)) -ge 900 ] || fail "start app returned after $((T1 - T0))ms; it should wait for prepare.service"
i=0; while [ ! -s "$TMP/result" ] && [ $i -lt 30 ]; do sleep 0.1; i=$((i + 1)); done
[ "$(cat "$TMP/result" 2>/dev/null)" = ordered ] || fail "app started before prepare.service was ready: $(cat "$TMP/result" 2>/dev/null)"
run status prepare.service
case $out in *"active (exited)"*) ;; *) fail "prepare.service should be active (exited): $out" ;; esac
run status app.service
case $out in *"active (running)"*) ;; *) fail "app.service should be running: $out" ;; esac

# 2. Type=exec reports a failed exec as a failed start
expect_rc 1 start badexec
run status badexec.service
case $out in *failed*) ;; *) fail "badexec.service should be failed: $out" ;; esac

# 3. deferred reply while the daemon stays responsive
T0=$(now_ms)
( ctl start slowpre > "$TMP/slow.out" 2>&1; echo $? > "$TMP/slow.rc" ) &
SLOWPID=$!
sleep 0.3
T1=$(now_ms)
expect_rc 0 start quick
T2=$(now_ms)
[ $((T2 - T1)) -lt 600 ] || fail "the daemon was blocked by a slow ExecStartPre ($((T2 - T1))ms for an unrelated start)"
wait "$SLOWPID"
T3=$(now_ms)
[ "$(cat "$TMP/slow.rc")" = 0 ] || fail "start slowpre failed: $(cat "$TMP/slow.out")"
[ $((T3 - T0)) -ge 900 ] || fail "start slowpre was answered before its ExecStartPre finished ($((T3 - T0))ms)"
wait_state slowpre.service "active (running)"

# 4. failed ExecStartPre= triggers Restart=
expect_rc 1 start flaky
touch "$TMP/allow"
wait_state flaky.service "active (running)"

# 5. runtime stop waits for dependents to exit before signalling the unit they depend on
: > "$ORDER"
expect_rc 0 start top
expect_rc 0 stop base
run status top.service
case $out in *"Active: active"*) fail "top.service should have been stopped with base.service: $out" ;; esac
order=$(tr '\n' ' ' < "$ORDER")
case $order in
    "top-exit base-term base-stoppost ") ;;
    *) fail "unexpected stop order: $order" ;;
esac

# 6. graceful shutdown: ExecStopPost= runs for services that are still up
: > "$ORDER"
expect_rc 0 start base
kill -TERM "$PID"
wait "$PID" 2>/dev/null; PID=
grep -q "base-stoppost" "$ORDER" || fail "ExecStopPost= did not run at shutdown"

echo "job engine, Type= readiness and deferred replies work"
