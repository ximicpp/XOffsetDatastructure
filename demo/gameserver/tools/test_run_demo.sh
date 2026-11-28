#!/usr/bin/env bash
# The demo must verify its own Redis and wait for its logic nodes.
set -euo pipefail

runner=$1
fixture=$(mktemp -d "${TMPDIR:-/tmp}/xoffset-demo-startup.XXXXXX")
trap 'rm -rf "$fixture"' EXIT
mkdir "$fixture/bin"

# Keep the purported Redis process alive long enough to exercise the PID check.
cat >"$fixture/bin/redis-server" <<'SERVER'
#!/usr/bin/env bash
if [ -n "${REDIS_PIDFILE:-}" ]; then
    printf '%s\n' "$$" > "$REDIS_PIDFILE"
    if [ -n "${REDIS_STOPFILE:-}" ]; then
        while [ ! -e "$REDIS_STOPFILE" ]; do sleep 0.05; done
        exit 0
    fi
    exec sleep 20
fi
exec sleep 1
SERVER
cat >"$fixture/bin/redis-cli" <<'CLIENT'
#!/usr/bin/env bash
printf '%s\n' "$*" >>"$REDIS_COMMANDS"
case "${*: -1}" in
    ping) printf 'PONG\n' ;;
    server)
        pid=999999999
        if [ -n "${REDIS_PIDFILE:-}" ]; then
            [ -s "$REDIS_PIDFILE" ] || exit 1
            pid=$(cat "$REDIS_PIDFILE")
        fi
        printf 'process_id:%s\r\n' "$pid"
        ;;
    *) exit 97 ;;
esac
CLIENT
chmod +x "$fixture/bin/redis-server" "$fixture/bin/redis-cli"

if PATH="$fixture/bin:$PATH" OUT_DIR="$fixture/out" REDIS_COMMANDS="$fixture/commands" \
    REDIS_SERVER="$fixture/bin/redis-server" REDIS_CLI="$fixture/bin/redis-cli" \
    bash "$runner" "$fixture/bin" >"$fixture/launcher.log" 2>&1; then
    echo "The demo started against a different Redis process" >&2
    exit 1
fi
if test -f "$fixture/commands" && grep -Eqi '(^| )flush(db|all)( |$)' "$fixture/commands"; then
    echo "The demo tried to clear an existing Redis database" >&2
    exit 1
fi
grep -Eq '(^| )info server$' "$fixture/commands"
grep -F "Demo Redis failed to start on 127.0.0.1:" "$fixture/launcher.log"

cat >"$fixture/bin/gs_logic" <<'LOGIC'
#!/usr/bin/env bash
printf '%s\n' "$@" > "$LOGIC_ARGS"
exit 1
LOGIC
cat >"$fixture/bin/gs_gateway" <<'GATEWAY'
#!/usr/bin/env bash
touch "$GATEWAY_STARTED"
exit 1
GATEWAY
chmod +x "$fixture/bin/gs_logic" "$fixture/bin/gs_gateway"

if PATH="$fixture/bin:$PATH" OUT_DIR="$fixture/logic-out" REDIS_COMMANDS="$fixture/logic-commands" \
    REDIS_PIDFILE="$fixture/redis.pid" LOGIC_ARGS="$fixture/logic-args" GATEWAY_STARTED="$fixture/gateway-started" \
    REDIS_SERVER="$fixture/bin/redis-server" REDIS_CLI="$fixture/bin/redis-cli" \
    bash "$runner" "$fixture/bin" 1 1 1 1 1 >"$fixture/logic-launcher.log" 2>&1; then
    echo "The demo started with a failed logic node" >&2
    exit 1
fi
test ! -e "$fixture/gateway-started"
grep -Fxq -- --bind "$fixture/logic-args"
grep -Fxq 127.0.0.1 "$fixture/logic-args"
grep -F "Demo startup failed waiting for 'node 0: listening on '" "$fixture/logic-launcher.log"

# A permanently dead private store cannot recover a writer's pending saves.
cat >"$fixture/bin/gs_logic" <<'LOGIC'
#!/usr/bin/env bash
trap '' TERM
echo 'node 0: listening on 7200' >&2
exec sleep 20
LOGIC
cat >"$fixture/bin/gs_gateway" <<'GATEWAY'
#!/usr/bin/env bash
touch "$REDIS_STOPFILE"
while kill -0 "$(cat "$REDIS_PIDFILE")" 2>/dev/null; do sleep 0.05; done
exit 1
GATEWAY
if PATH="$fixture/bin:$PATH" OUT_DIR="$fixture/dead-out" REDIS_COMMANDS="$fixture/dead-commands" \
    REDIS_PIDFILE="$fixture/dead.pid" REDIS_STOPFILE="$fixture/stop-store" \
    REDIS_SERVER="$fixture/bin/redis-server" REDIS_CLI="$fixture/bin/redis-cli" \
    bash "$runner" "$fixture/bin" 1 1 1 1 1 >"$fixture/dead-launcher.log" 2>&1; then
    echo "The demo succeeded after its own Redis exited" >&2
    exit 1
fi
grep -F 'Demo Redis exited before its clients drained' "$fixture/dead-launcher.log"
