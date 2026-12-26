#!/bin/bash
# StandardInput=/StandardOutput=/StandardError=: null stdin by default, socket (inetd style, with
# Accept=yes), file:/append:/truncate: targets, stderr following stdout, refusal of socket stdio
# without a connection, unsupported values falling back to inherit.
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-stdio.XXXXXX")
UNITS="$TMP/units"; LOG="$TMP/daemon.log"
PID=
mkdir -p "$UNITS"
cleanup() {
    exec 7<&- 2>/dev/null || true
    if [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null; then
        kill -TERM "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM
[ -x "$BIN" ] && command -v python3 >/dev/null || { echo "binary or python3 missing" >&2; exit 77; }
fail() { echo "FAIL: $*" >&2; tail -40 "$LOG" >&2 2>/dev/null || true; exit 1; }

oneshot() {   # oneshot NAME EXEC [extra lines...]
    local name=$1 exec=$2; shift 2
    { echo "[Service]"; echo "Type=oneshot"; echo "ExecStart=$exec"; for l in "$@"; do echo "$l"; done; } > "$UNITS/$name.service"
}

# default stdin is /dev/null: a read must see EOF although the daemon's own stdin never ends
oneshot nullin "/bin/sh -c 'if read x; then echo data > $TMP/nullin; else echo eof > $TMP/nullin; fi'"
# stdout to a file, stderr follows it
oneshot append1 "/bin/sh -c 'echo out; echo err >&2'" "StandardOutput=append:$TMP/both.log"
oneshot append2 "/bin/sh -c 'echo second'" "StandardOutput=append:$TMP/both.log"
# stderr separately, %n specifier in the path
oneshot split "/bin/sh -c 'echo o; echo e >&2'" "StandardOutput=file:$TMP/split.out" "StandardError=file:$TMP/split.%n.err"
# input from a file
printf 'from a file\n' > "$TMP/input"
oneshot fromfile /bin/cat "StandardInput=file:$TMP/input" "StandardOutput=truncate:$TMP/fromfile.out"
# unsupported values fall back (the service still runs)
oneshot journal "/bin/sh -c 'echo ran > $TMP/journal.ran'" "StandardOutput=fd:stdout"
# socket stdio without a connection is refused
oneshot nosock /bin/true "StandardInput=socket"

# inetd style: Accept=yes, the connection is stdin and stdout
cat > "$UNITS/inetd.socket" <<EOF2
[Socket]
ListenStream=$TMP/inetd.sock
Accept=yes
EOF2
cat > "$UNITS/inetd@.service" <<EOF2
[Service]
ExecStart=/bin/cat
StandardInput=socket
EOF2
# connection as stdin, output to a file instead of the client
cat > "$UNITS/sink.socket" <<EOF2
[Socket]
ListenStream=$TMP/sink.sock
Accept=yes
EOF2
cat > "$UNITS/sink@.service" <<EOF2
[Service]
ExecStart=/bin/cat
StandardInput=socket
StandardOutput=append:$TMP/sink.log
EOF2

mkfifo "$TMP/fifo"
exec 7<>"$TMP/fifo"
"$BIN" --unit-dir "$UNITS" --no-timers --no-control <&7 > "$LOG" 2>&1 &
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

# plain cat with the socket as stdin/stdout echoes
c = connect("inetd")
c.sendall(b"hello inetd\n")
if c.recv(100) != b"hello inetd\n":
    print("FAIL: inetd echo"); sys.exit(1)
c.shutdown(socket.SHUT_WR)               # EOF on the service's stdin: cat exits, the manager closes
if c.recv(100) != b"":
    print("FAIL: connection not closed after the service exited"); sys.exit(1)
c.close()

# output redirected to a file: nothing comes back on the socket
c = connect("sink")
c.sendall(b"into the sink\n")
c.shutdown(socket.SHUT_WR)
if c.recv(100) != b"":
    print("FAIL: sink wrote to the client"); sys.exit(1)
c.close()
PY
[ $? = 0 ] || fail "client script failed"
sleep 1

[ "$(cat "$TMP/nullin" 2>/dev/null)" = eof ] || fail "stdin was not /dev/null by default: $(cat "$TMP/nullin" 2>/dev/null)"
grep -q '^out$' "$TMP/both.log" && grep -q '^err$' "$TMP/both.log" || fail "stderr did not follow stdout into both.log: $(cat "$TMP/both.log" 2>/dev/null)"
grep -q '^second$' "$TMP/both.log" || fail "append: did not append: $(cat "$TMP/both.log" 2>/dev/null)"
[ "$(cat "$TMP/split.out" 2>/dev/null)" = o ] || fail "StandardOutput=file: wrong: $(cat "$TMP/split.out" 2>/dev/null)"
[ "$(cat "$TMP/split.split.service.err" 2>/dev/null)" = e ] || fail "StandardError=file: with %n wrong: $(ls "$TMP")"
[ "$(cat "$TMP/fromfile.out" 2>/dev/null)" = "from a file" ] || fail "StandardInput=file: wrong: $(cat "$TMP/fromfile.out" 2>/dev/null)"
[ "$(cat "$TMP/journal.ran" 2>/dev/null)" = ran ] || fail "service with StandardOutput=fd:stdout did not run"
grep -q "StandardOutput/StandardError=fd:stdout is not implemented" "$LOG" || fail "unsupported value not reported"
[ "$(cat "$TMP/sink.log" 2>/dev/null)" = "into the sink" ] || fail "sink.log wrong: $(cat "$TMP/sink.log" 2>/dev/null)"
grep -q "nosock.service: StandardInput/Output=socket needs an Accept=yes connection" "$LOG" || \
    grep -q "needs an Accept=yes connection" "$LOG" || fail "socket stdio without a connection was not refused"

echo "stdio works"
