#!/bin/bash
# 0.29: Condition*/Assert*, Requisite=, Conflicts=, BindsTo=, OnFailure=, StopWhenUnneeded=,
# RefuseManualStart/Stop=, JobTimeoutSec=, StartLimit window/action, RestartPreventExitStatus=,
# SendSIGKILL=, SuccessExitStatus= ranges and signal names.
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-deps.XXXXXX")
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
[ -x "$BIN" ] || { echo "binary missing" >&2; exit 77; }
fail() { echo "FAIL: $*" >&2; grep -v "coreinitd-event\|Request: status" "$LOG" | tail -60 >&2 2>/dev/null || true; exit 1; }

ctl() { COREINITD_SOCKET="$SOCK" "$BIN" "$@"; }
run() { rc=0; out=$(ctl "$@" 2>&1) || rc=$?; }
wait_state() {   # wait_state UNIT PATTERN
    local i=0
    while [ $i -lt 80 ]; do
        run status "$1"
        case $out in *"$2"*) return 0 ;; esac
        sleep 0.1; i=$((i + 1))
    done
    fail "$1 never reached '$2' (last status: $out)"
}
wait_not_state() {
    local i=0
    while [ $i -lt 80 ]; do
        run status "$1"
        case $out in *"$2"*) sleep 0.1; i=$((i + 1)); continue ;; esac
        return 0
    done
    fail "$1 still '$2'"
}
svc() {   # svc NAME "unit lines" "service lines"
    printf '[Unit]\n%b\n[Service]\n%b\n' "$2" "$3" > "$UNITS/$1.service"
}
SLEEP="ExecStart=/bin/sleep 30"

# Conditions / asserts
svc cond-skip "ConditionPathExists=$TMP/nope" "$SLEEP"
svc cond-neg "ConditionPathExists=!$TMP/nope" "$SLEEP"
touch "$TMP/there"
svc cond-or "ConditionPathExists=|$TMP/nope\nConditionPathExists=|$TMP/there" "$SLEEP"
svc cond-and-fail "ConditionPathExists=$TMP/there\nConditionPathExists=$TMP/nope" "$SLEEP"
svc assert-fail "AssertPathExists=$TMP/nope" "$SLEEP\nRestart=always\nRestartSec=0"
# Requisite
svc req-dep "" "$SLEEP"
svc req-user "Requisite=req-dep.service\nAfter=req-dep.service" "$SLEEP"
# Conflicts
svc conf-a "" "$SLEEP"
svc conf-b "Conflicts=conf-a.service" "$SLEEP"
# BindsTo
svc bind-main "" "$SLEEP"
svc bind-user "BindsTo=bind-main.service\nAfter=bind-main.service" "$SLEEP"
svc bind-crash "" "ExecStart=/bin/sleep 1"
svc bind-crash-user "BindsTo=bind-crash.service\nAfter=bind-crash.service" "$SLEEP"
# OnFailure
svc fails "OnFailure=handler.service" "ExecStart=/bin/false"
svc handler "" "ExecStart=/bin/sh -c 'echo handled > $TMP/handled; sleep 30'"
# StopWhenUnneeded
svc swu-dep "StopWhenUnneeded=yes" "$SLEEP"
svc swu-user "Requires=swu-dep.service\nAfter=swu-dep.service" "$SLEEP"
# RefuseManual*
svc refuse "RefuseManualStart=yes" "$SLEEP"
svc refuse-stop "RefuseManualStop=yes" "$SLEEP"
svc refuse-dep "Requires=refuse.service\nAfter=refuse.service" "$SLEEP"
# JobTimeoutSec: Type=notify never becomes ready
svc timeout "JobTimeoutSec=1" "Type=notify\n$SLEEP"
# StartLimit: window
svc lim-burst "StartLimitIntervalSec=30\nStartLimitBurst=2" "ExecStart=/bin/false\nRestart=always\nRestartSec=0"
svc lim-spread "StartLimitIntervalSec=1\nStartLimitBurst=2" "ExecStart=/bin/false\nRestart=always\nRestartSec=0.6"
svc lim-action "StartLimitIntervalSec=30\nStartLimitBurst=2\nStartLimitAction=exit" "ExecStart=/bin/false\nRestart=always\nRestartSec=0"
# Exit status handling
svc prevent "" "ExecStart=/bin/sh -c 'exit 3'\nRestart=always\nRestartSec=0\nRestartPreventExitStatus=3"
svc success-range "" "ExecStart=/bin/sh -c 'exit 4'\nType=oneshot\nSuccessExitStatus=2-5"
svc success-sig "" "ExecStart=/bin/sh -c 'kill -USR1 \$\$'\nType=oneshot\nSuccessExitStatus=SIGUSR1"
# SendSIGKILL=no: ignores SIGTERM, must survive the stop timeout
cat > "$TMP/nokill.sh" <<SH
trap "" TERM
echo \$\$ > $TMP/nokill.pid
while :; do sleep 0.2; done
SH
svc nokill "" "ExecStart=/bin/sh $TMP/nokill.sh\nTimeoutStopSec=1\nSendSIGKILL=no"

"$BIN" --unit-dir "$UNITS" --control-socket "$SOCK" --no-timers --no-sockets --no-services > "$LOG" 2>&1 &
PID=$!
for _ in $(seq 1 50); do [ -S "$SOCK" ] && break; sleep 0.1; done
[ -S "$SOCK" ] || fail "control socket never appeared"

# --- Conditions ---
run start cond-skip.service
run status cond-skip.service
case $out in *"skipped"*"not met"*) ;; *) fail "condition skip not in status: $out" ;; esac
grep -q "Skipping .*cond-skip.service" "$LOG" || fail "skip not logged"
run start cond-neg.service; wait_state cond-neg.service "active (running)"
run start cond-or.service;  wait_state cond-or.service "active (running)"
run start cond-and-fail.service
run status cond-and-fail.service
case $out in *"active (running)"*) fail "AND of conditions should have skipped" ;; esac
run start assert-fail.service
sleep 1
grep -q "assertion failed" "$LOG" || fail "assert failure not logged"
[ "$(grep -c 'Starting.*assert-fail\|assert-fail.service.*[Ss]tart' "$LOG")" -lt 4 ] || fail "failed assert was restarted"

# --- Requisite ---
run start req-user.service
[ "$rc" != 0 ] || fail "Requisite= start succeeded without the unit active"
run status req-dep.service
case $out in *"active (running)"*) fail "Requisite= pulled the unit in" ;; esac
run start req-dep.service; wait_state req-dep.service "active (running)"
run start req-user.service; [ "$rc" = 0 ] || fail "Requisite= start failed with the unit active: $out"
wait_state req-user.service "active (running)"

# --- Conflicts ---
run start conf-a.service; wait_state conf-a.service "active (running)"
run start conf-b.service; [ "$rc" = 0 ] || fail "conf-b start: $out"
wait_state conf-b.service "active (running)"
wait_not_state conf-a.service "active (running)"

# --- BindsTo ---
run start bind-user.service; wait_state bind-user.service "active (running)"
wait_state bind-main.service "active (running)"
run stop bind-main.service
wait_not_state bind-user.service "active (running)"
run start bind-crash-user.service; wait_state bind-crash-user.service "active (running)"
wait_not_state bind-crash-user.service "active (running)"

# --- OnFailure ---
run start fails.service
for _ in $(seq 1 50); do [ -f "$TMP/handled" ] && break; sleep 0.1; done
[ -f "$TMP/handled" ] || fail "OnFailure= handler did not run"

# --- StopWhenUnneeded ---
run start swu-user.service; wait_state swu-user.service "active (running)"
wait_state swu-dep.service "active (running)"
run stop swu-user.service
wait_not_state swu-dep.service "active (running)"

# --- RefuseManual* ---
run start refuse.service; [ "$rc" != 0 ] || fail "RefuseManualStart= allowed a manual start"
case $out in *RefuseManualStart*) ;; *) fail "refusal message: $out" ;; esac
run start refuse-dep.service; wait_state refuse.service "active (running)"
run start refuse-stop.service; wait_state refuse-stop.service "active (running)"
run stop refuse-stop.service; [ "$rc" != 0 ] || fail "RefuseManualStop= allowed a manual stop"
run status refuse-stop.service
case $out in *"active (running)"*) ;; *) fail "unit stopped despite RefuseManualStop=: $out" ;; esac

# --- JobTimeoutSec ---
run start timeout.service
[ "$rc" != 0 ] || fail "JobTimeoutSec= start reported success"
grep -q "timed out (JobTimeoutSec=1)" "$LOG" || fail "job timeout not logged"

# --- StartLimit ---
run start lim-burst.service
sleep 1.5
grep -q "Start limit hit for .*lim-burst" "$LOG" || fail "StartLimitBurst within the interval did not trip"
run start lim-spread.service
sleep 4
if grep -q "Start limit hit for .*lim-spread" "$LOG"; then fail "starts spread beyond the interval hit the limit"; fi
run stop lim-spread.service

# --- RestartPreventExitStatus / SuccessExitStatus ---
run start prevent.service
sleep 1
[ "$(grep -c 'Started.*prevent.service\|Starting.*prevent.service' "$LOG")" -le 2 ] || fail "RestartPreventExitStatus= did not stop restarts"
run start success-range.service
[ "$rc" = 0 ] || fail "SuccessExitStatus=2-5 range: $out"
run start success-sig.service
[ "$rc" = 0 ] || fail "SuccessExitStatus=SIGUSR1: $out"

# --- SendSIGKILL=no ---
run start nokill.service; wait_state nokill.service "active (running)"
sleep 0.5
timeout 3 "$BIN" --control-socket "$SOCK" stop nokill.service >/dev/null 2>&1   # blocks, like systemd: the job waits
sleep 1
NK=$(cat "$TMP/nokill.pid" 2>/dev/null)
if [ -n "$NK" ] && kill -0 "$NK" 2>/dev/null; then
    kill -KILL "$NK" 2>/dev/null
else
    fail "SendSIGKILL=no still killed the process"
fi

# --- StartLimitAction=exit (last: shuts the daemon down) ---
run start lim-action.service
for _ in $(seq 1 60); do kill -0 "$PID" 2>/dev/null || break; sleep 0.1; done
if kill -0 "$PID" 2>/dev/null; then fail "StartLimitAction=exit did not stop the daemon"; fi
PID=
echo "dependencies-failure: ok"
