#!/bin/bash
# 0.30 sockets: several Listen*= per unit, ListenDatagram= (UNIX + UDP), ListenSequentialPacket=,
# ListenFIFO=, ListenNetlink=, IPv6, bare ports, SocketMode=/SocketUser=/SocketGroup=, Symlinks=,
# RemoveOnStop=, Backlog=/KeepAlive=/NoDelay=/ReusePort=/BindIPv6Only=, MaxConnectionsPerSource=.
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-sockets.XXXXXX")
chmod 755 "$TMP"
UNITS="$TMP/units"; LOG="$TMP/daemon.log"; OUT="$TMP/out"
PID=
mkdir -p "$UNITS" "$OUT"
cleanup() {
    if [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null; then
        kill -TERM "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM
[ -x "$BIN" ] && command -v python3 >/dev/null || { echo "binary or python3 missing" >&2; exit 77; }
fail() { echo "FAIL: $*" >&2; grep -v "coreinitd-event\|control\]" "$LOG" | tail -50 >&2 2>/dev/null || true; exit 1; }
waitfor() {   # waitfor FILE [SECONDS]
    local i=0 n=$(( ${2:-5} * 10 ))
    while [ $i -lt $n ]; do [ -s "$1" ] && return 0; sleep 0.1; i=$((i + 1)); done
    return 1
}
freeport() { python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])'; }
HAVE6=0
python3 -c 'import socket; s=socket.socket(socket.AF_INET6); s.bind(("::1",0))' 2>/dev/null && HAVE6=1

# A service that records what it was given: LISTEN_FDS, the names, and one read from each fd.
cat > "$TMP/inspect.py" <<'PY'
import os, socket, sys, select
out = sys.argv[1]
n = int(os.environ.get("LISTEN_FDS", "0"))
lines = [f"fds={n}", f"names={os.environ.get('LISTEN_FDNAMES','')}"]
for fd in range(3, 3 + n):
    try:
        s = socket.socket(fileno=fd)
        t = s.type & 0xf
        fam = s.family.name
        info = f"fd{fd}={fam}/{socket.SocketKind(t).name}"
        if s.family in (socket.AF_INET, socket.AF_INET6) and t == socket.SOCK_STREAM:
            info += f" keepalive={s.getsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE)}"
            info += f" nodelay={s.getsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY)}"
            info += f" reuseport={s.getsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT)}"
            if s.family == socket.AF_INET6:
                info += f" v6only={s.getsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY)}"
        if t in (socket.SOCK_DGRAM, socket.SOCK_RAW):
            r, _, _ = select.select([s], [], [], 2)
            if r and t == socket.SOCK_DGRAM:
                info += " data=" + s.recv(100).decode()
        lines.append(info)
        s.detach()
    except OSError as e:
        # a FIFO is not a socket: read from it
        try:
            r, _, _ = select.select([fd], [], [], 2)
            data = os.read(fd, 100).decode().strip() if r else ""
            lines.append(f"fd{fd}=fifo data={data}")
        except OSError as e2:
            lines.append(f"fd{fd}=error {e2}")
open(out, "w").write("\n".join(lines) + "\n")
PY
svc() {   # svc NAME : a service that inspects its fds into $OUT/NAME
    printf '[Service]\nExecStart=/usr/bin/env python3 %s %s/%s\n' "$TMP/inspect.py" "$OUT" "$1" > "$UNITS/$1.service"
}

UPORT=$(freeport); TPORT=$(freeport); T6PORT=$(freeport); BPORT=$(freeport); KPORT=$(freeport)
ME_UID=$(id -u); ME_GID=$(id -g)

# 1. several listeners in one unit, one datagram activates, everything is passed on
cat > "$UNITS/multi.socket" <<EOF
[Socket]
ListenStream=$TMP/multi.stream
ListenDatagram=$TMP/multi.dgram
ListenFIFO=$TMP/multi.fifo
ListenSequentialPacket=$TMP/multi.seq
SocketMode=0600
FileDescriptorName=mine
EOF
svc multi

# 2. FIFO activation with RemoveOnStop=yes / without it; Symlinks=
cat > "$UNITS/fifo.socket" <<EOF
[Socket]
ListenFIFO=$TMP/fifo.pipe
RemoveOnStop=yes
EOF
svc fifo
cat > "$UNITS/keep.socket" <<EOF
[Socket]
ListenFIFO=$TMP/keep.pipe
EOF
svc keep
cat > "$UNITS/link.socket" <<EOF
[Socket]
ListenStream=$TMP/link.sock
Symlinks=$TMP/link-a.sock $TMP/link-b.sock
RemoveOnStop=yes
SocketUser=$ME_UID
SocketGroup=$ME_GID
SocketMode=0640
EOF
svc link

# 3. UDP
cat > "$UNITS/udp.socket" <<EOF
[Socket]
ListenDatagram=127.0.0.1:$UPORT
EOF
svc udp

# 4. TCP options, IPv6, bare port
cat > "$UNITS/opts.socket" <<EOF
[Socket]
ListenStream=127.0.0.1:$TPORT
Backlog=7
KeepAlive=yes
NoDelay=yes
ReusePort=yes
EOF
svc opts
if [ $HAVE6 = 1 ]; then
cat > "$UNITS/six.socket" <<EOF
[Socket]
ListenStream=[::1]:$T6PORT
BindIPv6Only=ipv6-only
EOF
svc six
fi
cat > "$UNITS/bare.socket" <<EOF
[Socket]
ListenStream=$BPORT
EOF
svc bare

# 5. netlink (may be unavailable in a sandbox: only checked when the listener opened)
cat > "$UNITS/nl.socket" <<EOF
[Socket]
ListenNetlink=route 0
EOF
svc nl

# 6. MaxConnectionsPerSource=
cat > "$UNITS/per.socket" <<EOF
[Socket]
ListenStream=$TMP/per.sock
Accept=yes
MaxConnectionsPerSource=1
EOF
printf '[Service]\nExecStart=/bin/sleep 5\n' > "$UNITS/per@.service"

# 7. an invalid mode must not leave a half configured listener
cat > "$UNITS/badmode.socket" <<EOF
[Socket]
ListenStream=$TMP/badmode.sock
SocketMode=banana
EOF
svc badmode

"$BIN" --unit-dir "$UNITS" --no-timers --no-services --no-control > "$LOG" 2>&1 &
PID=$!
for _ in $(seq 1 50); do grep -q "Initialized .* socket listener" "$LOG" && break; sleep 0.1; done
grep -q "Initialized .* socket listener" "$LOG" || fail "daemon did not start listening"

# --- multi: modes, then a datagram wakes the service which gets all four fds ---
for f in multi.stream multi.dgram multi.fifo multi.seq; do
    [ -e "$TMP/$f" ] || fail "$f was not created"
    [ "$(stat -c %a "$TMP/$f")" = 600 ] || fail "SocketMode=0600 not applied to $f: $(stat -c %a "$TMP/$f")"
done
[ -p "$TMP/multi.fifo" ] || fail "multi.fifo is not a FIFO"
python3 - "$TMP/multi.dgram" <<'PY' || fail "could not send the datagram"
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM); s.sendto(b"hello", sys.argv[1])
PY
waitfor "$OUT/multi" || fail "datagram did not activate multi.service"
grep -q "^fds=4$" "$OUT/multi" || fail "LISTEN_FDS: $(cat "$OUT/multi")"
grep -q "^names=mine:mine:mine:mine$" "$OUT/multi" || fail "LISTEN_FDNAMES: $(grep names "$OUT/multi")"
grep -q "fd3=AF_UNIX/SOCK_STREAM" "$OUT/multi" || fail "fd 3 not the stream socket: $(cat "$OUT/multi")"
grep -q "fd4=AF_UNIX/SOCK_DGRAM data=hello" "$OUT/multi" || fail "fd 4 not the datagram socket with data: $(cat "$OUT/multi")"
grep -q "fd5=fifo" "$OUT/multi" || fail "fd 5 not the FIFO: $(cat "$OUT/multi")"
grep -q "fd6=AF_UNIX/SOCK_SEQPACKET" "$OUT/multi" || fail "fd 6 not the seqpacket socket: $(cat "$OUT/multi")"

# --- FIFO activation ---
python3 - "$TMP/fifo.pipe" <<'PY' || fail "could not write to the FIFO"
import os, sys
fd = os.open(sys.argv[1], os.O_WRONLY | os.O_NONBLOCK); os.write(fd, b"ping\n"); os.close(fd)
PY
waitfor "$OUT/fifo" || fail "FIFO write did not activate fifo.service"
grep -q "fd3=fifo data=ping" "$OUT/fifo" || fail "FIFO data: $(cat "$OUT/fifo")"

# --- UDP ---
python3 - "$UPORT" <<'PY' || fail "could not send UDP"
import socket, sys
socket.socket(socket.AF_INET, socket.SOCK_DGRAM).sendto(b"udp-hi", ("127.0.0.1", int(sys.argv[1])))
PY
waitfor "$OUT/udp" || fail "UDP datagram did not activate udp.service"
grep -q "fd3=AF_INET/SOCK_DGRAM data=udp-hi" "$OUT/udp" || fail "UDP: $(cat "$OUT/udp")"

# --- TCP options ---
python3 -c "import socket,sys; socket.create_connection(('127.0.0.1',$TPORT)).close()" || fail "connect to opts"
waitfor "$OUT/opts" || fail "opts.service not activated"
grep -q "fd3=AF_INET/SOCK_STREAM keepalive=1 nodelay=1 reuseport=1" "$OUT/opts" || fail "socket options: $(cat "$OUT/opts")"

# --- IPv6 ---
if [ $HAVE6 = 1 ]; then
    python3 -c "import socket; socket.create_connection(('::1',$T6PORT)).close()" || fail "connect to [::1]"
    waitfor "$OUT/six" || fail "six.service not activated"
    grep -q "fd3=AF_INET6/SOCK_STREAM .*v6only=1" "$OUT/six" || fail "IPv6 / BindIPv6Only: $(cat "$OUT/six")"
fi
# bare port: dual stack when IPv6 exists, IPv4 otherwise; reachable over IPv4 either way
python3 -c "import socket; socket.create_connection(('127.0.0.1',$BPORT)).close()" || fail "connect to bare port"
waitfor "$OUT/bare" || fail "bare-port socket did not activate its service"

# --- Symlinks= / owner / mode ---
[ -S "$TMP/link.sock" ] || fail "link.sock missing"
[ "$(readlink "$TMP/link-a.sock")" = "$TMP/link.sock" ] || fail "Symlinks= link-a: $(readlink "$TMP/link-a.sock")"
[ "$(readlink "$TMP/link-b.sock")" = "$TMP/link.sock" ] || fail "Symlinks= link-b"
[ "$(stat -c %a "$TMP/link.sock")" = 640 ] || fail "SocketMode=0640: $(stat -c %a "$TMP/link.sock")"
[ "$(stat -c %u:%g "$TMP/link.sock")" = "$ME_UID:$ME_GID" ] || fail "SocketUser/Group: $(stat -c %u:%g "$TMP/link.sock")"
if [ "$(id -u)" = 0 ] && id nobody >/dev/null 2>&1; then
    cat > "$UNITS/own.socket" <<EOF
[Socket]
ListenStream=$TMP/own.sock
SocketUser=nobody
SocketGroup=$(id -g nobody)
EOF
    # (units are read at startup: checked in a second daemon below)
    HAVE_OWN=1
else
    HAVE_OWN=0
fi

# --- netlink ---
if grep -q "Listening on netlink socket route 0" "$LOG"; then :; else
    grep -q "netlink.*failed\|socket(AF_NETLINK" "$LOG" || fail "ListenNetlink= neither opened nor reported"
fi

# --- invalid SocketMode ---
grep -q "invalid SocketMode=banana" "$LOG" || fail "invalid SocketMode= not reported"
[ ! -e "$TMP/badmode.sock" ] || fail "socket with an invalid SocketMode= was left behind"

# --- MaxConnectionsPerSource= ---
python3 - "$TMP/per.sock" <<'PY' || fail "per-source limit"
import socket, sys, time
a = socket.socket(socket.AF_UNIX); a.connect(sys.argv[1])
time.sleep(0.8)
b = socket.socket(socket.AF_UNIX); b.connect(sys.argv[1])
b.settimeout(3)
try:
    data = b.recv(10)        # the manager closes the surplus connection: EOF
except socket.timeout:
    print("second connection from the same source was not closed"); sys.exit(1)
if data != b"":
    print("unexpected data"); sys.exit(1)
PY
grep -q "MaxConnectionsPerSource=1 reached" "$LOG" || fail "per-source refusal not logged"

# --- shutdown: sockets gone; RemoveOnStop= removes FIFOs and symlinks ---
kill -TERM "$PID"; wait "$PID" 2>/dev/null; PID=
[ ! -e "$TMP/multi.stream" ] && [ ! -e "$TMP/multi.dgram" ] && [ ! -e "$TMP/multi.seq" ] || fail "socket files not removed at stop"
[ ! -e "$TMP/fifo.pipe" ] || fail "RemoveOnStop=yes left the FIFO"
[ -p "$TMP/keep.pipe" ] || fail "a FIFO without RemoveOnStop= was removed"
[ ! -e "$TMP/link-a.sock" ] && [ ! -L "$TMP/link-a.sock" ] && [ ! -L "$TMP/link-b.sock" ] || fail "RemoveOnStop=yes left the symlinks"

# --- SocketUser=nobody (root only) ---
if [ $HAVE_OWN = 1 ]; then
    find "$UNITS" -name '*.socket' ! -name own.socket -delete
    "$BIN" --unit-dir "$UNITS" --no-timers --no-services --no-control > "$LOG" 2>&1 &
    PID=$!
    for _ in $(seq 1 30); do [ -S "$TMP/own.sock" ] && break; sleep 0.1; done
    [ "$(stat -c %U "$TMP/own.sock")" = nobody ] || fail "SocketUser=nobody: $(stat -c %U "$TMP/own.sock")"
    kill -TERM "$PID"; wait "$PID" 2>/dev/null; PID=
fi
echo "sockets: ok"
