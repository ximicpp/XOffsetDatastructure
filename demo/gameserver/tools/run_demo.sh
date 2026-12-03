#!/usr/bin/env bash
# Runs the game server demo on one machine: Redis, logic nodes, a gateway and
# the bots, then prints the bots' report and every server's last metrics.
#
#   demo/gameserver/tools/run_demo.sh BIN_DIR [bots] [seconds] [rate] [nodes] [shards]
#
# BIN_DIR holds gs_logic, gs_gateway and gs_bot. Needs redis-server and
# redis-cli on PATH (or REDIS_SERVER=/path, REDIS_CLI=/path). The script starts
# a Redis of its own on 127.0.0.1 with a new data directory and never touches
# another server's data: REDIS_PORT names its port (then a port already in use
# is an error), unset it takes the first free port from 6390. The servers
# listen on 127.0.0.1. Ports: GATEWAY_PORT (7100) and
# GATEWAY_ADMIN_PORT (GATEWAY_PORT + 1),
# logic nodes from NODE_PORT (7200). Logs and the JSON report go to OUT_DIR
# (default: a new temporary directory). The gateway and the bots share a new
# ticket secret (OUT_DIR/auth.key). Exit status: the bots' (0 = every check
# passed).
set -euo pipefail

BIN=${1:?usage: run_demo.sh BIN_DIR [bots] [seconds] [rate] [nodes] [shards]}
BOTS=${2:-200}
SECONDS_=${3:-10}
RATE=${4:-10}
NODES=${5:-2}
SHARDS=${6:-4}
REDIS_SERVER=${REDIS_SERVER:-redis-server}
REDIS_CLI=${REDIS_CLI:-redis-cli}
REDIS_PORT=${REDIS_PORT:-}
GATEWAY_PORT=${GATEWAY_PORT:-7100}
NODE_PORT=${NODE_PORT:-7200}
RECONNECTS=${RECONNECTS:-20}
MIGRATIONS=${MIGRATIONS:-20}
OUT_DIR=${OUT_DIR:-$(mktemp -d "${TMPDIR:-/tmp}/gsdemo.XXXXXX")}
mkdir -p "$OUT_DIR"
head -c 32 /dev/urandom > "$OUT_DIR/auth.key"
GATEWAY_ADMIN_PORT=${GATEWAY_ADMIN_PORT:-$((GATEWAY_PORT + 1))}

pids=()
cleanup() {
    for p in "${pids[@]}"; do kill "$p" 2>/dev/null || true; done
    wait 2>/dev/null || true
}
trap cleanup EXIT

# True while the process runs (a child that exited is a zombie until waited for).
alive() {
    local st
    st=$(ps -o stat= -p "$1" 2>/dev/null) || return 1
    [[ -n $st && $st != Z* ]]
}
# Waits until LOG (written by PID) has a line with TEXT; false when PID exits or
# after 15 seconds (a node gives Redis 10 s to answer at startup).
wait_for_log() {
    local pid=$1 text=$2 log=$3
    for _ in $(seq 150); do
        grep -Fq -- "$text" "$log" 2>/dev/null && return 0
        alive "$pid" || break
        sleep 0.1
    done
    grep -Fq -- "$text" "$log" 2>/dev/null
}

# The demo's own Redis: AOF with an fsync every second, as a deployment would
# run it, in a new directory. start_redis PORT is true when the server that
# answers on 127.0.0.1:PORT is the process started here (its INFO process_id);
# a server that was already there is never written to.
redis_dir=$(mktemp -d "$OUT_DIR/redis.XXXXXX")
redis_pid=""
start_redis() {
    local port=$1 info
    "$REDIS_SERVER" --bind 127.0.0.1 --port "$port" --save "" --appendonly yes --appendfsync everysec \
        --dir "$redis_dir" --daemonize no >>"$OUT_DIR/redis.log" 2>&1 &
    redis_pid=$!
    for _ in $(seq 50); do
        if info=$("$REDIS_CLI" -h 127.0.0.1 -p "$port" --raw info server 2>/dev/null) &&
            grep -Fxq "process_id:$redis_pid" <<<"${info//$'\r'/}"; then
            return 0
        fi
        alive "$redis_pid" || break
        sleep 0.1
    done
    kill "$redis_pid" 2>/dev/null || true
    wait "$redis_pid" 2>/dev/null || true
    return 1
}
if [[ -n $REDIS_PORT ]]; then
    start_redis "$REDIS_PORT" ||
        { echo "run_demo.sh: no Redis of this run on 127.0.0.1:$REDIS_PORT (port in use?); see $OUT_DIR/redis.log" >&2; exit 1; }
else
    for port in $(seq 6390 6439); do
        if "$REDIS_CLI" -h 127.0.0.1 -p "$port" ping >/dev/null 2>&1; then continue; fi  # another server's
        start_redis "$port" && { REDIS_PORT=$port; break; }
    done
    [[ -n $REDIS_PORT ]] ||
        { echo "run_demo.sh: could not start Redis on 127.0.0.1:6390-6439; see $OUT_DIR/redis.log" >&2; exit 1; }
fi
pids+=("$redis_pid")

node_list=""
for ((i = 0; i < NODES; i++)); do
    node_list+="${node_list:+,}127.0.0.1:$((NODE_PORT + i))"
done
for ((i = 0; i < NODES; i++)); do
    "$BIN/gs_logic" --node "$i" --nodes "$node_list" --shards "$SHARDS" --bind 127.0.0.1 \
        --redis "127.0.0.1:$REDIS_PORT" --spill-file "$OUT_DIR/node$i.spill" >"$OUT_DIR/logic$i.log" 2>&1 &
    pids+=($!)
done
# Each node listens before the gateway connects (pids[0] is Redis).
for ((i = 0; i < NODES; i++)); do
    wait_for_log "${pids[i + 1]}" "node $i: listening on " "$OUT_DIR/logic$i.log" ||
        { echo "run_demo.sh: logic node $i did not start; see $OUT_DIR/logic$i.log" >&2; exit 1; }
done
"$BIN/gs_gateway" --id 1 --port "$GATEWAY_PORT" --nodes "$node_list" --bind 127.0.0.1 \
    --rate 100 --auth-secret-file "$OUT_DIR/auth.key" --admin-port "$GATEWAY_ADMIN_PORT" \
    >"$OUT_DIR/gateway.log" 2>&1 &
pids+=($!)
for _ in $(seq 50); do
    [ "$(grep -c verified "$OUT_DIR/gateway.log" || true)" -ge "$NODES" ] && break
    sleep 0.1
done

# CPU seconds a process has used so far (Linux /proc; empty elsewhere).
cpu_seconds() {
    local stat
    stat=$(cat "/proc/$1/stat" 2>/dev/null) || return 0
    # After the ") " that ends the command name, utime and stime are fields 12 and 13.
    awk -v hz="$(getconf CLK_TCK)" '{ printf "%.2f", ($12 + $13) / hz }' <<<"${stat##*) }"
}
names=(redis)
for ((i = 0; i < NODES; i++)); do names+=("logic$i"); done
names+=(gateway)
declare -a cpu0
for i in "${!pids[@]}"; do cpu0[i]=$(cpu_seconds "${pids[i]}"); done

status=0
"$BIN/gs_bot" --gateway "127.0.0.1:$GATEWAY_PORT" --gateway-admin "127.0.0.1:$GATEWAY_ADMIN_PORT" \
    --redis "127.0.0.1:$REDIS_PORT" --auth-secret-file "$OUT_DIR/auth.key" \
    --bots "$BOTS" --seconds "$SECONDS_" --rate "$RATE" --nodes "$NODES" \
    --reconnects "$RECONNECTS" --migrations "$MIGRATIONS" \
    --report "$OUT_DIR/report.json" 2>"$OUT_DIR/bot.log" || status=$?

if [ -r /proc/self/stat ]; then
    echo
    echo "== server CPU during the bot run (seconds) =="
    for i in "${!pids[@]}"; do
        now=$(cpu_seconds "${pids[i]}")
        awk -v n="${names[i]}" -v a="${cpu0[i]:-0}" -v b="${now:-0}" 'BEGIN { printf "%-8s %.2f\n", n, b - a }'
    done
fi
sleep 5.2  # one more metrics line from every server
echo
echo "== servers (last metrics line) =="
for f in "$OUT_DIR"/logic*.log "$OUT_DIR/gateway.log"; do
    grep -E '^(node|gateway) [0-9]+: (players|sessions)' "$f" | tail -n 1 || true
done
redis_keys=$("$REDIS_CLI" -h 127.0.0.1 -p "$REDIS_PORT" dbsize 2>/dev/null || true)
redis_memory=$("$REDIS_CLI" -h 127.0.0.1 -p "$REDIS_PORT" info memory 2>/dev/null | grep '^used_memory_human' | cut -d: -f2 | tr -d '\r' || true)
echo "redis (127.0.0.1:$REDIS_PORT): $redis_keys keys, $redis_memory"
echo "logs and report.json: $OUT_DIR"
exit "$status"
