#!/bin/bash
# Targets and [Install]: enable/disable/is-enabled round trip, built-in and file targets,
# --target boot closure, runtime start/stop of a target, ignored unknown targets.
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-targets.XXXXXX")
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
[ -x "$BIN" ] || { echo "$BIN is missing" >&2; exit 77; }

fail() { echo "FAIL: $*" >&2; echo "--- daemon log" >&2; grep -v "coreinitd-event" "$LOG" >&2 2>/dev/null || true; exit 1; }
ctl() { COREINITD_SOCKET="$SOCK" "$BIN" "$@"; }
run() { rc=0; out=$(ctl "$@" 2>&1) || rc=$?; }
expect_rc() { want=$1; shift; run "$@"; [ "$rc" = "$want" ] || fail "'coreinitd $*' exited $rc, wanted $want (output: $out)"; }
offline() { rc=0; out=$("$BIN" --unit-dir "$UNITS" "$@" 2>&1) || rc=$?; }
wait_state() {
    i=0
    while [ $i -lt 60 ]; do run status "$1"; case $out in *"$2"*) return 0 ;; esac; sleep 0.1; i=$((i + 1)); done
    fail "$1 never reached '$2' (last status: $out)"
}

for n in alpha beta gamma delta; do
cat > "$UNITS/$n.service" <<EOF2
[Unit]
After=basic.target
Requires=network.target
[Service]
ExecStart=/bin/sleep 30
[Install]
WantedBy=multi.target
EOF2
done
# gamma is not wanted by anything; delta is only required by other.target
sed -i '/^WantedBy=/d' "$UNITS/gamma.service"
sed -i 's/^WantedBy=multi.target/RequiredBy=other.target/' "$UNITS/delta.service"

cat > "$UNITS/multi.target" <<EOF2
[Unit]
Description=test target
EOF2
cat > "$UNITS/other.target" <<EOF2
[Unit]
Wants=multi.target
After=multi.target
EOF2

# 1. enable / is-enabled / disable
offline is-enabled alpha;           [ "$rc" = 1 ] && [ "$out" = disabled ] || fail "alpha should start disabled: rc=$rc $out"
offline enable alpha beta;          [ "$rc" = 0 ] || fail "enable failed: $out"
[ -L "$UNITS/multi.target.wants/alpha.service" ] || fail "alpha link missing"
[ "$(readlink "$UNITS/multi.target.wants/beta.service")" = "../beta.service" ] || fail "link target wrong"
offline is-enabled alpha beta;      [ "$rc" = 0 ] && [ "$out" = enabled ] || fail "alpha/beta should be enabled: rc=$rc $out"
offline enable delta;               [ -L "$UNITS/other.target.requires/delta.service" ] || fail "RequiredBy link missing"
offline enable gamma;               case $out in *"nothing to enable"*) ;; *) fail "gamma has no [Install]: $out" ;; esac
offline enable alpha;               [ "$rc" = 0 ] || fail "enable must be idempotent: $out"
offline enable ../etc/passwd;       [ "$rc" != 0 ] || fail "path separators must be rejected"
offline disable beta;               [ ! -e "$UNITS/multi.target.wants/beta.service" ] || fail "disable left the link"
offline is-enabled beta;            [ "$rc" = 1 ] || fail "beta should be disabled"
offline enable beta

# 2. boot to a target: only its closure starts (alpha, beta via multi.target.wants; delta via other.target.requires)
"$BIN" --unit-dir "$UNITS" --control-socket "$SOCK" --no-timers --no-sockets --target other.target \
    > "$LOG" 2>&1 &
PID=$!
i=0; while [ ! -S "$SOCK" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
[ -S "$SOCK" ] || fail "control socket did not appear"
wait_state alpha.service "active (running)"
wait_state beta.service "active (running)"
wait_state delta.service "active (running)"
wait_state multi.target "active"
wait_state other.target "active"
run status gamma.service
case $out in *"inactive (never started)"*|*"never started"*) ;; *) fail "gamma is outside the closure and must not run: $out" ;; esac

# 3. runtime: stop and start a target
expect_rc 0 stop other.target
run status other.target;  case $out in *"inactive (dead)"*) ;; *) fail "other.target should be inactive: $out" ;; esac
expect_rc 0 start other.target
run status other.target;  case $out in *"Active: active"*) ;; *) fail "other.target should be active again: $out" ;; esac
expect_rc 0 start gamma
wait_state gamma.service "active (running)"

kill -TERM "$PID"; wait "$PID" 2>/dev/null; PID=

# 4. built-in target + missing target
"$BIN" --unit-dir "$UNITS" --no-control --no-timers --no-sockets --target nonexistent.target > "$LOG" 2>&1
[ $? -ne 0 ] || fail "--target nonexistent.target should fail"
grep -q "no such target" "$LOG" || fail "missing target not reported"
"$BIN" --unit-dir "$UNITS" --list-units 2>&1 | grep -q "multi.target" || fail "multi.target not listed"

mkdir "$TMP/units2"
cat > "$TMP/units2/solo.service" <<EOF2
[Unit]
After=basic.target
[Service]
ExecStart=/bin/sleep 30
[Install]
WantedBy=default.target
EOF2
"$BIN" --unit-dir "$TMP/units2" enable solo > /dev/null
[ -L "$TMP/units2/default.target.wants/solo.service" ] || fail "default.target.wants link missing"
"$BIN" --unit-dir "$TMP/units2" --control-socket "$SOCK" --no-timers --no-sockets --run-for-sec 3 > "$LOG" 2>&1 &
PID=$!
i=0; while [ ! -S "$SOCK" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
wait_state solo.service "active (running)"      # default.target is not a file: legacy boot starts every service
expect_rc 0 start default.target
run status default.target; case $out in *"Active: active"*) ;; *) fail "built-in default.target should be active: $out" ;; esac
wait "$PID"; PID=

echo "targets and WantedBy= work"
