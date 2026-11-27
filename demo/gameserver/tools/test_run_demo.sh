#!/usr/bin/env bash
# The demo must refuse a Redis instance that it did not start.
set -euo pipefail

runner=$1
fixture=$(mktemp -d "${TMPDIR:-/tmp}/xoffset-demo-startup.XXXXXX")
trap 'rm -rf "$fixture"' EXIT
mkdir "$fixture/bin"

# Keep the purported Redis process alive long enough to exercise the PID check.
cat >"$fixture/bin/redis-server" <<'SERVER'
#!/usr/bin/env bash
exec sleep 1
SERVER
cat >"$fixture/bin/redis-cli" <<'CLIENT'
#!/usr/bin/env bash
printf '%s\n' "$*" >>"$REDIS_COMMANDS"
case "${*: -1}" in
    ping) printf 'PONG\n' ;;
    server) printf 'process_id:999999999\r\n' ;;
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
