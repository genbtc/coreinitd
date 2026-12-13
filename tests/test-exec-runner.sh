#!/bin/sh
# ExecStartPre=, ExecStartPost=, ExecStop=, ExecStopPost=, ExecReload= and the '-' prefix, end to end.
set -eu

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-exec.XXXXXX")
UNITS="$TMP/units"
SOCK="$TMP/control.sock"
LOG="$TMP/daemon.log"
OUT="$TMP/out.log"
PID=
mkdir -p "$UNITS"
: > "$OUT"

cleanup() {
    if [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null; then
        kill -TERM "$PID" 2>/dev/null || true
        wait "$PID" 2>/dev/null || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM

[ -x "$BIN" ] || { echo "$BIN is missing" >&2; exit 77; }

fail() {
    echo "FAIL: $*" >&2
    echo "--- daemon log" >&2; grep -v "Loaded main\|coreinitd-event" "$LOG" >&2 2>/dev/null || true
    echo "--- out" >&2; cat "$OUT" >&2 2>/dev/null || true
    exit 1
}

ctl() { COREINITD_SOCKET="$SOCK" "$BIN" "$@"; }
run() { rc=0; out=$(ctl "$@" 2>&1) || rc=$?; }
has() { grep -q "^$1\$" "$OUT"; }
line_of() { grep -n "^$1\$" "$OUT" | head -1 | cut -d: -f1; }
wait_for() { i=0; while [ $i -lt 60 ]; do has "$1" && return 0; sleep 0.1; i=$((i+1)); done; fail "timed out waiting for '$1'"; }
before() { a=$(line_of "$1"); b=$(line_of "$2"); [ -n "$a" ] && [ -n "$b" ] && [ "$a" -lt "$b" ] \
              || fail "expected '$1' before '$2' (lines ${a:-none}/${b:-none})"; }
unit() { cat > "$UNITS/$1.service"; }

unit pre-ok <<EOT
[Service]
ExecStartPre=-/bin/false
ExecStartPre=/bin/sh -c 'echo pre1 >> $OUT'
ExecStartPre=/bin/sh -c 'echo pre2 >> $OUT'
ExecStart=/bin/sh -c 'echo main-pre-ok >> $OUT; exec sleep 60'
ExecStartPost=/bin/sh -c 'echo post-pre-ok >> $OUT'
EOT

unit pre-fail <<EOT
[Service]
ExecStartPre=/bin/sh -c 'echo prefail-ran >> $OUT; exit 1'
ExecStartPre=/bin/sh -c 'echo prefail-second >> $OUT'
ExecStart=/bin/sh -c 'echo main-pre-fail >> $OUT; exec sleep 60'
EOT

unit pre-timeout <<EOT
[Service]
TimeoutStartSec=1
ExecStartPre=/bin/sh -c 'sleep 30'
ExecStart=/bin/sh -c 'echo main-pre-timeout >> $OUT; exec sleep 60'
EOT

unit post-fail <<EOT
[Service]
ExecStart=/bin/sh -c 'echo main-post-fail >> $OUT; exec sleep 60'
ExecStartPost=/bin/false
EOT

unit stopper <<EOT
[Service]
ExecStart=/bin/sh -c 'exec sleep 60'
ExecStop=/bin/sh -c 'echo "stop \$MAINPID" >> $OUT'
ExecStopPost=/bin/sh -c 'echo "stoppost \$SERVICE_RESULT \$EXIT_CODE \$EXIT_STATUS" >> $OUT'
EOT

unit reloader <<EOT
[Service]
ExecStart=/bin/sh -c 'trap "echo hup >> $OUT" HUP; while :; do sleep 0.1; done'
ExecReload=/bin/kill -HUP \$MAINPID
EOT

unit noreload <<EOT
[Service]
ExecStart=/bin/sh -c 'exec sleep 60'
EOT

unit dash-exit <<EOT
[Service]
ExecStart=-/bin/sh -c 'exit 5'
EOT

"$BIN" --unit-dir "$UNITS" --control-socket "$SOCK" --no-timers --run-for-sec 60 > "$LOG" 2>&1 &
PID=$!

wait_for "post-pre-ok"
sleep 1.5      # pre-timeout blocks the manager for TimeoutStartSec while units start

# ExecStartPre= runs in order and '-' hides a failure; ExecStartPost= runs right after the fork
# (so it may race with the main process's first output)
has post-pre-ok || fail "ExecStartPost did not run"
before pre1 pre2
before pre2 main-pre-ok

# a failing ExecStartPre= stops the sequence and the start; the unit is failed
has prefail-ran || fail "failing ExecStartPre did not run"
has prefail-second && fail "ExecStartPre sequence continued after a failure"
has main-pre-fail && fail "ExecStart ran after a failed ExecStartPre"
run status pre-fail
echo "$out" | grep -q "failed" || fail "pre-fail should be failed: $out"

# a hanging ExecStartPre= is cut off at TimeoutStartSec=
has main-pre-timeout && fail "ExecStart ran after ExecStartPre timed out"
run status pre-timeout
echo "$out" | grep -q "failed" || fail "pre-timeout should be failed: $out"

# a failing ExecStartPost= takes the service down
# (the failure kills the service right away, so its own echo may never run: poll the state instead)
i=0
while [ $i -lt 50 ]; do
    run status post-fail
    echo "$out" | grep -q "failed" && break
    sleep 0.1; i=$((i + 1))
done
run status post-fail
echo "$out" | grep -q "failed" || fail "post-fail should be failed: $out"
if ps -eo args | grep -q "[s]leep 60" && run status post-fail && echo "$out" | grep -q "running"; then
    fail "post-fail is still running: $out"
fi

# '-' on ExecStart= makes any exit status a success
run status dash-exit
echo "$out" | grep -q "failed" && fail "-ExecStart exit status must not count as failure: $out"

# ExecStop= (with $MAINPID) runs before the signal, ExecStopPost= after the process exited
run status stopper
mainpid=$(echo "$out" | sed -n 's/.*PID \([0-9][0-9]*\).*/\1/p' | head -1)
[ -n "$mainpid" ] || fail "no PID in status: $out"
run stop stopper
[ "$rc" = 0 ] || fail "stop failed: $out"
wait_for "stop $mainpid"
wait_for "stoppost success killed 15"
before "stop $mainpid" "stoppost success killed 15"

# ExecReload=
run reload reloader
[ "$rc" = 0 ] || fail "reload failed ($rc): $out"
wait_for hup
run reload noreload
[ "$rc" = 1 ] || fail "reload without ExecReload should exit 1, got $rc: $out"
run reload stopper
[ "$rc" = 3 ] || fail "reload of a stopped service should exit 3, got $rc: $out"
run reload nosuchunit
[ "$rc" = 4 ] || fail "reload of an unknown unit should exit 4, got $rc: $out"

echo "exec runner tests passed"
