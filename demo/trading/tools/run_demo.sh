#!/usr/bin/env bash
# The trading demo end to end (demo/trading/README.md section 4):
#
#   tools/run_demo.sh BIN_DIR [OUT_DIR]
#
# Starts the gateway, node A as primary, node B as its replica, the strategy
# (shared memory reader) and, a second later, risk (a late joiner on the
# replica's shared deltas). Then three takeovers, each followed by the old
# primary started again as the new primary's replica:
#
#   1. crash      kill -9 the primary: the replica (replay) sees its link close
#   2. handover   SIGTERM the primary: the gateway marks the feed, the replica (replay)
#                 compares the digest at the mark and takes over at once; the old
#                 primary comes back as a replica that follows by deltas
#   3. stall      SIGSTOP the primary past --failover-ms: the replica (delta) takes over,
#                 the gateway fences the old primary, which stops with status 3 after
#                 SIGCONT and comes back as a replica that replays the feed
#
# Then a rolling upgrade to version 2 of the state's schema (td_state_v2), with the
# replicas following by deltas while the versions differ: the replica is replaced by a
# version-2 one, the version-1 primary hands over to it, the old primary runs briefly as
# a version-1 replica of the version-2 primary and is then replaced by a version-2
# replica (deltas too: a replaying replica would start from a checkpoint of before the
# switch). The strategy and risk stay version 1 throughout, and a second
# version-1 strategy opens the region while a version-2 replica writes it.
#
# Then SIGTERM to the gateway ends the session: the end travels gateway -> primary ->
# replica -> risk, each comparing its state; the strategy reads once more. Last,
# td_replay checks every checkpoint against the next one through the feed recording.
# Exit status 0 when every check passed.
#
# Environment: PORT_BASE (7400; the gateway, A = +1, B = +2), CHECKPOINT_MS (10000),
# FAILOVER_MS (250), PHASE_S (seconds between the steps, 12: each replica lives long enough to write
# a checkpoint at the default 10 s).
set -u
BIN=${1:?usage: run_demo.sh BIN_DIR [OUT_DIR]}
OUT=${2:-./trading-demo-out}
PORT_BASE=${PORT_BASE:-7400}
CHECKPOINT_MS=${CHECKPOINT_MS:-10000}
FAILOVER_MS=${FAILOVER_MS:-250}
PHASE_S=${PHASE_S:-12}
GW_PORT=$PORT_BASE
declare -A NODE_PORT=([A]=$((PORT_BASE + 1)) [B]=$((PORT_BASE + 2)))
declare -A PEER=([A]=B [B]=A)
SHM=/td-demo-$$
for p in td_gateway td_state td_state_v2 td_strategy td_risk td_replay; do
    [[ -x $BIN/$p ]] || { echo "run_demo: $BIN/$p not found" >&2; exit 2; }
done
rm -rf "$OUT"
mkdir -p "$OUT/checkpoints"
OUT=$(cd "$OUT" && pwd)

declare -A PID RUN
FAILED=0
pids=()
cleanup() {
    for p in "${pids[@]}"; do kill -CONT "$p" 2>/dev/null; kill -9 "$p" 2>/dev/null; done
}
trap cleanup EXIT

log() { printf '[run_demo %s] %s\n' "$(date -u +%H:%M:%S)" "$*"; }
check() {  # check DESCRIPTION CONDITION...
    local what=$1
    shift
    if "$@"; then printf '  ok    %s\n' "$what"; else printf '  FAIL  %s\n' "$what"; FAILED=1; fi
}
stat_of() { sed -n "s/^$2=//p" "$OUT/$1.stats" 2>/dev/null | tail -n 1; }
is() { [[ "$1" == "$2" ]]; }
ge() { [[ -n $1 && $1 -ge $2 ]]; }
wait_log() {  # wait_log FILE PATTERN SECONDS
    local i
    for ((i = 0; i < $3 * 20; ++i)); do
        grep -q -- "$2" "$OUT/$1" 2>/dev/null && return 0
        sleep 0.05
    done
    log "timed out waiting for \"$2\" in $1"
    tail -n 5 "$OUT/$1" 2>/dev/null
    return 1
}

start_node() {  # start_node NAME ROLE [REPLICATE: replay (default) or delta] [SCHEMA_VERSION: 1 (default) or 2]
    local n=$1 run=$((${RUN[$1]:-0} + 1)) program=td_state
    [[ ${4:-1} == 2 ]] && program=td_state_v2
    RUN[$n]=$run
    "$BIN/$program" --name "$n" --role "$2" --replicate "${3:-replay}" --port "${NODE_PORT[$n]}" \
        --peer "127.0.0.1:${NODE_PORT[${PEER[$n]}]}" --gateway "127.0.0.1:$GW_PORT" --shm "$SHM" \
        --checkpoints "$OUT/checkpoints" --checkpoint-ms "$CHECKPOINT_MS" --failover-ms "$FAILOVER_MS" \
        --stats "$OUT/$n.$run.stats" > "$OUT/$n.$run.log" 2>&1 &
    PID[$n]=$!
    pids+=($!)
    log "node $n started as $2 ($n.$run${3:+, $3}, schema version ${4:-1})"
}
wait_status() {  # wait_status VAR PID: waits for the process, its exit status into VAR
    wait "$2"
    printf -v "$1" '%d' $?
}

log "output in $OUT"
"$BIN/td_gateway" --port "$GW_PORT" --feed-log "$OUT/feed.log" --stats "$OUT/gateway.stats" > "$OUT/gateway.log" 2>&1 &
GW=$!
pids+=($!)
sleep 0.2
start_node A primary
wait_log A.1.log "the gateway feeds this node" 10 || exit 1
start_node B replica
wait_log B.1.log "REPLICA READY" 10 || exit 1
"$BIN/td_strategy" --shm "$SHM" --stats "$OUT/strategy.stats" > "$OUT/strategy.log" 2>&1 &
STRATEGY=$!
pids+=($!)
sleep 1
"$BIN/td_risk" --nodes "127.0.0.1:${NODE_PORT[A]},127.0.0.1:${NODE_PORT[B]}" --stats "$OUT/risk.stats" > "$OUT/risk.log" 2>&1 &
RISK=$!
pids+=($!)
wait_log risk.log "JOINED" 10 || exit 1
log "risk joined the replica mid-session"

# 1. The primary crashes.
sleep "$PHASE_S"
log "1. crash: kill -9 the primary (A), after it wrote its statistics (SIGUSR1)"
kill -USR1 "${PID[A]}"
wait_log A.1.log "statistics written" 5 || exit 1
kill -9 "${PID[A]}"
wait "${PID[A]}" 2>/dev/null
wait_log B.1.log "TAKEOVER reason=primary lost" 10 || exit 1
start_node A replica
wait_log A.2.log "REPLICA READY" 10 || exit 1

# 2. A controlled handover (an upgrade, a host move).
sleep "$PHASE_S"
log "2. handover: SIGTERM the primary (B)"
kill -TERM "${PID[B]}"
wait_status B1_STATUS "${PID[B]}"
wait_log A.2.log "TAKEOVER reason=handover" 10 || exit 1
start_node B replica delta
wait_log B.2.log "REPLICA READY" 10 || exit 1

# 3. The primary stalls (a long GC pause, a hung disk): it is alive but silent.
sleep "$PHASE_S"
log "3. stall: SIGSTOP the primary (A) past ${FAILOVER_MS} ms"
kill -STOP "${PID[A]}"
wait_log B.2.log "TAKEOVER reason=timeout" 10 || { kill -CONT "${PID[A]}"; exit 1; }
sleep 0.2
log "   SIGCONT the old primary (A): the gateway fenced it"
kill -CONT "${PID[A]}"
wait_status A2_STATUS "${PID[A]}"
start_node A replica
wait_log A.3.log "REPLICA READY" 10 || exit 1

# 4. A rolling upgrade to version 2 of the schema, replica first; deltas while the
# versions differ (their logic may differ, so a replay could give another state).
sleep "$PHASE_S"
log "4. upgrade: the replica (A) is replaced by a version-2 replica"
kill -TERM "${PID[A]}"
wait_status A3_STATUS "${PID[A]}"
start_node A replica delta 2
wait_log A.4.log "REPLICA READY" 10 || exit 1
wait_log A.4.log "this replica is its writer" 10 || exit 1
log "   a second version-1 strategy opens the region the version-2 replica writes"
"$BIN/td_strategy" --shm "$SHM" --stats "$OUT/strategy2.stats" > "$OUT/strategy2.log" 2>&1 &
STRATEGY2=$!
pids+=($!)
wait_log strategy2.log "strategy: reading" 10 || exit 1
sleep "$PHASE_S"
log "   switch: SIGTERM the version-1 primary (B); the version-2 replica takes over"
kill -TERM "${PID[B]}"
wait_status B2_STATUS "${PID[B]}"
wait_log A.4.log "TAKEOVER reason=handover" 10 || exit 1
start_node B replica delta 1
wait_log B.3.log "REPLICA READY" 10 || exit 1
sleep 3  # a version-1 replica of the version-2 primary: three deltas with the image's digest
log "   the old primary (B) is replaced by a version-2 replica"
kill -TERM "${PID[B]}"
wait_status B3_STATUS "${PID[B]}"
# Deltas too: a replaying replica would start from the newest checkpoint, which
# can be from before the switch, and count executions version 1 applied.
start_node B replica delta 2
wait_log B.4.log "REPLICA READY" 10 || exit 1

# The end of the session.
sleep "$PHASE_S"
log "end: SIGTERM the gateway"
kill -TERM "$GW"
wait_status GW_STATUS "$GW"
wait_status A4_STATUS "${PID[A]}"
wait_status B4_STATUS "${PID[B]}"
wait_status RISK_STATUS "$RISK"
sleep 0.2
kill -TERM "$STRATEGY" "$STRATEGY2"
wait_status STRATEGY_STATUS "$STRATEGY"
wait_status STRATEGY2_STATUS "$STRATEGY2"
log "replaying the checkpoints"
"$BIN/td_replay" --checkpoints "$OUT/checkpoints" --feed "$OUT/feed.log" --verify --stats "$OUT/replay.stats" \
    > "$OUT/replay.log" 2>&1
REPLAY_STATUS=$?
trap - EXIT

echo
echo "== takeovers (node, reason, how it followed, sequence number, detect / promote / catch up / total ms, gap)"
echo "   (promote: replay hands the replica's buffer over; delta copies it into the prefaulted standby)"
for s in B.1 A.2 B.2 A.4; do
    printf '  %s  %-12s %-6s seq %-9s %6s / %6s / %6s / %6s ms  %s packets (%s messages)  state = exchange: %s\n' "$s" \
        "$(stat_of "$s" takeover1_reason)" "$(stat_of "$s" takeover1_replicate)" "$(stat_of "$s" takeover1_seq)" \
        "$(stat_of "$s" takeover1_detect_ms)" \
        "$(stat_of "$s" takeover1_promote_ms)" "$(stat_of "$s" takeover1_catch_up_ms)" "$(stat_of "$s" takeover1_total_ms)" \
        "$(stat_of "$s" takeover1_gap_packets)" "$(stat_of "$s" takeover1_gap_messages)" \
        "$(stat_of "$s" takeover1_state_matches_exchange)"
done
echo "== measures"
apply_of() { echo "$(stat_of "$1" apply_us_p50)/$(stat_of "$1" apply_us_p99)"; }
echo "  primary apply per period, p50/p99 us (each primary's own buffer):"
echo "    A.1 the first primary, opened before the open, replica replays: $(apply_of A.1), no touches"
echo "    B.1 took over by replay (the replica's buffer, its delta tracking stopped), replica replays: $(apply_of B.1), no touches"
echo "    B.2 took over by delta (a clone into the standby), replica replays: $(apply_of B.2), no touches"
echo "    A.2 took over by replay, replica follows by deltas: $(apply_of A.2) with touches," \
     "delta encode $(stat_of A.2 encode_us_p50)/$(stat_of A.2 encode_us_p99) us, $(stat_of A.2 delta_bytes_avg) bytes per delta"
for s in B.1 A.2 A.3; do
    how="the primary's snapshot"
    [[ $(stat_of "$s" start_from) == checkpoint ]] && how="a checkpoint (loaded and reserved in $(stat_of "$s" start_ms) ms)"
    echo "  replaying replica $s: started from $how at seq $(stat_of "$s" start_seq)," \
         "then $(stat_of "$s" start_gap_packets) packets from the gateway to catch up"
done
echo "  replaying replica (A.3): replay p50/p99 $(stat_of A.3 replay_us_p50)/$(stat_of A.3 replay_us_p99) us per period with touches," \
     "feed-to-replica p50/p99 $(stat_of A.3 lag_us_p50)/$(stat_of A.3 lag_us_p99) us," \
     "publication p50/p99 $(stat_of A.3 publish_us_p50)/$(stat_of A.3 publish_us_p99) us," \
     "checkpoint $(stat_of A.3 checkpoint_bytes) bytes, at most $(stat_of A.3 checkpoint_us_max) us"
echo "  strategy: $(stat_of strategy reads) lease reads, p50/p99 $(stat_of strategy read_us_p50)/$(stat_of strategy read_us_p99) us," \
     "longest without a new publication $(stat_of strategy max_stale_ms) ms"
echo "  risk: $(stat_of risk joins) joins, longest without a replica $(stat_of risk max_gap_ms) ms," \
     "feed-to-risk p50/p99 $(stat_of risk lag_us_p50)/$(stat_of risk lag_us_p99) us"
echo "  replay: $(stat_of replay jumps) jumps, p50 $(stat_of replay jump_ms_p50) ms, max $(stat_of replay jump_ms_max) ms"

echo "== checks"
check "crash: B took over after A's link closed, its state equals the exchange's" \
    is "$(stat_of B.1 takeover1_reason)/$(stat_of B.1 takeover1_replicate)/$(stat_of B.1 takeover1_state_matches_exchange)" \
    "primary lost/replay/yes"
check "handover: B stopped with status 0, A compared the digest at the gateway's mark and took over" \
    is "$B1_STATUS/$(stat_of A.2 handover_check)/$(stat_of A.2 takeover1_reason)/$(stat_of A.2 takeover1_state_matches_exchange)/$(stat_of gateway marks)" \
    "0/ok/handover/yes/1"
check "stall: B (a delta replica) took over on the timeout, its state equals the exchange's" \
    is "$(stat_of B.2 takeover1_reason)/$(stat_of B.2 takeover1_replicate)/$(stat_of B.2 takeover1_state_matches_exchange)" \
    "timeout/delta/yes"
ok_checks=1
for s in B.1 A.2 A.3; do  # the replicas that replayed the feed
    [[ $(stat_of "$s" replicate) == replay && $(stat_of "$s" checks_ok) -ge 1 && $(stat_of "$s" checks_bad) == 0 ]] || ok_checks=0
done
check "replay: every drift check equal (the primary's digest and the replica's at the same sequence number)" is "$ok_checks" 1
check "replay: a restarted replica starts from the newest checkpoint and the gateway's packets (no snapshot)" \
    is "$(stat_of B.1 start_from)/$(stat_of A.2 start_from)/$(stat_of A.3 start_from)" "snapshot/checkpoint/checkpoint"
check "delta: B followed A by deltas, none refused, the library's digests of the image equal" \
    is "$(stat_of B.2 replicate)/$(stat_of B.2 resyncs)/$([[ $(stat_of B.2 deltas_applied) -ge 1 && $(stat_of B.2 digests_checked) -ge 1 ]] && echo y)" \
    "delta/0/y"
check "stall: the gateway fenced A, which stopped with status 3" \
    is "$A2_STATUS/$(stat_of A.2 fenced)" "3/1"
check "gateway: fenced a primary, ended with status 0" is "$GW_STATUS/$([[ $(stat_of gateway fenced) -ge 1 ]] && echo y)" "0/y"
check "upgrade: the version-1 replica stopped, the version-1 primary handed over with status 0" \
    is "$A3_STATUS/$B2_STATUS/$(stat_of A.3 schema)/$(stat_of B.2 schema)" "0/0/1/1"
check "upgrade: the version-2 replica (A, delta) compared the digest and took over, its state equals the exchange's" \
    is "$(stat_of A.4 schema)/$(stat_of A.4 replicate)/$(stat_of A.4 handover_check)/$(stat_of A.4 takeover1_reason)/$(stat_of A.4 takeover1_state_matches_exchange)" \
    "2/delta/ok/handover/yes"
check "upgrade: B as a version-1 replica of the version-2 primary: no delta refused, the image's digest equal, version 2's field in its spare bytes" \
    is "$B3_STATUS/$(stat_of B.3 schema)/$(stat_of B.3 resyncs)/$([[ $(stat_of B.3 digests_checked) -ge 1 && $(stat_of B.3 spare_quotes) -ge 1 ]] && echo y)" \
    "0/1/0/y"
check "upgrade: version 2's field: the primary's trade count = the gateway's executions since it took the feed, the replica's = the primary's" \
    is "$(stat_of A.4 takeover1_seq)/$(stat_of A.4 trades)/$(stat_of B.4 trades)/$([[ $(stat_of A.4 trades) -ge 1 ]] && echo y)" \
    "$(stat_of gateway epoch_from_seq)/$(stat_of gateway epoch_fills)/$(stat_of A.4 trades)/y"
check "upgrade: the version-1 readers kept working: risk joined the version-2 replicas, the strategy read their publications" \
    is "$([[ $(stat_of A.4 subscribers_served) -ge 1 && $(stat_of B.4 subscribers_served) -ge 1 && $(stat_of A.4 publications) -ge 1 ]] && echo y)/$(stat_of risk schema)/$(stat_of strategy schema)" \
    "y/1/1"
check "upgrade: a version-1 strategy opened the region of the version-2 writer, its reads consistent, its last read the final state" \
    is "$STRATEGY2_STATUS/$(stat_of strategy2 schema)/$(stat_of strategy2 inconsistent)/$(stat_of strategy2 failed)/$(stat_of strategy2 last_digest)" \
    "0/1/0/0/$(stat_of A.4 end_digest)"
check "end: the primary's state equals the exchange's order set" is "$A4_STATUS/$(stat_of A.4 end_check)" "0/ok"
check "end: the replica's state equals the exchange's, its digest the primary's" is "$B4_STATUS/$(stat_of B.4 end_check)" "0/ok"
check "end: risk's digest equals the replica's" is "$RISK_STATUS/$(stat_of risk end_check)" "0/ok"
check "end: the strategy's last read is the final state" \
    is "$STRATEGY_STATUS/$(stat_of strategy last_digest)" "0/$(stat_of A.4 end_digest)"
check "strategy: lease reads all consistent" is "$(stat_of strategy inconsistent)/$(stat_of strategy failed)" "0/0"
ok_audits=1
for s in A.1 B.1 A.2 B.2 A.4; do  # A.1: its statistics just before the kill
    [[ $(stat_of "$s" audits_bad) == 0 && $(stat_of "$s" unknown_orders) == 0 && $(stat_of "$s" refused) == 0 &&
       $(stat_of "$s" index_growths) == 0 ]] || ok_audits=0
done
check "every primary: audits against the exchange passed, no unknown order, no growth" is "$ok_audits" 1
check "risk: joined mid-session and again after each change of replica" ge "$(stat_of risk joins)" 7
check "replay: every checkpoint reached from the one before" \
    is "$REPLAY_STATUS/$(stat_of replay mismatches)/$([[ $(stat_of replay jumps) -ge 3 ]] && echo y)" "0/0/y"
echo
if ((FAILED)); then
    echo "run_demo: FAILED (logs in $OUT)"
    exit 1
fi
echo "run_demo: all checks passed"
