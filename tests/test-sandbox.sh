#!/bin/bash
# 0.31 sandboxing: PrivateTmp=, PrivateDevices=, PrivateNetwork=, ProtectSystem=, ProtectHome=,
# ProtectKernelTunables=, ReadWritePaths=, ReadOnlyPaths=, InaccessiblePaths=, CapabilityBoundingSet=,
# NoNewPrivileges=, and the "+" prefix. Needs root and mount namespaces (skipped otherwise).
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
[ -x "$BIN" ] || { echo "binary missing" >&2; exit 77; }
[ "$(id -u)" = 0 ] || { echo "needs root" >&2; exit 77; }
unshare -m true 2>/dev/null || { echo "no mount namespaces here" >&2; exit 77; }

TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-sandbox.XXXXXX")
UNITS="$TMP/units"; SOCK="$TMP/control.sock"; LOG="$TMP/daemon.log"; OUT="$TMP/out"
PID=
mkdir -p "$UNITS" "$OUT" "$TMP/rw" "$TMP/ro" "$TMP/secret"
echo hidden > "$TMP/secret/file"
cleanup() {
    if [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null; then
        kill -TERM "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true
    fi
    rm -f /tmp/coreinitd-sandbox-marker /etc/coreinitd-sandbox-x /var/coreinitd-sandbox-x /usr/coreinitd-sandbox-x
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM
fail() { echo "FAIL: $*" >&2; grep -v "Request: status" "$LOG" | tail -40 >&2 2>/dev/null || true; exit 1; }
ctl() { COREINITD_SOCKET="$SOCK" "$BIN" "$@"; }

# unit NAME "extra [Service] lines" "shell command": a oneshot whose stdout lands in $OUT/NAME
unit() {
    printf '[Service]\nType=oneshot\nStandardOutput=truncate:%s/%s\nStandardError=append:%s/%s.err\n%b\nExecStart=/bin/sh -c %q\n' \
        "$OUT" "$1" "$OUT" "$1" "$2" "$3" > "$UNITS/$1.service"
}
run() {   # run NAME: start it, wait for the oneshot to finish
    ctl start "$1.service" > "$OUT/$1.ctl" 2>&1; rc=$?
}
out() { cat "$OUT/$1"; }

unit tmp "PrivateTmp=yes" 'touch /tmp/coreinitd-sandbox-marker; ls /tmp'
unit plus "PrivateTmp=yes\nExecStart=" 'true'
printf '[Service]\nType=oneshot\nPrivateTmp=yes\nExecStart=+/bin/sh -c "touch /tmp/coreinitd-sandbox-marker"\n' > "$UNITS/plus.service"
unit sysyes "ProtectSystem=yes" 'touch /usr/coreinitd-sandbox-x 2>/dev/null && echo usr-rw || echo usr-ro; touch /etc/coreinitd-sandbox-x 2>/dev/null && echo etc-rw || echo etc-ro'
unit sysfull "ProtectSystem=full" 'touch /etc/coreinitd-sandbox-x 2>/dev/null && echo etc-rw || echo etc-ro'
unit sysstrict "ProtectSystem=strict\nReadWritePaths=$TMP/rw" 'touch /var/coreinitd-sandbox-x 2>/dev/null && echo var-rw || echo var-ro; touch '"$TMP"'/rw/f && echo rw-ok || echo rw-no; touch '"$TMP"'/ro/f 2>/dev/null && echo other-rw || echo other-ro; ls /proc/self >/dev/null && echo proc-ok'
unit homeyes "ProtectHome=yes" 'ls -A /root | wc -l'
unit homero "ProtectHome=read-only" 'touch /root/coreinitd-sandbox-x 2>/dev/null && echo home-rw || echo home-ro'
unit dev "PrivateDevices=yes" 'ls /dev | tr "\n" " "; echo; echo hi > /dev/null && echo null-ok'
unit net "PrivateNetwork=yes" "tail -n +3 /proc/net/dev | cut -d: -f1 | tr -d ' ' | tr '\n' ' '"
unit caps "CapabilityBoundingSet=CAP_NET_BIND_SERVICE CAP_CHOWN" 'grep CapBnd /proc/self/status'
unit capsneg "CapabilityBoundingSet=~CAP_SYS_ADMIN ~CAP_NET_ADMIN" 'grep CapBnd /proc/self/status'
unit capsmix "CapabilityBoundingSet=CAP_NET_ADMIN ~CAP_SYS_ADMIN" 'grep CapBnd /proc/self/status'
unit capsnone "CapabilityBoundingSet=" 'grep CapBnd /proc/self/status'
unit nnp "NoNewPrivileges=yes" 'grep NoNewPrivs /proc/self/status'
unit paths "ReadOnlyPaths=$TMP/ro\nInaccessiblePaths=$TMP/secret" 'touch '"$TMP"'/ro/f 2>/dev/null && echo ro-rw || echo ro-ro; ls -A '"$TMP"'/secret | wc -l'
unit tunables "ProtectKernelTunables=yes" 'echo 1 > /proc/sys/kernel/domainname 2>/dev/null && echo sys-rw || echo sys-ro'
unit badsys "ProtectSystem=banana" 'true'
unit badcap "CapabilityBoundingSet=CAP_BOGUS" 'true'
unit plain "" 'ls /dev | wc -l'

"$BIN" --unit-dir "$UNITS" --control-socket "$SOCK" --no-timers --no-sockets --no-services > "$LOG" 2>&1 &
PID=$!
for _ in $(seq 1 50); do [ -S "$SOCK" ] && break; sleep 0.1; done
[ -S "$SOCK" ] || fail "control socket never appeared"

run tmp
grep -q coreinitd-sandbox-marker "$OUT/tmp" || fail "PrivateTmp: marker not visible inside: $(out tmp)"
[ ! -e /tmp/coreinitd-sandbox-marker ] || fail "PrivateTmp: the marker leaked into the host /tmp"
run plus
[ -e /tmp/coreinitd-sandbox-marker ] || fail "the + prefix did not run unsandboxed"
rm -f /tmp/coreinitd-sandbox-marker

run sysyes
[ "$(out sysyes)" = "usr-ro
etc-rw" ] || fail "ProtectSystem=yes: $(out sysyes)"
rm -f /etc/coreinitd-sandbox-x
run sysfull
[ "$(out sysfull)" = "etc-ro" ] || fail "ProtectSystem=full: $(out sysfull)"
run sysstrict
[ "$(out sysstrict)" = "var-ro
rw-ok
other-ro
proc-ok" ] || fail "ProtectSystem=strict + ReadWritePaths=: $(out sysstrict)"
[ ! -e /usr/coreinitd-sandbox-x ] && [ ! -e /var/coreinitd-sandbox-x ] || fail "a sandboxed write reached the host"

run homeyes
[ "$(out homeyes)" = 0 ] || fail "ProtectHome=yes left /root populated: $(out homeyes)"
run homero
[ "$(out homero)" = home-ro ] || fail "ProtectHome=read-only: $(out homero)"

run dev
for n in $(head -1 "$OUT/dev"); do
    case $n in null|zero|full|random|urandom|tty|shm|fd|stdin|stdout|stderr) ;; *) fail "PrivateDevices: unexpected /dev/$n" ;; esac
done
grep -q null-ok "$OUT/dev" || fail "PrivateDevices: /dev/null unusable"
run plain
[ "$(out plain)" -gt 12 ] || fail "baseline /dev unexpectedly small"

run net
[ "$(out net)" = "lo " ] || fail "PrivateNetwork: '$(out net)'"

run caps
[ "$(out caps)" = "CapBnd:	0000000000000401" ] || fail "CapabilityBoundingSet=: $(out caps)"
run capsneg
bnd=$(sed 's/.*:\s*//' "$OUT/capsneg")
[ $(( (0x$bnd >> 21) & 1 )) = 0 ] && [ $(( (0x$bnd >> 12) & 1 )) = 0 ] && [ $(( (0x$bnd >> 0) & 1 )) = 1 ] || fail "~CAP_SYS_ADMIN ~CAP_NET_ADMIN: $bnd"
run capsmix
[ "$(out capsmix)" = "CapBnd:	0000000000001000" ] || fail "allow list minus a denied one: $(out capsmix)"
run capsnone
[ "$(out capsnone)" = "CapBnd:	0000000000000000" ] || fail "empty CapabilityBoundingSet=: $(out capsnone)"
run nnp
grep -q "NoNewPrivs:.1" "$OUT/nnp" || fail "NoNewPrivileges=: $(out nnp)"

run paths
[ "$(out paths)" = "ro-ro
0" ] || fail "ReadOnlyPaths=/InaccessiblePaths=: $(out paths)"
run tunables
[ "$(out tunables)" = sys-ro ] || fail "ProtectKernelTunables=: $(out tunables)"

run badsys
[ "$rc" != 0 ] || fail "ProtectSystem=banana started"
run badcap
[ "$rc" != 0 ] || fail "CapabilityBoundingSet=CAP_BOGUS started"
grep -q "unknown capability 'CAP_BOGUS'" "$LOG" "$OUT/badcap.err" || fail "unknown capability not reported"
echo "sandbox: ok"
