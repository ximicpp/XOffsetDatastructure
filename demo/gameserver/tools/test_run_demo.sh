#!/usr/bin/env bash
# Tests of run_demo.sh's startup (CTest gameserver_run_demo_startup):
#
#   test_run_demo.sh RUN_DEMO [REDIS_SERVER REDIS_CLI]
#
# 1. With stand-ins for Redis and the servers: a Redis on the requested port
#    that is not the process the script started (another process_id) stops
#    the script before any server starts, and the script sends that Redis
#    nothing but ping and INFO. Without REDIS_PORT the script skips a port
#    where a Redis already answers, starts its own on the next one, and gives
#    the servers --bind 127.0.0.1 and that port; a logic node that never
#    reports listening stops it before the gateway starts.
# 2. With a real REDIS_SERVER and REDIS_CLI (both given): a foreign Redis with
#    data on the first free port of the default range keeps its keys after a
#    whole run of the script (stand-in servers), and the run used another port.
set -euo pipefail

runner=$1
fixture=$(mktemp -d "${TMPDIR:-/tmp}/xbuffer-run-demo.XXXXXX")
foreign_pid=""
cleanup() {
    [[ -n $foreign_pid ]] && kill "$foreign_pid" 2>/dev/null || true
    wait 2>/dev/null || true
    rm -rf "$fixture"
}
trap cleanup EXIT
fail() { echo "test_run_demo: $*" >&2; exit 1; }

# ---- 1. stand-ins ---------------------------------------------------------------
fake=$fixture/fake
mkdir -p "$fake"
# redis-server: records its port; with FAKE_REDIS_PIDS it answers as itself.
cat >"$fake/redis-server" <<'SERVER'
#!/usr/bin/env bash
port=""
while [[ $# -gt 0 ]]; do [[ $1 == --port ]] && port=$2; shift; done
[[ -n ${FAKE_REDIS_PIDS:-} ]] && printf '%s %s\n' "$port" "$$" >>"$FAKE_REDIS_PIDS"
exec sleep 20
SERVER
# redis-cli: logs every call; ping answers on FAKE_FOREIGN_PORT only; INFO
# reports the process started for that port (or another process).
cat >"$fake/redis-cli" <<'CLIENT'
#!/usr/bin/env bash
printf '%s\n' "$*" >>"$FAKE_COMMANDS"
port=""
args=("$@")
for ((i = 0; i < ${#args[@]}; i++)); do [[ ${args[i]} == -p ]] && port=${args[i + 1]}; done
case "$*" in
    *" ping") [[ $port == "${FAKE_FOREIGN_PORT:-none}" ]] && { echo PONG; exit 0; }; exit 1 ;;
    *"info server")
        pid=999999999
        if [[ -n ${FAKE_REDIS_PIDS:-} ]]; then
            pid=$(awk -v p="$port" '$1 == p { print $2 }' "$FAKE_REDIS_PIDS" | tail -n 1)
            [[ -n $pid ]] || exit 1
        fi
        printf 'process_id:%s\r\n' "$pid" ;;
    *) exit 97 ;;
esac
CLIENT
cat >"$fake/gs_logic" <<'LOGIC'
#!/usr/bin/env bash
printf '%s\n' "$@" >"$LOGIC_ARGS"
exit 1
LOGIC
cat >"$fake/gs_gateway" <<'GATEWAY'
#!/usr/bin/env bash
touch "$GATEWAY_STARTED"
exit 1
GATEWAY
chmod +x "$fake"/*

# 1a. The Redis that answers is not the script's: stop before any server.
if REDIS_SERVER=$fake/redis-server REDIS_CLI=$fake/redis-cli REDIS_PORT=16390 \
    FAKE_COMMANDS=$fixture/1a.commands LOGIC_ARGS=$fixture/1a.logic GATEWAY_STARTED=$fixture/1a.gateway \
    OUT_DIR=$fixture/1a bash "$runner" "$fake" 1 1 1 1 1 >"$fixture/1a.log" 2>&1; then
    fail "the script ran with a Redis it did not start"
fi
grep -Fq "no Redis of this run on 127.0.0.1:16390" "$fixture/1a.log" || fail "1a: no refusal message"
[[ ! -e $fixture/1a.logic && ! -e $fixture/1a.gateway ]] || fail "1a: a server started"
if grep -Ev -- '-h 127\.0\.0\.1 -p 16390 (--raw info server|ping)$' "$fixture/1a.commands"; then
    fail "1a: the script sent the other Redis more than ping and INFO"
fi

# 1b. No REDIS_PORT: a port where a Redis answers is skipped, the next one is
#     the script's own; the servers get loopback; a node that never listens
#     stops the script before the gateway.
if REDIS_SERVER=$fake/redis-server REDIS_CLI=$fake/redis-cli FAKE_REDIS_PIDS=$fixture/1b.pids \
    FAKE_FOREIGN_PORT=6390 FAKE_COMMANDS=$fixture/1b.commands LOGIC_ARGS=$fixture/1b.logic \
    GATEWAY_STARTED=$fixture/1b.gateway OUT_DIR=$fixture/1b \
    bash "$runner" "$fake" 1 1 1 1 1 >"$fixture/1b.log" 2>&1; then
    fail "1b: the script ran with a logic node that never listened"
fi
grep -Fq "logic node 0 did not start" "$fixture/1b.log" || fail "1b: no logic node message"
[[ ! -e $fixture/1b.gateway ]] || fail "1b: the gateway started before the nodes listened"
! awk '{ print $1 }' "$fixture/1b.pids" | grep -Fxq 6390 || fail "1b: started a Redis on the port in use"
grep -A1 -Fx -- --bind "$fixture/1b.logic" | tail -n 1 | grep -Fxq 127.0.0.1 || fail "1b: no --bind 127.0.0.1"
grep -A1 -Fx -- --redis "$fixture/1b.logic" | tail -n 1 | grep -Fxq 127.0.0.1:6391 || fail "1b: not the next port"
if grep -E -- '-p 6390 ' "$fixture/1b.commands" | grep -Ev -- ' ping$'; then
    fail "1b: the script sent the other Redis more than ping"
fi

# ---- 2. a real foreign Redis -----------------------------------------------------
if [[ $# -lt 3 ]]; then
    echo "test_run_demo: stand-in checks passed (no REDIS_SERVER and REDIS_CLI given: real Redis check not run)"
    exit 0
fi
redis_server=$2
redis_cli=$3
port=""
for p in $(seq 6390 6439); do
    "$redis_cli" -h 127.0.0.1 -p "$p" ping >/dev/null 2>&1 && continue
    mkdir -p "$fixture/foreign"
    "$redis_server" --bind 127.0.0.1 --port "$p" --save "" --appendonly no --dir "$fixture/foreign" \
        --daemonize no >"$fixture/foreign.log" 2>&1 &
    foreign_pid=$!
    for _ in $(seq 50); do
        info=$("$redis_cli" -h 127.0.0.1 -p "$p" --raw info server 2>/dev/null) &&
            grep -Fxq "process_id:$foreign_pid" <<<"${info//$'\r'/}" && { port=$p; break; }
        sleep 0.1
    done
    [[ -n $port ]] && break
    kill "$foreign_pid" 2>/dev/null || true
    wait "$foreign_pid" 2>/dev/null || true
    foreign_pid=""
done
[[ -n $port ]] || fail "2: no free port for the foreign Redis in 6390-6439"
"$redis_cli" -h 127.0.0.1 -p "$port" set foreign:key kept >/dev/null
"$redis_cli" -h 127.0.0.1 -p "$port" set foreign:other 42 >/dev/null

servers=$fixture/servers
mkdir -p "$servers"
cat >"$servers/gs_logic" <<'LOGIC'
#!/usr/bin/env bash
node="" redis=""
args=("$@")
for ((i = 0; i < ${#args[@]}; i++)); do
    [[ ${args[i]} == --node ]] && node=${args[i + 1]}
    [[ ${args[i]} == --redis ]] && redis=${args[i + 1]}
done
printf '%s\n' "$redis" >"$LOGIC_REDIS"
echo "node $node: listening on 0, 1 shards, redis $redis (stand-in)" >&2
exec sleep 30
LOGIC
cat >"$servers/gs_gateway" <<'GATEWAY'
#!/usr/bin/env bash
echo "gateway 1: link to node 0 verified (stand-in)" >&2
exec sleep 30
GATEWAY
cat >"$servers/gs_bot" <<'BOT'
#!/usr/bin/env bash
exit 0
BOT
chmod +x "$servers"/*
REDIS_SERVER=$redis_server REDIS_CLI=$redis_cli LOGIC_REDIS=$fixture/2.redis OUT_DIR=$fixture/2 \
    bash "$runner" "$servers" 1 1 1 1 1 >"$fixture/2.log" 2>&1 || { cat "$fixture/2.log" >&2; fail "2: the run failed"; }
used=$(sed -n 's/^127\.0\.0\.1://p' "$fixture/2.redis")
[[ -n $used && $used != "$port" ]] || fail "2: the run used the foreign Redis's port $port"
[[ $("$redis_cli" -h 127.0.0.1 -p "$port" get foreign:key) == kept &&
   $("$redis_cli" -h 127.0.0.1 -p "$port" get foreign:other) == 42 &&
   $("$redis_cli" -h 127.0.0.1 -p "$port" dbsize) == 2 ]] || fail "2: the foreign Redis lost data"
! "$redis_cli" -h 127.0.0.1 -p "$used" ping >/dev/null 2>&1 || fail "2: the run left its Redis running"
echo "test_run_demo: passed (foreign Redis on $port kept its 2 keys; the run used $used)"
