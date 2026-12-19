#!/bin/sh
# A socket unit's ExecStartPost= `systemctl --user set-environment` must change the
# manager's own environment, so a service activated later inherits the variable.
set -eu

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-setenv.XXXXXX")
UNITS="$TMP/units"
RUNTIME="$TMP/run"
OUT="$TMP/out.txt"
LOG="$TMP/coreinitd.log"
PID=
mkdir -p "$UNITS" "$RUNTIME"

cleanup() {
    if [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null; then
        kill -TERM "$PID" 2>/dev/null || true
        wait "$PID" 2>/dev/null || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM

if [ ! -x "$BIN" ]; then
    echo "$BIN is missing; build with: meson setup build && meson compile -C build" >&2
    exit 77
fi

# %t/gnupg does not exist yet: coreinitd must create it with DirectoryMode=.
cat > "$UNITS/agent.socket" <<EOF_SOCKET
[Unit]
Description=Test socket that exports its path

[Socket]
ListenStream=%t/gnupg/S.agent.ssh
Service=agent.service
DirectoryMode=0700
ExecStartPost=-/bin/systemctl --user set-environment SSH_AUTH_SOCK=%t/gnupg/S.agent.ssh
EOF_SOCKET

cat > "$UNITS/agent.service" <<EOF_SERVICE
[Unit]
Description=Socket-activated service that reports its environment

[Service]
ExecStart=/bin/sh -c 'printf "%s" "\$SSH_AUTH_SOCK" > "$OUT.tmp" && mv "$OUT.tmp" "$OUT"'
EOF_SERVICE

XDG_RUNTIME_DIR="$RUNTIME" "$BIN" --unit-dir "$UNITS" --no-timers --run-for-sec 6 >"$LOG" 2>&1 &
PID=$!

SOCK="$RUNTIME/gnupg/S.agent.ssh"

python3 - "$SOCK" <<'PY'
import os, socket, sys, time
path = sys.argv[1]
for _ in range(50):
    if os.path.exists(path):
        break
    time.sleep(0.1)
else:
    print("socket was not created at", path, file=sys.stderr)
    sys.exit(1)
c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
c.connect(path)
c.close()
PY

for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
    [ -s "$OUT" ] && break
    sleep 0.1
done

got=$(cat "$OUT" 2>/dev/null || true)
if [ "$got" != "$SOCK" ]; then
    echo "activated service did not inherit SSH_AUTH_SOCK" >&2
    echo "  want: $SOCK" >&2
    echo "  got:  $got" >&2
    cat "$LOG" >&2
    exit 1
fi

mode=$(stat -c %a "$RUNTIME/gnupg")
if [ "$mode" != "700" ]; then
    echo "DirectoryMode=0700 not applied to created directory (got $mode)" >&2
    exit 1
fi

echo "set-environment reached the manager and the activated service inherited it"
