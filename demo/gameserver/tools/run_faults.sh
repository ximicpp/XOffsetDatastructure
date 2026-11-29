#!/usr/bin/env bash
# Fault-injection tests of the game server demo (demo/gameserver/README.md).
#
#   demo/gameserver/tools/run_faults.sh BIN_DIR SCENARIO...
#
# BIN_DIR holds gs_logic, gs_gateway and gs_bot. SCENARIO is a name from the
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
# exits with 0.
#
#   baseline       1,000 bots x 10 cmd/s for 20 s with session resumes,
#                  migrations and the hostile-client checks; no fault. The
#                  servers count every hostile input they refused
#   node-kill      kill -9 logic node 1 at second 4, restart it at second 5
#   gateway-kill   kill -9 the gateway at second 4; the nodes must unload its
#                  players within the grace period (3 s) + 2 s; the gateway
#                  comes back at second 10
#   redis-restart  kill -9 Redis at second 4, restart it at second 5
#   capacity       40,000 players on one logic node through 3 gateways
#   login-storm    40,000 bots log in at once (2 nodes, 3 gateways)
#
# The default topology: 1 Redis, 2 logic nodes with 2 shards each, 1
# gateway (100 commands per second per session), 200 bots x 10 cmd/s for
# 12 s; faults are timed from the start of the bots' measurement. Gateways
# and bots share a new ticket secret (auth.key in OUT_DIR).
#
# Env: REDIS_SERVER and REDIS_CLI (default: from PATH), GS_FAULTS_PORT (base
# port, default 17000; uses the 60 ports above it), OUT_DIR (logs, reports
# and summary.tsv; default a new temporary directory). Needs bash 5, curl
# and python3.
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

ALL_SCENARIOS="baseline node-kill gateway-kill redis-restart capacity login-storm"
REQUIRED=$(grep -vE '^\s*(#|$)' "$HERE/faults_required.txt" | awk '{print $1}' | paste -sd ' ')

scenarios=()
for a in "$@"; do
    case $a in
        all) scenarios+=($ALL_SCENARIOS) ;;
        required) scenarios+=($REQUIRED) ;;
        *) [[ " $ALL_SCENARIOS " == *" $a "* ]] || { echo "unknown scenario: $a ($ALL_SCENARIOS)" >&2; exit 2; }
           scenarios+=("$a") ;;
    esac
done

log() { printf '[faults %s] %s\n' "$(date -u +%H:%M:%S)" "$*" >&2; }

# ---------------------------------------------------------------- servers

# Per scenario: SC (name), SC_DIR, NODES, SHARDS, GATEWAYS, NODE_ARGS, GW_ARGS.
RP=$P
node_port() { echo $((P + 10 + $1)); }
node_admin() { echo $((P + 20 + $1)); }
gw_port() { echo $((P + 30 + $1)); }
gw_admin() { echo $((P + 40 + $1)); }

declare -A PID        # role -> pid (redis, node0, node1, gw1, ...)
declare -A KILLED     # role -> 1 when the scenario killed it on purpose (and did not restart it)
declare -A BOT_PID

start_redis() {
    local mode=${1:-memory}
    local args=(--port "$RP" --bind 127.0.0.1 --save "" --daemonize no --dir "$SC_DIR")
    if [[ $mode == aof ]]; then args+=(--appendonly yes --appendfsync everysec); else args+=(--appendonly no); fi
    "$REDIS_SERVER" "${args[@]}" >>"$SC_DIR/redis.log" 2>&1 &
    PID[redis]=$!
    for _ in $(seq 100); do
        "$REDIS_CLI" -p "$RP" ping >/dev/null 2>&1 && return 0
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
    "$BIN/gs_logic" --node "$i" --nodes "$(node_list)" --shards "$SHARDS" --redis "127.0.0.1:$RP" \
        --admin-port "$(node_admin "$i")" "${NODE_ARGS[@]}" >>"$SC_DIR/logic$i.log" 2>&1 &
    PID[node$i]=$!
    unset "KILLED[node$i]"
}

start_gateway() {
    local g=$1
    "$BIN/gs_gateway" --id "$g" --port "$(gw_port "$g")" --nodes "$(node_list)" --redis "127.0.0.1:$RP" \
        --rate 100 --auth-secret-file "$SECRET" --admin-port "$(gw_admin "$g")" "${GW_ARGS[@]}" \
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

gateway_links_up() {   # every gateway has a verified link to every node
    local g v
    for ((g = 1; g <= GATEWAYS; g++)); do
        v=$(metric "$(gw_admin "$g")" gs_gateway_node_up)
        [[ $v == "$NODES" ]] || return 1
    done
}

start_cluster() {   # [redis mode]
    start_redis "${1:-memory}" || return 1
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
        --redis "127.0.0.1:$RP" --nodes "$NODES" --auth-secret-file "$SECRET" \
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
        v = v[k]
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
    kill -9 "${PID[redis]}" 2>/dev/null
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
        t=$(awk -v a="$t" -v b="$v" 'BEGIN { print a + b }')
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
    start_bots bots 1 --bots 200 --seconds 12 --rate 10 --hostile 0 --outage-ms 4000,10000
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
    note "throughput $(json "$SC_DIR/bots.json" throughput) cmd/s (target 2000)"
}

sc_gateway_kill() {
    GW_ARGS=(--grace-ms 3000)
    start_cluster || return 1
    start_bots bots 1 --bots 200 --seconds 16 --rate 10 --hostile 0 --outage-ms 4000,12000
    wait_measuring bots || return 1
    sleep 4
    kill9 gw1
    log "$SC: gateway killed"
    local unloaded=0 t0
    t0=$(date +%s)
    wait_until 5 '[[ $(node_players 0) == 0 && $(node_players 1) == 0 ]]' && unloaded=1
    check "both nodes unload the gateway's players within 3 s + 2 s" "$unloaded" \
        "players now $(node_players 0) and $(node_players 1)"
    local backlog
    backlog=$(( $(metric "$(node_admin 0)" gs_storage_backlog_entities) + $(metric "$(node_admin 1)" gs_storage_backlog_entities) ))
    note "save backlog after the unload: $backlog"
    sleep $(( 6 - ($(date +%s) - t0) > 0 ? 6 - ($(date +%s) - t0) : 0 ))
    start_gateway 1
    log "$SC: gateway restarted"
    wait_bots
    check_bots
}

sc_redis_restart() {
    start_cluster memory || return 1
    start_bots bots 1 --bots 200 --seconds 12 --rate 10 --hostile 0
    wait_measuring bots || return 1
    sleep 4
    kill9 redis
    log "$SC: redis killed"
    sleep 1
    start_redis memory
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

# 40,000 players on one node. One process here may hold at most 20,000 file
# descriptors, so three gateways and three bot processes share the load.
sc_capacity() {
    NODES=1 SHARDS=4 GATEWAYS=3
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
    wait_bots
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
    local stall
    stall=$(for i in 0 1; do curl -s "http://127.0.0.1:$(node_admin $i)/metrics" | awk '$1 ~ /^gs_node_shard_max_stall_seconds/ {print $2}'; done | sort -g | tail -n 1)
    check "the longest shard stall is under 50 ms" "$([[ -n $stall ]] && lt "$stall" 0.05 && echo 1 || echo 0)" "${stall:-NA} s"
    check_bots
}

# ---------------------------------------------------------------- driver

printf 'scenario\tresult\trequired\tdetail\n' > "$OUT_ROOT/summary.tsv"
overall=0
for SC in "${scenarios[@]}"; do
    SC_DIR="$OUT_ROOT/$SC"
    rm -rf "$SC_DIR"
    mkdir -p "$SC_DIR"
    NODES=2 SHARDS=2 GATEWAYS=1
    NODE_ARGS=() GW_ARGS=()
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
