#!/bin/bash
# 0.30 timers: OnActiveSec=, OnStartupSec=, OnCalendar=, OnUnitActiveSec=, OnUnitInactiveSec=, several
# triggers per timer, Persistent= catch-up, RandomizedDelaySec=, invalid values.
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-timers.XXXXXX")
UNITS="$TMP/units"; LOG="$TMP/daemon.log"; OUT="$TMP/out"
mkdir -p "$UNITS" "$OUT"
trap 'rm -rf "$TMP"' EXIT INT TERM
[ -x "$BIN" ] || { echo "binary missing" >&2; exit 77; }
fail() { echo "FAIL: $*" >&2; tail -50 "$LOG" >&2 2>/dev/null || true; exit 1; }

now_ms() { echo $(( $(date +%s%N) / 1000000 )); }
# unit NAME "[Timer] lines" ["[Service] lines"]: a service that logs its start/end times
unit() {
    local n=$1
    printf '[Service]\nExecStart=/bin/sh -c '"'"'date +%%s%%N >> %s/%s.start; %s date +%%s%%N >> %s/%s.end'"'"'\n%b\n' \
        "$OUT" "$n" "${4:-}" "$OUT" "$n" "${3:-}" > "$UNITS/$n.service"
    printf '[Timer]\n%b\n' "$2" > "$UNITS/$n.timer"
}
runs() { [ -f "$OUT/$1.start" ] && wc -l < "$OUT/$1.start" || echo 0; }

export COREINITD_DIR_PREFIX="$TMP/fs"
HOUR_AGO=$(( $(date +%s) - 7200 ))
mkdir -p "$TMP/fs/var/lib/coreinitd/timers"
echo "$HOUR_AGO" > "$TMP/fs/var/lib/coreinitd/timers/persist.timer.stamp"
echo "$HOUR_AGO" > "$TMP/fs/var/lib/coreinitd/timers/nopersist.timer.stamp"

unit active "OnActiveSec=1s"
unit multi "OnActiveSec=1s\nOnActiveSec=2s"
unit startup "OnStartupSec=1s"
unit cal "OnCalendar=*-*-* *:*:*\nAccuracySec=100ms"
unit cal2 "OnCalendar=*:*:0/2 UTC\nAccuracySec=100ms"
unit inactive "OnActiveSec=500ms\nOnUnitInactiveSec=1s" "" "sleep 0.5;"
unit unitactive "OnActiveSec=500ms\nOnUnitActiveSec=1s\nAccuracySec=10ms"
unit persist "OnCalendar=hourly\nPersistent=yes"
unit nopersist "OnCalendar=hourly"
unit random "OnActiveSec=1s\nRandomizedDelaySec=2s"
unit bad "OnCalendar=not a calendar\nOnActiveSec=bogus"
unit mixedbad "OnCalendar=garbage\nOnActiveSec=1s"
unit never "OnCalendar=*-02-31 00:00 UTC"

START=$(now_ms)
"$BIN" --unit-dir "$UNITS" --no-sockets --no-services --no-control --run-for-sec 6 > "$LOG" 2>&1
RC=$?
[ $RC = 0 ] || fail "daemon exited $RC"

[ "$(runs active)" = 1 ] || fail "OnActiveSec=1s ran $(runs active) time(s)"
t=$(( $(head -1 "$OUT/active.start") / 1000000 - START ))
[ "$t" -ge 900 ] && [ "$t" -le 3500 ] || fail "OnActiveSec=1s fired after ${t}ms"
[ "$(runs multi)" = 2 ] || fail "two OnActiveSec= triggers ran $(runs multi) time(s)"
[ "$(runs startup)" = 1 ] || fail "OnStartupSec=1s ran $(runs startup) time(s)"
[ "$(runs cal)" -ge 3 ] || fail "OnCalendar every second ran $(runs cal) time(s)"
c2=$(runs cal2); [ "$c2" -ge 1 ] && [ "$c2" -le 4 ] || fail "OnCalendar=*:*:0/2 UTC ran $c2 time(s)"
# every even second only
while read -r ns; do
    s=$(( (ns / 1000000000) % 2 ))
    [ "$s" = 0 ] || fail "OnCalendar=*:*:0/2 fired on an odd second ($ns)"
done < "$OUT/cal2.start"

# OnUnitInactiveSec: the next run starts >= 1s after the previous one ended
[ "$(runs inactive)" -ge 2 ] || fail "OnUnitInactiveSec= ran $(runs inactive) time(s)"
e1=$(sed -n 1p "$OUT/inactive.end"); s2=$(sed -n 2p "$OUT/inactive.start")
gap=$(( (s2 - e1) / 1000000 ))
[ "$gap" -ge 900 ] || fail "OnUnitInactiveSec=1s restarted only ${gap}ms after the end"
# OnUnitActiveSec: a steady 1s between starts
[ "$(runs unitactive)" -ge 3 ] || fail "OnUnitActiveSec= ran $(runs unitactive) time(s)"
d=$(( ($(sed -n 2p "$OUT/unitactive.start") - $(sed -n 1p "$OUT/unitactive.start")) / 1000000 ))
[ "$d" -ge 900 ] && [ "$d" -le 1400 ] || fail "OnUnitActiveSec=1s period was ${d}ms"

# Persistent
[ "$(runs persist)" = 1 ] || fail "Persistent=yes did not catch up the missed elapse ($(runs persist) runs)"
[ "$(runs nopersist)" = 0 ] || fail "a timer without Persistent= caught up"
[ "$(cat "$TMP/fs/var/lib/coreinitd/timers/persist.timer.stamp")" -gt "$HOUR_AGO" ] || fail "stamp was not updated"

# RandomizedDelaySec=
r=$(runs random)
if [ "$r" = 1 ]; then
    t=$(( $(head -1 "$OUT/random.start") / 1000000 - START ))
    [ "$t" -ge 900 ] || fail "RandomizedDelaySec= fired early (${t}ms)"
fi

# invalid / empty
[ "$(runs bad)" = 0 ] || fail "a timer with only invalid triggers ran"
grep -q "Skipping .*bad.timer" "$LOG" || fail "timer with no valid triggers not reported"
grep -q "ignoring invalid OnCalendar=garbage" "$LOG" || fail "invalid OnCalendar= not reported"
[ "$(runs mixedbad)" = 1 ] || fail "valid trigger next to an invalid one did not work"
[ "$(runs never)" = 0 ] || fail "impossible calendar date ran"
echo "timers: ok"
