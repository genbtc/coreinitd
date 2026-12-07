#!/bin/sh
set -eu

BIN=${COREINITD_BIN:-./build/coreinitd}
TMPDIR=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-environment.XXXXXX")
LOG="$TMPDIR/coreinitd.log"
OUT="$TMPDIR/out.txt"
UNITS="$TMPDIR/units"
mkdir "$UNITS"
trap 'rm -rf "$TMPDIR"' EXIT INT TERM

cat > "$UNITS/envtest.service" <<EOF_SERVICE
[Unit]
Description=Environment and specifier test

[Service]
Environment="FOO=bar"
Environment=BAZ=qux
Environment="SPACED=two words" EXTRA=3
ExecStart=/bin/sh -c 'printf "FOO=%s BAZ=%s SPACED=%s EXTRA=%s UNIT=%s\n" "\$FOO" "\$BAZ" "\$SPACED" "\$EXTRA" "%n" > "$OUT"'
EOF_SERVICE

"$BIN" --unit-dir "$UNITS" --no-sockets --no-timers --run-for-sec 1 >"$LOG" 2>&1

want="FOO=bar BAZ=qux SPACED=two words EXTRA=3 UNIT=envtest.service"
got=$(cat "$OUT" 2>/dev/null || true)

if [ "$got" != "$want" ]; then
    echo "environment/specifier mismatch" >&2
    echo "  want: $want" >&2
    echo "  got:  $got" >&2
    cat "$LOG" >&2
    exit 1
fi

echo "Environment= and ExecStart specifiers were applied to the service"
