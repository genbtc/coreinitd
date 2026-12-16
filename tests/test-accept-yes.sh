#!/bin/bash
# Accept=yes: one instance (name@N.service from the template name@.service) per connection,
# client socket as fd 3, %i/%n specifiers, slot reuse (more connections than table slots),
# MaxConnections=, templates are never started directly; instances go through the job engine
# (Requires=/After= of the template), show up in status, stop in order at shutdown, Restart= is
# ignored, REMOTE_ADDR/REMOTE_PORT for TCP peers; and `start name@inst` works for any template.
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-accept.XXXXXX")
UNITS="$TMP/units"; LOG="$TMP/daemon.log"; SOCK="$TMP/control.sock"
ctl() { COREINITD_SOCKET="$SOCK" "$BIN" "$@"; }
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

# ordering: the instance must start only after dep.service (slow oneshot) is done
cat > "$UNITS/dep.service" <<EOF2
[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh -c 'sleep 1.5; echo ready > $TMP/dep.ok'
EOF2
cat > "$TMP/ord.sh" <<SH
if [ -f $TMP/dep.ok ]; then echo ordered > $TMP/ord.seen; else echo missing > $TMP/ord.seen; fi
exec cat <&3 >&3
SH
cat > "$UNITS/ord.socket" <<EOF2
[Socket]
ListenStream=$TMP/ord.sock
Accept=yes
EOF2
cat > "$UNITS/ord@.service" <<EOF2
[Unit]
Requires=dep.service
After=dep.service
[Service]
ExecStart=/bin/sh $TMP/ord.sh
Restart=always
EOF2
# TCP peer environment
cat > "$TMP/tcp.sh" <<SH
echo "\$REMOTE_ADDR \$REMOTE_PORT" > $TMP/remote
exec cat <&3 >&3
SH
TCPPORT=$(python3 -c "import socket; s=socket.socket(); s.bind(('127.0.0.1',0)); print(s.getsockname()[1])")
cat > "$UNITS/tcp.socket" <<EOF2
[Socket]
ListenStream=127.0.0.1:$TCPPORT
Accept=yes
EOF2
cat > "$UNITS/tcp@.service" <<EOF2
[Service]
ExecStart=/bin/sh $TMP/tcp.sh
EOF2
# generic template, started by name
cat > "$UNITS/gen@.service" <<EOF2
[Service]
ExecStart=/bin/sh -c 'echo "%i" > $TMP/gen.%i; exec sleep 30'
EOF2

"$BIN" --unit-dir "$UNITS" --control-socket "$SOCK" --no-timers > "$LOG" 2>&1 &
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

# connect immediately: the instance waits for dep.service
o = connect("ord")
o.sendall(b"ordered?")
if o.recv(100) != b"ordered?":
    print("FAIL: ord instance did not echo"); sys.exit(1)
o.close()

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

[ "$(cat "$TMP/ord.seen" 2>/dev/null)" = ordered ] || fail "instance started before its template's Requires=/After= dependency"
grep -q "Restart=always is ignored for Accept=yes" "$LOG" || fail "Restart= on an instance was not reported"

[ "$(wc -l < "$TMP/instances")" -ge 82 ] || fail "expected at least 82 instances, got $(wc -l < "$TMP/instances")"
head -2 "$TMP/instances" | sort | head -1 | grep -q '^[0-9]* echo@[0-9]*.service 1 connection$' || fail "bad instance line: $(head -2 "$TMP/instances")"
a=$(head -1 "$TMP/instances" | cut -d' ' -f1); b=$(sed -n 2p "$TMP/instances" | cut -d' ' -f1)
[ "$a" != "$b" ] || fail "both connections got the same instance id"
grep -q "MaxConnections=1 reached" "$LOG" || fail "MaxConnections not reported"
grep -q "echo@.service is a template" "$LOG" || fail "template was not skipped at boot"
grep -q "Service table full" "$LOG" && fail "instances are not released"

# status lists live instances; templates cannot be started; generic instances start/stop by name
python3 - "$TMP" <<'PY' &
import socket, sys, time
c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
c.connect("%s/slow.sock" % sys.argv[1])
time.sleep(4)
PY
HOLD=$!
sleep 1
out=$(ctl status 2>&1); echo "$out" | grep -q 'slow@[0-9]*.service.*active' || fail "instance missing from status: $out"
wait "$HOLD" 2>/dev/null

rc=0; out=$(ctl start 'gen@.service' 2>&1) || rc=$?
[ "$rc" != 0 ] || fail "starting a template directly succeeded: $out"
rc=0; out=$(ctl start gen@one 2>&1) || rc=$?
[ "$rc" = 0 ] || fail "start gen@one failed ($rc): $out"
[ "$(cat "$TMP/gen.one" 2>/dev/null)" = one ] || fail "%i not expanded for gen@one"
out=$(ctl status gen@one 2>&1); echo "$out" | grep -qi 'active' || fail "gen@one not active: $out"
ctl stop gen@one >/dev/null 2>&1 || fail "stop gen@one failed"
out=$(ctl status 2>&1); echo "$out" | grep -q 'gen@one.service' && fail "stopped instance still listed: $out"
rc=0; out=$(ctl start nosuch@x 2>&1) || rc=$?
[ "$rc" != 0 ] || fail "instance of a missing template started"

# TCP peers get REMOTE_ADDR / REMOTE_PORT
python3 -c "
import socket, sys
s = socket.create_connection(('127.0.0.1', $TCPPORT), 5); s.sendall(b'x'); s.settimeout(5)
sys.exit(0 if s.recv(1) == b'x' else 1)" || fail "tcp instance did not echo"
grep -q '^127.0.0.1 [0-9][0-9]*$' "$TMP/remote" 2>/dev/null || fail "REMOTE_ADDR/REMOTE_PORT not set: $(cat "$TMP/remote" 2>/dev/null)"

# graceful shutdown stops a running instance before the service it requires
python3 - "$TMP" <<'PY' &
import socket, sys, time
c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
c.connect("%s/ord.sock" % sys.argv[1])
time.sleep(8)
PY
HOLD=$!
sleep 1
out=$(ctl status 2>&1); echo "$out" | grep -q 'ord@[0-9]*.service' || fail "running ord instance not listed: $out"
kill -TERM "$PID"; wait "$PID" 2>/dev/null; PID=
kill "$HOLD" 2>/dev/null; wait "$HOLD" 2>/dev/null
i=$(grep -n 'Stopped [^ ]*ord@[0-9]*.service' "$LOG" | tail -1 | cut -d: -f1)
d=$(grep -n 'Stopped [^ ]*dep.service' "$LOG" | tail -1 | cut -d: -f1)
[ -n "$i" ] && [ -n "$d" ] && [ "$i" -lt "$d" ] || fail "shutdown did not stop the instance before dep.service (instance line '$i', dep line '$d')"

echo "Accept=yes works"
