#!/bin/bash
# Accept=yes: one instance (name@N.service from the template name@.service) per connection,
# client socket as fd 3, %i/%n specifiers, slot reuse (more connections than table slots),
# MaxConnections=, templates are never started directly.
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-accept.XXXXXX")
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
fail() { echo "FAIL: $*" >&2; grep -v "coreinitd-event\|control\]" "$LOG" | tail -40 >&2 2>/dev/null || true; exit 1; }

cat > "$TMP/inst.sh" <<SH
echo "\$1 \$2 \$LISTEN_FDS \$LISTEN_FDNAMES" >> $TMP/instances
exec cat <&3 >&3
SH
cat > "$UNITS/echo.socket" <<EOF2
[Socket]
ListenStream=$TMP/echo.sock
Accept=yes
EOF2
cat > "$UNITS/echo@.service" <<EOF2
[Service]
ExecStart=/bin/sh $TMP/inst.sh %i %n
EOF2
cat > "$UNITS/slow.socket" <<EOF2
[Socket]
ListenStream=$TMP/slow.sock
Accept=yes
MaxConnections=1
EOF2
cat > "$UNITS/slow@.service" <<EOF2
[Service]
ExecStart=/bin/sleep 5
EOF2

"$BIN" --unit-dir "$UNITS" --no-timers --no-control > "$LOG" 2>&1 &
PID=$!

python3 - "$TMP" <<'PY' || exit 1
import socket, sys, time
tmp = sys.argv[1]

def connect(name):
    for _ in range(50):
        try:
            c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            c.connect("%s/%s.sock" % (tmp, name))
            c.settimeout(5)
            return c
        except OSError:
            time.sleep(0.1)
    print("FAIL: cannot connect to %s" % name); sys.exit(1)

# two concurrent connections -> two instances, each echoing its own client
a, b = connect("echo"), connect("echo")
a.sendall(b"alpha"); b.sendall(b"beta")
ra, rb = a.recv(100), b.recv(100)
if (ra, rb) != (b"alpha", b"beta"):
    print("FAIL: wrong echo", ra, rb); sys.exit(1)
a.close(); b.close()

# more connections than the 64 service slots, one after the other: instances must be released
for i in range(80):
    c = connect("echo")
    msg = ("n%d" % i).encode()
    c.sendall(msg)
    if c.recv(100) != msg:
        print("FAIL: connection %d not echoed" % i); sys.exit(1)
    c.close()
    time.sleep(0.02)

# MaxConnections=1: the second connection is closed by the manager while the first is held
first = connect("slow")
time.sleep(0.5)
second = connect("slow")
try:
    data = second.recv(10)
    closed = data == b""
except ConnectionResetError:
    closed = True
except socket.timeout:
    closed = False
if not closed:
    print("FAIL: connection beyond MaxConnections was not closed"); sys.exit(1)
first.close()
PY
[ $? = 0 ] || fail "client script failed"

[ "$(wc -l < "$TMP/instances")" -ge 82 ] || fail "expected at least 82 instances, got $(wc -l < "$TMP/instances")"
head -2 "$TMP/instances" | sort | head -1 | grep -q '^[0-9]* echo@[0-9]*.service 1 connection$' || fail "bad instance line: $(head -2 "$TMP/instances")"
a=$(head -1 "$TMP/instances" | cut -d' ' -f1); b=$(sed -n 2p "$TMP/instances" | cut -d' ' -f1)
[ "$a" != "$b" ] || fail "both connections got the same instance id"
grep -q "MaxConnections=1 reached" "$LOG" || fail "MaxConnections not reported"
grep -q "echo@.service is a template" "$LOG" || fail "template was not skipped at boot"
grep -q "Service table full" "$LOG" && fail "instances are not released"

echo "Accept=yes works"
