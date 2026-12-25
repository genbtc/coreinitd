#!/bin/bash
# 0.31 logging: StandardOutput=/StandardError= journal|syslog(+console), SyslogIdentifier=, SyslogLevel=,
# SyslogFacility=, SyslogLevelPrefix=, LogLevelMax=, StandardInput=data|tty, StandardInputText/Data=.
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-logging.XXXXXX")
UNITS="$TMP/units"; SOCK="$TMP/control.sock"; LOG="$TMP/daemon.log"; OUT="$TMP/out"
PID=; SYSPID=
mkdir -p "$UNITS" "$OUT"
cleanup() {
    for p in "$PID" "$SYSPID"; do
        if [ -n "${p:-}" ] && kill -0 "$p" 2>/dev/null; then kill -TERM "$p" 2>/dev/null || true; wait "$p" 2>/dev/null || true; fi
    done
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM
[ -x "$BIN" ] && command -v python3 >/dev/null || { echo "binary or python3 missing" >&2; exit 77; }
fail() { echo "FAIL: $*" >&2; grep -v "Request: status" "$LOG" | tail -30 >&2 2>/dev/null || true; exit 1; }
ctl() { COREINITD_SOCKET="$SOCK" "$BIN" "$@"; }
waitfor() { local i=0; while [ $i -lt 50 ]; do grep -q "$2" "$1" 2>/dev/null && return 0; sleep 0.1; i=$((i + 1)); done; return 1; }

export COREINITD_DIR_PREFIX="$TMP/fs"
export COREINITD_SYSLOG_SOCKET="$TMP/syslog.sock"
LOGDIR="$TMP/fs/var/log/coreinitd"

# a fake syslog daemon: appends every datagram to a file
python3 - "$COREINITD_SYSLOG_SOCKET" "$OUT/syslog" <<'PY' &
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM); s.bind(sys.argv[1])
with open(sys.argv[2], "ab", buffering=0) as f:
    while True:
        f.write(s.recv(9000) + b"\n")
PY
SYSPID=$!
for _ in $(seq 1 30); do [ -S "$COREINITD_SYSLOG_SOCKET" ] && break; sleep 0.1; done

svc() { printf '[Service]\nType=oneshot\n%b\n' "$2" > "$UNITS/$1.service"; }

svc plainlog "StandardOutput=journal\nStandardError=journal\nExecStart=/bin/sh -c 'echo to-stdout; echo to-stderr >&2; echo \"<3>an error\"; printf no-newline'"
svc named "SyslogIdentifier=myid\nStandardOutput=journal\nExecStartPre=/bin/echo from-pre\nExecStart=/bin/echo hello-named"
svc limited "SyslogIdentifier=limited\nLogLevelMax=warning\nStandardOutput=journal\nExecStart=/bin/sh -c 'echo \"<7>debug-line\"; echo \"<4>warn-line\"; echo \"<2>crit-line\"; echo plain-info'"
svc noprefix "SyslogIdentifier=noprefix\nSyslogLevelPrefix=no\nStandardOutput=journal\nExecStart=/bin/echo '<3>keep-the-prefix'"
svc sys "SyslogIdentifier=sysid\nSyslogFacility=local3\nSyslogLevel=notice\nStandardOutput=syslog\nExecStart=/bin/sh -c 'echo plain-syslog; echo \"<3>err-syslog\"'"
svc console "SyslogIdentifier=consoleid\nStandardOutput=journal+console\nExecStart=/bin/echo also-on-console"
svc data "StandardInput=data\nStandardInputText=hello\nStandardInputText=wor\\\\tld\nStandardInputData=YjY0IQ==\nStandardOutput=truncate:$OUT/data\nExecStart=/bin/cat"
: > "$TMP/tty"; : > "$TMP/ttyout"
svc tty "StandardInput=tty\nStandardOutput=tty\nTTYPath=$TMP/ttyout\nExecStart=/bin/echo to-the-tty"

"$BIN" --unit-dir "$UNITS" --control-socket "$SOCK" --no-timers --no-sockets --no-services > "$LOG" 2>&1 &
PID=$!
for _ in $(seq 1 50); do [ -S "$SOCK" ] && break; sleep 0.1; done
[ -S "$SOCK" ] || fail "control socket never appeared"

for u in plainlog named limited noprefix sys console data tty; do ctl start $u.service >/dev/null 2>&1 || fail "$u.service did not run"; done

# --- journal ---
F="$LOGDIR/plainlog.log"
waitfor "$F" "no-newline" || fail "plainlog.log never completed (partial line not flushed?): $(cat "$F" 2>/dev/null)"
grep -Eq '^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9:]{8}[+-][0-9]{4} plainlog: to-stdout$' "$F" || fail "stdout line / timestamp format: $(cat "$F")"
grep -q ' plainlog: to-stderr$' "$F" || fail "stderr is not captured"
grep -q ' plainlog: an error$' "$F" || fail "<3> prefix not stripped"
grep -q ' plainlog: no-newline$' "$F" || fail "unterminated last line lost"
grep -q "^to-stdout$" "$LOG" && fail "captured output leaked to coreinitd's stderr"
ctl start plainlog.service >/dev/null 2>&1
for _ in $(seq 1 50); do [ "$(grep -c ' plainlog: to-stdout$' "$F")" = 2 ] && break; sleep 0.1; done
[ "$(grep -c ' plainlog: to-stdout$' "$F")" = 2 ] || fail "second run was not captured"

waitfor "$LOGDIR/myid.log" "hello-named" || fail "SyslogIdentifier= log missing"
grep -q ' myid: from-pre$' "$LOGDIR/myid.log" || fail "ExecStartPre output not captured"

waitfor "$LOGDIR/limited.log" "plain-info" 2 && fail "LogLevelMax=warning let an info line through"
grep -q 'warn-line' "$LOGDIR/limited.log" && grep -q 'crit-line' "$LOGDIR/limited.log" || fail "LogLevelMax dropped too much: $(cat "$LOGDIR/limited.log" 2>/dev/null)"
grep -q 'debug-line\|plain-info' "$LOGDIR/limited.log" && fail "LogLevelMax=warning kept debug/info lines"

waitfor "$LOGDIR/noprefix.log" "keep-the-prefix" || fail "noprefix log missing"
grep -q ' noprefix: <3>keep-the-prefix$' "$LOGDIR/noprefix.log" || fail "SyslogLevelPrefix=no stripped the prefix: $(cat "$LOGDIR/noprefix.log")"

# --- syslog ---
waitfor "$OUT/syslog" "err-syslog" || fail "nothing reached the syslog socket"
grep -Eq '^<157>[A-Z][a-z]{2} [ 0-9][0-9] [0-9:]{8} sysid: plain-syslog$' "$OUT/syslog" || fail "syslog priority (local3.notice = 157) / format: $(cat "$OUT/syslog")"
grep -Eq '^<155>.* sysid: err-syslog$' "$OUT/syslog" || fail "syslog <3> prefix (local3.err = 155): $(cat "$OUT/syslog")"
[ ! -e "$LOGDIR/sysid.log" ] || fail "syslog output also went to a file"

# --- +console ---
waitfor "$LOG" "consoleid: also-on-console" || fail "+console did not reach coreinitd's stderr"
grep -q ' consoleid: also-on-console$' "$LOGDIR/consoleid.log" || fail "+console skipped the log file"

# --- StandardInput=data / tty ---
waitfor "$OUT/data" "b64!" || fail "StandardInput=data: $(cat "$OUT/data" 2>/dev/null)"
[ "$(cat "$OUT/data")" = "hello
wor	ld
b64!" ] || fail "StandardInputText=/Data= content: $(cat -A "$OUT/data")"
[ "$(cat "$TMP/ttyout")" = "to-the-tty" ] || fail "StandardOutput=tty / TTYPath=: $(cat "$TMP/ttyout")"
echo "logging: ok"
