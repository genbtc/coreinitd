#!/bin/bash
# Socket units: ExecStartPre= before the socket exists, ExecStopPost= after it is closed,
# and a failing ExecStartPre= means the socket is not created.
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-sockexec.XXXXXX")
UNITS="$TMP/units"; LOG="$TMP/daemon.log"; ORDER="$TMP/order"
mkdir -p "$UNITS"; : > "$ORDER"
trap 'rm -rf "$TMP"' EXIT INT TERM
[ -x "$BIN" ] || { echo "$BIN is missing" >&2; exit 77; }
fail() { echo "FAIL: $*" >&2; cat "$LOG" >&2 2>/dev/null; echo "--- order" >&2; cat "$ORDER" >&2; exit 1; }

cat > "$UNITS/good.socket" <<EOF2
[Socket]
ListenStream=$TMP/good.sock
ExecStartPre=/bin/sh -c 'if [ -S $TMP/good.sock ]; then echo pre-saw-socket >> $ORDER; else echo pre >> $ORDER; fi'
ExecStopPost=/bin/sh -c 'if [ -S $TMP/good.sock ]; then echo post-saw-socket >> $ORDER; else echo post >> $ORDER; fi'
EOF2
cat > "$UNITS/bad.socket" <<EOF2
[Socket]
ListenStream=$TMP/bad.sock
ExecStartPre=/bin/false
EOF2

"$BIN" --unit-dir "$UNITS" --no-timers --run-for-sec 2 > "$LOG" 2>&1 &
PID=$!
i=0; while [ ! -S "$TMP/good.sock" ] && [ $i -lt 30 ]; do sleep 0.1; i=$((i + 1)); done
[ -S "$TMP/good.sock" ] || fail "good.socket was not created"
[ ! -e "$TMP/bad.sock" ] || fail "bad.socket should not exist after a failed ExecStartPre="
wait "$PID"
[ "$(tr '\n' ' ' < "$ORDER")" = "pre post " ] || fail "unexpected hook order: $(tr '\n' ' ' < "$ORDER")"
echo "socket ExecStartPre/ExecStopPost work"
