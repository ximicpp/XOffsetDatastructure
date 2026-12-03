#!/usr/bin/env bash
# Fault-injection tests of the game server demo (demo/gameserver/README.md).
#
#   demo/gameserver/tools/run_faults.sh BIN_DIR SCENARIO...
#
# BIN_DIR holds gs_logic, gs_logic_v1, gs_gateway, gs_bot and gs_client_noexc
# (or gs_client). SCENARIO is a name from the
# list below, `all`, or `required` (the names in tools/faults_required.txt).
# Each scenario starts its own Redis, logic nodes, gateways and bots, injects
# its fault, and checks the outcome with the bots' exit status and the
# servers' /metrics (admin ports on 127.0.0.1). A scenario named in
# faults_required.txt must pass; the others are report-only: their result is
# printed and written to the summary, the exit status leaves them out.
#
# Checks every scenario makes: the bots exit with 0 (no timeouts, every
# command answered, completion of the target, a random sample of saves equal
# to the replicas); no server exits on its own; after SIGTERM every server
# exits with 0. The bots are mixed clients: V1_SHARE (default 0.3) of them
# play the previous release (game_v1::Player, no vip_level), the others the
# current one.
#
#   baseline       1,000 bots x 10 cmd/s for 20 s with session resumes,
#                  migrations and the hostile-client checks; no fault. The
#                  servers count every hostile input they refused
#   node-kill      kill -9 logic node 1 at second 4, restart it at second 5;
#                  its players are back within 5 s, every one of them told
#                  rolled_back, commands during the outage end retry_later
#   gateway-kill   kill -9 the gateway at second 4; the nodes must unload and
#                  save its players within the detach grace (3 s) + 2 s; the
#                  gateway comes back at second 10
#   multi-gateway  2 gateways; 50 bots log in again through the second one:
#                  the first closes their old connections (l_kick), one
#                  session per player; the second refuses connections over
#                  --max-connections
#   slow-client    20 clients ask for key deltas 200 times a second and never
#                  read: the gateway closes all 20, its RSS grows < 20 MiB,
#                  the other bots' p99 while they send stays under twice
#                  normal (the median of the 4-second windows without them)
#   overload       1,000 bots at 10 cmd/s, then 200 cmd/s for 10 s, then 10
#                  again: the excess gets rate_limited or busy, RSS stays
#                  bounded, p99 is back under twice normal 5 s after the drop
#                  (medians of 3-second windows before and after)
#   redis-restart  kill -9 Redis at second 4, restart it at second 5: the
#                  nodes count failed save rounds, the backlog is empty 5 s
#                  after the restart
#   redis-down     Redis stopped (SIGSTOP) for 10 s: loaded players keep
#                  playing (95% completion), new logins get
#                  storage_unavailable, /healthz answers 503, the backlog
#                  stays at most one save per loaded entity and is empty 5 s
#                  after Redis is back
#   redis-down-shutdown  Redis shut down, then SIGTERM to logic node 1: it
#                  exits with 4 and leaves its spill file; Redis and node 1
#                  start again, node 1 writes the spill file, and the saves
#                  equal the replicas
#   fencing        SIGSTOP logic node 1; the script takes 10 of its players
#                  over in Redis as a new incarnation of node 1 and writes
#                  their saves of 2 s earlier; SIGCONT: the old process's
#                  saves of them are refused, it exits with 3 (superseded),
#                  Redis keeps the takeover's saves; node 1 starts again
#   capacity       40,000 players on one logic node through 3 gateways
#                  (--max-players 40000): fewer than 20,000 mappings, the
#                  40,001st login is refused with full
#   login-storm    40,000 bots log in at once (2 nodes, 3 gateways): all in
#                  within 30 s, no heartbeat closes, no shard stall over
#                  50 ms up to 3 s after the last login
#   migrate-under-load  200 bots x 10 cmd/s (2,000 cmd/s) and 20 migrations
#                  a second for 10 s: all 200 complete, every command is
#                  answered, l_unknown no more often than migrations
#   migrate-kill   200 migrations from node 0 to node 1 in progress (node 1
#                  stopped with SIGSTOP), then (a) kill -9 the target, or
#                  (b) kill -9 the source and SIGCONT the target; the dead
#                  node starts again. Every player's owner record in Redis
#                  names one live node, that node holds it, and the bots'
#                  saves equal their replicas
#   migrate-bounce 200 bots x 10 cmd/s and 100 migrations, each sent back to
#                  its source as soon as the gateway routes the session to
#                  the target (gs_bot --bounce), so the l_moved notices of
#                  both moves cross on the two nodes' links: every move
#                  completes, every moved session has downlinks again within
#                  2 s (its new owner's key deltas, or a resync), the saves
#                  equal the replicas. Reports the former owners' downlinks
#                  the gateway dropped, apply failures and resyncs
#   migrate-redis-refuses  under load Redis refuses writes (maxmemory 1) for
#                  5 s while node 0 migrates 50 players to node 1 and node 1
#                  50 to node 0: no player is lost, every migration ends
#                  (handed over, or served by its source again); after
#                  Redis accepts writes again the backlog drains, 50 more
#                  migrations complete, every owner record names the node
#                  that holds the player, and the saves equal the replicas
#   migrate-lagging-link  the gateway reaches node 0 through
#                  tools/delay_link.py (node 0's bytes 50 ms late); 200 bots
#                  x 10 cmd/s, 100 migrations. A player leaving node 0 is
#                  routed to node 1 while node 0's last deltas are still on
#                  the slow link: the gateway drops them (more than 0), no
#                  delta fails to apply, no resync, the commands they
#                  acknowledged end by the new owner's key deltas (no
#                  timeout), every moved session has downlinks again within
#                  2 s
#   drain          POST /drain on node 1 under load: no players left on it,
#                  SIGTERM (exit 0), start again, POST /rebalance on node 0:
#                  node 1 holds its players again; no bot connection drops
#   rolling-upgrade  both nodes start as gs_logic_v1 (the previous release,
#                  no vip_level); under load each one is drained, stopped,
#                  started as gs_logic and given its players back: no bot
#                  connection drops, vip_level is set in the saves (a
#                  release-2 rule) and seen by the current-release bots, the
#                  previous-release bots stay in step (every save equals its
#                  replica, for both releases)
#   config-reload  under load a new configuration table (farm upgrades 60
#                  gold per level instead of 100) is written and POST
#                  /reload-config sent to both nodes: the bots see the new
#                  price in every upgrade after it and the old one in every
#                  upgrade before it, every shard takes the table (one job
#                  of its loop) in under 10 ms; the p99 of each 3-second
#                  window is reported
#   windows-client gs_client, the console client on the client core, next to
#                  200 bots: login, 100 commands, the connection dropped with
#                  a command in flight and the session resumed, logout; every
#                  command answered, and its replicas equal the save in Redis
#                  field by field (gs_bot --check-replica). GS_CLIENT_EXE
#                  names a Windows build (tools/windows_client.sh: MSVC
#                  /EHs-c-) to run under wine; without it the native
#                  gs_client_noexc runs
#
# Run by name only (not in `all`):
#
#   perf           same-machine A/B: 2,000 bots x 10 cmd/s (a fixed 20,000
#                  commands a second) for 20 s, no fault. Reports the logic
#                  nodes' CPU per command (process_cpu_seconds_total over
#                  gs_node_commands_total, both nodes, from 3 s into the
#                  measurement to 3 s before its end), the gateway's CPU
#                  over the same commands, p50, p99 and the nodes' RSS;
#                  writes them to perf.tsv. Old and new
#                  binaries take turns (tools/perf_ab.sh)
#   soak           30 minutes (GS_SOAK_SECONDS) of 1,000 bots x 5 cmd/s with
#                  session resumes all along; from minute 6 to 27 a fault
#                  every 90 to 150 s, the four kinds in a random order
#                  (GS_SOAK_SEED), then again: a logic node killed, a logic
#                  node stopped (SIGTERM), each started again, Redis killed
#                  and started again, or 100 players migrated and
#                  rebalanced back. Every command answered, the saves equal the
#                  replicas, and each server's RSS grows less than 5% from
#                  minute 5 to minute 30 (medians of three samples 10 s
#                  apart; Redis is reported)
#
# The default topology: 1 Redis (AOF, fsync every second, so a Redis
# restart tests the nodes and not Redis's own losses), 2 logic nodes with 2
# shards each, 1 gateway (100 commands per second per session), 200 bots x
# 10 cmd/s for 12 s; faults are timed from the start of the bots'
# measurement. Gateways and bots share a new ticket secret (auth.key in
# OUT_DIR).
#
# Env: REDIS_SERVER and REDIS_CLI (default: from PATH), GS_FAULTS_PORT (base
# port, default 17000; uses the 60 ports above it), OUT_DIR (logs, reports
# and summary.tsv; default a new temporary directory), V1_SHARE (the bots of
# the previous release, 0 to 1), GS_CLIENT_EXE and WINE (windows-client),
# GS_NODE_ARGS (more arguments for every logic node, such as --baseline
# touches or --delta-digest on).
# Needs bash 5, curl and python3.
set -uo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
BIN=${1:?usage: run_faults.sh BIN_DIR SCENARIO... (or all, required)}
shift
[[ $# -gt 0 ]] || { echo "usage: run_faults.sh BIN_DIR SCENARIO... (or all, required)" >&2; exit 2; }
BIN=$(cd "$BIN" && pwd)
REDIS_SERVER=${REDIS_SERVER:-redis-server}
REDIS_CLI=${REDIS_CLI:-redis-cli}
P=${GS_FAULTS_PORT:-17000}
OUT_ROOT=${OUT_DIR:-$(mktemp -d "${TMPDIR:-/tmp}/gsfaults.XXXXXX")}
mkdir -p "$OUT_ROOT"
OUT_ROOT=$(cd "$OUT_ROOT" && pwd)
SECRET=$OUT_ROOT/auth.key
head -c 32 /dev/urandom > "$SECRET"

ALL_SCENARIOS="baseline node-kill gateway-kill multi-gateway slow-client overload redis-restart redis-down
redis-down-shutdown fencing capacity login-storm migrate-under-load migrate-kill migrate-bounce migrate-redis-refuses
migrate-lagging-link drain rolling-upgrade config-reload windows-client"
ALL_SCENARIOS=$(echo $ALL_SCENARIOS)
BY_NAME_SCENARIOS="perf soak"
REQUIRED=$(grep -vE '^\s*(#|$)' "$HERE/faults_required.txt" | awk '{print $1}' | paste -sd ' ' -)

scenarios=()
for a in "$@"; do
    case $a in
        all) scenarios+=($ALL_SCENARIOS) ;;
        required) scenarios+=($REQUIRED) ;;
        *) [[ " $ALL_SCENARIOS $BY_NAME_SCENARIOS " == *" $a "* ]] ||
               { echo "unknown scenario: $a ($ALL_SCENARIOS $BY_NAME_SCENARIOS)" >&2; exit 2; }
           scenarios+=("$a") ;;
    esac
done

log() { printf '[faults %s] %s\n' "$(date -u +%H:%M:%S)" "$*" >&2; }

# ---------------------------------------------------------------- servers

# Per scenario: SC (name), SC_DIR, NODES, SHARDS, GATEWAYS, NODE_ARGS, GW_ARGS,
# GW_NODES (the gateways' --nodes; default: the nodes themselves).
RP=$P
node_port() { echo $((P + 10 + $1)); }
node_admin() { echo $((P + 20 + $1)); }
gw_port() { echo $((P + 30 + $1)); }
gw_admin() { echo $((P + 40 + $1)); }
link_port() { echo $((P + 50 + $1)); }   # tools/delay_link.py in front of node I

declare -A PID        # role -> pid (redis, node0, node1, gw1, ...)
declare -A KILLED     # role -> 1 when the scenario killed it on purpose (and did not restart it)
declare -A BOT_PID
declare -A GW_ARGS_BY  # gateway -> extra arguments (one string)
declare -A NODE_BIN_BY  # node -> its binary (default gs_logic)

start_redis() {
    local mode=${1:-aof}
    if "$REDIS_CLI" -p "$RP" ping >/dev/null 2>&1; then  # left over from an earlier run: its data would leak in
        log "$SC: a Redis already answers on port $RP"
        return 1
    fi
    local args=(--port "$RP" --bind 127.0.0.1 --save "" --daemonize no --dir "$SC_DIR")
    if [[ $mode == aof ]]; then args+=(--appendonly yes --appendfsync everysec); else args+=(--appendonly no); fi
    "$REDIS_SERVER" "${args[@]}" >>"$SC_DIR/redis.log" 2>&1 &
    PID[redis]=$!
    for _ in $(seq 100); do
        "$REDIS_CLI" -p "$RP" ping >/dev/null 2>&1 && alive "${PID[redis]}" && return 0
        sleep 0.05
    done
    log "$SC: redis did not start"
    return 1
}

node_list() {
    local l="" i
    for ((i = 0; i < NODES; i++)); do l+="${l:+,}127.0.0.1:$(node_port $i)"; done
    echo "$l"
}

start_node() {
    local i=$1
    "$BIN/${NODE_BIN_BY[$i]:-gs_logic}" --node "$i" --nodes "$(node_list)" --shards "$SHARDS" --redis "127.0.0.1:$RP" \
        --admin-port "$(node_admin "$i")" --spill-file "$SC_DIR/node$i.spill" "${NODE_ARGS[@]}" ${GS_NODE_ARGS:-} \
        >>"$SC_DIR/logic$i.log" 2>&1 &
    PID[node$i]=$!
    unset "KILLED[node$i]"
}

start_gateway() {
    local g=$1
    local extra=(${GW_ARGS_BY[$g]:-})
    "$BIN/gs_gateway" --id "$g" --port "$(gw_port "$g")" --nodes "${GW_NODES:-$(node_list)}" \
        --rate 100 --auth-secret-file "$SECRET" --admin-port "$(gw_admin "$g")" "${GW_ARGS[@]}" "${extra[@]}" \
        >>"$SC_DIR/gateway$g.log" 2>&1 &
    PID[gw$g]=$!
    unset "KILLED[gw$g]"
}

# The sum of a metric's samples (all label sets, or those whose labels contain
# FILTER); NA when the process does not answer.
metric() {
    local port=$1 name=$2 filter=${3:-}
    curl -s --max-time 3 "http://127.0.0.1:$port/metrics" 2>/dev/null | awk -v n="$name" -v f="$filter" '
        $1 !~ /^#/ { k = $1; sub(/\{.*/, "", k); if (k == n && (f == "" || index($1, f) > 0)) { s += $2; found = 1 } }
        END { if (found) printf "%.15g\n", s; else print "NA" }'
}

# Waits until the shell condition `cond` holds; false after `secs` seconds.
wait_until() {
    local secs=$1 cond=$2 deadline
    deadline=$(( $(now_ms) + secs * 1000 ))
    while ! eval "$cond"; do
        (( $(now_ms) >= deadline )) && return 1
        sleep 0.1
    done
}

now_ms() { local t=${EPOCHREALTIME/./}; echo $(( t / 1000 )); }

# True while the process runs (a child that exited is a zombie until waited for).
alive() {
    local st
    st=$(ps -o stat= -p "$1" 2>/dev/null) || return 1
    [[ -n $st && $st != Z* ]]
}

# Float comparison: lt A B is true when A < B.
lt() { awk -v a="$1" -v b="$2" 'BEGIN { exit !(a + 0 < b + 0) }'; }

max_shard_stall() {   # seconds, the longest job or save round on any shard of the nodes
    local i
    for i in 0 1; do
        curl -s "http://127.0.0.1:$(node_admin $i)/metrics" | awk '$1 ~ /^gs_node_shard_max_stall_seconds/ {print $2}'
    done | sort -g | tail -n 1
}

gateway_links_up() {   # every gateway has a verified link to every node
    local g v
    for ((g = 1; g <= GATEWAYS; g++)); do
        v=$(metric "$(gw_admin "$g")" gs_gateway_node_up)
        [[ $v == "$NODES" ]] || return 1
    done
}

start_cluster() {   # [redis mode]
    start_redis "${1:-aof}" || return 1
    local i g
    for ((i = 0; i < NODES; i++)); do start_node "$i"; done
    sleep 0.3
    for ((g = 1; g <= GATEWAYS; g++)); do start_gateway "$g"; done
    wait_until 15 gateway_links_up || { log "$SC: gateway links not up"; return 1; }
}

# start_bots NAME GATEWAY ARGS...: one gs_bot process.
start_bots() {
    local name=$1 g=$2
    shift 2
    "$BIN/gs_bot" --gateway "127.0.0.1:$(gw_port "$g")" --gateway-admin "127.0.0.1:$(gw_admin "$g")" \
        --redis "127.0.0.1:$RP" --nodes "$NODES" --auth-secret-file "$SECRET" --v1-share "${V1_SHARE:-0.3}" \
        --report "$SC_DIR/$name.json" "$@" >"$SC_DIR/$name.out" 2>"$SC_DIR/$name.log" &
    BOT_PID[$name]=$!
}

wait_measuring() {   # NAME [secs]: until the bots start measuring
    wait_until "${2:-90}" "grep -q '^bot: measuring' '$SC_DIR/$1.log' 2>/dev/null"
}

wait_bots() {   # sets BOT_RC[name]
    local n
    for n in "${!BOT_PID[@]}"; do
        wait "${BOT_PID[$n]}"
        BOT_RC[$n]=$?
    done
}
declare -A BOT_RC

json() {   # FILE KEY: a number from a bot's report
    python3 -c 'import json, sys
try:
    d = json.load(open(sys.argv[1]))
    v = d
    for k in sys.argv[2].split("."):
        v = v[int(k)] if isinstance(v, list) else v[k]
    print(v)
except Exception:
    print("NA")' "$1" "$2"
}

# ---------------------------------------------------------------- checks

check() {   # DESCRIPTION OK(0|1) [DETAIL]
    local what=$1 ok=$2 detail=${3:-}
    if [[ $ok == 1 ]]; then
        printf '  ok      %s%s\n' "$what" "${detail:+ ($detail)}" | tee -a "$SC_DIR/checks.txt" >&2
    else
        printf '  FAILED  %s%s\n' "$what" "${detail:+ ($detail)}" | tee -a "$SC_DIR/checks.txt" >&2
        SC_FAILED=1
    fi
}

note() { printf '  note    %s\n' "$*" | tee -a "$SC_DIR/checks.txt" >&2; NOTES+="${NOTES:+; }$*"; }

# The bots' exit status and their reports.
check_bots() {
    local n rc
    for n in $(printf '%s\n' "${!BOT_RC[@]}" | sort); do
        rc=${BOT_RC[$n]}
        check "gs_bot $n exits with 0" "$([[ $rc == 0 ]] && echo 1 || echo 0)" \
            "$(tail -n 1 "$SC_DIR/$n.out" 2>/dev/null); completed $(json "$SC_DIR/$n.json" completed) of $(json "$SC_DIR/$n.json" target), timeouts $(json "$SC_DIR/$n.json" timeouts), unanswered $(json "$SC_DIR/$n.json" unresolved), saves $(json "$SC_DIR/$n.json" verified)/$(json "$SC_DIR/$n.json" verify_checked)"
    done
}

# No server died on its own; then SIGTERM each one and expect exit status 0.
stop_cluster() {
    local role pid rc up wd
    for role in $(printf '%s\n' "${!PID[@]}" | sort); do
        [[ $role == redis || -n ${KILLED[$role]:-} ]] && continue
        pid=${PID[$role]}
        if alive "$pid"; then up=1; else up=0; fi
        check "$role still running before shutdown" "$up"
    done
    for role in $(printf '%s\n' "${!PID[@]}" | sort); do
        [[ $role == redis || -n ${KILLED[$role]:-} ]] && continue
        kill -TERM "${PID[$role]}" 2>/dev/null
    done
    for role in $(printf '%s\n' "${!PID[@]}" | sort); do
        [[ $role == redis || -n ${KILLED[$role]:-} ]] && continue
        pid=${PID[$role]}
        ( sleep 20; kill -9 "$pid" 2>/dev/null ) &
        wd=$!
        wait "$pid" 2>/dev/null
        rc=$?
        kill "$wd" 2>/dev/null
        wait "$wd" 2>/dev/null
        check "$role exits with 0 after SIGTERM" "$([[ $rc == 0 ]] && echo 1 || echo 0)" \
            "status $rc$([[ $rc == 137 ]] && echo ', killed after 20 s')"
    done
    [[ -n ${PID[redis]:-} ]] && kill -9 "${PID[redis]}" 2>/dev/null
    wait 2>/dev/null
}

kill_all() {
    local role n
    for role in "${!PID[@]}"; do kill -9 "${PID[$role]}" 2>/dev/null; done
    for n in "${!BOT_PID[@]}"; do kill -9 "${BOT_PID[$n]}" 2>/dev/null; done
    wait 2>/dev/null
}

# kill -9 of a server the scenario stops on purpose (reaped quietly).
kill9() {
    local role=$1
    kill -9 "${PID[$role]}" 2>/dev/null
    wait "${PID[$role]}" 2>/dev/null
    KILLED[$role]=1
}

# The players a node holds (all shards).
node_players() { metric "$(node_admin "$1")" gs_node_players; }

# SIGTERM to logic node I and wait for it (kill -9 after 20 s); STOP_RC is
# its exit status. The scenario starts it again or leaves it stopped.
stop_node() {
    local pid=${PID[node$1]} wd
    kill -TERM "$pid" 2>/dev/null
    ( sleep 20; kill -9 "$pid" 2>/dev/null ) &
    wd=$!
    wait "$pid" 2>/dev/null
    STOP_RC=$?
    kill "$wd" 2>/dev/null
    wait "$wd" 2>/dev/null
    KILLED[node$1]=1
}

# POST to an admin port: ADMIN_CODE is the HTTP status, ADMIN_BODY the body.
admin_post() {
    ADMIN_CODE=$(curl -s -o "$SC_DIR/admin.body" -w '%{http_code}' -X POST --max-time 10 "http://127.0.0.1:$1$2" 2>/dev/null)
    ADMIN_CODE=${ADMIN_CODE:-000}
    ADMIN_BODY=$(tr -d '\n' < "$SC_DIR/admin.body" 2>/dev/null)
}

# Both logic nodes have a verified link to each other, and the gateways to both.
mesh_up() {
    [[ $(metric "$(node_admin 0)" gs_node_peer_up) == 1 && $(metric "$(node_admin 1)" gs_node_peer_up) == 1 ]] &&
        gateway_links_up
}

# The owner records of players FIRST..FIRST+N-1 in Redis: "dead none n0 n1"
# (records naming an incarnation that is no longer its node's, no record,
# then the records naming each live node).
OWNERS_LUA='local first, n, nodes = tonumber(ARGV[1]), tonumber(ARGV[2]), tonumber(ARGV[3])
local live, dead, none = {}, 0, 0
for i = 0, nodes - 1 do live[i] = 0 end
for id = first, first + n - 1 do
  local cur = redis.call("GET", "gs:owner:player:" .. id)
  if not cur then none = none + 1 else
    local node, inc = string.match(cur, "^(%d+):(%d+):")
    if node and redis.call("GET", "gs:node:" .. node) == inc then
      live[tonumber(node)] = live[tonumber(node)] + 1
    else dead = dead + 1 end
  end
end
local out = {dead, none}
for i = 0, nodes - 1 do out[#out + 1] = live[i] end
return out'
owners() { "$REDIS_CLI" -p "$RP" EVAL "$OWNERS_LUA" 0 "$1" "$2" "$NODES" 2>/dev/null | paste -sd ' ' -; }

# ---------------------------------------------------------------- scenarios

# at_least WHAT VALUE MIN: a counter reached MIN.
at_least() {
    check "$1" "$([[ $2 != NA ]] && ! lt "$2" "$3" && echo 1 || echo 0)" "$2"
}

nodes_sum() {   # NAME [FILTER]: a metric summed over the logic nodes
    local i v t=0
    for ((i = 0; i < NODES; i++)); do
        v=$(metric "$(node_admin "$i")" "$1" "${2:-}")
        [[ $v == NA ]] && { echo NA; return; }
        t=$(awk -v a="$t" -v b="$v" 'BEGIN { printf "%.15g\n", a + b }')
    done
    echo "$t"
}

sc_baseline() {
    start_cluster || return 1
    start_bots bots 1 --bots 1000 --seconds 20 --rate 10 --reconnects 20 --migrations 20 --hostile 1
    wait_bots
    check_bots
    # The hostile inputs, as the servers counted them.
    local gw
    gw=$(gw_admin 1)
    at_least "the gateway refused 2 hellos (bad schema, other protocol version)" "$(metric "$gw" gs_gateway_refused_hellos_total)" 2
    at_least "the gateway refused 2 forged tickets (one under another player's id)" \
        "$(metric "$gw" gs_gateway_refused_logins_total 'reason="bad_ticket"')" 2
    at_least "the gateway refused 1 expired ticket" "$(metric "$gw" gs_gateway_refused_logins_total 'reason="expired_ticket"')" 1
    at_least "the gateway answered rate_limited" "$(metric "$gw" gs_gateway_results_total 'code="rate_limited"')" 1
    at_least "the nodes answered 1 replayed seq with duplicate" "$(nodes_sum gs_node_results_total 'code="duplicate"')" 1
    at_least "the nodes answered 2 malformed commands" "$(nodes_sum gs_node_results_total 'code="malformed"')" 2
    at_least "the nodes refused 2 commands (another player, unknown kind)" "$(nodes_sum gs_node_results_total 'code="refused"')" 2
    note "p50 $(json "$SC_DIR/bots.json" latency_us.p50) us, p99 $(json "$SC_DIR/bots.json" latency_us.p99) us, mean $(json "$SC_DIR/bots.json" latency_us.mean) us, $(json "$SC_DIR/bots.json" throughput) cmd/s"
}

sc_node_kill() {
    start_cluster || return 1
    start_bots bots 1 --bots 200 --seconds 12 --rate 10 --hostile 0 --outage-ms 4000,6000
    wait_measuring bots || return 1
    sleep 4
    local before
    before=$(node_players 1)
    kill9 node1
    log "$SC: node 1 killed ($before players)"
    sleep 1
    start_node 1
    log "$SC: node 1 restarted"
    local back=0
    wait_until 5 '[[ $(node_players 1) == "$before" ]]' && back=1
    check "node 1 holds its $before players again within 5 s of the restart" "$back" "now $(node_players 1)"
    wait_bots
    check_bots
    local told
    told=$(json "$SC_DIR/bots.json" rolled_back_bots)
    check "every bot of node 1 was told rolled_back (a login on its live connection)" \
        "$([[ $told != NA && $before != NA ]] && ! lt "$told" "$before" && echo 1 || echo 0)" "$told of $before bots"
    at_least "commands during the outage ended retry_later" "$(json "$SC_DIR/bots.json" results.retry_later)" 1
    note "throughput $(json "$SC_DIR/bots.json" throughput) cmd/s (target 2000)"
}

sc_gateway_kill() {
    NODE_ARGS=(--detach-grace-ms 3000)
    start_cluster || return 1
    start_bots bots 1 --bots 200 --seconds 16 --rate 10 --hostile 0 --outage-ms 4000,12000
    wait_measuring bots || return 1
    sleep 4
    kill9 gw1
    log "$SC: gateway killed"
    local unloaded=0 t0
    t0=$(date +%s)
    backlog_now() {
        echo $(( $(metric "$(node_admin 0)" gs_storage_backlog_entities) + $(metric "$(node_admin 1)" gs_storage_backlog_entities) ))
    }
    wait_until 5 '[[ $(node_players 0) == 0 && $(node_players 1) == 0 && $(backlog_now) == 0 ]]' && unloaded=1
    check "both nodes unload and save the gateway's players within 3 s + 2 s" "$unloaded" \
        "players now $(node_players 0) and $(node_players 1), save backlog $(backlog_now)"
    at_least "the nodes unloaded 200 detached players" "$(nodes_sum gs_node_detached_unloads_total)" 200
    sleep $(( 6 - ($(date +%s) - t0) > 0 ? 6 - ($(date +%s) - t0) : 0 ))
    start_gateway 1
    log "$SC: gateway restarted"
    wait_bots
    check_bots
}

gw_sessions() { metric "$(gw_admin "$1")" gs_gateway_sessions; }

sc_multi_gateway() {
    GATEWAYS=2
    GW_ARGS_BY[2]="--max-connections 52"
    start_cluster || return 1
    start_bots bots 1 --bots 200 --seconds 12 --rate 10 --hostile 0 \
        --switch 50 --gateway2 "127.0.0.1:$(gw_port 2)" --switch-at-ms 4000
    wait_measuring bots || return 1
    sleep 4
    local moved=0
    wait_until 5 '[[ $(gw_sessions 1) == 150 && $(gw_sessions 2) == 50 ]]' && moved=1
    check "50 sessions moved to the second gateway, the first ended theirs" "$moved" \
        "sessions $(gw_sessions 1) and $(gw_sessions 2)"
    check "the first gateway closed the 50 old connections at the node's l_kick" \
        "$([[ $(metric "$(gw_admin 1)" gs_gateway_node_kicks_total) == 50 ]] && echo 1 || echo 0)" \
        "$(metric "$(gw_admin 1)" gs_gateway_node_kicks_total)"
    check "one session per player on the nodes (200 players)" \
        "$([[ $(nodes_sum gs_node_players_total) == 200 ]] && echo 1 || echo 0)" "$(nodes_sum gs_node_players_total)"
    # Five more connections to the second gateway: 2 fit under --max-connections 52.
    local fds=() fd i
    for i in 1 2 3 4 5; do
        exec {fd}<>"/dev/tcp/127.0.0.1/$(gw_port 2)" && fds+=("$fd")
    done
    sleep 0.5
    at_least "the second gateway refused 3 connections over --max-connections" \
        "$(metric "$(gw_admin 2)" gs_gateway_refused_connections_total)" 3
    for fd in "${fds[@]}"; do exec {fd}>&-; done
    wait_bots
    check_bots
}

sc_slow_client() {
    NODE_ARGS=(--new-player-profile slg)   # 5 KB key deltas: the unread output piles up fast
    start_cluster || return 1
    # Six 4-second windows; the slow clients start at second 8 (window 2).
    start_bots bots 1 --bots 200 --schedule 10:4,10:4,10:4,10:4,10:4,10:4 --hostile 0 \
        --slow 20 --slow-rate 200 --slow-at-ms 8000
    wait_measuring bots || return 1
    sleep 3
    local rss0 peak=0 v
    rss0=$(metric "$(gw_admin 1)" process_resident_memory_bytes)
    while alive "${BOT_PID[bots]}"; do
        v=$(metric "$(gw_admin 1)" process_resident_memory_bytes)
        [[ $v != NA ]] && (( ${v%.*} > peak )) && peak=${v%.*}
        sleep 0.5
    done
    wait_bots
    check_bots
    check "the gateway closed the 20 clients that do not read" \
        "$([[ $(metric "$(gw_admin 1)" gs_gateway_slow_client_closes_total) == 20 && $(json "$SC_DIR/bots.json" slow_closed) == 20 ]] && echo 1 || echo 0)" \
        "gateway $(metric "$(gw_admin 1)" gs_gateway_slow_client_closes_total), the clients saw $(json "$SC_DIR/bots.json" slow_closed) of $(json "$SC_DIR/bots.json" slow_started)"
    local growth=NA
    [[ $rss0 != NA ]] && growth=$(( (peak - ${rss0%.*}) / 1048576 ))
    check "the gateway's RSS grew less than 20 MiB" "$([[ $growth != NA ]] && (( growth < 20 )) && echo 1 || echo 0)" "$growth MiB"
    # A window's p99 swings by 2x on a shared 4-core machine with or without
    # slow clients, so one window before is not a stable reference. Normal is
    # the median p99 of the windows without the slow clients (window 0 starts
    # right after the logins and is left out); the slow clients send and get
    # closed within window 2.
    local p0 p1 pp
    pp=$(python3 -c 'import json, statistics, sys
try:
    p = [s["p99"] for s in json.load(open(sys.argv[1]))["segments"]]
    print(p[2], int(statistics.median([p[1]] + p[3:6])))
except Exception:
    print("NA NA")' "$SC_DIR/bots.json")
    p1=${pp% *} p0=${pp#* }
    check "the other bots' p99 while the slow clients send stays under twice normal" \
        "$([[ $p0 != NA && $p1 != NA ]] && lt "$p1" "$(( 2 * p0 ))" && echo 1 || echo 0)" \
        "$p1 us, normal $p0 us"
}

sc_overload() {
    GW_ARGS=(--rate 50)   # the default: the surge asks for more than that per session
    start_cluster || return 1
    # Windows: 4 x 3 s at 10 cmd/s, the surge (10 s at 200), 5 s at 10, then
    # 3 x 3 s at 10 (from 5 s after the drop) and a last 3 s that is not
    # compared (the bots' drain at the end lands in it).
    start_bots bots 1 --bots 1000 --schedule 10:3,10:3,10:3,10:3,200:10,10:5,10:3,10:3,10:3,10:3 --window 64 --hostile 0 \
        --min-completion 0 --verify 100
    wait_measuring bots || return 1
    sleep 21
    local role rss bound gw_rss
    for role in gw1 node0 node1; do
        case $role in
            gw1) rss=$(metric "$(gw_admin 1)" process_resident_memory_bytes); bound=512 ;;
            node*) rss=$(metric "$(node_admin "${role#node}")" process_resident_memory_bytes); bound=1024 ;;
        esac
        check "$role RSS under $bound MiB at the end of the surge" \
            "$([[ $rss != NA ]] && (( ${rss%.*} < bound * 1048576 )) && echo 1 || echo 0)" \
            "$([[ $rss != NA ]] && echo $(( ${rss%.*} / 1048576 )) MiB || echo NA)"
    done
    wait_bots
    check_bots
    local limited busy
    limited=$(json "$SC_DIR/bots.json" results.rate_limited)
    busy=$(json "$SC_DIR/bots.json" results.busy)
    at_least "the excess got rate_limited or busy" "$([[ $limited != NA && $busy != NA ]] && echo $((limited + busy)) || echo NA)" 1
    # One window's p99 swings by 2x on a shared 4-core machine (see
    # slow-client): normal is the median p99 of windows 1-3 before the surge
    # (window 0 starts right after the logins), and "back" the median of
    # the three windows from 5 s after the drop.
    local p0 p3 pp all
    pp=$(python3 -c 'import json, statistics, sys
try:
    p = [s["p99"] for s in json.load(open(sys.argv[1]))["segments"]]
    print(int(statistics.median(p[6:9])), int(statistics.median(p[1:4])), "/".join(map(str, p)))
except Exception:
    print("NA NA NA")' "$SC_DIR/bots.json")
    read -r p3 p0 all <<< "$pp"
    check "p99 is back under twice normal 5 s after the load drops" \
        "$([[ $p0 != NA && $p3 != NA ]] && lt "$p3" "$(( 2 * p0 ))" && echo 1 || echo 0)" "$p3 us, normal $p0 us"
    note "rate_limited $limited, busy $busy; segments p99 $all us"
}

sc_redis_restart() {
    start_cluster || return 1
    start_bots bots 1 --bots 200 --seconds 12 --rate 10 --hostile 0
    wait_measuring bots || return 1
    sleep 4
    kill9 redis
    log "$SC: redis killed"
    sleep 1
    start_redis
    log "$SC: redis restarted"
    local f0 f1
    sleep 1
    f0=$(metric "$(node_admin 0)" gs_storage_failures_total)
    f1=$(metric "$(node_admin 1)" gs_storage_failures_total)
    check "the nodes count failed save rounds" "$([[ $f0 != NA && $f1 != NA && $((f0 + f1)) -gt 0 ]] && echo 1 || echo 0)" "$f0 + $f1"
    local drained=0
    wait_until 5 '[[ $(metric $(node_admin 0) gs_storage_backlog_entities) == 0 && $(metric $(node_admin 1) gs_storage_backlog_entities) == 0 ]]' && drained=1
    check "the save backlog is empty within 5 s of the restart" "$drained"
    wait_bots
    check_bots
    note "redis keys at the end: $("$REDIS_CLI" -p "$RP" dbsize 2>/dev/null)"
}

backlog_sum() { nodes_sum gs_storage_backlog_entities; }
healthz() { curl -s -o /dev/null -w '%{http_code}' --max-time 3 "http://127.0.0.1:$(node_admin "$1")/healthz"; }

sc_redis_down() {
    start_cluster || return 1
    start_bots bots 1 --bots 200 --seconds 20 --rate 10 --hostile 0
    wait_measuring bots || return 1
    sleep 3
    kill -STOP "${PID[redis]}"
    log "$SC: redis stopped"
    sleep 6
    # 6 s in: past 5 x --flush-ms, both nodes are degraded.
    local h0 h1
    h0=$(healthz 0)
    h1=$(healthz 1)
    check "/healthz answers 503 on both nodes" "$([[ $h0 == 503 && $h1 == 503 ]] && echo 1 || echo 0)" "$h0, $h1"
    "$BIN/gs_bot" --gateway "127.0.0.1:$(gw_port 1)" --auth-secret-file "$SECRET" --bots 4 --first-player 9000000 \
        --expect-login-fail storage_unavailable --report "$SC_DIR/new.json" >"$SC_DIR/new.out" 2>"$SC_DIR/new.log"
    local new_rc=$?
    check "new logins are refused with storage_unavailable" "$([[ $new_rc == 0 ]] && echo 1 || echo 0)" \
        "$(head -n 1 "$SC_DIR/new.out")"
    local backlog loaded
    backlog=$(backlog_sum)
    loaded=$(( $(nodes_sum gs_node_players_total) + 16 ))   # players and the 16 alliances
    check "the backlog holds at most one save per loaded entity" \
        "$([[ $backlog != NA ]] && (( ${backlog%.*} <= loaded )) && echo 1 || echo 0)" "$backlog saves, $loaded entities"
    sleep $(( 10 - 6 - 1 ))
    kill -CONT "${PID[redis]}"
    log "$SC: redis back"
    local drained=0
    wait_until 5 '[[ $(backlog_sum) == 0 ]]' && drained=1
    check "the backlog is empty within 5 s of Redis coming back" "$drained" "now $(backlog_sum)"
    at_least "the nodes counted failed save rounds" "$(nodes_sum gs_storage_failures_total)" 1
    check "/healthz answers 200 again" "$([[ $(healthz 0) == 200 && $(healthz 1) == 200 ]] && echo 1 || echo 0)"
    wait_bots
    check_bots
    note "backlog $backlog of $loaded entities, completion $(json "$SC_DIR/bots.json" completed) of $(json "$SC_DIR/bots.json" target)"
}

sc_redis_down_shutdown() {
    NODE_ARGS=(--shutdown-timeout-ms 3000)
    start_cluster || return 1
    start_bots bots 1 --bots 200 --seconds 16 --rate 10 --hostile 0 --outage-ms 4000,13000
    wait_measuring bots || return 1
    sleep 4
    kill -TERM "${PID[redis]}"
    wait "${PID[redis]}" 2>/dev/null
    log "$SC: redis shut down"
    sleep 1
    kill -TERM "${PID[node1]}"
    local rc
    wait "${PID[node1]}" 2>/dev/null
    rc=$?
    KILLED[node1]=1
    log "$SC: node 1 stopped with status $rc"
    check "node 1 exits with 4 (saves not written)" "$([[ $rc == 4 ]] && echo 1 || echo 0)" "status $rc"
    check "node 1 left its spill file" "$([[ -s $SC_DIR/node1.spill ]] && echo 1 || echo 0)" \
        "$(grep -m1 'kept in' "$SC_DIR/logic1.log" | sed 's/.*: //')"
    start_redis || return 1
    log "$SC: redis started"
    start_node 1
    log "$SC: node 1 restarted"
    local replayed=0
    wait_until 5 "grep -q 'saves from' '$SC_DIR/logic1.log'" && [[ ! -e $SC_DIR/node1.spill ]] && replayed=1
    check "node 1 wrote the spill file at its start and removed it" "$replayed" \
        "$(grep -m1 'saves from' "$SC_DIR/logic1.log" | sed 's/^node 1: //')"
    wait_bots
    check_bots
}

sc_fencing() {
    start_cluster || return 1
    start_bots bots 1 --bots 200 --seconds 16 --rate 10 --hostile 0 --outage-ms 4000,12000
    wait_measuring bots || return 1
    # Players 100001, 100003, ...: node 1's (id % 2). Their saves at second 2
    # are what the takeover writes.
    local ids=() id
    for ((id = 100001; id < 100021; id += 2)); do ids+=("$id"); done
    sleep 2
    for id in "${ids[@]}"; do
        "$REDIS_CLI" -p "$RP" copy "gs:player:$id" "gs:fence:player:$id" replace >/dev/null
        "$REDIS_CLI" -p "$RP" copy "gs:city:$id" "gs:fence:city:$id" replace >/dev/null
    done
    sleep 2
    kill -STOP "${PID[node1]}"
    log "$SC: node 1 stopped (SIGSTOP)"
    # A new incarnation of node 1, as a restart elsewhere would take it.
    local inc k=0
    inc=$("$REDIS_CLI" -p "$RP" incr gs:incarnation)
    "$REDIS_CLI" -p "$RP" set gs:node:1 "$inc" >/dev/null
    for id in "${ids[@]}"; do
        k=$((k + 1))
        "$REDIS_CLI" -p "$RP" set "gs:owner:player:$id" "1:$inc:$k" >/dev/null
        "$REDIS_CLI" -p "$RP" del "gs:ver:player:$id" >/dev/null
        "$REDIS_CLI" -p "$RP" copy "gs:fence:player:$id" "gs:player:$id" replace >/dev/null
        "$REDIS_CLI" -p "$RP" copy "gs:fence:city:$id" "gs:city:$id" replace >/dev/null
    done
    log "$SC: ${#ids[@]} players taken over by incarnation $inc"
    sleep 1
    kill -CONT "${PID[node1]}"
    log "$SC: node 1 continued"
    local exited=0 rc=NA
    wait_until 5 "! alive ${PID[node1]}" && exited=1
    if (( exited )); then
        wait "${PID[node1]}" 2>/dev/null
        rc=$?
    else   # still serving: the check below fails; do not leave it holding the port
        kill -9 "${PID[node1]}" 2>/dev/null
        wait "${PID[node1]}" 2>/dev/null
    fi
    KILLED[node1]=1
    check "the old node 1 exits with 3 (superseded)" "$([[ $rc == 3 ]] && echo 1 || echo 0)" \
        "status $rc; $(grep -m1 'superseded:' "$SC_DIR/logic1.log" | sed 's/^gs_logic: //')"
    local refused
    refused=$(grep -m1 'refused by the owner check' "$SC_DIR/logic1.log" | sed -E 's/.* ([0-9]+) refused by.*/\1/')
    at_least "its saves of the taken-over players were refused" "${refused:-NA}" 1
    local same=0
    for id in "${ids[@]}"; do
        [[ $("$REDIS_CLI" -p "$RP" eval "return redis.call('GET', KEYS[1]) == redis.call('GET', KEYS[2]) and redis.call('GET', KEYS[3]) == redis.call('GET', KEYS[4]) and 1 or 0" 4 \
            "gs:player:$id" "gs:fence:player:$id" "gs:city:$id" "gs:fence:city:$id") == 1 ]] && same=$((same + 1))
    done
    check "Redis holds the takeover's saves of all ${#ids[@]} players" "$([[ $same == "${#ids[@]}" ]] && echo 1 || echo 0)" \
        "$same of ${#ids[@]}"
    start_node 1
    log "$SC: node 1 restarted"
    wait_bots
    check_bots
}

# 40,000 players on one node. One process here may hold at most 20,000 file
# descriptors, so three gateways and three bot processes share the load.
sc_capacity() {
    NODES=1 SHARDS=4 GATEWAYS=3
    NODE_ARGS=(--max-players 40000)
    start_cluster || return 1
    local g per=13334
    for g in 1 2 3; do
        start_bots "bots$g" "$g" --bots $per --first-player $((g * 1000000)) --seconds 10 --rate 0.2 --hostile 0 \
            --verify 100 --login-timeout-s 60 --min-completion 0.9 --seed $g
        per=13333
    done
    local all=0 peak=0
    track_peak() {
        local v
        v=$(node_players 0)
        [[ $v != NA ]] && (( ${v%.*} > peak )) && peak=${v%.*}
        [[ $v == 40000 ]] || ! alive "${PID[node0]}"
    }
    wait_until 90 track_peak && [[ $peak == 40000 ]] && all=1
    check "40,000 players loaded on node 0" "$all" "at most $peak loaded$(alive "${PID[node0]}" || echo ', then the node died')"
    "$BIN/gs_bot" --gateway "127.0.0.1:$(gw_port 1)" --auth-secret-file "$SECRET" --bots 1 --first-player 9000000 \
        --expect-login-fail full --report "$SC_DIR/extra.json" >"$SC_DIR/extra.out" 2>"$SC_DIR/extra.log"
    local extra_rc=$?
    check "the 40,001st login is refused with full" "$([[ $extra_rc == 0 ]] && echo 1 || echo 0)" "$(head -n 1 "$SC_DIR/extra.out")"
    local maps rss
    maps=$(metric "$(node_admin 0)" process_memory_maps)
    rss=$(metric "$(node_admin 0)" process_resident_memory_bytes)
    check "node 0 uses fewer than 20,000 memory mappings" "$([[ $maps != NA && $maps -lt 20000 ]] && echo 1 || echo 0)" "$maps"
    [[ $rss != NA ]] && note "node RSS $(awk -v r="$rss" 'BEGIN { printf "%.0f MiB, %.2f KiB per player", r / 1048576, r / 1024 / 40000 }')"
    wait_bots
    check_bots
}

sc_login_storm() {
    GATEWAYS=3
    start_cluster || return 1
    local g per=13334
    for g in 1 2 3; do
        start_bots "bots$g" "$g" --bots $per --first-player $((g * 1000000)) --seconds 5 --rate 0.2 --hostile 0 \
            --verify 100 --login-timeout-s 30 --seed $g
        per=13333
    done
    # The stall is read 3 s after the last login, while the bots still play
    # (every shard saves its 10,000 new players in that time): at the end
    # the bots close 40,000 sockets at once and the kernel takes all four
    # cores of a test machine for a moment, which is not the storm.
    local stall stall_end
    wait_until 35 '[[ $(nodes_sum gs_node_players_total) == 40000 ]]'
    sleep 3
    stall=$(max_shard_stall)
    wait_bots
    stall_end=$(max_shard_stall)
    local g in=0 slowest=0 hb=0 v
    for g in 1 2 3; do
        v=$(json "$SC_DIR/bots$g.json" logged_in)
        [[ $v != NA ]] && in=$((in + v))
        v=$(json "$SC_DIR/bots$g.json" login_all_s)
        [[ $v == NA ]] && v=-1
        slowest=$(awk -v a="$v" -v b="$slowest" 'BEGIN { print (a < 0 || b < 0) ? -1 : (a > b ? a : b) }')
        v=$(metric "$(gw_admin "$g")" gs_gateway_heartbeat_closes_total)
        [[ $v != NA ]] && hb=$((hb + ${v%.*}))
    done
    check "all 40,000 bots logged in within 30 s" "$([[ $in == 40000 ]] && echo 1 || echo 0)" "$in in, the last after $slowest s"
    check "no connection closed for a missed heartbeat" "$([[ $hb == 0 ]] && echo 1 || echo 0)" "$hb"
    check "the longest shard stall during the storm is under 50 ms" "$([[ -n $stall ]] && lt "$stall" 0.05 && echo 1 || echo 0)" "${stall:-NA} s"
    check_bots
    note "40,000 in after $slowest s, longest shard stall ${stall:-NA} s (${stall_end:-NA} s once the bots closed)"
}

sc_migrate_under_load() {
    start_cluster || return 1
    # 200 bots x 10 cmd/s; the bots spread their 200 migrations over 80% of
    # the 12.5 s: 20 a second for 10 s, through the gateway's POST /migrate.
    start_bots bots 1 --bots 200 --seconds 12.5 --rate 10 --migrations 200 --hostile 0
    wait_bots
    check_bots
    local out unknown
    out=$(nodes_sum gs_node_migrations_out_total)
    unknown=$(nodes_sum gs_node_unknown_total)
    check "all 200 migrations completed: the target took every player over" "$([[ $out == 200 ]] && echo 1 || echo 0)" \
        "$out handed over, $(nodes_sum gs_node_migrations_kept_total) kept, $(nodes_sum gs_node_migrations_resolved_total) decided by Redis"
    check "l_unknown sent no more often than there were migrations" \
        "$([[ $unknown != NA ]] && ! lt 200 "$unknown" && echo 1 || echo 0)" "$unknown"
    note "migration (request -> the new owner's key deltas) p50 $(json "$SC_DIR/bots.json" migrate_p50_us) us, l_unknown $unknown, retry_later $(json "$SC_DIR/bots.json" results.retry_later), p99 $(json "$SC_DIR/bots.json" latency_us.p99) us; former-owner downlinks dropped $(metric "$(gw_admin 1)" gs_gateway_former_owner_downlinks_total), apply failures $(json "$SC_DIR/bots.json" apply_failures), resyncs $(json "$SC_DIR/bots.json" resyncs), longest downlink gap after a move $(json "$SC_DIR/bots.json" move_gap_max_us) us"
}

sc_migrate_bounce() {
    start_cluster || return 1
    # 200 bots x 10 cmd/s; 100 migrations over 80% of the 12.5 s, each one
    # sent back as soon as the gateway takes the request (its route moved).
    start_bots bots 1 --bots 200 --seconds 12.5 --rate 10 --migrations 100 --bounce 100 --verify 200 --hostile 0
    wait_bots
    check_bots
    local B=$SC_DIR/bots.json gaps back drops
    back=$(json "$B" bounces_done)
    gaps=$(json "$B" move_gaps_over_2s)
    drops=$(metric "$(gw_admin 1)" gs_gateway_former_owner_downlinks_total)
    check "all 100 moves back were taken" "$([[ $back == 100 ]] && echo 1 || echo 0)" \
        "$back taken, $(json "$B" bounces_refused) refused"
    check "every moved session had downlinks again within 2 s" "$([[ $gaps == 0 ]] && echo 1 || echo 0)" \
        "gaps over 2 s: $gaps, longest $(json "$B" move_gap_max_us) us"
    note "former-owner downlinks dropped $drops, apply failures $(json "$B" apply_failures), resyncs $(json "$B" resyncs) (gateway $(metric "$(gw_admin 1)" gs_gateway_resyncs_total)), longest gap $(json "$B" move_gap_max_us) us, handed over $(nodes_sum gs_node_migrations_out_total), l_unknown $(nodes_sum gs_node_unknown_total)"
}

sc_migrate_lagging_link() {
    # The gateway reaches node 0 through a relay that delivers node 0's bytes
    # 50 ms late (node 1's link is direct). A player that leaves node 0 is
    # routed to node 1 by node 1's l_moved while node 0's last deltas for it
    # are still on the slow link.
    start_redis || return 1
    local i
    for ((i = 0; i < NODES; i++)); do start_node "$i"; done
    python3 "$HERE/delay_link.py" "$(link_port 0)" "$(node_port 0)" 50 >>"$SC_DIR/delay_link.log" 2>&1 &
    PID[link0]=$!
    wait_until 5 "grep -q '^delay_link: listening' '$SC_DIR/delay_link.log'" || { log "$SC: delay_link did not start"; return 1; }
    sleep 0.3
    GW_NODES="127.0.0.1:$(link_port 0),127.0.0.1:$(node_port 1)"
    start_gateway 1
    wait_until 15 gateway_links_up || { log "$SC: gateway links not up"; return 1; }
    start_bots bots 1 --bots 200 --seconds 12.5 --rate 10 --migrations 100 --hostile 0
    wait_bots
    check_bots
    local B=$SC_DIR/bots.json drops fails rs gw_rs gaps
    drops=$(metric "$(gw_admin 1)" gs_gateway_former_owner_downlinks_total)
    fails=$(json "$B" apply_failures)
    rs=$(json "$B" resyncs)
    gw_rs=$(metric "$(gw_admin 1)" gs_gateway_resyncs_total)
    gaps=$(json "$B" move_gaps_over_2s)
    check "the gateway dropped former owners' downlinks (node 0's link is late)" \
        "$([[ $drops != NA ]] && lt 0 "$drops" && echo 1 || echo 0)" "$drops"
    check "no delta failed to apply" "$([[ $fails == 0 ]] && echo 1 || echo 0)" "$fails"
    check "no resync" "$([[ $rs == 0 && $gw_rs == 0 ]] && echo 1 || echo 0)" "bots $rs, gateway $gw_rs"
    check "every moved session had downlinks again within 2 s" "$([[ $gaps == 0 ]] && echo 1 || echo 0)" \
        "gaps over 2 s: $gaps, longest $(json "$B" move_gap_max_us) us"
    note "former-owner downlinks dropped $drops, commands settled by a key delta $(json "$B" handled_on_key), apply failures $fails, resyncs $rs (gateway $gw_rs), timeouts $(json "$B" timeouts), longest gap $(json "$B" move_gap_max_us) us, handed over $(nodes_sum gs_node_migrations_out_total)"
}

# Migrations that ended at their target: taken in, transfer refused (another
# owner in Redis), or refused on arrival.
targets_done() {
    local a b c
    a=$(nodes_sum gs_node_migrations_in_total)
    b=$(nodes_sum gs_node_transfers_refused_total)
    c=$(nodes_sum gs_node_migrations_refused_total)
    [[ $a == NA || $b == NA || $c == NA ]] && { echo NA; return; }
    echo $(( ${a%.*} + ${b%.*} + ${c%.*} ))
}

sc_migrate_redis_refuses() {
    start_cluster || return 1
    # The players migrating while Redis refuses wait for it (retry_later):
    # that window is left out of the completion target.
    start_bots bots 1 --bots 200 --seconds 26 --rate 10 --hostile 0 --verify 200 --outage-ms 2000,10000
    wait_measuring bots || return 1
    sleep 2
    local set
    set=$("$REDIS_CLI" -p "$RP" CONFIG SET maxmemory 1 2>&1)
    check "Redis refuses writes (maxmemory 1)" "$([[ $set == OK ]] && echo 1 || echo 0)" "$set"
    log "$SC: redis refuses writes"
    local c0 c1
    admin_post "$(node_admin 0)" "/migrate?to=1&count=50"
    c0=$ADMIN_CODE
    sleep 1
    admin_post "$(node_admin 1)" "/migrate?to=0&count=50"
    c1=$ADMIN_CODE
    sleep 4
    "$REDIS_CLI" -p "$RP" CONFIG SET maxmemory 0 >/dev/null 2>&1
    log "$SC: redis accepts writes"
    check "both migration requests taken while Redis refused writes" "$([[ $c0 == 200 && $c1 == 200 ]] && echo 1 || echo 0)" \
        "node 0: $c0, node 1: $c1"
    # Both ends settled: no source waits for an answer, and every target
    # took its player in or let it go (its transfer found another owner,
    # or it refused at once). A target retries its transfer every second.
    local ended=0
    wait_until 10 '[[ $(nodes_sum gs_node_migrations_in_progress) == 0 && $(targets_done) == $(nodes_sum gs_node_migrations_started_total) ]]' && ended=1
    local started out kept lost
    started=$(nodes_sum gs_node_migrations_started_total)
    out=$(nodes_sum gs_node_migrations_out_total)
    kept=$(nodes_sum gs_node_migrations_kept_total)
    lost=$(nodes_sum gs_node_migrations_lost_total)
    check "every migration ended: handed over or served by its source again, none lost" \
        "$([[ $ended == 1 && $lost == 0 && $started != NA && $(( ${out%.*} + ${kept%.*} )) == "${started%.*}" ]] && echo 1 || echo 0)" \
        "started $started, handed over $out, kept $kept, lost $lost; at the targets: ended $(targets_done)"
    local drained=0
    wait_until 10 '[[ $(backlog_sum) == 0 ]]' && drained=1
    check "the backlog is empty within 10 s of Redis accepting writes" "$drained" "now $(backlog_sum)"
    local before after=0
    before=$(nodes_sum gs_node_migrations_out_total)
    admin_post "$(node_admin 0)" "/migrate?to=1&count=50"
    wait_until 10 '[[ $(nodes_sum gs_node_migrations_in_progress) == 0 && $(( $(nodes_sum gs_node_migrations_out_total) - ${before%.*} )) -ge 50 ]]' && after=1
    check "50 migrations after Redis came back are handed over" "$after" \
        "POST $ADMIN_CODE $ADMIN_BODY; handed over $(( $(nodes_sum gs_node_migrations_out_total) - ${before%.*} )); now started $(nodes_sum gs_node_migrations_started_total), kept $(nodes_sum gs_node_migrations_kept_total), decided by Redis $(nodes_sum gs_node_migrations_resolved_total), refused by the target $(nodes_sum gs_node_migrations_refused_total), in progress $(nodes_sum gs_node_migrations_in_progress)"
    check_owners "after" 200
    wait_bots
    check_bots
    note "during the refusal: started $started, handed over $out, kept $kept, decided by Redis $(nodes_sum gs_node_migrations_resolved_total); failed save rounds $(nodes_sum gs_storage_failures_total)"
}

# Every bot's player has an owner record naming a live node, and each node
# holds as many players as the records name it.
check_owners() {   # LABEL BOTS
    local dead none l0 l1 p0 p1 settled=0
    WANT=$2
    wait_until 15 '[[ $(nodes_sum gs_node_players) == "$WANT" && $(nodes_sum gs_node_migrations_in_progress) == 0 ]]' && settled=1
    sleep 1
    read -r dead none l0 l1 <<< "$(owners 100000 "$2")"
    p0=$(node_players 0)
    p1=$(node_players 1)
    check "$1: every owner record names one live node, which holds the player" \
        "$([[ $settled == 1 && $dead == 0 && $none == 0 && $l0 == "$p0" && $l1 == "$p1" ]] && echo 1 || echo 0)" \
        "records: node 0 $l0, node 1 $l1, dead incarnation $dead, none $none; held: node 0 $p0, node 1 $p1"
}

# 200 migrations from node 0 to node 1 in flight: node 1 is stopped, so they
# wait in its socket.
migrations_in_flight() {   # LABEL
    local code inflight
    kill -STOP "${PID[node1]}"
    admin_post "$(node_admin 0)" "/migrate?to=1&count=200"
    code=$ADMIN_CODE
    sleep 0.5
    inflight=$(metric "$(node_admin 0)" gs_node_migrations_in_progress)
    check "$1: 200 migrations from node 0 to node 1 in progress" "$([[ $code == 200 && $inflight == 200 ]] && echo 1 || echo 0)" \
        "POST /migrate: $code $ADMIN_BODY; in progress $inflight"
}

sc_migrate_kill() {
    start_cluster || return 1
    start_bots bots 1 --bots 600 --seconds 26 --rate 10 --hostile 0 --outage-ms 3000,20000
    wait_measuring bots || return 1
    sleep 3
    # (a) the target dies: node 0 hears no answer, its link to node 1
    # drops, Redis still names node 0, which serves the 200 again.
    migrations_in_flight "a"
    kill -9 "${PID[node1]}" 2>/dev/null
    wait "${PID[node1]}" 2>/dev/null
    log "$SC: (a) target node 1 killed with 200 migrations in flight"
    sleep 1
    start_node 1
    check_owners "a" 600
    local kept resolved
    kept=$(metric "$(node_admin 0)" gs_node_migrations_kept_total)
    resolved=$(metric "$(node_admin 0)" gs_node_migrations_resolved_total)
    check "a: node 0 asked Redis about all 200 and kept them" "$([[ $kept == 200 && $resolved == 200 ]] && echo 1 || echo 0)" \
        "kept $kept, decided by Redis $resolved, lost $(metric "$(node_admin 0)" gs_node_migrations_lost_total)"
    wait_until 15 mesh_up
    sleep 1
    # (b) the source dies: node 1 takes the 200 over when it runs again
    # (the owner records still name node 0's old token), the gateway follows
    # its l_moved; node 0's other players come back when it restarts.
    migrations_in_flight "b"
    kill9 node0
    kill -CONT "${PID[node1]}"
    log "$SC: (b) source node 0 killed with 200 migrations in flight, node 1 continued"
    sleep 1
    start_node 0
    check_owners "b" 600
    local in held_b
    held_b="node 0 $(node_players 0), node 1 $(node_players 1)"
    in=$(metric "$(node_admin 1)" gs_node_migrations_in_total)
    check "b: node 1 took the 200 over" "$([[ $in == 200 ]] && echo 1 || echo 0)" "$in"
    wait_bots
    check_bots
    note "players held after (b): $held_b; bots logged in again by the gateway $(json "$SC_DIR/bots.json" relogins_seen)"
}

sc_drain() {
    start_cluster || return 1
    start_bots bots 1 --bots 400 --seconds 20 --rate 10 --hostile 0
    wait_measuring bots || return 1
    sleep 3
    local code t0 drained=0 back=0
    t0=$(now_ms)
    admin_post "$(node_admin 1)" /drain
    code=$ADMIN_CODE
    wait_until 10 '[[ $(node_players 1) == 0 ]]' && drained=1
    check "POST /drain: node 1 holds no players within 10 s" "$([[ $code == 202 && $drained == 1 ]] && echo 1 || echo 0)" \
        "$code $ADMIN_BODY; $(node_players 1) left after $(( $(now_ms) - t0 )) ms, node 0 holds $(node_players 0)"
    stop_node 1
    check "node 1 exits with 0 after SIGTERM, drained" "$([[ $STOP_RC == 0 ]] && echo 1 || echo 0)" "status $STOP_RC"
    start_node 1
    wait_until 15 mesh_up
    t0=$(now_ms)
    admin_post "$(node_admin 0)" /rebalance
    code=$ADMIN_CODE
    wait_until 10 '[[ $(node_players 1) == 200 ]]' && back=1
    check "POST /rebalance on node 0: node 1 holds its 200 players again" "$([[ $code == 202 && $back == 1 ]] && echo 1 || echo 0)" \
        "node 1 holds $(node_players 1) after $(( $(now_ms) - t0 )) ms"
    wait_bots
    check_bots
    local drops
    drops=$(json "$SC_DIR/bots.json" drops)
    check "no bot connection dropped" "$([[ $drops == 0 ]] && echo 1 || echo 0)" "$drops"
    note "migrations: node 1 out $(metric "$(node_admin 1)" gs_node_migrations_out_total) (restarted), node 0 out $(metric "$(node_admin 0)" gs_node_migrations_out_total); retry_later $(json "$SC_DIR/bots.json" results.retry_later), p99 $(json "$SC_DIR/bots.json" latency_us.p99) us"
}

# Drain node I, stop it, start it as gs_logic, give it its players back
# from node O.
upgrade_node() {
    local i=$1 o=$2 code drained=0 back=0
    admin_post "$(node_admin "$i")" /drain
    code=$ADMIN_CODE
    wait_until 15 "[[ \$(node_players $i) == 0 ]]" && drained=1
    check "node $i (gs_logic_v1) drained" "$([[ $code == 202 && $drained == 1 ]] && echo 1 || echo 0)" \
        "$(node_players "$i") left, node $o holds $(node_players "$o")"
    stop_node "$i"
    check "node $i (gs_logic_v1) exits with 0 after SIGTERM" "$([[ $STOP_RC == 0 ]] && echo 1 || echo 0)" "status $STOP_RC"
    NODE_BIN_BY[$i]=gs_logic
    start_node "$i"
    wait_until 15 mesh_up
    admin_post "$(node_admin "$o")" /rebalance
    code=$ADMIN_CODE
    wait_until 15 "[[ \$(node_players $i) == 200 ]]" && back=1
    check "node $i (gs_logic) holds its 200 players again after /rebalance on node $o" \
        "$([[ $code == 202 && $back == 1 ]] && echo 1 || echo 0)" "$(node_players "$i")"
    log "$SC: node $i upgraded"
}

sc_rolling_upgrade() {
    NODE_BIN_BY[0]=gs_logic_v1
    NODE_BIN_BY[1]=gs_logic_v1
    start_cluster || return 1
    start_bots bots 1 --bots 400 --seconds 30 --rate 10 --hostile 0
    wait_measuring bots || return 1
    sleep 3
    upgrade_node 1 0
    upgrade_node 0 1
    local v1
    v1=$(grep -c 'release 1' "$SC_DIR/logic0.log" "$SC_DIR/logic1.log" | awk -F: '{ s += $2 } END { print s }')
    check "both nodes ran gs_logic_v1 first, then gs_logic" \
        "$([[ $v1 == 2 ]] && grep -q 'release 2' "$SC_DIR/logic0.log" && grep -q 'release 2' "$SC_DIR/logic1.log" && echo 1 || echo 0)"
    wait_bots
    check_bots
    local drops vip seen v1n v1c v1v
    drops=$(json "$SC_DIR/bots.json" drops)
    vip=$(json "$SC_DIR/bots.json" vip_set)
    seen=$(json "$SC_DIR/bots.json" vip_seen)
    v1n=$(json "$SC_DIR/bots.json" v1_bots)
    v1c=$(json "$SC_DIR/bots.json" v1_checked)
    v1v=$(json "$SC_DIR/bots.json" v1_verified)
    check "no bot connection dropped during the upgrade" "$([[ $drops == 0 ]] && echo 1 || echo 0)" "$drops"
    check "vip_level (release 2) is set in the saves and the current-release bots see it" \
        "$([[ $vip != NA && $seen != NA && $vip -gt 0 && $seen -gt 0 ]] && echo 1 || echo 0)" \
        "set in $vip of $(json "$SC_DIR/bots.json" verify_checked) saves checked, seen by $seen current-release bots"
    check "the previous-release bots stay in step: every save of theirs equals their replica" \
        "$([[ $v1c != NA && $v1c -gt 0 && $v1v == "$v1c" ]] && echo 1 || echo 0)" \
        "$v1n of $(json "$SC_DIR/bots.json" bots) bots are release 1; $v1v of $v1c of their saves checked are equal"
    note "retry_later $(json "$SC_DIR/bots.json" results.retry_later), p99 $(json "$SC_DIR/bots.json" latency_us.p99) us, completed $(json "$SC_DIR/bots.json" completed) of $(json "$SC_DIR/bots.json" target)"
}

sc_config_reload() {
    "$BIN/gs_logic" --write-config "$SC_DIR/config.bin" >/dev/null || return 1
    NODE_ARGS=(--config-file "$SC_DIR/config.bin")
    start_cluster || return 1
    # Six 3-second windows; the table changes in the third.
    start_bots bots 1 --bots 400 --schedule 10:3,10:3,10:3,10:3,10:3,10:3 --hostile 0
    wait_measuring bots || return 1
    sleep 7.5
    "$BIN/gs_logic" --write-config "$SC_DIR/config.bin" --farm-gold-per-level 60 --config-version 2 >/dev/null
    local i code ok=1 bodies=""
    for ((i = 0; i < NODES; i++)); do
        admin_post "$(node_admin "$i")" /reload-config
        code=$ADMIN_CODE
        [[ $code == 200 ]] || ok=0
        bodies+="${bodies:+; }node $i: $code $ADMIN_BODY"
    done
    local versions
    versions=$(nodes_sum gs_node_config_version)
    check "POST /reload-config: every shard of both nodes uses version 2" \
        "$([[ $ok == 1 && $versions == $((2 * NODES * SHARDS)) ]] && echo 1 || echo 0)" "$bodies"
    # Each shard takes the table in one job of its loop, between its other
    # jobs: that job's time (set before the shard answers the node) is what
    # the reload adds to the wait of the frames behind it.
    local took
    took=$(for i in 0 1; do
        curl -s "http://127.0.0.1:$(node_admin $i)/metrics" | awk '$1 ~ /^gs_node_shard_config_reload_seconds/ {print $2}'
    done | sort -g | tail -n 1)
    wait_bots
    check_bots
    local before after p
    before=$(python3 -c 'import json, sys
s = json.load(open(sys.argv[1]))["segments"]
print(" ".join("%d..%d" % (x["price_min"], x["price_max"]) for x in s))' "$SC_DIR/bots.json" 2>/dev/null)
    read -r p0 p1 p2 p3 p4 p5 <<< "$before"
    check "upgrades before the reload cost 100 gold per level" "$([[ $p0 == 100..100 && $p1 == 100..100 ]] && echo 1 || echo 0)" \
        "windows 0-1: $p0, $p1"
    check "upgrades after the reload cost 60 gold per level" \
        "$([[ $p3 == 60..60 && $p4 == 60..60 && $p5 == 60..60 ]] && echo 1 || echo 0)" "windows 3-5: $p3, $p4, $p5 (the reload's window: $p2)"
    check "every shard takes the table in under 10 ms" \
        "$([[ -n $took ]] && lt "$took" 0.01 && echo 1 || echo 0)" "the slowest shard ${took:-NA} s"
    # Report only: the p99 of one 3-second window is a histogram bucket and
    # moves by 2x from window to window on a loaded machine (the reload's
    # window was often below the others), so it cannot tell what the reload
    # costs from noise; the time each shard took above can.
    local windows reload normal
    read -r windows reload normal <<< "$(python3 -c 'import json, statistics, sys
s = json.load(open(sys.argv[1]))["segments"]
p = [x["p99"] for x in s]
print("/".join(map(str, p)), p[2], statistics.median([p[1], p[3], p[4]]))' "$SC_DIR/bots.json" 2>/dev/null)"
    note "p99 per window ${windows:-NA} us; the reload's window ${reload:-NA} us, normal (median of windows 1, 3, 4) ${normal:-NA} us"
}

# A path as the client sees it: a Windows path under wine.
client_path() {
    if [[ -n ${GS_CLIENT_EXE:-} ]]; then
        env -u TMPDIR WINEDEBUG=-all winepath -w "$1" 2>/dev/null || echo "Z:$1"
    else
        echo "$1"
    fi
}

sc_windows_client() {
    start_cluster || return 1
    start_bots bots 1 --bots 200 --seconds 15 --rate 10 --hostile 0
    wait_measuring bots || return 1
    local id=900001 rc kind out=$SC_DIR/replica cmd=()
    mkdir -p "$out"
    if [[ -n ${GS_CLIENT_EXE:-} ]]; then
        kind="$(basename "$GS_CLIENT_EXE") under wine"
        cmd=(env -u TMPDIR WINEDEBUG=-all "${WINE:-wine}" "$GS_CLIENT_EXE")
    elif [[ -x $BIN/gs_client_noexc ]]; then
        kind="gs_client_noexc"
        cmd=("$BIN/gs_client_noexc")
    else
        kind="gs_client"
        cmd=("$BIN/gs_client")
    fi
    "${cmd[@]}" --gateway "127.0.0.1:$(gw_port 1)" --auth-secret-file "$(client_path "$SECRET")" --player "$id" \
        --commands 100 --resume-at 50 --replica-out "$(client_path "$out")" >"$SC_DIR/client.out" 2>"$SC_DIR/client.log"
    rc=$?
    tr -d '\r' < "$SC_DIR/client.out" > "$SC_DIR/client.txt"
    check "$kind: login, 100 commands, every one answered" \
        "$([[ $rc == 0 ]] && grep -qx OK "$SC_DIR/client.txt" && echo 1 || echo 0)" \
        "status $rc; $(grep ' commands: ' "$SC_DIR/client.txt" | sed 's/^gs_client: //')"
    check "the connection dropped with a command in flight and the session resumed" \
        "$(grep -q 'resuming' "$SC_DIR/client.txt" && [[ $rc == 0 ]] && echo 1 || echo 0)"
    # The save the node writes when the logout unloads the player.
    local same=0
    wait_until 10 "'$BIN/gs_bot' --check-replica '$out' --redis 127.0.0.1:$RP --first-player $id >'$SC_DIR/check.out' 2>&1" &&
        same=1
    check "the client's replicas equal the player's save in Redis, field by field" "$same" "$(head -n 1 "$SC_DIR/check.out")"
    wait_bots
    check_bots
}

# Same-machine A/B (report-only): the logic nodes' and the gateway's CPU per
# command at a fixed load. The cloud test machine has 4 cores that the bots share with the
# servers: compare old and new binaries run in turns, not absolute values.
sc_perf() {
    start_cluster || return 1
    start_bots bots 1 --bots 2000 --seconds 20 --rate 10 --hostile 0
    wait_measuring bots || return 1
    sleep 3
    local cpu0 cmd0 cpu1 cmd1 gw0 gw1 i rss=0 v
    cpu0=$(nodes_sum process_cpu_seconds_total)
    gw0=$(metric "$(gw_admin 1)" process_cpu_seconds_total)
    cmd0=$(nodes_sum gs_node_commands_total)
    sleep 14
    cpu1=$(nodes_sum process_cpu_seconds_total)
    gw1=$(metric "$(gw_admin 1)" process_cpu_seconds_total)
    cmd1=$(nodes_sum gs_node_commands_total)
    for ((i = 0; i < NODES; i++)); do
        v=$(metric "$(node_admin "$i")" process_resident_memory_bytes)
        [[ $v != NA ]] && rss=$((rss + ${v%.*}))
    done
    wait_bots
    check_bots
    local us gw p50 p99 tput
    per_command() {
        awk -v a="$1" -v b="$2" -v c="$cmd0" -v d="$cmd1" \
            'BEGIN { if (a == "NA" || b == "NA" || c == "NA" || d == "NA" || d - c <= 0) print "NA"; else printf "%.3f", (b - a) * 1e6 / (d - c) }'
    }
    us=$(per_command "$cpu0" "$cpu1")
    gw=$(per_command "$gw0" "$gw1")
    p50=$(json "$SC_DIR/bots.json" latency_us.p50)
    p99=$(json "$SC_DIR/bots.json" latency_us.p99)
    tput=$(json "$SC_DIR/bots.json" throughput)
    printf 'cpu_us_per_command\tgateway_cpu_us_per_command\tp50_us\tp99_us\tcmd_per_s\tnode_rss_mib\n%s\t%s\t%s\t%s\t%s\t%s\n' \
        "$us" "$gw" "$p50" "$p99" "$tput" "$((rss / 1048576))" > "$SC_DIR/perf.tsv"
    note "node CPU $us us/command ($(awk -v a="$cpu0" -v b="$cpu1" 'BEGIN { printf "%.2f", b - a }') s over $((${cmd1%.*} - ${cmd0%.*})) commands), gateway CPU $gw us/command, p50 $p50 us, p99 $p99 us, $tput cmd/s, nodes RSS $((rss / 1048576)) MiB"
}

# Soak (report-only, run by name): faults at random among steady load, and
# the servers' RSS from minute 5 to the end.
sc_soak() {
    local total=${GS_SOAK_SECONDS:-1800}
    start_cluster || return 1
    start_bots bots 1 --bots 1000 --seconds "$total" --rate 5 --reconnects $((total / 2)) --hostile 0 \
        --verify 200 --min-completion 0.9 --login-timeout-s 60
    wait_measuring bots || return 1
    local t0
    t0=$(now_ms)
    elapsed() { echo $(( ($(now_ms) - t0) / 1000 )); }
    # RSS every 10 s: seconds, role, bytes.
    (
        while :; do
            local t i
            t=$(( ($(now_ms) - t0) / 1000 ))
            for i in 0 1; do
                echo "$t node$i $(metric "$(node_admin $i)" process_resident_memory_bytes)"
                # The library's slot storage: bytes handed out as slots, dirty bytes of the free ones.
                echo "$t node$i.slot_carved $(metric "$(node_admin $i)" gs_slot_carved_bytes)"
                echo "$t node$i.slot_free_dirty $(metric "$(node_admin $i)" gs_slot_free_dirty_bytes)"
            done
            echo "$t gw1 $(metric "$(gw_admin 1)" process_resident_memory_bytes)"
            echo "$t redis $("$REDIS_CLI" -p "$RP" info memory 2>/dev/null | tr -d '\r' | awk -F: '/^used_memory_rss:/ {print $2}')"
            sleep 10
        done
    ) > "$SC_DIR/rss.tsv" 2>/dev/null &
    local sampler=$!
    # Before the reference point (minute 5), one migration round each way: the library keeps a
    # node's slot chunks and free slots for reuse, so the first intake of migrated players is a
    # step up to the node's working set, not growth.
    local w
    for w in 0 1; do
        while (( $(elapsed) < total * (w + 1) / 30 )); do sleep 1; done
        log "$SC: $(elapsed) s: warm-up, 100 players from node $w to node $((1 - w)), then back"
        admin_post "$(node_admin "$w")" "/migrate?to=$((1 - w))&count=100"
        sleep 5
        admin_post "$(node_admin "$((1 - w))")" /rebalance
        wait_until 30 mesh_up || log "$SC: links not up 30 s after the warm-up round"
    done
    RANDOM=${GS_SOAK_SEED:-7}
    local next=$((total / 5 + RANDOM % 60)) last=$((total * 9 / 10)) kind n events="" i j t
    local -a counts=(0 0 0 0) deck=()
    while (( next < last )); do
        while (( $(elapsed) < next )); do sleep 1; done
        # The four kinds in a random order, then again: every kind comes up.
        if (( ${#deck[@]} == 0 )); then
            deck=(0 1 2 3)
            for ((i = 3; i > 0; i--)); do
                j=$((RANDOM % (i + 1)))
                t=${deck[i]}; deck[i]=${deck[j]}; deck[j]=$t
            done
        fi
        kind=${deck[0]}
        deck=("${deck[@]:1}")
        n=$((RANDOM % 2))
        counts[$kind]=$((counts[$kind] + 1))
        case $kind in
            0) log "$SC: $(elapsed) s: kill -9 node $n"
               kill9 "node$n"
               sleep 1
               start_node "$n" ;;
            1) log "$SC: $(elapsed) s: SIGTERM node $n, start it again"
               stop_node "$n"
               start_node "$n" ;;
            2) log "$SC: $(elapsed) s: kill -9 redis"
               kill9 redis
               sleep 1
               start_redis ;;
            3) log "$SC: $(elapsed) s: 100 players from node $n to node $((1 - n)), then back"
               admin_post "$(node_admin "$n")" "/migrate?to=$((1 - n))&count=100"
               sleep 5
               admin_post "$(node_admin "$((1 - n))")" /rebalance ;;
        esac
        wait_until 30 mesh_up || log "$SC: links not back 30 s after the fault"
        events+="${events:+ }$kind"
        next=$((next + 90 + RANDOM % 60))
    done
    # Every player at home before the last samples.
    admin_post "$(node_admin 0)" /rebalance
    admin_post "$(node_admin 1)" /rebalance
    wait_bots
    kill "$sampler" 2>/dev/null
    wait "$sampler" 2>/dev/null
    check_bots
    note "faults: ${counts[0]} node kills, ${counts[1]} node restarts (SIGTERM), ${counts[2]} redis kills, ${counts[3]} migration rounds; $(json "$SC_DIR/bots.json" resumes) session resumes"
    local role growth
    for role in node0 node1 gw1 redis node0.slot_carved node1.slot_carved; do
        growth=$(python3 -c 'import statistics, sys
role, ref, end = sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
pts = []
for line in open(sys.argv[1]):
    f = line.split()
    if len(f) == 3 and f[1] == role and f[2] not in ("NA", ""):
        pts.append((int(f[0]), float(f[2])))
a = [v for t, v in pts if abs(t - ref) <= 15]
b = [v for t, v in pts if t >= end - 30 and t <= end]
if not a or not b:
    print("NA NA NA")
else:
    x, y = statistics.median(a), statistics.median(b)
    print("%.2f %.1f %.1f" % (100 * (y / x - 1), x / 1048576, y / 1048576))' "$SC_DIR/rss.tsv" "$role" $((total / 6)) "$total")
        read -r pct from to <<< "$growth"
        if [[ $role == redis ]]; then
            note "redis RSS $from -> $to MiB ($pct%) from minute 5 to the end"
        elif [[ $role == *.slot_carved ]]; then
            note "${role%.*} slot storage handed out $from -> $to MiB from minute 5 to the end"
        else
            check "$role RSS grows less than 5% from minute 5 to the end" \
                "$([[ $pct != NA ]] && lt "$pct" 5 && echo 1 || echo 0)" "$from -> $to MiB, $pct%"
        fi
    done
}

# ---------------------------------------------------------------- driver

printf 'scenario\tresult\trequired\tdetail\n' > "$OUT_ROOT/summary.tsv"
overall=0
for SC in "${scenarios[@]}"; do
    SC_DIR="$OUT_ROOT/$SC"
    rm -rf "$SC_DIR"
    mkdir -p "$SC_DIR"
    NODES=2 SHARDS=2 GATEWAYS=1
    NODE_ARGS=() GW_ARGS=() GW_ARGS_BY=() NODE_BIN_BY=() GW_NODES=""
    PID=() KILLED=() BOT_PID=() BOT_RC=()
    SC_FAILED=0 NOTES=""
    req=no
    [[ " $REQUIRED " == *" $SC "* ]] && req=yes
    log "$SC: start (required: $req)"
    t0=$(date +%s)
    "sc_${SC//-/_}" || { check "scenario ran to the end" 0; kill_all; }
    stop_cluster
    kill_all
    secs=$(( $(date +%s) - t0 ))
    if (( SC_FAILED )); then res=FAIL; else res=pass; fi
    [[ $res == FAIL && $req == yes ]] && overall=1
    failed=$(grep -c '^  FAILED' "$SC_DIR/checks.txt" 2>/dev/null)
    detail="$(grep -c '^  ok' "$SC_DIR/checks.txt" 2>/dev/null) checks ok, ${failed:-0} failed${NOTES:+; $NOTES}; ${secs} s"
    printf '%s\t%s\t%s\t%s\n' "$SC" "$res" "$req" "$detail" >> "$OUT_ROOT/summary.tsv"
    log "$SC: $res ($detail)"
done

echo
echo "== fault scenarios =="
awk -F'\t' '{ printf "%-16s %-6s %-9s %s\n", $1, $2, $3, $4 }' "$OUT_ROOT/summary.tsv"
echo "logs: $OUT_ROOT"
exit $overall
