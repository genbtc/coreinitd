# Accept=yes examples

Two socket/template pairs showing `Accept=yes`: the manager accepts each connection and
starts a separate instance `name@N.service` of the template `name@.service` for it, with the
client socket as fd 3. Instances honour the template's `Requires=`/`After=`, show up in
`coreinitd status`, and are freed when the client disconnects (`MaxConnections=` caps them).

| Files | Port | Receiver |
|---|---|---|
| `netcat.socket`, `netcat@.service`, `netcat-receive.sh` | 5599 | shell redirect of fd 3 into a per-client log (netcat is the client) |
| `socat.socket`, `socat@.service` | 5598 | `socat` reads fd 3 itself (`FD:3`); needs socat installed |

## Try it

```sh
sudo install -m 755 examples/accept-yes/netcat-receive.sh /usr/local/bin/
./build/coreinitd -u examples/accept-yes --control-socket /tmp/ci.sock --no-timers &
echo "hello from A" | nc -q1 127.0.0.1 5599
echo "hello from B" | nc -q1 127.0.0.1 5599
cat /tmp/coreinitd-netcat/*.log          # one log per connection
COREINITD_SOCKET=/tmp/ci.sock ./build/coreinitd status
```

Instance numbers restart at 0 when the daemon restarts, so logs of a previous run with the same
number are overwritten. Starting a template directly (`start netcat@.service`) is refused;
`coreinitd start netcat@manual` creates a one-off instance without a connection.
