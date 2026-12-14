#!/bin/bash
# Socket activation with descriptor passing (LISTEN_FDS): two sockets -> one service,
# LISTEN_PID/LISTEN_FDS/LISTEN_FDNAMES, the service accepts itself, the manager stops watching
# while it runs and re-arms when it has exited.
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-listenfds.XXXXXX")
UNITS="$TMP/units"; LOG="$TMP/daemon.log"
PID=
mkdir -p "$UNITS"
cleanup() {
    if [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null; then
        kill -TERM "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM
[ -x "$BIN" ] && command -v python3 >/dev/null || { echo "binary or python3 missing" >&2; exit 77; }
fail() { echo "FAIL: $*" >&2; grep -v "coreinitd-event\|control\]" "$LOG" >&2 2>/dev/null || true; exit 1; }

cat > "$TMP/server.py" <<PY
import os, select, socket, sys
n = int(os.environ["LISTEN_FDS"])
with open("$TMP/env", "a") as f:
    f.write("%s %s %s %s\n" % (os.environ["LISTEN_PID"], os.getpid(), n, os.environ["LISTEN_FDNAMES"]))
names = os.environ["LISTEN_FDNAMES"].split(":")
socks = [socket.socket(fileno=3 + i) for i in range(n)]
while True:
    r, _, _ = select.select(socks, [], [], 1.5)
    if not r:
        break                      # idle: exit, the manager must take over the sockets again
    for s in r:
        c, _ = s.accept()
        data = c.recv(100)
        c.sendall(names[socks.index(s)].encode() + b":" + data)
        c.close()
PY
cat > "$UNITS/echo.socket" <<EOF2
[Socket]
ListenStream=$TMP/echo.sock
FileDescriptorName=primary
EOF2
cat > "$UNITS/echo2.socket" <<EOF2
[Socket]
ListenStream=$TMP/echo2.sock
Service=echo.service
FileDescriptorName=second
EOF2
cat > "$UNITS/echo.service" <<EOF2
[Service]
Socket=echo.socket
ExecStart=/usr/bin/env python3 $TMP/server.py
EOF2

"$BIN" --unit-dir "$UNITS" --no-timers --no-control > "$LOG" 2>&1 &
PID=$!

ask() {   # ask SOCKET MESSAGE -> reply on stdout
python3 - "$1" "$2" <<'PY'
import socket, sys, time
path, msg = sys.argv[1], sys.argv[2]
for _ in range(50):
    try:
        c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        c.connect(path)
        break
    except OSError:
        time.sleep(0.1)
else:
    sys.exit(1)
c.settimeout(5)
c.sendall(msg.encode())
sys.stdout.write(c.recv(100).decode())
PY
}

# 1. first client activates the service and is served over the inherited socket
[ "$(ask "$TMP/echo.sock" hello)" = "primary:hello" ] || fail "no answer on the first socket"
[ "$(ask "$TMP/echo2.sock" world)" = "second:world" ] || fail "no answer on the second socket"
read -r lpid spid nfds names < "$TMP/env"
[ "$lpid" = "$spid" ] || fail "LISTEN_PID ($lpid) is not the service's pid ($spid)"
[ "$nfds" = 2 ] && [ "$names" = "primary:second" ] || fail "unexpected LISTEN_FDS/LISTEN_FDNAMES: $nfds $names"
[ "$(grep -c 'Activity on' "$LOG")" = 1 ] || fail "the sockets must not be watched while the service runs"

# 2. the service goes idle and exits; the manager listens again and starts it for the next client
sleep 2.5
[ "$(ask "$TMP/echo.sock" again)" = "primary:again" ] || fail "no answer after the service exited"
[ "$(wc -l < "$TMP/env")" = 2 ] || fail "the service should have been started twice"
[ "$(grep -c 'Activity on' "$LOG")" = 2 ] || fail "expected a second activation"

echo "LISTEN_FDS socket activation works"
