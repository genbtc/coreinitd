#!/bin/sh
# End-to-end dependency handling: startup order, pull-in, failed Requires=, stop/restart propagation,
# and reverse-order shutdown.
set -eu

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-deps.XXXXXX")
UNITS="$TMP/units"
SOCK="$TMP/control.sock"
LOG="$TMP/daemon.log"
ORDER="$TMP/order.log"
PID=
mkdir -p "$UNITS"

cleanup() {
    if [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null; then
        kill -TERM "$PID" 2>/dev/null || true
        wait "$PID" 2>/dev/null || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM

[ -x "$BIN" ] || { echo "$BIN is missing" >&2; exit 77; }

fail() { echo "FAIL: $*" >&2; echo "--- daemon log" >&2; grep -v "Loaded main\|coreinitd-event" "$LOG" >&2 2>/dev/null || true
         echo "--- order log" >&2; cat "$ORDER" >&2 2>/dev/null || true; exit 1; }

ctl() { COREINITD_SOCKET="$SOCK" "$BIN" "$@"; }

# Helper run by every service (kept in a file: ExecStart= values are length limited).
cat > "$TMP/svc.sh" <<SH
echo start \$1 >> $ORDER
trap "echo term \$1 >> $ORDER; exit 0" TERM
while :; do sleep 0.1; done
SH

# service NAME [extra [Unit] lines...]: logs "start NAME" when it spawns and "term NAME" on SIGTERM
svc() {
    name=$1; shift
    {
        echo "[Unit]"
        for l in "$@"; do echo "$l"; done
        echo "[Service]"
        echo "ExecStart=/bin/sh $TMP/svc.sh $name"
    } > "$UNITS/$name.service"
}

# "start X" is judged by the daemon's own spawn log (the child's echo would race); "term X" by the order log.
line_of() {
    case "$1" in
        start\ *) grep -n "Started .*/${1#start }\.service " "$LOG" | tail -1 | cut -d: -f1 \
                   | awk -v m="${MARK:-0}" '$1 > m' ;;
        # "sig X": order in which the daemon signalled X (runtime stop sends SIGTERM to all affected units back to back)
        sig\ *) grep -n "SIGTERM to .*/${1#sig }\.service " "$LOG" | cut -d: -f1 \
                   | awk -v m="${MARK:-0}" '$1 > m' | head -1 ;;
        stopped\ *) grep -n "\] Stopped .*/${1#stopped }\.service " "$LOG" | tail -1 | cut -d: -f1 \
                   | awk -v m="${MARK:-0}" '$1 > m' ;;
        *) grep -n "^$1\$" "$ORDER" | head -1 | cut -d: -f1 ;;
    esac
}
before() { a=$(line_of "$1"); b=$(line_of "$2"); [ -n "$a" ] && [ -n "$b" ] && [ "$a" -lt "$b" ] \
              || fail "expected '$1' before '$2' (lines ${a:-none}/${b:-none})"; }
absent() { [ -z "$(line_of "$1")" ] || fail "'$1' should not have happened"; }
# after a phase, remember how long the logs are so "start" checks only see newer lines

wait_for() { i=0; while [ $i -lt 50 ]; do [ -n "$(line_of "$1")" ] && return 0; sleep 0.1; i=$((i+1)); done
             fail "timed out waiting for '$1'"; }

# File order is alphabetical-ish (readdir), so use names that disagree with the wanted order.
svc zz-db
svc mm-app "After=zz-db.service" "Requires=zz-db.service"
svc aa-web "After=mm-app.service" "Wants=mm-app.service" "Wants=sockets.target"
svc bb-late "Before=zz-db.service"
svc cc-broken "Requires=nonexistent.service"
svc dd-child "Requires=cc-broken.service" "After=cc-broken.service"
svc ee-part "PartOf=zz-db.service" "After=zz-db.service"
svc ff-optional "Wants=nonexistent.service"
svc gg-pulled
svc hh-puller "Wants=gg-pulled.service" "After=gg-pulled.service"

: > "$ORDER"
"$BIN" --unit-dir "$UNITS" --control-socket "$SOCK" --no-timers --run-for-sec 40 > "$LOG" 2>&1 &
PID=$!
wait_for "start hh-puller"; wait_for "start aa-web"; wait_for "start ee-part"; sleep 0.5

before "start bb-late" "start zz-db"
before "start zz-db" "start mm-app"
before "start mm-app" "start aa-web"
before "start zz-db" "start ee-part"
before "start gg-pulled" "start hh-puller"
wait_for "start ff-optional"            # missing Wants= is not fatal
absent "start cc-broken"                # Requires= on a missing unit
absent "start dd-child"                 # requires the broken unit
grep -q "nonexistent.service: no such unit" "$LOG" || fail "no warning for the missing Requires="

MARK=$(wc -l < "$LOG")
# stop of zz-db propagates to the units that Require it / are PartOf it (not to After-only units)
: > "$ORDER"
ctl stop zz-db.service > /dev/null 2>&1 || fail "stop zz-db failed"
wait_for "stopped zz-db"
wait_for "stopped mm-app"; wait_for "stopped ee-part"
before "sig mm-app" "sig zz-db"       # dependents are signalled before the unit they depend on
before "sig ee-part" "sig zz-db"
absent "stopped gg-pulled"

# manual start of mm-app pulls zz-db back in first (only count spawns logged from here on)
sleep 0.5
: > "$ORDER"
MARK=$(wc -l < "$LOG")
ctl start mm-app.service > /dev/null 2>&1 || fail "start mm-app failed"
wait_for "start mm-app"
before "start zz-db" "start mm-app"
absent "start ff-optional"

# starting a unit whose Requires= is missing is refused
rc=0; ctl start cc-broken.service > /dev/null 2>&1 || rc=$?
[ "$rc" != 0 ] || fail "start of a unit with a missing Requires= should fail"
absent "start cc-broken"

mark=$(wc -l < "$LOG")
# shutdown stops in reverse dependency order: aa-web (needs mm-app) before mm-app before zz-db
: > "$ORDER"
kill -TERM "$PID"; wait "$PID" 2>/dev/null || true; PID=
# each level is signalled only after the previous one has fully exited
MARK=$mark
before "stopped aa-web" "sig mm-app"
before "stopped mm-app" "sig zz-db"

echo "dependency ordering tests passed"
