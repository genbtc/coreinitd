#!/bin/sh
# Per-client receiver for netcat@.service. Install as /usr/local/bin/netcat-receive.sh.
#
# fd 3 is the accepted client connection. REMOTE_ADDR / REMOTE_PORT describe a TCP
# peer. Data from the client is appended to "$RECV_DIR/<connection>.log".
# (netcat itself cannot adopt an inherited descriptor, so a shell redirect does it;
# use `nc` on the *client* side:  echo hello | nc 127.0.0.1 5599)
dir=${RECV_DIR:-/tmp/coreinitd-netcat}
mkdir -p "$dir" || exit 1
out="$dir/$1.log"
echo "# client ${REMOTE_ADDR:-unix}:${REMOTE_PORT:-} as $2" > "$out"
exec cat <&3 >> "$out"
