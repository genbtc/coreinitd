#!/bin/bash
# Service launch context: User=/Group=/SupplementaryGroups= (root only), WorkingDirectory=,
# EnvironmentFile=, UMask=, Nice=, LimitNOFILE=, OOMScoreAdjust=, Runtime/State/Cache/Logs/
# ConfigurationDirectory= (+ modes, removal of RuntimeDirectory=), ExecCondition=, and the
# '@' '+' ':' command prefixes.
set -u

BIN=${COREINITD_BIN:-./build/coreinitd}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/coreinitd-launch.XXXXXX")
chmod 755 "$TMP"
UNITS="$TMP/units"; LOG="$TMP/daemon.log"; OUT="$TMP/out"
PID=
mkdir -p "$UNITS" "$OUT"
chmod 777 "$OUT"
cleanup() {
    if [ -n "${PID:-}" ] && kill -0 "$PID" 2>/dev/null; then
        kill -TERM "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM
[ -x "$BIN" ] || { echo "binary missing" >&2; exit 77; }
fail() { echo "FAIL: $*" >&2; tail -40 "$LOG" >&2 2>/dev/null || true; exit 1; }

oneshot() {   # oneshot NAME EXEC [extra lines...]
    local name=$1 exec=$2; shift 2
    { echo "[Service]"; echo "Type=oneshot"; echo "ExecStart=$exec"; for l in "$@"; do echo "$l"; done; } > "$UNITS/$name.service"
}
sh_unit() { oneshot "$1" "/bin/sh -c '$2'" "${@:3}"; }

# --- everyone: working directory, environment file, umask, nice, limits, oom score ---
mkdir -p "$TMP/wd"
printf '# comment\nFROMFILE=hello world\nQUOTED="a b"\nOVERRIDE=file\n' > "$TMP/envfile"
sh_unit wd 'pwd > '"$OUT"'/wd' "WorkingDirectory=$TMP/wd"
sh_unit envfile 'echo "$FROMFILE|$QUOTED|$OVERRIDE" > '"$OUT"'/envfile' "EnvironmentFile=$TMP/envfile" "Environment=OVERRIDE=unit"
sh_unit envopt 'echo ran > '"$OUT"'/envopt' "EnvironmentFile=-$TMP/does-not-exist"
sh_unit umask 'touch '"$OUT"'/um; stat -c %a '"$OUT"'/um > '"$OUT"'/umask' "UMask=0027"
sh_unit nice 'nice > '"$OUT"'/nice' "Nice=7"
sh_unit nofile 'ulimit -n > '"$OUT"'/nofile' "LimitNOFILE=777"
sh_unit oom 'cat /proc/self/oom_score_adj > '"$OUT"'/oom' "OOMScoreAdjust=250"
sh_unit badenv 'echo should-not-run > '"$OUT"'/badenv' "EnvironmentFile=$TMP/missing-required"

# --- directories (relocated under a prefix so this also works without root) ---
export COREINITD_DIR_PREFIX="$TMP/fs"
sh_unit dirs 'echo "$RUNTIME_DIRECTORY|$STATE_DIRECTORY|$CACHE_DIRECTORY|$LOGS_DIRECTORY|$CONFIGURATION_DIRECTORY" > '"$OUT"'/dirs; touch "$RUNTIME_DIRECTORY/marker" "$STATE_DIRECTORY/marker"' \
    "RuntimeDirectory=app/run" "RuntimeDirectoryMode=0750" "StateDirectory=app" "CacheDirectory=app" "LogsDirectory=app" "ConfigurationDirectory=app"
sh_unit dirs-keep 'touch "$RUNTIME_DIRECTORY/kept"' "RuntimeDirectory=keepme" "RuntimeDirectoryPreserve=yes"
sh_unit dirs-bad 'echo should-not-run > '"$OUT"'/dirsbad' "StateDirectory=../escape"

# --- ExecCondition ---
oneshot cond-skip "/bin/sh -c 'echo ran > $OUT/cond-skip'" "ExecCondition=/bin/sh -c 'exit 1'"
oneshot cond-ok "/bin/sh -c 'echo ran > $OUT/cond-ok'" "ExecCondition=/bin/true"
oneshot cond-fail "/bin/sh -c 'echo ran > $OUT/cond-fail'" "ExecCondition=/bin/sh -c 'exit 255'"

# --- prefixes: @ argv0, : no substitution, + privileged ---
oneshot argv0 "@/bin/cat renamed-zero /proc/self/cmdline" "StandardOutput=file:$OUT/argv0"
oneshot noexpand ":/bin/echo \$HOME" "StandardOutput=file:$OUT/noexpand"
oneshot expand "/bin/echo \$LITERAL_TEST" "Environment=LITERAL_TEST=expanded" "StandardOutput=file:$OUT/expand"

# --- root only: identity ---
if [ "$(id -u)" = 0 ] && getent passwd nobody >/dev/null; then
    NOBODY_UID=$(id -u nobody); NOBODY_GID=$(id -g nobody)
    sh_unit asuser 'echo "$(id -u):$(id -g):$USER:$LOGNAME:$HOME" > '"$OUT"'/asuser' "User=nobody"
    sh_unit asgroup 'id -g > '"$OUT"'/asgroup' "User=nobody" "Group=0"
    sh_unit priv 'id -u > '"$OUT"'/priv' "User=nobody"
    oneshot plus "+/bin/sh -c 'id -u > $OUT/plus'" "User=nobody"
    sh_unit supp 'id -G > '"$OUT"'/supp' "User=nobody" "SupplementaryGroups=0"
    sh_unit baduser 'echo should-not-run > '"$OUT"'/baduser' "User=no-such-user-xyz"
    HAVE_ROOT=1
else
    sh_unit asuser_nonroot 'echo ok > '"$OUT"'/nonroot' "User=root"
    HAVE_ROOT=0
fi

"$BIN" --unit-dir "$UNITS" --no-timers --no-sockets --no-control > "$LOG" 2>&1 &
PID=$!

# the first RuntimeDirectory is gone once its service stopped; wait for the oneshots
for _ in $(seq 1 100); do
    [ -f "$OUT/cond-ok" ] && [ -f "$OUT/dirs" ] && [ -f "$OUT/expand" ] && [ -f "$OUT/argv0" ] && grep -q "cond-fail.*failed\|ExecCondition failed" "$LOG" && break
    sleep 0.1
done
sleep 1

[ "$(cat "$OUT/wd" 2>/dev/null)" = "$TMP/wd" ] || fail "WorkingDirectory: $(cat "$OUT/wd" 2>/dev/null)"
[ "$(cat "$OUT/envfile" 2>/dev/null)" = "hello world|a b|file" ] || fail "EnvironmentFile (file must override Environment=): $(cat "$OUT/envfile" 2>/dev/null)"
[ "$(cat "$OUT/envopt" 2>/dev/null)" = ran ] || fail "EnvironmentFile=- with a missing file blocked the service"
[ ! -e "$OUT/badenv" ] || fail "service ran although its required EnvironmentFile is missing"
[ "$(cat "$OUT/umask" 2>/dev/null)" = 640 ] || fail "UMask=0027 gave mode $(cat "$OUT/umask" 2>/dev/null)"
[ "$(cat "$OUT/nice" 2>/dev/null)" = 7 ] || fail "Nice=: $(cat "$OUT/nice" 2>/dev/null)"
[ "$(cat "$OUT/nofile" 2>/dev/null)" = 777 ] || fail "LimitNOFILE=: $(cat "$OUT/nofile" 2>/dev/null)"
[ "$(cat "$OUT/oom" 2>/dev/null)" = 250 ] || fail "OOMScoreAdjust=: $(cat "$OUT/oom" 2>/dev/null)"

# directories: env vars, modes, removal of RuntimeDirectory= on stop, preserve=yes
dirs=$(cat "$OUT/dirs" 2>/dev/null)
[ "$dirs" = "$TMP/fs/run/app/run|$TMP/fs/var/lib/app|$TMP/fs/var/cache/app|$TMP/fs/var/log/app|$TMP/fs/etc/app" ] || fail "directory variables: $dirs"
[ -f "$TMP/fs/var/lib/app/marker" ] || fail "StateDirectory= not usable"
[ ! -e "$TMP/fs/run/app/run" ] || fail "RuntimeDirectory= was not removed after the service stopped"
[ -f "$TMP/fs/run/keepme/kept" ] || fail "RuntimeDirectoryPreserve=yes removed the directory"
[ ! -e "$OUT/dirsbad" ] && [ ! -e "$TMP/fs/var/escape" ] && [ ! -e "$TMP/fs/escape" ] || fail "StateDirectory=../escape was accepted"

# ExecCondition
[ "$(cat "$OUT/cond-ok" 2>/dev/null)" = ran ] || fail "ExecCondition=/bin/true did not let the service run"
[ ! -e "$OUT/cond-skip" ] || fail "ExecCondition exit 1 did not skip the service"
grep -q "Skipping .*cond-skip.service: ExecCondition= not met" "$LOG" || fail "skip not logged"
[ ! -e "$OUT/cond-fail" ] || fail "ExecCondition exit 255 did not fail the service"
grep -q "ExecCondition failed" "$LOG" || fail "failing condition not reported"

# prefixes
[ "$(tr '\0' ' ' < "$OUT/argv0" 2>/dev/null)" = "renamed-zero /proc/self/cmdline " ] || fail "@ prefix argv0: $(tr '\0' ' ' < "$OUT/argv0" 2>/dev/null)"
[ "$(cat "$OUT/noexpand" 2>/dev/null)" = '$HOME' ] || fail ": prefix substituted: $(cat "$OUT/noexpand" 2>/dev/null)"
[ "$(cat "$OUT/expand" 2>/dev/null)" = expanded ] || fail "\$VAR expansion without ':' broke: $(cat "$OUT/expand" 2>/dev/null)"

if [ "$HAVE_ROOT" = 1 ]; then
    [ "$(cat "$OUT/asuser" 2>/dev/null)" = "$NOBODY_UID:$NOBODY_GID:nobody:nobody:$(getent passwd nobody | cut -d: -f6)" ] || fail "User=nobody: $(cat "$OUT/asuser" 2>/dev/null)"
    [ "$(cat "$OUT/asgroup" 2>/dev/null)" = 0 ] || fail "Group=0: $(cat "$OUT/asgroup" 2>/dev/null)"
    [ "$(cat "$OUT/priv" 2>/dev/null)" = "$NOBODY_UID" ] || fail "priv: $(cat "$OUT/priv" 2>/dev/null)"
    [ "$(cat "$OUT/plus" 2>/dev/null)" = 0 ] || fail "'+' prefix did not keep root: $(cat "$OUT/plus" 2>/dev/null)"
    [ "$(cat "$OUT/supp" 2>/dev/null)" = "$NOBODY_GID 0" ] || fail "SupplementaryGroups=0: $(cat "$OUT/supp" 2>/dev/null)"
    [ ! -e "$OUT/baduser" ] || fail "unknown User= still started"
    grep -q "User=no-such-user-xyz does not exist" "$LOG" || fail "unknown user not reported"
else
    sleep 0.5
    grep -q "User=/Group= need root" "$LOG" || [ "$(cat "$OUT/nonroot" 2>/dev/null)" = ok ] || fail "User= as non-root neither worked nor reported"
fi

echo "launch environment works"
